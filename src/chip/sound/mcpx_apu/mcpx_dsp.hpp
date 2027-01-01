#pragma once
// MCPX APU DSPs: the MCPX glue around two DSP56300-family cores
// (chip/dsp/dsp563xx/dsp56300.hpp).
//
// The MCPX APU holds two DSP56300 cores: the Global Processor (GP), which
// DirectSound programs for effects and the final mix and to which it talks
// through scratch memory, and the Encode Processor (EP), whose program
// (as observed) turns the GP's output into the PCM blocks the AC'97 plays.
//
//  * McpxDsp — the MCPX side: the peripheral registers in X:$FFFF80.., the
//    DMA engine between DSP memory and scratch memory / FIFOs, bootstrap from
//    scratch memory, and the per-frame start/idle handshake.  Guest memory is
//    reached through host callbacks (see mcpx_apu.hpp).
//
// The MCPX-specific behaviour (memory sizes and map, peripheral addresses,
// DMA descriptor layout, bootstrap and frame handshake) follows xemu's
// hw/xbox/mcpx/apu/dsp (dsp.c, dsp_dma.c, gp_ep.c), whose core in turn is
// derived from Hatari's DSP56001 emulation.  What the DSPs produce reaches
// guest memory through their DMA (scratch memory, FIFOs), where the AC'97
// plays it (see doc/design/apu.md).
#include "chip/dsp/dsp563xx/dsp56300.hpp"
#include "cpu/log.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace chip::inline sound {

// =========================== MCPX DSP glue ==================================
//
// Peripheral registers (X:$FFFFxx), as used by DirectSound's DSP code:
//   $FFFFB3  read 0
//   $FFFFC4  write bit 0: idle until the next frame
//   $FFFFC5  interrupt status: bit 0 abort frame, bit 1 start of frame,
//            bit 7 DMA end of list; write 1 to clear
//   $FFFFD4  DMA next block   $FFFFD5  DMA start block
//   $FFFFD6  DMA control      $FFFFD7  DMA configuration
//
// DMA block descriptors live in DSP memory (7 words): next block (bit 14 =
// end of list), control, count, DSP address, scratch offset, scratch base,
// scratch size - 1.  Control: bit 0 interleave, bit 1 direction (1 = DSP to
// memory), bit 4 write back the offset, bits 8:5 buffer (0-3 FIFOs, $E
// circular scratch, $F scratch), bits 12:10 sample format.

namespace mcpx_dsp {
inline constexpr uint32_t kIrqAbortFrame = 1u << 0;
inline constexpr uint32_t kIrqStartFrame = 1u << 1;
inline constexpr uint32_t kIrqDmaEol     = 1u << 7;

inline constexpr uint32_t kRegZero       = 0xFFFFB3;
inline constexpr uint32_t kRegIdle       = 0xFFFFC4;
inline constexpr uint32_t kRegIrq        = 0xFFFFC5;
inline constexpr uint32_t kRegDmaNext    = 0xFFFFD4;
inline constexpr uint32_t kRegDmaStart   = 0xFFFFD5;
inline constexpr uint32_t kRegDmaControl = 0xFFFFD6;
inline constexpr uint32_t kRegDmaConfig  = 0xFFFFD7;

inline constexpr uint32_t kDmaActionMask     = 0x7;
inline constexpr uint32_t kDmaActionStart    = 1;
inline constexpr uint32_t kDmaActionStop     = 2;
inline constexpr uint32_t kDmaActionFreeze   = 3;
inline constexpr uint32_t kDmaActionUnfreeze = 4;
inline constexpr uint32_t kDmaActionAbort    = 5;
inline constexpr uint32_t kDmaFrozen  = 1u << 3;
inline constexpr uint32_t kDmaRunning = 1u << 4;
inline constexpr uint32_t kDmaStopped = 1u << 5;

inline constexpr uint32_t kNodeAddrMask = 0x3FFF;
inline constexpr uint32_t kNodeEol      = 1u << 14;

// DSP addresses in DMA descriptors: X below $1800, Y at $1800, P at $2800.
inline constexpr uint32_t kDmaYBase = 0x1800, kDmaYEnd = 0x2000;
inline constexpr uint32_t kDmaPBase = 0x2800, kDmaPEnd = 0x3800;

// DMA timing (Emusyne hardware research, raddad772: snd_G2, snd_G3, the
// GP polling the end-of-list bit after a start): the core runs at full
// speed while a list runs (no cycles taken from it); a list takes a few
// cycles to start and each block a latency plus a rate, by bytes out and
// by words in (16-bit items are cheaper per word, not per byte):
//   out: 32 words 200 cycles, 1024 words 4 980 (4.9 a word)
//   in:  32 words 330 cycles, 1024 words 5 670 (5.5 a word)
// Blocks do not overlap (16 blocks of 32 words out: 3 580 cycles).  The
// fit below is within 14 % of every case measured (1-1024 words, formats
// 1, 2 and 6, linear and circular scratch, FIFO 0).  Transfers move their
// data at the start; the list reports RUNNING, then STOPPED and its end
// of list when that time has passed.
inline constexpr uint32_t kDmaStartCycles = 10;
constexpr uint32_t dma_block_cycles(bool to_guest, uint32_t item_size, uint32_t words) {
    const uint32_t bytes = words * item_size;
    if (to_guest) return std::max(145 + bytes * 19 / 32, bytes * 39 / 32);
    return std::max(260 + bytes * 9 / 16, words * (item_size == 2 ? 473u : 554u) / 100);
}

// Bootstrap: the boot ROM copies this many words from scratch offset 0 to P:0.
inline constexpr uint32_t kBootstrapWords = 0x800;
} // namespace mcpx_dsp

struct McpxDsp {
    dsp563xx::Core core;

    uint32_t interrupts = 0;          // X:$FFFFC5
    uint32_t periph[0x80] = {};       // other peripheral registers (read back)
    // DMA engine
    uint32_t dma_config = 0, dma_control = 0, dma_start = 0, dma_next = 0;
    bool     dma_eol = false;
    bool     dma_eol_due = false;     // the running list ended: end of list when it is done
    uint64_t dma_done = 0;            // when the running list is done (now() time)
    // Cycles the core idled between frames (it does not count them): the
    // DMA a program starts before it idles runs on meanwhile.
    uint64_t idle_credit = 0;
    uint64_t run_end = 0;             // core cycles where mcpx_dsp_run stops; 0 outside it

    // Host side: scratch memory (byte offset, through the SGE table) and
    // FIFOs (index 0-3 output / 0-1 input).  `to_guest` = DSP -> memory.
    void* host = nullptr;
    void (*scratch_rw)(void* host, uint8_t* buf, uint32_t addr, uint32_t len, bool to_guest) = nullptr;
    void (*fifo_rw)(void* host, uint8_t* buf, uint32_t index, uint32_t len, bool to_guest) = nullptr;
    // Diagnostic (null unless asked for): each DMA to guest memory, before
    // it is written: buffer (0-3 FIFO, $E circular scratch, $F scratch),
    // DSP address, scratch base and offset, item size (2 or 4) and the
    // staged bytes.
    void (*dma_trace)(void* host, uint32_t buf_id, uint32_t dsp_addr, uint32_t base, uint32_t off,
                      uint32_t size, uint32_t item_size, const uint8_t* buf, uint32_t len) = nullptr;

    uint64_t frames = 0;              // frames run
    uint64_t frame_cycles = 0;        // cycles of the last frame

    uint8_t  xfer[0x4000 * 4] = {};   // DMA / bootstrap staging buffer
};

inline uint32_t mcpx_dsp_periph_read(void* user, uint32_t addr);
inline void mcpx_dsp_periph_write(void* user, uint32_t addr, uint32_t val);

inline void mcpx_dsp_init(McpxDsp& d, const char* name, uint32_t xsize, uint32_t ysize, uint32_t psize) {
    d.core.name = name;
    d.core.xsize = xsize;
    d.core.ysize = ysize;
    d.core.psize = psize;
    d.core.periph_read = mcpx_dsp_periph_read;
    d.core.periph_write = mcpx_dsp_periph_write;
    d.core.periph_user = &d;
    dsp563xx::reset(d.core);
}

// Save states: the core and its MCPX peripherals.  Not saved: the host
// links and the staging buffer (xfer: filled and used within one DMA or
// bootstrap), run_end (0 between frames).
template<class Ar> void state(Ar& ar, McpxDsp& d) {
    ar(d.core, d.interrupts, d.periph, d.dma_config, d.dma_control, d.dma_start, d.dma_next, d.dma_eol,
       d.dma_eol_due, d.dma_done, d.idle_credit, d.frames, d.frame_cycles);
}

inline void mcpx_dsp_reset(McpxDsp& d) {
    dsp563xx::reset(d.core);
    d.interrupts = 0;
    d.dma_control = d.dma_config = d.dma_start = d.dma_next = 0;
    d.dma_eol = d.dma_eol_due = false;
    d.dma_done = d.idle_credit = 0;
}

// The DSP's time: its cycles and the ones it spent idle between frames.
inline uint64_t mcpx_dsp_now(const McpxDsp& d) { return d.core.cycles + d.idle_credit; }

// A running list whose time has passed is done.
inline void mcpx_dsp_dma_settle(McpxDsp& d) {
    using namespace mcpx_dsp;
    if (!(d.dma_control & kDmaRunning) || mcpx_dsp_now(d) < d.dma_done) return;
    d.dma_control = (d.dma_control & ~kDmaRunning) | kDmaStopped;
    if (d.dma_eol_due) d.dma_eol = true;
    d.dma_eol_due = false;
}

// The cycles until the running list is done (0 when none runs).
inline uint64_t mcpx_dsp_dma_left(const McpxDsp& d) {
    const uint64_t now = mcpx_dsp_now(d);
    return (d.dma_control & mcpx_dsp::kDmaRunning) && d.dma_done > now ? d.dma_done - now : 0;
}

// The boot ROM's copy of the program image from scratch memory into P:.
inline void mcpx_dsp_bootstrap(McpxDsp& d) {
    using namespace mcpx_dsp;
    uint8_t* buf = d.xfer;
    memset(buf, 0, kBootstrapWords * 4);
    if (d.scratch_rw) d.scratch_rw(d.host, buf, 0, kBootstrapWords * 4, false);
    for (uint32_t i = 0; i < kBootstrapWords && i < d.core.psize; ++i) {
        uint32_t w;
        memcpy(&w, buf + i * 4, 4);
        dsp563xx::load_p(d.core, i, w);
    }
    // After the boot, the program reads the DMA's next-descriptor and start
    // registers (X:$FFFFD4/D5) as 4000h, end of list, on both cores
    // (Emusyne hardware research, raddad772: snd_G9).  That the boot ROM's
    // own transfer leaves them so is a guess.
    d.dma_next = d.dma_start = kNodeEol;
}

inline void mcpx_dsp_dma_run(McpxDsp& d) {
    using namespace mcpx_dsp;
    dsp563xx::Core& c = d.core;
    if (!(d.dma_control & kDmaRunning) || (d.dma_control & kDmaFrozen)) return;
    uint64_t time = kDmaStartCycles;
    for (uint32_t guard = 0; !(d.dma_next & kNodeEol); ++guard) {
        if (guard >= 1024) {
            if (dsp563xx::warn_ok(c))
                xlog::print(xlog::Level::warning, "[%s] DMA list does not end, stopped\n", c.name);
            break;
        }
        // Descriptor location.
        auto map = [](uint32_t a, uint32_t& space, uint32_t& addr) {
            if (a < kDmaYBase) { space = dsp563xx::kSpaceX; addr = a; return true; }
            if (a < kDmaYEnd) { space = dsp563xx::kSpaceY; addr = a - kDmaYBase; return true; }
            if (a >= kDmaPBase && a < kDmaPEnd) { space = dsp563xx::kSpaceP; addr = a - kDmaPBase; return true; }
            return false;
        };
        uint32_t bspace, baddr;
        if (!map(d.dma_next & kNodeAddrMask, bspace, baddr)) {
            if (dsp563xx::warn_ok(c))
                xlog::print(xlog::Level::warning, "[%s] DMA descriptor at bad address $%04X\n",
                            c.name, d.dma_next & kNodeAddrMask);
            break;
        }
        uint32_t w[7];
        for (uint32_t i = 0; i < 7; ++i) w[i] = dsp563xx::mem_read(c, bspace, baddr + i);
        const uint32_t control = w[1], count = w[2], dsp_addr = w[3];
        uint32_t scratch_off = w[4];
        uint32_t scratch_base = w[5], scratch_size = w[6] + 1;
        d.dma_next = w[0];
        if (d.dma_next & kNodeEol) d.dma_eol_due = true;

        const bool interleave = control & 1;
        const bool to_guest = control & 2;
        const bool writeback = control & 0x10;
        const uint32_t buf_id = (control >> 5) & 0xF;
        const uint32_t format = (control >> 10) & 7;

        // 24-bit words in 32 bits: format 2 in the high three bytes, format 6
        // in the low three (snd_rings: C04080h goes out as bytes 00 40 80 C0
        // and 40 80 C0 00).
        uint32_t item_size = 4, item_mask = 0xFFFFFFFFu, item_shift = 0;
        switch (format) {
        case 1: item_size = 2; item_mask = 0xFFFF; break;        // 16-bit
        case 2: item_mask = dsp563xx::kMask24; item_shift = 8; break;
        case 6: item_mask = dsp563xx::kMask24; break;
        default:
            if (dsp563xx::warn_ok(c))
                xlog::print(xlog::Level::warning, "[%s] DMA format %u not handled\n", c.name, format);
            break;
        }
        // A circular scratch ring in whole dwords, whatever the format: base
        // and start offset lose their low two bits, the size (d6, size - 1)
        // rounds up to a dword, (d6 | 3) + 1 (Emusyne hardware research,
        // raddad772: snd_rings, unaligned bases and offsets and sizes 1-13h
        // in formats 1, 2 and 6).
        if (buf_id == 0xE) {
            scratch_base &= ~3u;
            scratch_off &= ~3u;
            scratch_size = (w[6] | 3u) + 1;
        }
        uint32_t mspace, maddr;
        if (!map(dsp_addr, mspace, maddr)) {
            if (dsp563xx::warn_ok(c))
                xlog::print(xlog::Level::warning, "[%s] DMA to bad DSP address $%04X\n", c.name, dsp_addr);
            continue;
        }
        const uint32_t channels = (count & 0xF) + 1;
        const uint32_t blocks = count >> 4;
        const uint32_t words = (interleave && to_guest) ? blocks * channels : count;
        const uint32_t len = words * item_size;
        uint8_t* buf = d.xfer;
        if (len > sizeof(d.xfer)) {
            if (dsp563xx::warn_ok(c))
                xlog::print(xlog::Level::warning, "[%s] DMA of %u bytes too large\n", c.name, len);
            continue;
        }

        auto transfer = [&](bool dir) {
            if (buf_id <= 3) {
                if (d.fifo_rw) d.fifo_rw(d.host, buf, buf_id, len, dir);
            } else if (buf_id == 0xE) {                           // circular scratch
                // The offset wraps to 0 when it reaches the size; one that
                // starts past it runs on and never wraps (snd_rings: d4
                // 101h in a ring of 100h ends at 120h).
                uint32_t done = 0;
                while (done < len) {
                    const uint32_t left = len - done;
                    const uint32_t chunk = scratch_off < scratch_size ? std::min(left, scratch_size - scratch_off) : left;
                    if (d.scratch_rw) d.scratch_rw(d.host, buf + done, scratch_base + scratch_off, chunk, dir);
                    done += chunk;
                    scratch_off += chunk;
                    if (scratch_off == scratch_size) scratch_off = 0;
                }
            } else if (buf_id == 0xF) {
                if (d.scratch_rw) d.scratch_rw(d.host, buf, scratch_base + scratch_off, len, dir);
            } else if (dsp563xx::warn_ok(c)) {
                xlog::print(xlog::Level::warning, "[%s] DMA buffer %X not handled\n", c.name, buf_id);
            }
        };

        // The DSP side all in X or Y RAM: the words directly (as mem_read
        // and mem_write would take them), else word by word.
        uint32_t* direct = nullptr;
        if (mspace == dsp563xx::kSpaceX && (uint64_t)maddr + words <= std::min<uint32_t>(c.xsize, dsp563xx::Core::kMaxX))
            direct = c.xmem + maddr;
        else if (mspace == dsp563xx::kSpaceY && (uint64_t)maddr + words <= std::min<uint32_t>(c.ysize, dsp563xx::Core::kMaxY))
            direct = c.ymem + maddr;
        auto put = [&](uint32_t i, uint32_t v) {
            if (item_size == 2) { const uint16_t h = (uint16_t)(v >> 8); memcpy(buf + i * 2, &h, 2); }
            else memcpy(buf + i * 4, &v, 4);
        };
        if (to_guest) {
            if (direct && interleave) {
                for (uint32_t b = 0, i = 0; b < blocks; ++b)
                    for (uint32_t ch = 0; ch < channels; ++ch, ++i) put(i, direct[ch * blocks + b]);
            } else if (direct) {
                for (uint32_t i = 0; i < words; ++i) put(i, direct[i]);
            } else {
                for (uint32_t i = 0; i < words; ++i) {
                    const uint32_t src = interleave ? maddr + (i % channels) * blocks + i / channels : maddr + i;
                    put(i, dsp563xx::mem_read(c, mspace, src));
                }
            }
            if (d.dma_trace)
                d.dma_trace(d.host, buf_id, dsp_addr, scratch_base, scratch_off, scratch_size, item_size, buf, len);
            if (item_shift)   // (the trace takes the words as the DSP has them)
                for (uint32_t i = 0; i < words; ++i) {
                    uint32_t v;
                    memcpy(&v, buf + i * 4, 4);
                    v <<= item_shift;
                    memcpy(buf + i * 4, &v, 4);
                }
            transfer(true);
        } else {
            transfer(false);
            for (uint32_t i = 0; i < words; ++i) {
                uint32_t v;
                if (item_size == 2) { uint16_t h; memcpy(&h, buf + i * 2, 2); v = (uint32_t)h << 8; }
                else { memcpy(&v, buf + i * 4, 4); v = (v >> item_shift) & item_mask; }
                if (direct) direct[i] = v & dsp563xx::kMask24;
                else dsp563xx::mem_write(c, mspace, maddr + i, v);
            }
        }
        if (writeback) dsp563xx::mem_write(c, bspace, baddr + 4, scratch_off);
        time += dma_block_cycles(to_guest, item_size, words);
    }
    d.dma_done = mcpx_dsp_now(d) + time;
}

inline void mcpx_dsp_dma_control(McpxDsp& d, uint32_t v) {
    using namespace mcpx_dsp;
    switch (v & kDmaActionMask) {
    case kDmaActionStart:
        d.dma_control = (d.dma_control | kDmaRunning) & ~kDmaStopped;
        break;
    case kDmaActionStop:
    case kDmaActionAbort:
        d.dma_control = (d.dma_control | kDmaStopped) & ~kDmaRunning;
        if (d.dma_eol_due) d.dma_eol = true;
        d.dma_eol_due = false;
        break;
    case kDmaActionFreeze:   d.dma_control |= kDmaFrozen; break;
    case kDmaActionUnfreeze: d.dma_control &= ~kDmaFrozen; break;
    default: break;
    }
    mcpx_dsp_dma_run(d);
}

// A program that waits for its DMA list spins on one instruction that
// branches to itself while a status bit has not changed (DirectSound's GP
// program: brclr #7,x:$ffffc5,*, thousands of times a frame).  When the
// instruction reading the status is such a loop, and the bit changes only
// when the list is done, the passes it would make until then (or until the
// run's cycles are spent) are counted at once: the same cycles, the same
// state, without running them one by one.
inline void mcpx_dsp_poll_ahead(McpxDsp& d, uint32_t addr) {
    using namespace mcpx_dsp;
    dsp563xx::Core& c = d.core;
    if (!d.run_end || !(d.dma_control & kDmaRunning) || c.rep_count || c.pc + 1 >= c.psize) return;
    const uint64_t now = mcpx_dsp_now(d);
    if (now >= d.dma_done || c.cycles >= d.run_end) return;
    // JCLR/JSET #n,x:pp,pc and BRCLR/BRSET #n,x:pp,* (displacement 0).
    const uint32_t op = c.pmem[c.pc], ext = c.pmem[c.pc + 1];
    const bool jump = (op & 0xFFC0C0) == 0x0A8080 && ext == c.pc;
    const bool branch = (op & 0xFFC0C0) == 0x0CC000 && ext == 0;
    if ((!jump && !branch) || 0xFFFFC0 + ((op >> 8) & 0x3F) != addr) return;
    uint32_t before, after;
    if (addr == kRegIrq) {
        before = d.interrupts | (d.dma_eol ? kIrqDmaEol : 0u);
        after = before | (d.dma_eol_due ? kIrqDmaEol : 0u);
    } else if (addr == kRegDmaControl) {
        before = d.dma_control;
        after = (before & ~kDmaRunning) | kDmaStopped;
    } else {
        return;
    }
    const uint32_t bit = 1u << (op & 0x1F);
    const bool loop_while_set = op & 0x20;
    if (((before & bit) != 0) != loop_while_set || ((after & bit) != 0) == loop_while_set) return;
    // Passes until the list is done, or until the run stops.
    const uint64_t pass = dsp563xx::timing(op);     // taken

    const uint64_t to_done = (d.dma_done - now + pass - 1) / pass;
    const uint64_t to_end = (d.run_end - c.cycles + pass - 1) / pass;
    const uint64_t n = std::min(to_done, to_end);
    c.cycles += n * pass;
    c.instructions += n;
}

inline uint32_t mcpx_dsp_periph_read(void* user, uint32_t addr) {
    using namespace mcpx_dsp;
    auto& d = *static_cast<McpxDsp*>(user);
    mcpx_dsp_poll_ahead(d, addr);
    switch (addr) {
    case kRegZero:       return 0;
    case kRegIrq:        mcpx_dsp_dma_settle(d); return d.interrupts | (d.dma_eol ? kIrqDmaEol : 0u);
    case kRegDmaNext:    return d.dma_next;
    case kRegDmaStart:   return d.dma_start;
    case kRegDmaControl: mcpx_dsp_dma_settle(d); return d.dma_control;
    case kRegDmaConfig:  return d.dma_config;
    default:             return d.periph[addr & 0x7F];
    }
}

inline void mcpx_dsp_periph_write(void* user, uint32_t addr, uint32_t val) {
    using namespace mcpx_dsp;
    auto& d = *static_cast<McpxDsp*>(user);
    switch (addr) {
    case kRegIdle:
        if (val & 1) d.core.idle = true;
        break;
    case kRegIrq:
        d.interrupts &= ~val;
        if (val & kIrqDmaEol) d.dma_eol = false;
        break;
    case kRegDmaNext:    d.dma_next = val; break;
    case kRegDmaStart:   d.dma_start = val; break;
    case kRegDmaControl: mcpx_dsp_dma_control(d, val); break;
    case kRegDmaConfig:  d.dma_config = val; break;
    default:             d.periph[addr & 0x7F] = val; break;
    }
}

// Run until the program idles or `budget` cycles have been spent.
inline uint64_t mcpx_dsp_run(McpxDsp& d, uint64_t budget) {
    using namespace mcpx_dsp;
    dsp563xx::Core& c = d.core;
    const uint64_t start = c.cycles;
    dsp563xx::JitShared* const jit = dsp563xx::jit_enabled() ? dsp563xx::jit_attach(c) : nullptr;
    d.run_end = start + budget;
    while (!c.idle && !c.halted && c.cycles - start < budget) {
        if (jit && c.pc < dsp563xx::Core::kMaxP && !jit->nojit[c.pc] &&
            dsp563xx::jit_run(c, budget - (c.cycles - start)))
            continue;
        dsp563xx::step(c);
    }
    d.run_end = 0;
    return c.cycles - start;
}

// One audio frame of `budget` cycles: signal start of frame, wake the
// program and run it.  A program that idled in the frame before spent the
// rest of that frame idle.
inline void mcpx_dsp_frame(McpxDsp& d, uint64_t budget) {
    if (d.core.idle && d.frame_cycles < budget) d.idle_credit += budget - d.frame_cycles;
    d.interrupts |= mcpx_dsp::kIrqStartFrame;
    d.core.idle = false;
    d.frame_cycles = mcpx_dsp_run(d, budget);
    d.frames++;
}

} // namespace chip::sound

