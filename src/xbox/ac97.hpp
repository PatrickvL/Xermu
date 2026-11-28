#pragma once
// ---------------------------------------------------------------------------
// ac97.hpp — MCPX AC'97 audio controller interface (ACI), minimal.
//
// The ACI's registers sit at PA 0xFEC00000: the codec mixer (NAM) at
// 0x000-0x0FF, the bus master block (NABM) from 0x100.  This model covers
// the bus master block only (the I/O APIC model owns the first 0x100
// bytes): DirectSound cold-resets the link through Global Control and waits
// for "primary codec ready" in Global Status before it creates its device.
// Registers read back what was written; no audio is produced.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <cstring>

namespace xbox {

static constexpr uint32_t AC97_BASE      = 0xFEC00000u;
static constexpr uint32_t AC97_NABM      = 0x100;      // bus master block offset
static constexpr uint32_t AC97_SIZE      = 0x1000;
static constexpr uint32_t AC97_GLOB_CNT  = 0x12C;      // global control
static constexpr uint32_t AC97_GLOB_STA  = 0x130;      // global status
static constexpr uint32_t AC97_CAS       = 0x134;      // codec access semaphore
static constexpr uint32_t AC97_STA_PRI_READY = 1u << 8;

struct Ac97State {
    uint8_t regs[AC97_SIZE] = {};
};

static uint32_t ac97_read(uint32_t pa, unsigned size, void* user) {
    auto* ac = static_cast<Ac97State*>(user);
    uint32_t off = pa - AC97_BASE;
    if (off + size > AC97_SIZE) return 0;
    if (off == AC97_GLOB_STA) return AC97_STA_PRI_READY;   // codec up, no interrupts pending
    if (off == AC97_CAS) return 0;                         // semaphore free
    uint32_t v = 0;
    memcpy(&v, ac->regs + off, size);
    return v;
}

static void ac97_write(uint32_t pa, uint32_t val, unsigned size, void* user) {
    auto* ac = static_cast<Ac97State*>(user);
    uint32_t off = pa - AC97_BASE;
    if (off + size > AC97_SIZE) return;
    memcpy(ac->regs + off, &val, size);
    // Bus master channels (PCM in/out, mic, S/PDIF: 0x10 bytes each from
    // 0x100): Control register (+0x0B) bit 1 resets the channel's
    // registers and clears itself at once.  DirectSound waits for it.
    for (uint32_t b = off; b < off + size; ++b) {
        if (b >= AC97_NABM && b < AC97_NABM + 0x80 && (b & 0xF) == 0x0B && (ac->regs[b] & 0x02)) {
            uint32_t ch = b & ~0xFu;
            memset(ac->regs + ch, 0, 0x0B);
            ac->regs[ch + 0x06] = 0x01;      // status: DMA controller halted
            ac->regs[b] &= ~0x02;
        }
    }
}

} // namespace xbox
