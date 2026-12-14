#pragma once
// ac97_codec.hpp — an AC'97 2.x codec's mixer registers (the NAM: 64 16-bit
// registers), as the controller (ac97_controller.hpp) reaches them over the AC-link.
// Register defaults, the reset register, read-only vendor IDs and the
// powerdown status.  Audio itself is the controller's (no mixing here).
#include "chip/chip_link.hpp"
#include <cstdint>
#include <cstring>

namespace chip {
inline namespace sound {


namespace ac97 {
static constexpr uint32_t NAM_SIZE     = 0x080;  // the codec's registers
static constexpr uint32_t RATE = 48000;          // the link's fixed sample rate
// Codec registers (offsets in the NAM)
static constexpr uint32_t CODEC_RESET      = 0x00;
static constexpr uint32_t CODEC_MASTER_VOL = 0x02;
static constexpr uint32_t CODEC_PCM_VOL    = 0x18;
static constexpr uint32_t CODEC_POWERDOWN  = 0x26;
static constexpr uint32_t CODEC_EXT_AUDIO_STATUS = 0x2A;   // bit 0: variable rate audio on
static constexpr uint32_t CODEC_FRONT_DAC_RATE   = 0x2C;
static constexpr uint32_t CODEC_VENDOR_ID1 = 0x7C;
static constexpr uint32_t CODEC_VENDOR_ID2 = 0x7E;
} // namespace ac97

struct Ac97Codec {
    static constexpr ChipInfo INFO = {"AC'97 codec", "", "AC'97 2.x codec"};
    uint8_t regs[ac97::NAM_SIZE] = {};

    Ac97Codec() { reset(); }

    uint16_t reg16(uint32_t off) const { uint16_t v; memcpy(&v, regs + off, 2); return v; }
    void set16(uint32_t off, uint16_t v) { memcpy(regs + off, &v, 2); }

    // Codec register defaults after a reset (an AC'97 2.x codec; the
    // vendor ID is a Realtek ALC650, as xemu reports).
    void reset() {
        memset(regs, 0, sizeof(regs));
        set16(ac97::CODEC_MASTER_VOL, 0x8000);   // muted
        set16(ac97::CODEC_PCM_VOL, 0x8808);      // muted, 0 dB
        set16(ac97::CODEC_POWERDOWN, 0x000F);    // ADC/DAC/analog/Vref ready
        set16(ac97::CODEC_FRONT_DAC_RATE, (uint16_t)ac97::RATE);
        set16(ac97::CODEC_VENDOR_ID1, 0x414C);
        set16(ac97::CODEC_VENDOR_ID2, 0x4720);
    }
    // Powerdown control/status (0x26, AC'97 2.3 5.8.11): the low nibble is
    // read-only status (bit 0 ADC, 1 DAC, 2 analog mixer, 3 Vref ready);
    // PR0-PR3 (bits 8-11) power the ADC, the DAC, the mixer and Vref down,
    // PR2 and PR3 taking the mixer and Vref down together.  Bits 4-7 read 0.
    void update_powerdown() {
        const uint16_t ctl = reg16(ac97::CODEC_POWERDOWN) & 0xFF00;
        uint16_t ready = 0;
        if (!(ctl & 0x0100)) ready |= 0x1;
        if (!(ctl & 0x0200)) ready |= 0x2;
        if (!(ctl & 0x0C00)) ready |= 0x4;
        if (!(ctl & 0x0800)) ready |= 0x8;
        set16(ac97::CODEC_POWERDOWN, uint16_t(ctl | ready));
    }

    // A register write of `size` bytes at `off` (< NAM_SIZE): the reset
    // register resets, the vendor IDs are read-only.
    void write(uint32_t off, uint32_t val, unsigned size) {
        if (off == ac97::CODEC_RESET) { reset(); return; }
        if (off >= ac97::CODEC_VENDOR_ID1) return;
        memcpy(regs + off, &val, size);
        if (off < ac97::CODEC_POWERDOWN + 2 && off + size > ac97::CODEC_POWERDOWN) update_powerdown();
    }
};

} // namespace sound
} // namespace chip
