#pragma once
// tv_encoder.hpp — a video encoder on SMBus (tv_encoder_traits.hpp: the
// CX25871, the FS454 or the Xcalibur) as a register file, as in xemu
// (smbus_cx25871.c, smbus_fs454.c, smbus_xcalibur.c): writes store at the
// command byte and up, reads return from it.
//  - CX25871 and FS454: byte registers 0x00-0xFF.  The CX25871 is zero at
//    power-on, as xemu's; the FS454 holds the defaults of the FS453/4
//    datasheet's control register map (Focus Enhancements; the registers it
//    lists, 0x00-0x46; the rest zero, not documented there).
//  - Xcalibur: 0x90 registers of 32 bits, the command selecting one; the
//    kernel and Cromwell (drivers/video/xcalibur.c, XboxDev/cromwell)
//    move them with 4-byte block cycles.  Byte and word cycles reach the
//    register's low bytes (not known from any source).  Zero at power-on.
#include "chip/video/tv_encoder/tv_encoder_traits.hpp"
#include <cstdint>
#include <cstring>

namespace chip {
inline namespace video {
inline namespace tv_encoder {

struct TvEncoder {
    static constexpr int XCALIBUR_REGS = 0x90;
    static constexpr int SIZE = XCALIBUR_REGS * 4;
    VideoEncoder part = VideoEncoder::Conexant;
    uint8_t regs[SIZE] = {};
    uint8_t ptr = 0;    // the register a receive byte reads next
    // Called after the guest writes registers (xbox_system.hpp: the refresh rate
    // follows the encoder's timing).
    void (*written)(void* user) = nullptr;
    void* written_user = nullptr;

    uint8_t address() const { return video_encoder_address(part); }
    void notify() { if (written) written(written_user); }

    void power_on(VideoEncoder p) {
        part = p;
        memset(regs, 0, sizeof regs);
        ptr = 0;
        if (p != VideoEncoder::Focus) return;
        static const struct { uint8_t reg, size; uint32_t v; } fs454[] = {
            {0x04, 2, 0x02D0}, {0x0C, 2, 0x0003}, {0x0E, 2, 0x8000}, {0x10, 4, 0x00020000},
            {0x14, 4, 0x00020000}, {0x18, 2, 0x0409}, {0x1A, 2, 0x00AE}, {0x1C, 2, 0x0505},
            {0x32, 2, 0xFE05}, {0x34, 2, 0x0008}, {0x38, 2, 0x0512}, {0x40, 4, 0x1F7CF021},
            {0x46, 1, 0x09}};   // IHW, CR, MISC, NCON, NCOD, PLL M/N/P, ID, status, FIFO_LAT, CHR_FREQ, MISC_46
        for (const auto& d : fs454)
            for (int i = 0; i < d.size; ++i) regs[d.reg + i] = uint8_t(d.v >> 8 * i);
    }

    // The offset of byte `i` from register `cmd` on: byte registers wrap at
    // 0xFF; -1 past the Xcalibur's last register.
    int at(uint8_t cmd, int i = 0) const {
        if (part != VideoEncoder::Xcalibur) return uint8_t(cmd + i);
        return cmd < XCALIBUR_REGS ? cmd * 4 + i : -1;
    }
    uint8_t get(int off) const { return off >= 0 && off < SIZE ? regs[off] : 0; }
    void put(int off, uint8_t v) { if (off >= 0 && off < SIZE) regs[off] = v; }

    uint8_t receive() { return get(at(ptr++)); }
    void send(uint8_t cmd) { ptr = cmd; }
    uint8_t read(uint8_t cmd) { ptr = uint8_t(cmd + 1); return get(at(cmd)); }
    void write(uint8_t cmd, uint8_t v) { put(at(cmd), v); ptr = uint8_t(cmd + 1); notify(); }
    // Two bytes, low first: two byte registers, or an Xcalibur register's
    // low half.  Byte-register writes stop at the last register.
    void read_word(uint8_t cmd, uint8_t& lo, uint8_t& hi) {
        lo = get(at(cmd));
        hi = get(at(cmd, 1));
        ptr = uint8_t(cmd + 2);
    }
    void write_word(uint8_t cmd, uint8_t lo, uint8_t hi) {
        put(at(cmd), lo);
        if (cmd < 255 || part == VideoEncoder::Xcalibur) put(at(cmd, 1), hi);
        ptr = uint8_t(cmd + 2);
        notify();
    }
    void read_block(uint8_t cmd, uint8_t* out, int n) const {
        for (int i = 0; i < n; ++i) out[i] = get(at(cmd, i));
    }
    void write_block(uint8_t cmd, const uint8_t* in, int n) {
        for (int i = 0; i < n; ++i) put(at(cmd, i), in[i]);
        notify();
    }
};

// Save states (the part is the machine's; a load tells the host: notify()).
template<class Ar> void state(Ar& ar, TvEncoder& e) { ar(e.regs, e.ptr); }

} // namespace tv_encoder
} // namespace video
} // namespace chip
