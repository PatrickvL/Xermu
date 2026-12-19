#pragma once
// ac97_codec.hpp — the AC'97 codec's registers (the NAM: 64 16-bit
// registers), as the controller (ac97_controller.hpp) reaches them over the AC-link.
// The board's codec is a Wolfson WM9709, a DAC with no controllable
// registers: every register reads 0 but the vendor ID, 574Dh 4C09h, and
// writes change nothing (Emusyne hardware research, raddad772: sy_ac97, a
// console's reads of 00h-7Eh; nxdk's hal/audio.c, after Cromwell: "has NO
// PC-controllable registers").  So PCM plays at 48 kHz with no volume, mute
// or powerdown control.
#include "chip/chip_link.hpp"
#include <cstdint>
#include <cstring>

namespace chip {
inline namespace sound {


namespace ac97 {
static constexpr uint32_t NAM_SIZE     = 0x080;  // the codec's registers
static constexpr uint32_t RATE = 48000;          // the link's fixed sample rate
static constexpr uint32_t CODEC_VENDOR_ID1 = 0x7C;   // Codec registers (offsets in the NAM)
static constexpr uint32_t CODEC_VENDOR_ID2 = 0x7E;
} // namespace ac97

struct Ac97Codec {
    static constexpr ChipInfo INFO = {"AC'97 codec", "Wolfson", "WM9709"};
    uint8_t regs[ac97::NAM_SIZE] = {};

    Ac97Codec() { set16(ac97::CODEC_VENDOR_ID1, 0x574D); set16(ac97::CODEC_VENDOR_ID2, 0x4C09); }

    uint16_t reg16(uint32_t off) const { uint16_t v; memcpy(&v, regs + off, 2); return v; }
    void set16(uint32_t off, uint16_t v) { memcpy(regs + off, &v, 2); }
    // A register write: no register takes it.
    void write(uint32_t, uint32_t, unsigned) {}
};

} // namespace sound
} // namespace chip
