#pragma once
// adm1032.hpp — the Analog Devices ADM1032 temperature sensor (SMBus 0x4C):
// a local (board) and a remote (CPU diode) temperature, limits and
// configuration.  Fixed readings: the temperatures are not simulated.
#include "chip/chip_link.hpp"
#include <cstdint>
#include <cstring>

namespace chip {
inline namespace io {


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

struct Adm1032 {
    static constexpr ChipInfo INFO = {"ADM1032", "Analog Devices", "ADM1032 temperature sensor"};
    static constexpr uint8_t ADDRESS = 0x4C;
    uint8_t regs[256] = {};   // indexed by the read address
    uint8_t ptr = 0;          // the address pointer (receive byte)

    Adm1032() { reset(); }

    // Power-on values (data sheet): limits 85 C high / 0 C low, 8 conversions
    // per second (code 8), THERM limits 85 C, hysteresis 10 C.
    void reset() {
        namespace a = adm1032;
        memset(regs, 0, sizeof regs);
        regs[a::LOCAL_TEMP]   = a::BOARD_C;
        regs[a::REMOTE_TEMP]  = a::CPU_C;
        regs[a::CONVRATE_R]   = 0x08;
        regs[a::LOCAL_HIGH_R] = 85;
        regs[a::REMOTE_HIGH_R] = 85;
        regs[0x19] = 85;          // remote THERM limit
        regs[0x20] = 85;          // local THERM limit
        regs[0x21] = 10;          // THERM hysteresis
        regs[0x22] = 0x01;        // consecutive ALERT
        regs[a::MFR_ID] = 0x41;
    }

    uint8_t receive() const { return regs[ptr]; }
    void send(uint8_t cmd) { ptr = cmd; }
    uint8_t read(uint8_t cmd) { ptr = cmd; return regs[cmd]; }
    // A write: the write addresses alias the read registers.
    void write(uint8_t cmd, uint8_t v) {
        namespace a = adm1032;
        ptr = cmd;
        switch (cmd) {
        case a::CONFIG_W:      regs[a::CONFIG_R] = v; break;
        case a::CONVRATE_W:    regs[a::CONVRATE_R] = v; break;
        case a::LOCAL_HIGH_W:  regs[a::LOCAL_HIGH_R] = v; break;
        case a::LOCAL_LOW_W:   regs[a::LOCAL_LOW_R] = v; break;
        case a::REMOTE_HIGH_W: regs[a::REMOTE_HIGH_R] = v; break;
        case a::REMOTE_LOW_W:  regs[a::REMOTE_LOW_R] = v; break;
        case 0x19: case 0x20: case 0x21: case 0x22: regs[cmd] = v; break;
        default: break;        // one-shot and read-only registers
        }
    }
};

template<class Ar> void state(Ar& ar, Adm1032& t) { ar(t.regs, t.ptr); }

} // namespace io
} // namespace chip
