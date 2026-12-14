#pragma once
// tv_encoder.hpp — a video encoder on SMBus (tv_encoder_traits.hpp: the
// CX25871, the FS454 or the Xcalibur) as a 256-byte register file, as in
// xemu (smbus_cx25871.c, smbus_fs454.c, smbus_xcalibur.c): writes store at
// the command byte and up, reads return from it.  Zero at power-on, as
// xemu's.
#include "chip/video/tv_encoder/tv_encoder_traits.hpp"
#include <cstdint>

namespace chip {
inline namespace video {
inline namespace tv_encoder {


struct TvEncoder {
    VideoEncoder part = VideoEncoder::Conexant;
    uint8_t regs[256] = {};
    uint8_t ptr = 0;    // the register a receive byte reads next
    // Called after the guest writes registers (xbox_system.hpp: the refresh rate
    // follows the encoder's timing).
    void (*written)(void* user) = nullptr;
    void* written_user = nullptr;

    uint8_t address() const { return video_encoder_address(part); }
    void notify() { if (written) written(written_user); }

    uint8_t receive() { return regs[ptr++]; }
    void send(uint8_t cmd) { ptr = cmd; }
    uint8_t read(uint8_t cmd) { ptr = uint8_t(cmd + 1); return regs[cmd]; }
    void write(uint8_t cmd, uint8_t v) { regs[cmd] = v; ptr = uint8_t(cmd + 1); notify(); }
    // Two registers, low byte first; writes stop at the last register.
    void read_word(uint8_t cmd, uint8_t& lo, uint8_t& hi) {
        lo = regs[cmd];
        hi = regs[uint8_t(cmd + 1)];
        ptr = uint8_t(cmd + 2);
    }
    void write_word(uint8_t cmd, uint8_t lo, uint8_t hi) {
        regs[cmd] = lo;
        if (cmd < 255) regs[cmd + 1] = hi;
        ptr = uint8_t(cmd + 2);
        notify();
    }
    void read_block(uint8_t cmd, uint8_t* out, int n) const {
        for (int i = 0; i < n; ++i) out[i] = regs[uint8_t(cmd + i)];
    }
};

} // namespace tv_encoder
} // namespace video
} // namespace chip
