#pragma once
// pic16lc_smc.hpp — the Xbox system management controller: a PIC16LC
// microcontroller at SMBus 0x10 (fan, LEDs, DVD tray, A/V pack, power,
// events).  Its behaviour is the Xbox firmware's (xemu's SMC, xboxdevwiki).
#include "chip/chip_link.hpp"
#include "cpu/log.hpp"
#include <atomic>
#include <cstdint>
#include <cstring>

namespace chip {
inline namespace mcu {



// ======================== SMC Command Bytes ================================
// The SMC (PIC16LC microcontroller) at address 0x10 handles system management.

namespace pic16lc_smc {
static constexpr uint8_t SMC_VERSION      = 0x01;  // read: firmware version
static constexpr uint8_t TRAY_STATE       = 0x03;  // read: DVD tray state
static constexpr uint8_t AV_PACK          = 0x04;  // read: A/V pack type
static constexpr uint8_t FAN_MODE         = 0x05;  // write: fan control mode
static constexpr uint8_t FAN_SPEED        = 0x06;  // read/write: fan speed (0-50)
static constexpr uint8_t LED_OVERRIDE     = 0x07;  // write: LED state
static constexpr uint8_t LED_STATES       = 0x08;  // write: LED blink pattern
static constexpr uint8_t CPU_TEMP         = 0x09;  // read: CPU temperature (°C)
static constexpr uint8_t MB_TEMP          = 0x0A;  // read: motherboard temp (°C)
static constexpr uint8_t TRAY_EJECT       = 0x0C;  // write: eject/close tray
// 0x0E-0x10 and 0x1B as Xbox Linux's PIC page and xemu name them.
static constexpr uint8_t SCRATCH          = 0x0E;  // write: scratch (error code) register
static constexpr uint8_t SCRATCH_READ     = 0x0F;  // read: what SCRATCH holds
static constexpr uint8_t FAN_READBACK     = 0x10;  // read: the fan speed (0-50)
static constexpr uint8_t KERNEL_SCRATCH   = 0x1B;  // read/write: the kernel's flags across reboots

// SMC response values
// SMC_VERSION reads the PIC version string a character at a time; writing
// the register sets the index (xemu's SMC, xboxdevwiki "PIC version
// string").  The board's string (Pic16lcSmc::version, set from the board
// table); this one until then: "P05", the PIC of retail board 1.1
// (xboxdevwiki Xboxen Info).
static constexpr char    PIC_VERSION[4]   = "P05";
// TRAY_STATE values (xemu's SMC_REG_TRAYSTATE_*)
static constexpr uint8_t TRAY_OPEN        = 0x10;
static constexpr uint8_t TRAY_NO_MEDIA    = 0x40;  // closed, no disc
static constexpr uint8_t TRAY_MEDIA       = 0x60;  // closed, a disc detected
// TRAY_EJECT writes
static constexpr uint8_t EJECT_OPEN       = 0x00;
static constexpr uint8_t EJECT_LOAD       = 0x01;
// AV pack (AV_PACK reads; xemu's SMC_REG_AVPACK_*)
static constexpr uint8_t AVPACK_SCART     = 0x00;
static constexpr uint8_t AVPACK_HDTV      = 0x01;  // HDTV A/V pack (component)
static constexpr uint8_t AVPACK_VGA       = 0x02;
static constexpr uint8_t AVPACK_RFU       = 0x03;
static constexpr uint8_t AVPACK_SVIDEO    = 0x04;
static constexpr uint8_t AVPACK_COMPOSITE = 0x06;  // standard A/V cable
static constexpr uint8_t AVPACK_NONE      = 0x07;

static constexpr uint8_t CHALLENGE_0      = 0x1C;  // read: boot challenge byte 0
static constexpr uint8_t CHALLENGE_1      = 0x1D;  // read: boot challenge byte 1
static constexpr uint8_t CHALLENGE_2      = 0x1E;  // read: boot challenge byte 2
static constexpr uint8_t CHALLENGE_3      = 0x1F;  // read: boot challenge byte 3
static constexpr uint8_t RESPONSE_0       = 0x20;  // write: the 2BL's challenge response, low byte
static constexpr uint8_t RESPONSE_1       = 0x21;  // write: high byte
// The challenge the PIC hands the 2BL (xboxdevwiki, PIC: random on the
// hardware).  Fixed here, so runs repeat; any non-zero value does: a stock
// 1.0 2BL halts on an all-zero challenge (observed with the Complex 4627
// BIOS).  The response is taken without a check (the hardware PIC resets a
// machine that answers wrongly).
static constexpr uint8_t BOOT_CHALLENGE[4] = {0x5A, 0x3C, 0xA5, 0xC3};
static constexpr uint8_t RESET_ON_EJECT   = 0x19;  // write: reset-on-eject flag
static constexpr uint8_t INTERRUPT_REASON = 0x11;  // read: interrupt reason (clears it)
static constexpr uint8_t INTERRUPT_ENABLE = 0x1A;  // write: report events (nboxkrnl writes 1)
// INTERRUPT_REASON bits (nboxkrnl hw_io.hpp names; xemu's meanings)
static constexpr uint8_t REASON_SHUTDOWN     = 0x01;  // power button
static constexpr uint8_t REASON_TRAY_DETECTED = 0x02; // tray closed
static constexpr uint8_t REASON_TRAY_OPENED  = 0x04;  // tray opening
static constexpr uint8_t REASON_NEW_AV_PACK  = 0x08;  // AV pack plugged in
static constexpr uint8_t REASON_NO_AV_PACK   = 0x10;  // AV pack unplugged
static constexpr uint8_t REASON_TRAY_EJECT   = 0x20;  // eject button
static constexpr uint8_t REASON_TRAY_CLOSED  = 0x40;  // tray closing
static constexpr uint8_t POWER_OFF        = 0x02;  // write: power off / reset (POWER_*)
// POWER writes (Xbox Linux's SMC_SUBCMD_POWER_*, xemu's SMC_REG_POWER_*)
static constexpr uint8_t POWER_RESET      = 0x01;
static constexpr uint8_t POWER_CYCLE      = 0x40;
static constexpr uint8_t POWER_SHUTDOWN   = 0x80;
// An AV pack by name (hdtv, composite, svideo, rfu, scart, vga, none; the
// --av-pack option, settings).
inline bool av_pack_from_name(const char* name, uint8_t& pack) {
    static const struct { const char* n; uint8_t v; } packs[] = {
        { "hdtv", AVPACK_HDTV }, { "composite", AVPACK_COMPOSITE }, { "svideo", AVPACK_SVIDEO },
        { "rfu", AVPACK_RFU },   { "scart", AVPACK_SCART },         { "vga", AVPACK_VGA },
        { "none", AVPACK_NONE },
    };
    for (const auto& p : packs)
        if (std::strcmp(name, p.n) == 0) { pack = p.v; return true; }
    return false;
}
} // namespace pic16lc_smc

struct Pic16lcSmc {
    static constexpr ChipInfo INFO = {"PIC16LC", "Microchip", "Xbox system management controller (PIC16LC)"};
    static constexpr uint8_t ADDRESS = 0x10;

    uint8_t fan_mode    = 0;
    uint8_t fan_speed   = 20;   // default ~40% speed
    uint8_t led_mode    = 0;
    uint8_t led_states  = 0x01; // default: green
    uint8_t scratch     = 0;
    uint8_t kernel_scratch = 0;
    uint8_t ver_index   = 0;    // next PIC version string character
    const char* version = pic16lc_smc::PIC_VERSION;   // the board's (3 characters)
    uint8_t reset_eject = 0;
    // Events: reported (reason latched, EXTSMI# pulsed) once the guest has
    // enabled them; INTERRUPT_REASON reads and clears the latch.
    bool    irq_enabled = false;
    uint8_t irq_reason  = 0;
    void  (*extsmi)(void*)  = nullptr;   // the EXTSMI# line (ACPI GPE0)
    void*   extsmi_user     = nullptr;

    // An event (pic16lc_smc::REASON_* bits), e.g. the eject or power button.
    void event(uint8_t reason) {
        if (!irq_enabled) return;
        irq_reason |= reason;
        if (extsmi) extsmi(extsmi_user);
    }

    // The DVD tray (TRAY_STATE): moved by the guest's TRAY_EJECT writes (the
    // eject button only reports; the kernel answers it with an eject), and
    // what the drive sees of it (tray_moved: open, closed).  Instant: the
    // mechanism's travel time is not modelled.
    bool  tray_open = false;
    bool (*disc_present)(void*) = nullptr;   // the drive has a disc
    void  (*tray_moved)(void*, bool open) = nullptr;
    void*   tray_user = nullptr;
    uint8_t av_pack = pic16lc_smc::AVPACK_HDTV;      // the machine's option
    // The last POWER write (pic16lc_smc::POWER_SHUTDOWN / RESET / CYCLE; 0: none),
    // for the host to act on (the frontend polls it; any thread).  power_fn
    // is told at once (setup: a shutdown ends the CPU's run).
    std::atomic<uint8_t> power_request{0};
    void  (*power_fn)(void*, uint8_t) = nullptr;
    void*   power_user = nullptr;

    uint8_t tray_state() const {
        if (tray_open) return pic16lc_smc::TRAY_OPEN;
        return disc_present && disc_present(tray_user) ? pic16lc_smc::TRAY_MEDIA : pic16lc_smc::TRAY_NO_MEDIA;
    }
    void move_tray(bool open) {
        if (open == tray_open) return;
        tray_open = open;
        if (tray_moved) tray_moved(tray_user, open);
        event(open ? pic16lc_smc::REASON_TRAY_OPENED : pic16lc_smc::REASON_TRAY_DETECTED);
    }
    // Front panel and connectors (host side).
    void press_eject() { event(pic16lc_smc::REASON_TRAY_EJECT); }
    void press_power() { event(pic16lc_smc::REASON_SHUTDOWN); }
    void set_av_pack(uint8_t pack) {
        if (pack == av_pack) return;
        const bool was_none = av_pack == pic16lc_smc::AVPACK_NONE;
        av_pack = pack;
        if (pack == pic16lc_smc::AVPACK_NONE) event(pic16lc_smc::REASON_NO_AV_PACK);
        else if (was_none) event(pic16lc_smc::REASON_NEW_AV_PACK);
        else event(pic16lc_smc::REASON_NO_AV_PACK | pic16lc_smc::REASON_NEW_AV_PACK);   // swapped
    }

    // A register read (any protocol: the data byte).
    uint8_t read(uint8_t cmd) {
        switch (cmd) {
        case pic16lc_smc::SMC_VERSION: {
            const uint8_t c = uint8_t(version[ver_index % 3]);
            ver_index = uint8_t((ver_index + 1) % 3);
            return c;
        }
        case pic16lc_smc::TRAY_STATE:       return tray_state();
        case pic16lc_smc::AV_PACK:          return av_pack;
        case pic16lc_smc::FAN_SPEED:        return fan_speed;
        case pic16lc_smc::CPU_TEMP:         return 40;   // 40°C
        case pic16lc_smc::MB_TEMP:          return 35;   // 35°C
        case pic16lc_smc::SCRATCH:
        case pic16lc_smc::SCRATCH_READ:     return scratch;
        case pic16lc_smc::FAN_READBACK:     return fan_speed;
        case pic16lc_smc::KERNEL_SCRATCH:   return kernel_scratch;
        case pic16lc_smc::INTERRUPT_REASON: {
            const uint8_t r = irq_reason;
            irq_reason = 0;
            return r;
        }
        case pic16lc_smc::CHALLENGE_0: case pic16lc_smc::CHALLENGE_1:
        case pic16lc_smc::CHALLENGE_2: case pic16lc_smc::CHALLENGE_3:
            return pic16lc_smc::BOOT_CHALLENGE[cmd - pic16lc_smc::CHALLENGE_0];
        default:                    return 0;
        }
    }
    // A register write.
    void write(uint8_t cmd, uint8_t v) {
        switch (cmd) {
        case pic16lc_smc::FAN_MODE:         fan_mode    = v; break;
        case pic16lc_smc::FAN_SPEED:        fan_speed   = v; break;
        // The LEDs and the scratch register carry a kernel's boot and fatal
        // error state (a flashing LED pattern, the error-display bit), logged.
        case pic16lc_smc::LED_OVERRIDE:
            led_mode = v;
            xlog::print(xlog::Level::info, "[smc] LED mode %02X\n", v);
            break;
        case pic16lc_smc::LED_STATES:
            led_states = v;
            xlog::print(xlog::Level::info, "[smc] LED pattern %02X\n", v);
            break;
        case pic16lc_smc::SCRATCH:
            scratch = v;
            xlog::print(xlog::Level::info, "[smc] scratch %02X\n", v);
            break;
        case pic16lc_smc::KERNEL_SCRATCH:   kernel_scratch = v; break;
        case pic16lc_smc::SMC_VERSION:      ver_index   = uint8_t(v % 3); break;
        case pic16lc_smc::RESET_ON_EJECT:   reset_eject = v; break;
        case pic16lc_smc::INTERRUPT_ENABLE: irq_enabled = v != 0; break;
        case pic16lc_smc::TRAY_EJECT:
            if (v == pic16lc_smc::EJECT_OPEN) move_tray(true);
            else if (v == pic16lc_smc::EJECT_LOAD) move_tray(false);
            break;
        case pic16lc_smc::POWER_OFF:
            xlog::print(xlog::Level::info, "[smc] power %02X\n", v);
            power_request.store(v, std::memory_order_release);
            if (power_fn) power_fn(power_user, v);
            break;
        default: break;
        }
    }
};

// Save states (the board's version string and AV pack are the machine's).
template<class Ar> void state(Ar& ar, Pic16lcSmc& m) {
    ar(m.fan_mode, m.fan_speed, m.led_mode, m.led_states, m.scratch, m.kernel_scratch, m.ver_index, m.reset_eject,
       m.irq_enabled, m.irq_reason, m.tray_open);
    uint8_t power = m.power_request.load(std::memory_order_acquire);
    ar(power);
    if (ar.stores()) m.power_request.store(power, std::memory_order_release);
}

} // namespace mcu
} // namespace chip
