#pragma once
// SMBus controller stub — EEPROM, SMC, video encoders.
//
// Flat register array indexed by (port & 0xF), matching the PGRAPH/APU
// pattern.  Named constants in the smbus:: namespace mirror Xbox SMBus
// I/O port register layout.
//
// The video encoder is one of three chips, as on the boards: a Conexant
// CX25871 at 0x45 (the default), a Focus FS454 at 0x6A or the Xcalibur at
// 0x70 (1.6 boards).  The one present is a 256-byte register file, as in
// xemu (smbus_cx25871.c, smbus_fs454.c, smbus_xcalibur.c): writes store
// at the command byte and up, reads return from it.
//
// The devices on the bus: the SMC (0x10), the EEPROM (0x54), the ADM1032
// temperature sensor (0x4C) and the board's video encoder.  Any other
// address (the two absent encoders included) does not acknowledge: the
// transaction ends with a protocol error (status bit 2) instead of the done
// bit, as xemu's controller reports a NACK.  The second host controller
// (I/O BAR2 of the SMBus function, 0xC200; the X-codes enable it) has no
// devices: every transaction there ends in a protocol error.
//
// The interrupt (`irq`, IRQ 11 on the Xbox) is raised at the end of a
// transaction only with the interrupt enable bit (GE_HCYC_EN) set in the
// control register: nboxkrnl's HAL sets it and waits for the interrupt,
// oxkrnl polls the status without it.
#include "chip_link.hpp"
#include <atomic>
#include <cstdint>
#include <cstring>

namespace xbox {

// ======================== SMBus Register Offsets ===========================
// Port-relative offsets (port & 0xF).

namespace smbus {
static constexpr uint32_t STATUS  = 0x00;   // interrupt / completion status (W1C)
static constexpr uint32_t CONTROL = 0x02;   // transaction trigger
static constexpr uint32_t ADDRESS = 0x04;   // target device address + R/W bit
static constexpr uint32_t DATA    = 0x06;   // data byte
static constexpr uint32_t COMMAND = 0x08;   // SMBus command byte
static constexpr uint32_t FIFO    = 0x09;   // block transfer FIFO

// STATUS register bits
static constexpr uint8_t  STAT_PRERR = 0x04; // protocol error: no acknowledge (W1C)
static constexpr uint8_t  STAT_DONE = 0x10; // transaction complete (W1C)

// CONTROL register bits
static constexpr uint8_t  GE_SEND_RECV = 1;  // send / receive byte (no command)
static constexpr uint8_t  GE_RW_BYTE  = 2;   // byte protocol
static constexpr uint8_t  GE_RW_WORD  = 3;   // word protocol
static constexpr uint8_t  GE_RW_BLOCK = 5;   // block protocol
static constexpr uint8_t  GE_HOST_STC = 0x08; // start cycle
static constexpr uint8_t  GE_HCYC_EN  = 0x10; // interrupt enable
static constexpr uint8_t  PROTO_MASK  = 0x07; // low 3 bits = protocol

// Well-known SMBus device addresses (7-bit)
static constexpr uint8_t  DEV_SMC       = 0x10;  // PIC16LC system management controller
static constexpr uint8_t  DEV_EEPROM    = 0x54;  // 256-byte configuration EEPROM
static constexpr uint8_t  DEV_CONEXANT  = 0x45;  // Conexant CX25871 video encoder
static constexpr uint8_t  DEV_TEMP_SENS = 0x4C;  // ADM1032 temperature sensor
static constexpr uint8_t  DEV_FOCUS     = 0x6A;  // Focus FS454 video encoder
static constexpr uint8_t  DEV_XCALIBUR  = 0x70;  // Xcalibur video encoder (1.6)
} // namespace smbus

// ADM1032 temperature sensor (Analog Devices data sheet register map).
// Reads at the command byte; the limit/configuration registers are written
// through their own write addresses.
namespace adm1032 {
static constexpr uint8_t LOCAL_TEMP   = 0x00;  // board (sensor die) temperature, degrees C
static constexpr uint8_t REMOTE_TEMP  = 0x01;  // remote diode: the CPU
static constexpr uint8_t STATUS_REG   = 0x02;
static constexpr uint8_t CONFIG_R     = 0x03, CONFIG_W     = 0x09;
static constexpr uint8_t CONVRATE_R   = 0x04, CONVRATE_W   = 0x0A;
static constexpr uint8_t LOCAL_HIGH_R = 0x05, LOCAL_HIGH_W = 0x0B;
static constexpr uint8_t LOCAL_LOW_R  = 0x06, LOCAL_LOW_W  = 0x0C;
static constexpr uint8_t REMOTE_HIGH_R = 0x07, REMOTE_HIGH_W = 0x0D;
static constexpr uint8_t REMOTE_LOW_R = 0x08, REMOTE_LOW_W = 0x0E;
static constexpr uint8_t ONE_SHOT     = 0x0F;
static constexpr uint8_t REMOTE_FRAC  = 0x10;  // remote temperature, fraction (bits 7:5)
static constexpr uint8_t MFR_ID       = 0xFE;  // 0x41: Analog Devices
// Readings: the SMC's CPU / board temperature registers report the same.
static constexpr uint8_t CPU_C   = 40;
static constexpr uint8_t BOARD_C = 35;
} // namespace adm1032

// ======================== SMC Command Bytes ================================
// The SMC (PIC16LC microcontroller) at address 0x10 handles system management.

namespace smc {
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
static constexpr uint8_t SCRATCH          = 0x0E;  // read/write: scratch register

// SMC response values
// SMC_VERSION reads the PIC version string a character at a time; writing
// the register sets the index (xemu's SMC, xboxdevwiki "PIC version
// string").  "P01": the v1.0 retail PIC.
static constexpr char    PIC_VERSION[4]   = "P01";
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
static constexpr uint8_t AVTYPE_COMPOSITE = 0x05;  // composite video output

static constexpr uint8_t CHALLENGE_0      = 0x1C;  // read: boot challenge byte 0
static constexpr uint8_t CHALLENGE_1      = 0x1D;  // read: boot challenge byte 1
static constexpr uint8_t CHALLENGE_2      = 0x1E;  // read: boot challenge byte 2
static constexpr uint8_t CHALLENGE_3      = 0x1F;  // read: boot challenge byte 3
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
static constexpr uint8_t AV_TYPE          = 0x0F;  // read: AV type indicator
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
} // namespace smc

// =========================== SMBus State ==================================

// The video encoder on the board (XboxOptions::video_encoder).
enum class VideoEncoder : uint8_t { Conexant, Focus, Xcalibur };

inline uint8_t video_encoder_address(VideoEncoder e) {
    return e == VideoEncoder::Focus ? smbus::DEV_FOCUS : e == VideoEncoder::Xcalibur ? smbus::DEV_XCALIBUR
                                                                                     : smbus::DEV_CONEXANT;
}

struct SmbusState {
    static constexpr ChipInfo INFO = {"MCPX SMBus", "NVIDIA", "MCPX SMBus host controller"};
    static constexpr ChipInfo EEPROM_INFO = {"24C02", "", "24C02-class serial EEPROM (256 bytes)"};
    static constexpr uint32_t REG_COUNT = 16;
    uint8_t regs[REG_COUNT] = {};
    uint8_t eeprom[256] = {};
    // The EEPROM's internal write cycle (24C02 parts: Microchip 24LC02B
    // TWC and ST M24C02-R tW, 5 ms maximum each; Microchip gives 3 ms
    // typical): after a write the chip does not acknowledge its address
    // until the cycle ends (acknowledge polling).  Which part a console has
    // and its actual time are not known; the model takes the 5 ms maximum.
    // The machine's clock (`clock`, `clock_hz` ticks a second); without a
    // clock writes complete at once.
    static constexpr uint64_t EEPROM_WRITE_MS = 5;
    const uint64_t* clock = nullptr;
    uint64_t clock_hz = 0;
    uint64_t eeprom_busy_until = 0;
    bool eeprom_busy() const { return clock && *clock < eeprom_busy_until; }

    // FIFO buffer for block reads/writes.
    uint8_t fifo[32] = {};
    int     fifo_pos = 0;
    int     fifo_len = 0;

    // The interrupt at the end of a transaction.
    IrqLine irq;
    // A host controller with no devices behind it (the second one, 0xC200).
    bool empty_bus = false;
    // ADM1032 registers, indexed by the read address.
    uint8_t adm_regs[256] = {};

    // SMC state (PIC16LC at address 0x10)
    uint8_t smc_fan_mode    = 0;
    uint8_t smc_fan_speed   = 20;   // default ~40% speed
    uint8_t smc_led_mode    = 0;
    uint8_t smc_led_states  = 0x01; // default: green
    uint8_t smc_scratch     = 0;
    uint8_t smc_ver_index   = 0;   // next PIC version string character
    uint8_t smc_reset_eject = 0;
    // SMC events: reported (reason latched, EXTSMI# pulsed) once the guest
    // has enabled them; INTERRUPT_REASON reads and clears the latch.
    bool    smc_irq_enabled = false;
    uint8_t smc_irq_reason  = 0;
    void  (*extsmi)(void*)  = nullptr;   // the EXTSMI# line (ACPI GPE0)
    void*   extsmi_user     = nullptr;

    // An SMC event (smc::REASON_* bits), e.g. the eject or power button.
    void smc_event(uint8_t reason) {
        if (!smc_irq_enabled) return;
        smc_irq_reason |= reason;
        if (extsmi) extsmi(extsmi_user);
    }

    // The DVD tray (TRAY_STATE): moved by the guest's TRAY_EJECT writes (the
    // eject button only reports; the kernel answers it with an eject), and
    // what the drive sees of it (tray_moved: open, closed).  Instant: the
    // mechanism's travel time is not modelled.
    bool  smc_tray_open = false;
    bool (*disc_present)(void*) = nullptr;   // the drive has a disc
    void  (*tray_moved)(void*, bool open) = nullptr;
    void*   tray_user = nullptr;
    uint8_t smc_av_pack = smc::AVPACK_HDTV;   // XboxOptions::av_pack
    // The last POWER write (smc::POWER_SHUTDOWN / RESET / CYCLE; 0: none),
    // for the host to act on (the frontend polls it; any thread).  power_fn
    // is told at once (setup: a shutdown ends the CPU's run).
    std::atomic<uint8_t> smc_power_request{0};
    void  (*power_fn)(void*, uint8_t) = nullptr;
    void*   power_user = nullptr;
    uint8_t tray_state() const {
        if (smc_tray_open) return smc::TRAY_OPEN;
        return disc_present && disc_present(tray_user) ? smc::TRAY_MEDIA : smc::TRAY_NO_MEDIA;
    }
    void move_tray(bool open) {
        if (open == smc_tray_open) return;
        smc_tray_open = open;
        if (tray_moved) tray_moved(tray_user, open);
        smc_event(open ? smc::REASON_TRAY_OPENED : smc::REASON_TRAY_DETECTED);
    }
    // Front panel and connectors (host side).
    void press_eject() { smc_event(smc::REASON_TRAY_EJECT); }
    void press_power() { smc_event(smc::REASON_SHUTDOWN); }
    void set_av_pack(uint8_t pack) {
        if (pack == smc_av_pack) return;
        const bool was_none = smc_av_pack == smc::AVPACK_NONE;
        smc_av_pack = pack;
        if (pack == smc::AVPACK_NONE) smc_event(smc::REASON_NO_AV_PACK);
        else if (was_none) smc_event(smc::REASON_NEW_AV_PACK);
        else smc_event(smc::REASON_NO_AV_PACK | smc::REASON_NEW_AV_PACK);   // swapped
    }

    // The video encoder present and its registers (zero at power-on, as
    // xemu's); `encoder_ptr` is the register a receive-byte reads next.
    VideoEncoder video_encoder = VideoEncoder::Conexant;
    uint8_t encoder_regs[256] = {};
    uint8_t encoder_ptr = 0;
    // Called after the guest writes encoder registers (setup.hpp: the
    // refresh rate follows the encoder's timing).
    void (*encoder_written)(void* user) = nullptr;
    void* encoder_written_user = nullptr;
    uint8_t adm_ptr = 0;           // ADM1032 address pointer (receive byte)

    SmbusState() {
        init_eeprom();
        init_adm1032();
    }

    // Power-on values (data sheet): limits 85 C high / 0 C low, 8 conversions
    // per second (code 8), THERM limits 85 C, hysteresis 10 C.
    void init_adm1032() {
        namespace a = adm1032;
        memset(adm_regs, 0, sizeof adm_regs);
        adm_regs[a::LOCAL_TEMP]   = a::BOARD_C;
        adm_regs[a::REMOTE_TEMP]  = a::CPU_C;
        adm_regs[a::CONVRATE_R]   = 0x08;
        adm_regs[a::LOCAL_HIGH_R] = 85;
        adm_regs[a::REMOTE_HIGH_R] = 85;
        adm_regs[0x19] = 85;          // remote THERM limit
        adm_regs[0x20] = 85;          // local THERM limit
        adm_regs[0x21] = 10;          // THERM hysteresis
        adm_regs[0x22] = 0x01;        // consecutive ALERT
        adm_regs[a::MFR_ID] = 0x41;
    }

    // An ADM1032 write: the write addresses alias the read registers.
    void adm1032_write(uint8_t cmd, uint8_t v) {
        namespace a = adm1032;
        switch (cmd) {
        case a::CONFIG_W:      adm_regs[a::CONFIG_R] = v; break;
        case a::CONVRATE_W:    adm_regs[a::CONVRATE_R] = v; break;
        case a::LOCAL_HIGH_W:  adm_regs[a::LOCAL_HIGH_R] = v; break;
        case a::LOCAL_LOW_W:   adm_regs[a::LOCAL_LOW_R] = v; break;
        case a::REMOTE_HIGH_W: adm_regs[a::REMOTE_HIGH_R] = v; break;
        case a::REMOTE_LOW_W:  adm_regs[a::REMOTE_LOW_R] = v; break;
        case 0x19: case 0x20: case 0x21: case 0x22: adm_regs[cmd] = v; break;
        default: break;        // one-shot and read-only registers
        }
    }

    // The built-in EEPROM (no user EEPROM imported): the layout of a real
    // console's (xboxdevwiki "EEPROM"), with valid factory and user section
    // checksums, and the defaults HLE's synthesised image has (XC_MAX_ALL):
    // NTSC-M, game region North America, English, DVD region 1.
    //   0x00-0x2B  security section: zero (no encryption; the game region
    //              at 0x2C stays plain: 1 = North America)
    //   0x30       factory checksum over 0x34-0x5F
    //   0x34       serial [12], 0x40 MAC [6], 0x48 online key [16] (zero),
    //   0x58       video standard (0x00400100 NTSC-M)
    //   0x60       user checksum over 0x64-0xBF
    //   0x90       language (1 English), 0x94 video flags, 0x98 audio flags
    //              (0: stereo), 0x9C-0xA4 parental control (0: none),
    //   0xBC       DVD region (1)
    void init_eeprom() {
        memset(eeprom, 0, sizeof(eeprom));
        eeprom[0x2C] = 0x01;                                  // game region: North America
        memcpy(eeprom + 0x34, "000000000000", 12);            // serial
        static const uint8_t mac[6] = { 0x00, 0x50, 0xF2, 0x00, 0x00, 0x01 };
        memcpy(eeprom + 0x40, mac, 6);
        put_eeprom32(0x58, 0x00400100);                       // video standard: NTSC-M
        put_eeprom32(0x90, 1);                                // language: English
        put_eeprom32(0xBC, 1);                                // DVD region 1
        refresh_eeprom_checksums();
    }
    void put_eeprom32(size_t off, uint32_t v) { memcpy(eeprom + off, &v, 4); }
    // The section checksums (32-bit words summed with the carries folded
    // in, inverted): factory at 0x30 over 0x34-0x5F, user at 0x60 over
    // 0x64-0xBF.
    static uint32_t eeprom_checksum(const uint8_t* p, size_t len) {
        uint64_t sum = 0;
        for (size_t i = 0; i + 4 <= len; i += 4) { uint32_t w; memcpy(&w, p + i, 4); sum += w; }
        const uint32_t low = uint32_t(sum);
        uint32_t s = uint32_t(sum >> 32) + low;
        if (s < low) ++s;   // the fold's own carry back in (add, adc 0)
        return ~s;
    }
    void refresh_eeprom_checksums() {
        put_eeprom32(0x30, eeprom_checksum(eeprom + 0x34, 0x2C));
        put_eeprom32(0x60, eeprom_checksum(eeprom + 0x64, 0x5C));
    }
};

// ========================== I/O Handlers ==================================

inline uint32_t smbus_io_read(uint16_t port, unsigned size, void* user) {
    auto* s = static_cast<SmbusState*>(user);
    uint32_t r = port & 0xF;
    if (r == smbus::FIFO) {
        if (s->fifo_pos < s->fifo_len)
            return s->fifo[s->fifo_pos++];
        return 0;
    }
    if (r == smbus::DATA && size == 2) return s->regs[r] | uint32_t(s->regs[r + 1]) << 8;   // word data
    if (r < SmbusState::REG_COUNT) return s->regs[r];
    return 0;
}

inline void smbus_io_write(uint16_t port, uint32_t val, unsigned size, void* user) {
    auto* s = static_cast<SmbusState*>(user);
    uint32_t r = port & 0xF;
    if (r >= SmbusState::REG_COUNT) return;

    switch (r) {
    case smbus::STATUS:
        s->regs[r] &= ~(uint8_t)val;   // W1C
        // Lower IRQ when status is cleared.
        if (!(s->regs[r] & smbus::STAT_DONE))
            s->irq.lower();
        return;
    case smbus::CONTROL: {
        // Only a write with the start bit runs a cycle (Linux's i2c-amd756
        // writes the cycle type first, then reads it back and adds the
        // start bit); the start bit itself does not stick.
        s->regs[r] = (uint8_t)(val & ~smbus::GE_HOST_STC);
        if (!(val & smbus::GE_HOST_STC)) return;
        uint8_t dev_addr = s->regs[smbus::ADDRESS] >> 1;
        bool is_read = (s->regs[smbus::ADDRESS] & 1) != 0;
        uint8_t cmd = s->regs[smbus::COMMAND];
        uint8_t proto = val & smbus::PROTO_MASK;
        const bool encoder = dev_addr == video_encoder_address(s->video_encoder);
        const bool present = !s->empty_bus &&
            (encoder || dev_addr == smbus::DEV_SMC || (dev_addr == smbus::DEV_EEPROM && !s->eeprom_busy()) ||
             dev_addr == smbus::DEV_TEMP_SENS);
        s->regs[smbus::STATUS] |= present ? smbus::STAT_DONE : smbus::STAT_PRERR;

        if (!present) {
            // No device answers at this address: no acknowledge.
        } else if (dev_addr == smbus::DEV_TEMP_SENS) {
            uint8_t& lo = s->regs[smbus::DATA];
            if (proto == smbus::GE_SEND_RECV) {            // receive: the register last addressed
                if (is_read) lo = s->adm_regs[s->adm_ptr];
                else s->adm_ptr = cmd;
            } else if (proto == smbus::GE_RW_BYTE || proto == smbus::GE_RW_WORD) {
                s->adm_ptr = cmd;
                if (is_read) {
                    lo = s->adm_regs[cmd];
                    s->regs[smbus::DATA + 1] = 0;
                } else {
                    s->adm1032_write(cmd, lo);
                }
            }
        } else if (encoder) {
            uint8_t* e = s->encoder_regs;
            uint8_t& lo = s->regs[smbus::DATA];
            uint8_t& hi = s->regs[smbus::DATA + 1];
            if (proto == smbus::GE_SEND_RECV) {             // receive: the next register; send: set it
                if (is_read) lo = e[s->encoder_ptr++];
                else s->encoder_ptr = cmd;
            } else if (proto == smbus::GE_RW_WORD) {        // two registers, low byte first
                if (is_read) { lo = e[cmd]; hi = e[(uint8_t)(cmd + 1)]; }
                else { e[cmd] = lo; if (cmd < 255) e[cmd + 1] = hi; }   // writes stop at the last register
                s->encoder_ptr = (uint8_t)(cmd + 2);
                if (!is_read && s->encoder_written) s->encoder_written(s->encoder_written_user);
            } else if (proto == smbus::GE_RW_BLOCK) {
                if (is_read) {
                    int block_len = s->regs[smbus::DATA];
                    if (block_len > 32) block_len = 32;
                    s->fifo_pos = 0;
                    s->fifo_len = block_len;
                    for (int i = 0; i < block_len; ++i) s->fifo[i] = e[(uint8_t)(cmd + i)];
                }
            } else if (proto == smbus::GE_RW_BYTE) {        // byte data
                if (is_read) lo = e[cmd];
                else e[cmd] = lo;
                s->encoder_ptr = (uint8_t)(cmd + 1);
                if (!is_read && s->encoder_written) s->encoder_written(s->encoder_written_user);
            }
        } else if (dev_addr == smbus::DEV_EEPROM) {
            if (proto == smbus::GE_RW_BLOCK) {
                // Block read/write: DATA register holds block length.
                int block_len = s->regs[smbus::DATA];
                if (block_len > 32) block_len = 32;
                if (is_read) {
                    s->fifo_pos = 0;
                    s->fifo_len = block_len;
                    for (int i = 0; i < block_len; ++i)
                        s->fifo[i] = (cmd + i < 256) ? s->eeprom[cmd + i] : 0;
                } else {
                    // Block write — not typically used for EEPROM reads.
                }
            } else {
                // Byte/word protocol.  A word read is a sequential read of
                // two bytes (the address wraps at 256); a word write is a
                // two-byte page write (the address wraps within the 8-byte
                // page, as the smallest 24C02 page buffer), and either write
                // starts the internal write cycle.
                static_assert(sizeof(s->eeprom) == 256, "an 8-bit command indexes the EEPROM");
                const bool word = proto == smbus::GE_RW_WORD;
                if (is_read) {
                    s->regs[smbus::DATA] = s->eeprom[cmd];
                    if (word) s->regs[smbus::DATA + 1] = s->eeprom[uint8_t(cmd + 1)];
                } else {
                    s->eeprom[cmd] = s->regs[smbus::DATA];
                    if (word) s->eeprom[(cmd & ~7) | ((cmd + 1) & 7)] = s->regs[smbus::DATA + 1];
                    if (s->clock) s->eeprom_busy_until = *s->clock + s->clock_hz * SmbusState::EEPROM_WRITE_MS / 1000;
                }
            }
        } else if (dev_addr == smbus::DEV_SMC) {
            if (is_read) {
                switch (cmd) {
                case smc::SMC_VERSION:
                    s->regs[smbus::DATA] = uint8_t(smc::PIC_VERSION[s->smc_ver_index % 3]);
                    s->smc_ver_index = uint8_t((s->smc_ver_index + 1) % 3);
                    break;
                case smc::TRAY_STATE:       s->regs[smbus::DATA] = s->tray_state(); break;
                case smc::AV_PACK:          s->regs[smbus::DATA] = s->smc_av_pack; break;
                case smc::FAN_SPEED:        s->regs[smbus::DATA] = s->smc_fan_speed; break;
                case smc::CPU_TEMP:         s->regs[smbus::DATA] = 40;   break;  // 40°C
                case smc::MB_TEMP:          s->regs[smbus::DATA] = 35;   break;  // 35°C
                case smc::SCRATCH:          s->regs[smbus::DATA] = s->smc_scratch; break;
                case smc::AV_TYPE:          s->regs[smbus::DATA] = smc::AVTYPE_COMPOSITE; break;
                case smc::INTERRUPT_REASON:
                    s->regs[smbus::DATA] = s->smc_irq_reason;
                    s->smc_irq_reason = 0;
                    break;
                case smc::CHALLENGE_0:      s->regs[smbus::DATA] = 0x00; break;
                case smc::CHALLENGE_1:      s->regs[smbus::DATA] = 0x00; break;
                case smc::CHALLENGE_2:      s->regs[smbus::DATA] = 0x00; break;
                case smc::CHALLENGE_3:      s->regs[smbus::DATA] = 0x00; break;
                default:                    s->regs[smbus::DATA] = 0;    break;
                }
            } else {
                // SMC write commands
                switch (cmd) {
                case smc::FAN_MODE:       s->smc_fan_mode    = s->regs[smbus::DATA]; break;
                case smc::FAN_SPEED:      s->smc_fan_speed   = s->regs[smbus::DATA]; break;
                case smc::LED_OVERRIDE:   s->smc_led_mode    = s->regs[smbus::DATA]; break;
                case smc::LED_STATES:     s->smc_led_states  = s->regs[smbus::DATA]; break;
                case smc::SCRATCH:        s->smc_scratch     = s->regs[smbus::DATA]; break;
                case smc::SMC_VERSION:    s->smc_ver_index   = uint8_t(s->regs[smbus::DATA] % 3); break;
                case smc::RESET_ON_EJECT: s->smc_reset_eject = s->regs[smbus::DATA]; break;
                case smc::INTERRUPT_ENABLE: s->smc_irq_enabled = s->regs[smbus::DATA] != 0; break;
                case smc::TRAY_EJECT:
                    if (s->regs[smbus::DATA] == smc::EJECT_OPEN) s->move_tray(true);
                    else if (s->regs[smbus::DATA] == smc::EJECT_LOAD) s->move_tray(false);
                    break;
                case smc::POWER_OFF:
                    s->smc_power_request.store(s->regs[smbus::DATA], std::memory_order_release);
                    if (s->power_fn) s->power_fn(s->power_user, s->regs[smbus::DATA]);
                    break;
                default: break;
                }
            }
        }
        // The end-of-transaction interrupt, when enabled.
        if (val & smbus::GE_HCYC_EN) s->irq.raise();
        return;
    }
    default:
        s->regs[r] = (uint8_t)val;
        if (r == smbus::DATA && size == 2) s->regs[r + 1] = (uint8_t)(val >> 8);   // word data
        return;
    }
}

} // namespace xbox
