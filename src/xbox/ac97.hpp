#pragma once
// ---------------------------------------------------------------------------
// ac97.hpp — MCPX AC'97 audio controller interface (ACI).
//
// The ACI's MMIO window is PA 0xFEC00000 (4 KB):
//   0x000-0x07F  native audio mixer (NAM): the codec's 16-bit registers
//   0x100-0x17F  native audio bus master (NABM): 0x10-byte channel blocks for
//                PCM in (0x100), PCM out (0x110), mic (0x120) and S/PDIF out
//                (0x170), and the global control, status and codec access
//                semaphore registers (0x12C-0x137)
// DirectSound cold-resets the link through Global Control, waits for
// "primary codec ready" in Global Status, sets up the codec and resets the
// output channels before it creates its device.  Registers read back what
// was written; no audio is produced (DMA never runs).
// ---------------------------------------------------------------------------
#include "address_map.hpp"
#include <cstdint>
#include <cstring>

namespace xbox {

namespace ac97 {
static constexpr uint32_t NAM          = 0x000;  // codec mixer registers
static constexpr uint32_t NAM_SIZE     = 0x080;
static constexpr uint32_t NABM         = 0x100;  // bus master block
static constexpr uint32_t CH_SIZE      = 0x10;
// Channel blocks: PCM in, PCM out, mic, S/PDIF out
static constexpr uint32_t CHANNEL_BASES[] = { 0x100, 0x110, 0x120, 0x170 };
static constexpr uint32_t CH_SR        = 0x06;   // channel status register
static constexpr uint32_t CH_CR        = 0x0B;   // channel control register
static constexpr uint8_t  CR_RR        = 0x02;   // reset registers
static constexpr uint16_t SR_DCH       = 0x0001; // DMA controller halted
static constexpr uint32_t GLOB_CNT     = 0x12C;  // global control
static constexpr uint32_t GLOB_STA     = 0x130;  // global status
static constexpr uint32_t CAS          = 0x134;  // codec access semaphore
static constexpr uint32_t STA_PRI_READY = 1u << 8;

// Codec registers (offsets in the NAM)
static constexpr uint32_t CODEC_RESET      = 0x00;
static constexpr uint32_t CODEC_MASTER_VOL = 0x02;
static constexpr uint32_t CODEC_PCM_VOL    = 0x18;
static constexpr uint32_t CODEC_POWERDOWN  = 0x26;
static constexpr uint32_t CODEC_VENDOR_ID1 = 0x7C;
static constexpr uint32_t CODEC_VENDOR_ID2 = 0x7E;
} // namespace ac97

struct Ac97State {
    uint8_t regs[ACI_SIZE] = {};

    Ac97State() { reset_codec(); reset_channels(); }

    uint16_t nam16(uint32_t off) const { uint16_t v; memcpy(&v, regs + off, 2); return v; }
    void set_nam16(uint32_t off, uint16_t v) { memcpy(regs + off, &v, 2); }

    // Codec register defaults after a reset (an AC'97 2.x codec; the
    // vendor ID is a Realtek ALC650, as xemu reports).
    void reset_codec() {
        memset(regs + ac97::NAM, 0, ac97::NAM_SIZE);
        set_nam16(ac97::CODEC_MASTER_VOL, 0x8000);   // muted
        set_nam16(ac97::CODEC_PCM_VOL, 0x8808);      // muted, 0 dB
        set_nam16(ac97::CODEC_POWERDOWN, 0x000F);    // ADC/DAC/analog/Vref ready
        set_nam16(ac97::CODEC_VENDOR_ID1, 0x414C);
        set_nam16(ac97::CODEC_VENDOR_ID2, 0x4720);
    }
    void reset_channel(uint32_t base) {
        memset(regs + base, 0, ac97::CH_SIZE);
        uint16_t sr = ac97::SR_DCH;
        memcpy(regs + base + ac97::CH_SR, &sr, 2);
    }
    void reset_channels() { for (uint32_t base : ac97::CHANNEL_BASES) reset_channel(base); }
};

static uint32_t ac97_read(uint32_t pa, unsigned size, void* user) {
    auto* ac = static_cast<Ac97State*>(user);
    uint32_t off = pa - ACI_BASE;
    if (off + size > ACI_SIZE) return 0;
    if (off == ac97::GLOB_STA) return ac97::STA_PRI_READY;  // codec up, nothing pending
    if (off == ac97::CAS) return 0;                         // semaphore free
    uint32_t v = 0;
    memcpy(&v, ac->regs + off, size);
    return v;
}

static void ac97_write(uint32_t pa, uint32_t val, unsigned size, void* user) {
    auto* ac = static_cast<Ac97State*>(user);
    uint32_t off = pa - ACI_BASE;
    if (off + size > ACI_SIZE) return;
    // Codec: a write to the reset register resets it; vendor IDs are read-only.
    if (off < ac97::NAM_SIZE) {
        if (off == ac97::CODEC_RESET) { ac->reset_codec(); return; }
        if (off >= ac97::CODEC_VENDOR_ID1) return;
    }
    memcpy(ac->regs + off, &val, size);
    // Channel control register bit 1 resets the channel and clears itself.
    for (uint32_t b = off; b < off + size; ++b) {
        if ((b & 0xF) != ac97::CH_CR || !(ac->regs[b] & ac97::CR_RR)) continue;
        for (uint32_t base : ac97::CHANNEL_BASES)
            if (b == base + ac97::CH_CR) ac->reset_channel(base);
    }
}

} // namespace xbox
