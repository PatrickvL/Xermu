#pragma once
// MCPX APU DSPs: a Motorola DSP56300-family core and the MCPX glue around it.
//
// The MCPX APU holds two DSP56300 cores: the Global Processor (GP), which
// DirectSound programs for effects and the final mix and to which it talks
// through scratch memory, and the Encode Processor (EP), whose program
// (as observed) turns the GP's output into the PCM blocks the AC'97 plays.
//
//  * dsp56k::Core — registers, X/Y/P memories, the address generation units
//    (linear, modulo, multiple-wrap modulo and reverse-carry), the 16-entry
//    system stack, hardware DO/REP loops, exceptions, and the instruction set
//    with parallel moves.  Instructions are decoded once per P-memory word
//    into a cached handler, invalidated when that word is written.  Runs of
//    them are compiled to host code (apu_dsp_jit.cpp, off with
//    XERMU_DSP_JIT=0), bit-exact with this interpreter.
//  * McpxDsp — the MCPX side: the peripheral registers in X:$FFFF80.., the
//    DMA engine between DSP memory and scratch memory / FIFOs, bootstrap from
//    scratch memory, and the per-frame start/idle handshake.  Guest memory is
//    reached through host callbacks (see apu.hpp).
//
// The MCPX-specific behaviour (memory sizes and map, peripheral addresses,
// DMA descriptor layout, bootstrap and frame handshake) follows xemu's
// hw/xbox/mcpx/apu/dsp (dsp.c, dsp_dma.c, gp_ep.c), whose core in turn is
// derived from Hatari's DSP56001 emulation; the core here is an original
// implementation from the instruction encodings and semantics of the
// Motorola DSP56300 Family Manual.  What the DSPs produce reaches guest
// memory through their DMA (scratch memory, FIFOs), where the AC'97 plays
// it (see doc/design/apu.md).
#include "cpu/log.hpp"
#include <algorithm>
#include <array>
#include <utility>
#include <cstdint>
#include <cstring>

#if defined(_MSC_VER)
#define DSP_FORCE_INLINE __forceinline
#define DSP_LIKELY(x) (x)
#else
#define DSP_FORCE_INLINE inline __attribute__((always_inline))
#define DSP_LIKELY(x) __builtin_expect(!!(x), 1)
#endif

namespace systems::inline microsoft::xbox {
namespace dsp56k {

inline constexpr uint32_t kMask24 = 0xFFFFFFu;
inline constexpr uint64_t kMask56 = (1ull << 56) - 1;

// Memory spaces.
inline constexpr uint32_t kSpaceX = 0;
inline constexpr uint32_t kSpaceY = 1;
inline constexpr uint32_t kSpaceP = 2;

inline constexpr uint32_t kPeriphBase = 0xFFFF80u;   // X:$FFFF80..$FFFFFF
inline constexpr uint32_t kPpBase     = 0xFFFFC0u;   // short I/O "pp"
inline constexpr uint32_t kQqBase     = 0xFFFF80u;   // short I/O "qq"

// Status register bits.
inline constexpr uint32_t kSrC  = 1u << 0;
inline constexpr uint32_t kSrV  = 1u << 1;
inline constexpr uint32_t kSrZ  = 1u << 2;
inline constexpr uint32_t kSrN  = 1u << 3;
inline constexpr uint32_t kSrU  = 1u << 4;
inline constexpr uint32_t kSrE  = 1u << 5;
inline constexpr uint32_t kSrL  = 1u << 6;
inline constexpr uint32_t kSrS  = 1u << 7;
inline constexpr uint32_t kSrI  = 3u << 8;     // interrupt mask I1:I0
inline constexpr uint32_t kSrS0 = 1u << 10;    // scaling mode S1:S0
inline constexpr uint32_t kSrS1 = 1u << 11;
inline constexpr uint32_t kSrSC = 1u << 13;    // sixteen-bit compatibility
inline constexpr uint32_t kRepSkip = 0xFFFFFFFFu;   // Core::rep_count: REP 0, skip the next instruction
inline constexpr uint32_t kSrDM = 1u << 14;    // double-precision multiply
inline constexpr uint32_t kSrLF = 1u << 15;    // loop flag
inline constexpr uint32_t kSrFV = 1u << 16;    // DO FOREVER flag
inline constexpr uint32_t kSrSA = 1u << 17;    // sixteen-bit arithmetic
inline constexpr uint32_t kSrSM = 1u << 20;    // arithmetic saturation
inline constexpr uint32_t kSrRM = 1u << 21;    // rounding mode (1 = two's complement)
inline constexpr uint32_t kSrWritable = 0xFBEFFFu;
inline constexpr uint32_t kSrReset    = 0xC00300u;

// SP: P[3:0], SE (stack error), UF (underflow).
inline constexpr uint32_t kSpSE = 1u << 4;
inline constexpr uint32_t kSpUF = 1u << 5;

// Register numbers: the 6-bit DDDDDD encoding of the instruction set.
inline constexpr uint32_t kRegX0 = 0x04, kRegX1 = 0x05, kRegY0 = 0x06, kRegY1 = 0x07;
inline constexpr uint32_t kRegA0 = 0x08, kRegB0 = 0x09, kRegA2 = 0x0A, kRegB2 = 0x0B;
inline constexpr uint32_t kRegA1 = 0x0C, kRegB1 = 0x0D, kRegA  = 0x0E, kRegB  = 0x0F;
inline constexpr uint32_t kRegR0 = 0x10, kRegN0 = 0x18, kRegM0 = 0x20;
inline constexpr uint32_t kRegEP = 0x2A, kRegVBA = 0x30, kRegSC = 0x31, kRegSZ = 0x38;
inline constexpr uint32_t kRegSR = 0x39, kRegOMR = 0x3A, kRegSP = 0x3B, kRegSSH = 0x3C;
inline constexpr uint32_t kRegSSL = 0x3D, kRegLA = 0x3E, kRegLC = 0x3F;

// Exception vectors (offsets from VBA).
inline constexpr uint32_t kVecStackError = 0x02;
inline constexpr uint32_t kVecIllegal    = 0x04;
inline constexpr uint32_t kVecTrap       = 0x08;

struct Core;
using Handler = void (*)(Core&, uint32_t op);

// The JIT (apu_dsp_jit.cpp): straight-line runs of data ALU instructions and
// parallel moves compiled to host code, per core.
struct JitShared;
void jit_destroy(JitShared* j);
// Owner of a core's compiled code.  A copy of a core compiles its own; a
// core assigned over keeps its code buffer but drops every block (its P
// memory may differ).
struct JitHandle {
    JitShared* p = nullptr;
    JitHandle() = default;
    JitHandle(const JitHandle&) {}
    JitHandle& operator=(const JitHandle&);
    ~JitHandle() { if (p) jit_destroy(p); }
};

struct Core {
    // Largest memories of the MCPX DSPs (the GP's); an instance may use less.
    static constexpr uint32_t kMaxX = 0x1800;
    static constexpr uint32_t kMaxY = 0x0800;
    static constexpr uint32_t kMaxP = 0x1000;

    uint32_t xsize = kMaxX, ysize = kMaxY, psize = kMaxP;
    // An X address window [xalias_addr, xalias_addr + xalias_size) reads
    // and writes the RAM at xalias_base: the GP's mix buffer is the top
    // 0x400 words of X RAM (X:$0C00-$0FFF) and is also visible at
    // X:$1400-$17FF (xemu's DSP address map; NV_PAPU_GPMIXBUF).
    uint32_t xalias_addr = 0, xalias_base = 0, xalias_size = 0;
    uint32_t xmem[kMaxX] = {};
    uint32_t ymem[kMaxY] = {};
    uint32_t pmem[kMaxP] = {};
    Handler  decoded[kMaxP] = {};   // per P word; null = decode at next fetch
    uint8_t  dcycles[kMaxP] = {};   // timing() of the word, valid with decoded[]

    uint32_t pc = 0;
    uint32_t npc = 0;               // next PC, set up by the executing handler
    bool     branched = false;      // the executing instruction changed flow
    uint32_t xy[4] = {};            // x0, x1, y0, y1
    int64_t  acc[2] = {};           // A, B: 56 bits, sign-extended to 64
    uint32_t r[8] = {}, n[8] = {}, m[8] = {};
    uint32_t sr = 0, omr = 0, sp = 0, la = 0, lc = 0;
    uint32_t vba = 0, sc = 0, sz = 0, ep = 0;
    uint32_t ssh[16] = {}, ssl[16] = {};

    uint32_t rep_count = 0;         // REP: run the next instruction this often (kRepSkip: not at all)
    uint32_t rep_saved_lc = 0;
    uint32_t exc_pending = 0;       // bit v: exception at vector 2v pending
    bool     fast_irq = false;      // executing a fast interrupt's two words
    uint32_t fast_irq_end = 0, fast_irq_ret = 0;

    uint64_t cycles = 0;            // instruction cycles executed
    uint64_t instructions = 0;
    bool     idle = false;          // waiting for the next frame (MCPX idle / WAIT)
    bool     halted = false;        // stopped on a fatal error until reset

    // A read-only region of Y space above the RAM (the EP's data ROM at
    // Y:$800-$FFF): reads give yrom's words (0 without it), writes are
    // dropped.  yrom_size 0: none.
    uint32_t        yrom_base = 0, yrom_size = 0;
    const uint32_t* yrom = nullptr;
    bool            yrom_missed = false;   // the region was read with no yrom (sticky; cleared by the owner)

    // Peripheral space X:$FFFF80..$FFFFFF.
    uint32_t (*periph_read)(void* user, uint32_t addr) = nullptr;
    void     (*periph_write)(void* user, uint32_t addr, uint32_t val) = nullptr;
    void*    periph_user = nullptr;

    const char* name = "DSP";
    uint32_t warn_budget = 64;      // diagnostics left before going quiet

    JitHandle jit;                  // compiled code (null: interpreter only so far)
};

// The part of the JIT's state the inline code below touches.
struct JitShared {
    uint8_t  nojit[Core::kMaxP] = {};        // 1: no compiled block starts at this word
    uint32_t inval_lo = ~0u, inval_hi = 0;   // P words written since the JIT last looked
};

inline JitHandle& JitHandle::operator=(const JitHandle&) {
    if (p) { p->inval_lo = 0; p->inval_hi = Core::kMaxP - 1; }
    return *this;
}

// A P-memory word changed: blocks over it are recompiled before they run.
inline void jit_note_pwrite(Core& c, uint32_t a) {
    if (JitShared* j = c.jit.p) {
        if (a < j->inval_lo) j->inval_lo = a;
        if (a > j->inval_hi) j->inval_hi = a;
    }
}

// ============================== Helpers ====================================

inline bool warn_ok(Core& c) {
    if (c.warn_budget == 0) return false;
    if (--c.warn_budget == 0)
        xlog::print(xlog::Level::warning, "[%s] further diagnostics suppressed\n", c.name);
    return true;
}

constexpr int64_t sx56(int64_t v) { return (int64_t)((uint64_t)v << 8) >> 8; }
constexpr int32_t sx24(uint32_t v) { return (int32_t)(v << 8) >> 8; }
// A 24-bit word in the A1/B1 position of a 56-bit value, sign-extended.
constexpr int64_t hi24(uint32_t v) { return (int64_t)((uint64_t)v << 40) >> 16; }
// A 48-bit value (e.g. x1:x0) sign-extended to 56.
constexpr int64_t sx48(uint64_t v) { return (int64_t)(v << 16) >> 16; }
constexpr uint32_t acc0(int64_t a) { return (uint32_t)a & kMask24; }
constexpr uint32_t acc1(int64_t a) { return (uint32_t)(a >> 24) & kMask24; }
constexpr uint32_t acc2(int64_t a) { return (uint32_t)(a >> 48) & kMask24; }  // sign-extended 8 bits
inline int64_t set_acc0(int64_t a, uint32_t v) {
    return (int64_t)(((uint64_t)a & ~(uint64_t)kMask24) | (v & kMask24));
}
inline int64_t set_acc1(int64_t a, uint32_t v) {
    return (int64_t)(((uint64_t)a & ~((uint64_t)kMask24 << 24)) | ((uint64_t)(v & kMask24) << 24));
}
inline int64_t set_acc2(int64_t a, uint32_t v) {
    return sx56((int64_t)(((uint64_t)a & ((1ull << 48) - 1)) | ((uint64_t)(v & 0xFF) << 48)));
}

inline uint32_t bitrev24(uint32_t v) {
    v = ((v >> 1) & 0x55555555u) | ((v & 0x55555555u) << 1);
    v = ((v >> 2) & 0x33333333u) | ((v & 0x33333333u) << 2);
    v = ((v >> 4) & 0x0F0F0F0Fu) | ((v & 0x0F0F0F0Fu) << 4);
    v = ((v >> 8) & 0x00FF00FFu) | ((v & 0x00FF00FFu) << 8);
    v = (v >> 16) | (v << 16);
    return v >> 8;
}

// ============================== Memory =====================================

inline void bad_access(Core& c, uint32_t space, uint32_t a, const char* what) {
    if (warn_ok(c))
        xlog::print(xlog::Level::warning, "[%s] %s outside memory: %c:$%06X (pc=$%04X)\n",
                    c.name, what, "XYP"[space], a, c.pc);
}

// The k*Max bounds are redundant with the configured sizes (which never
// exceed them) but let the compiler see every index is in range.
inline uint32_t x_alias(const Core& c, uint32_t a) {
    return c.xalias_size && a - c.xalias_addr < c.xalias_size
               ? c.xalias_base + (a - c.xalias_addr) : a;
}

inline uint32_t mem_read(Core& c, uint32_t space, uint32_t a) {
    a &= kMask24;
    if (space == kSpaceX) {
        const uint32_t xa = x_alias(c, a);
        if (xa < c.xsize && xa < Core::kMaxX) return c.xmem[xa];
        if (a >= kPeriphBase)
            return c.periph_read ? c.periph_read(c.periph_user, a) & kMask24 : 0;
    } else if (space == kSpaceY) {
        if (a < c.ysize && a < Core::kMaxY) return c.ymem[a];
        if (a - c.yrom_base < c.yrom_size) {
            if (c.yrom) return c.yrom[a - c.yrom_base] & kMask24;
            c.yrom_missed = true;
            return 0;
        }
    } else if (a < c.psize && a < Core::kMaxP) {
        return c.pmem[a];
    }
    bad_access(c, space, a, "read");
    return 0;
}

inline void mem_write(Core& c, uint32_t space, uint32_t a, uint32_t v) {
    a &= kMask24;
    v &= kMask24;
    if (space == kSpaceX) {
        const uint32_t xa = x_alias(c, a);
        if (xa < c.xsize && xa < Core::kMaxX) { c.xmem[xa] = v; return; }
        if (a >= kPeriphBase) {
            if (c.periph_write) c.periph_write(c.periph_user, a, v);
            return;
        }
    } else if (space == kSpaceY) {
        if (a < c.ysize && a < Core::kMaxY) { c.ymem[a] = v; return; }
        if (a - c.yrom_base < c.yrom_size) return;          // ROM
    } else if (a < c.psize && a < Core::kMaxP) {
        // An unchanged word keeps its decoded handler and compiled blocks
        // (DMA reloading the same code overlay every frame: the EP).
        if (c.pmem[a] == v) return;
        c.pmem[a] = v;
        c.decoded[a] = nullptr;
        jit_note_pwrite(c, a);
        return;
    }
    bad_access(c, space, a, "write");
}

// Next word of the instruction stream (extension words).
inline uint32_t fetch_ext(Core& c) {
    const uint32_t a = c.npc++;
    return a < c.psize ? c.pmem[a] : 0;
}

// ============================== Flags / ALU primitives =====================

// Bit position of the "normalised" MSB for the current scaling mode.
inline int scale_msb(const Core& c) {
    switch ((c.sr >> 10) & 3) {
    case 1:  return 48;   // scale down
    case 2:  return 46;   // scale up
    default: return 47;
    }
}

inline void set_nzeu(Core& c, int64_t v) {
    uint32_t f = c.sr & ~(kSrN | kSrZ | kSrE | kSrU);
    if (v < 0) f |= kSrN;
    if (v == 0) f |= kSrZ;
    const int msb = scale_msb(c);
    const int64_t ext = v >> msb;
    if (ext != 0 && ext != -1) f |= kSrE;
    if (((v >> msb) & 1) == ((v >> (msb - 1)) & 1)) f |= kSrU;
    c.sr = f;
}

inline int64_t add56(int64_t d, int64_t s, uint32_t cin, uint32_t& carry, uint32_t& ovf) {
    const uint64_t u = ((uint64_t)d & kMask56) + ((uint64_t)s & kMask56) + cin;
    const int64_t r = sx56((int64_t)u);
    carry = (uint32_t)(u >> 56) & 1;
    ovf = ((d ^ r) & (s ^ r)) < 0;
    return r;
}

inline int64_t sub56(int64_t d, int64_t s, uint32_t bin, uint32_t& borrow, uint32_t& ovf) {
    const uint64_t ud = (uint64_t)d & kMask56;
    const uint64_t us = ((uint64_t)s & kMask56) + bin;
    const int64_t r = sx56((int64_t)(ud - us));
    borrow = ud < us;
    ovf = ((d ^ s) & (d ^ r)) < 0;
    return r;
}

// C/V/L and N/Z/E/U after an arithmetic result.
inline void flags_arith(Core& c, int64_t r, uint32_t carry, uint32_t ovf, bool set_c = true) {
    uint32_t f = c.sr & ~(kSrV | (set_c ? kSrC : 0u));
    if (ovf) f |= kSrV | kSrL;
    if (set_c && carry) f |= kSrC;
    c.sr = f;
    set_nzeu(c, r);
}

// An arithmetic result written to an accumulator: under SR.SM (arithmetic
// saturation) the logic checks three bits of the 56-bit result, EXT[7],
// EXT[0] and MSP[23] (bits 55, 48, 47; DSP56300 manual 3.2.3, Table 3-1):
// unless all three are equal the result clamps by bit 55 to
// $00:7FFFFF:FFFFFF / $FF:800000:000000 ($00:7FFFFF:000000 for the rounding
// instructions) and sets V (and L); N/Z/E/U come from the clamped value
// (MCPX silicon, dsp56300 difftest bank b9).  The unsigned multiplies do not clamp.
inline void sat_arith(Core& c, int64_t& D, uint32_t carry, uint32_t ovf, bool set_c = true, bool rnd = false) {
    if (c.sr & kSrSM) {
        const uint64_t u = (uint64_t)D;
        const uint32_t b55 = (uint32_t)(u >> 55) & 1, b48 = (uint32_t)(u >> 48) & 1, b47 = (uint32_t)(u >> 47) & 1;
        if ((b55 ^ b48) | (b48 ^ b47)) {
            D = b55 ? -((int64_t)1 << 47) : rnd ? (int64_t)0x7FFFFF000000 : (int64_t)0x7FFFFFFFFFFF;
            ovf = 1;
        }
    }
    flags_arith(c, D, carry, ovf, set_c);
}

// Logic result in A1/B1: N from bit 47, Z from the 24 bits, V cleared.
inline void flags_logic(Core& c, uint32_t v) {
    uint32_t f = c.sr & ~(kSrN | kSrZ | kSrV);
    if (v & 0x800000) f |= kSrN;
    if ((v & kMask24) == 0) f |= kSrZ;
    c.sr = f;
}

// Signed fractional 24x24 product, as a 56-bit accumulator value.
inline int64_t mul_ss(uint32_t a, uint32_t b) { return (int64_t)sx24(a) * sx24(b) * 2; }
inline int64_t mul_su(uint32_t a, uint32_t b) { return (int64_t)sx24(a) * (int64_t)(b & kMask24) * 2; }
inline int64_t mul_uu(uint32_t a, uint32_t b) { return (int64_t)((uint64_t)(a & kMask24) * (b & kMask24) * 2); }

// Round to the accumulator's MSP (convergent unless SR.RM); V on overflow.
inline int64_t rnd56(Core& c, int64_t v, uint32_t& ovf) {
    const int pos = scale_msb(c) - 24;          // half-LSB position: 23, 24 or 22
    const int64_t half = (int64_t)1 << pos;
    const int64_t below = (half << 1) - 1;
    uint32_t carry;
    int64_t r = add56(v, half, 0, carry, ovf);
    if (!(c.sr & kSrRM) && (v & below) == half) r &= ~(half << 1);   // tie: to even
    return r & ~below;
}

// Read an accumulator as 24 bits through the data shifter/limiter.
inline uint32_t read_acc24(Core& c, uint32_t i) {
    int64_t v = c.acc[i];
    const int msb = scale_msb(c);
    // S (scaling) bit: sticky, set when the two bits below the normalised MSB differ.
    if (((v >> (msb - 1)) ^ (v >> (msb - 2))) & 1) c.sr |= kSrS;
    if (msb == 48) v >>= 1;
    else if (msb == 46) v = (int64_t)((uint64_t)v << 1);
    const int64_t ext = sx56(v) >> 47;
    if ((ext != 0 && ext != -1) || sx56(v) != v) {
        c.sr |= kSrL;
        return c.acc[i] < 0 ? 0x800000u : 0x7FFFFFu;
    }
    return acc1(v);
}

// Read an accumulator as 48 bits (L moves of A/B) through the limiter.
inline uint64_t read_acc48(Core& c, uint32_t i) {
    int64_t v = c.acc[i];
    const int msb = scale_msb(c);
    if (((v >> (msb - 1)) ^ (v >> (msb - 2))) & 1) c.sr |= kSrS;
    if (msb == 48) v >>= 1;
    else if (msb == 46) v = (int64_t)((uint64_t)v << 1);
    const int64_t ext = sx56(v) >> 47;
    if ((ext != 0 && ext != -1) || sx56(v) != v) {
        c.sr |= kSrL;
        return c.acc[i] < 0 ? 0x800000000000ull : 0x7FFFFFFFFFFFull;
    }
    return (uint64_t)v & ((1ull << 48) - 1);
}

// ============================== Stack ======================================

inline void stack_error(Core& c, bool underflow) {
    c.sp |= kSpSE | (underflow ? kSpUF : 0u);
    c.exc_pending |= 1u << (kVecStackError / 2);
    if (warn_ok(c))
        xlog::print(xlog::Level::warning, "[%s] stack %s at pc=$%04X\n",
                    c.name, underflow ? "underflow" : "overflow", c.pc);
}

inline void push(Core& c, uint32_t hi, uint32_t lo) {
    uint32_t p = (c.sp & 0xF) + 1;
    if (p > 0xF) stack_error(c, false);
    p &= 0xF;
    c.sp = (c.sp & ~0xFu) | p;
    c.sc = (c.sc + 1) & 0x1F;                // SC counts every push and pop (not SP writes)
    c.ssh[p] = hi & kMask24;
    c.ssl[p] = lo & kMask24;
}

inline void pop(Core& c, uint32_t& hi, uint32_t& lo) {
    uint32_t p = c.sp & 0xF;
    hi = c.ssh[p];
    lo = c.ssl[p];
    if (p == 0) stack_error(c, true);
    c.sp = (c.sp & ~0xFu) | ((p - 1) & 0xF);
    c.sc = (c.sc - 1) & 0x1F;
}

// ============================== Registers ==================================

inline void bad_reg(Core& c, uint32_t id) {
    if (warn_ok(c))
        xlog::print(xlog::Level::warning, "[%s] invalid register %02X at pc=$%04X\n", c.name, id, c.pc);
}

// Read a register as a move source (A/B through the limiter, SSH pops).
inline uint32_t reg_read(Core& c, uint32_t id) {
    switch (id) {
    case kRegX0: case kRegX1: case kRegY0: case kRegY1: return c.xy[id - kRegX0];
    case kRegA0: return acc0(c.acc[0]);
    case kRegB0: return acc0(c.acc[1]);
    case kRegA2: return acc2(c.acc[0]);
    case kRegB2: return acc2(c.acc[1]);
    case kRegA1: return acc1(c.acc[0]);
    case kRegB1: return acc1(c.acc[1]);
    case kRegA:  return read_acc24(c, 0);
    case kRegB:  return read_acc24(c, 1);
    case kRegEP:  return c.ep;
    case kRegVBA: return c.vba;
    case kRegSC:  return c.sc;
    case kRegSZ:  return c.sz;
    case kRegSR:  return c.sr;
    case kRegOMR: return c.omr;
    case kRegSP:  return c.sp;
    case kRegSSH: { uint32_t hi, lo; pop(c, hi, lo); return hi; }
    case kRegSSL: return c.ssl[c.sp & 0xF];
    case kRegLA:  return c.la;
    case kRegLC:  return c.lc;
    default:
        if (id >= kRegR0 && id < kRegR0 + 8) return c.r[id - kRegR0];
        if (id >= kRegN0 && id < kRegN0 + 8) return c.n[id - kRegN0];
        if (id >= kRegM0 && id < kRegM0 + 8) return c.m[id - kRegM0];
        bad_reg(c, id);
        return 0;
    }
}

inline void reg_write(Core& c, uint32_t id, uint32_t v) {
    v &= kMask24;
    switch (id) {
    case kRegX0: case kRegX1: case kRegY0: case kRegY1: c.xy[id - kRegX0] = v; return;
    case kRegA0: c.acc[0] = set_acc0(c.acc[0], v); return;
    case kRegB0: c.acc[1] = set_acc0(c.acc[1], v); return;
    case kRegA2: c.acc[0] = set_acc2(c.acc[0], v); return;
    case kRegB2: c.acc[1] = set_acc2(c.acc[1], v); return;
    case kRegA1: c.acc[0] = set_acc1(c.acc[0], v); return;
    case kRegB1: c.acc[1] = set_acc1(c.acc[1], v); return;
    case kRegA:  c.acc[0] = hi24(v); return;
    case kRegB:  c.acc[1] = hi24(v); return;
    case kRegEP:  c.ep = v; return;
    case kRegVBA: c.vba = v & 0xFFFF00u; return;
    case kRegSC:  c.sc = v & 0x1F; return;
    case kRegSZ:  c.sz = v; return;
    case kRegSR:  c.sr = v & kSrWritable; return;
    case kRegOMR: c.omr = v; return;
    case kRegSP:  c.sp = v & 0x3F; return;
    case kRegSSH: push(c, v, c.ssl[(c.sp + 1) & 0xF]); return;
    case kRegSSL: c.ssl[c.sp & 0xF] = v; return;
    case kRegLA:  c.la = v; return;
    case kRegLC:  c.lc = v; return;
    default:
        if (id >= kRegR0 && id < kRegR0 + 8) { c.r[id - kRegR0] = v; return; }
        if (id >= kRegN0 && id < kRegN0 + 8) { c.n[id - kRegN0] = v; return; }
        if (id >= kRegM0 && id < kRegM0 + 8) { c.m[id - kRegM0] = v; return; }
        bad_reg(c, id);
    }
}

// ============================== Address generation =========================

// Rn + offset under modifier Mn: the modulo / reverse-carry cases.  The
// rules follow MCPX silicon (dsp56300 difftest goldens, banks b2/b8/b11):
// reverse carry is r' = rev(rev(r) +- rev(|off|)); standard modulo steps
// a positive offset above M+1 down by whole block sizes first, adds, and
// corrects only in the direction of travel (an offset of exactly M+1 is a
// plain add); multiple wrap-around is any Mn with bits 15:14 = 10.
inline uint32_t agu_add_mod(const Core& c, uint32_t i, uint32_t rv, int32_t off) {
    const uint32_t mm = c.m[i] & kMask24;
    if (mm == 0) {                                      // reverse carry
        const uint32_t rr = bitrev24(rv & kMask24);
        const uint32_t rn = bitrev24(off < 0 ? (uint32_t)(-(int64_t)off) & kMask24 : (uint32_t)off & kMask24);
        return bitrev24((off < 0 ? rr - rn : rr + rn) & kMask24);
    }
    if ((mm & 0xC000) == 0x8000) {                      // multiple wrap-around modulo
        const uint32_t bs = (mm & 0x3FFF) + 1;
        return ((rv & ~(bs - 1)) | ((rv + (uint32_t)off) & (bs - 1))) & kMask24;
    }
    if (mm > 0x7FFFFF) return rv;                       // reserved: no update (unprobed)
    const uint32_t mod = mm + 1;
    uint32_t bs = 1;
    while (bs < mod) bs <<= 1;
    const int32_t lo = (int32_t)(rv & ~(bs - 1) & kMask24);
    const int32_t hi = (int32_t)((uint32_t)(lo + (int32_t)mod - 1) & kMask24);
    int32_t r = (int32_t)rv, m = off;
    if (off > (int32_t)mod && m > (int32_t)bs) {        // whole block steps first
        const int32_t k = (m - 1) / (int32_t)bs;
        r += k * (int32_t)bs;
        m -= k * (int32_t)bs;
    }
    r += m;
    if (off != (int32_t)mod) {
        if (m > 0 && r > hi) r -= (int32_t)mod;
        else if (m < 0 && r < lo) r += (int32_t)mod;
    }
    return (uint32_t)r & kMask24;
}

// Rn + offset under modifier Mn; the linear case (the common one) inline.
DSP_FORCE_INLINE uint32_t agu_add(const Core& c, uint32_t i, uint32_t rv, int32_t off) {
    if ((c.m[i] & kMask24) == kMask24)                 // linear
        return (rv + (uint32_t)off) & kMask24;
    return agu_add_mod(c, i, rv, off);
}

// Effective address of MMMRRR; `imm` reports immediate data (#xxxxxx).
inline uint32_t calc_ea(Core& c, uint32_t mode, bool& imm) {
    const uint32_t i = mode & 7;
    imm = false;
    uint32_t a = c.r[i];
    switch ((mode >> 3) & 7) {
    case 0: c.r[i] = agu_add(c, i, a, -sx24(c.n[i])); break;   // (Rn)-Nn
    case 1: c.r[i] = agu_add(c, i, a, sx24(c.n[i])); break;    // (Rn)+Nn
    case 2: c.r[i] = agu_add(c, i, a, -1); break;              // (Rn)-
    case 3: c.r[i] = agu_add(c, i, a, 1); break;               // (Rn)+
    case 4: break;                                             // (Rn)
    case 5: a = agu_add(c, i, a, sx24(c.n[i])); break;              // (Rn+Nn)
    case 6:                                                    // absolute / immediate
        a = fetch_ext(c);
        imm = (i == 4);
        break;
    case 7: c.r[i] = a = agu_add(c, i, a, -1); break;               // -(Rn)
    }
    return a;
}

// Address-only ea (jumps, P: moves, bit ops): immediate is not meaningful.
inline uint32_t calc_ea(Core& c, uint32_t mode) {
    bool imm;
    return calc_ea(c, mode, imm);
}

// Read a value from S:ea (or the immediate).
inline uint32_t read_ea(Core& c, uint32_t space, uint32_t mode) {
    bool imm;
    const uint32_t a = calc_ea(c, mode, imm);
    return imm ? a : mem_read(c, space, a);
}

// ============================== Conditions =================================

inline bool cond(const Core& c, uint32_t cc) {
    const uint32_t s = c.sr;
    const bool C = s & kSrC, V = s & kSrV, Z = s & kSrZ, N = s & kSrN;
    const bool U = s & kSrU, E = s & kSrE, L = s & kSrL;
    switch (cc & 15) {
    case 0:  return !C;                    // CC/HS
    case 1:  return N == V;                // GE
    case 2:  return !Z;                    // NE
    case 3:  return !N;                    // PL
    case 4:  return !(Z || (!U && !E));    // NN
    case 5:  return !E;                    // EC
    case 6:  return !L;                    // LC
    case 7:  return !(Z || (N != V));      // GT
    case 8:  return C;                     // CS/LO
    case 9:  return N != V;                // LT
    case 10: return Z;                     // EQ
    case 11: return N;                     // MI
    case 12: return Z || (!U && !E);       // NR
    case 13: return E;                     // ES
    case 14: return L;                     // LS
    default: return Z || (N != V);         // LE
    }
}

inline void jump(Core& c, uint32_t target) {
    c.npc = target & kMask24;
    c.branched = true;
}

inline void call(Core& c, uint32_t target) {
    push(c, c.npc, c.sr);
    jump(c, target);
}

// ============================== Data ALU (parallel instructions) ===========

inline void alu_mul(Core& c, uint32_t a) {
    // QQQ operand pairs as indices into xy[] (x0, x1, y0, y1).
    static constexpr uint8_t kQ[8][2] = {
        {0, 0}, {2, 2}, {1, 0}, {3, 2}, {0, 3}, {2, 0}, {1, 2}, {3, 1}};
    const uint32_t q = (a >> 4) & 7;
    const uint32_t d = (a >> 3) & 1;
    int64_t p = mul_ss(c.xy[kQ[q][0]], c.xy[kQ[q][1]]);
    if (a & 4) p = -p;
    uint32_t carry = 0, ovf = 0, rovf = 0;
    int64_t r = p;
    if (a & 2) r = add56(c.acc[d], p, 0, carry, ovf);    // MAC
    if (a & 1) r = rnd56(c, r, rovf);                    // ...R
    sat_arith(c, r, 0, ovf | rovf, false, a & 1);
    c.acc[d] = r;
}

inline void alu(Core& c, uint32_t a) {
    a &= 0xFF;
    if (a & 0x80) { alu_mul(c, a); return; }
    const uint32_t jjj = (a >> 4) & 7;
    const uint32_t d = (a >> 3) & 1;
    const uint32_t o = a & 7;
    int64_t& D = c.acc[d];
    uint32_t carry = 0, ovf = 0;

    if (jjj >= 4) {   // source x0, y0, x1, y1
        static constexpr uint8_t kSrc[4] = {0, 2, 1, 3};
        const uint32_t s24 = c.xy[kSrc[jjj - 4]];
        const int64_t S = hi24(s24);
        switch (o) {
        case 0: D = add56(D, S, 0, carry, ovf); sat_arith(c, D, carry, ovf); break;
        case 1: D = S; break;                                                   // TFR
        case 2: { const uint32_t v = acc1(D) | s24; D = set_acc1(D, v); flags_logic(c, v); break; }
        case 3: { const uint32_t v = acc1(D) ^ s24; D = set_acc1(D, v); flags_logic(c, v); break; }
        case 4: D = sub56(D, S, 0, carry, ovf); sat_arith(c, D, carry, ovf); break;
        case 5: { const int64_t r = sub56(D, S, 0, carry, ovf); flags_arith(c, r, carry, ovf); break; }
        case 6: { const uint32_t v = acc1(D) & s24; D = set_acc1(D, v); flags_logic(c, v); break; }
        default: {                                                              // CMPM
            const int64_t r = sub56(D < 0 ? sx56(-D) : D, S < 0 ? -S : S, 0, carry, ovf);
            flags_arith(c, r, carry, ovf);
            break;
        }
        }
        return;
    }

    const int64_t other = c.acc[d ^ 1];
    switch (jjj) {
    case 0:
        switch (o) {
        case 0: break;                                                          // MOVE
        case 1: D = other; break;                                               // TFR
        case 2: D = add56(D >> 1, other, 0, carry, ovf); sat_arith(c, D, carry, ovf); break;  // ADDR
        case 3: c.sr &= ~kSrV; set_nzeu(c, D); break;                           // TST
        case 5: { const int64_t r = sub56(D, other, 0, carry, ovf); flags_arith(c, r, carry, ovf); break; }
        case 6: D = sub56(D >> 1, other, 0, carry, ovf); sat_arith(c, D, carry, ovf); break;  // SUBR
        case 7: {                                                               // CMPM
            const int64_t r = sub56(D < 0 ? sx56(-D) : D, other < 0 ? sx56(-other) : other, 0, carry, ovf);
            flags_arith(c, r, carry, ovf);
            break;
        }
        default:
            if (a != 0 && warn_ok(c))
                xlog::print(xlog::Level::warning, "[%s] undefined ALU op %02X at pc=$%04X\n", c.name, a, c.pc);
            break;
        }
        return;
    case 1:
        switch (o) {
        case 0: D = add56(D, other, 0, carry, ovf); sat_arith(c, D, carry, ovf); break;
        case 1: D = rnd56(c, D, ovf); sat_arith(c, D, 0, ovf, false, true); break;  // RND
        case 2: case 6: {                                                       // ADDL / SUBL
            const uint32_t sv = (uint32_t)(((D >> 55) ^ (D >> 54)) & 1);
            const int64_t sh = sx56((int64_t)((uint64_t)D << 1));
            D = (o == 2) ? add56(sh, other, 0, carry, ovf) : sub56(sh, other, 0, carry, ovf);
            sat_arith(c, D, carry, ovf | sv);
            break;
        }
        case 3:                                                                 // CLR
            D = 0;
            c.sr = (c.sr & ~(kSrE | kSrN | kSrV)) | kSrU | kSrZ;
            break;
        case 4: D = sub56(D, other, 0, carry, ovf); sat_arith(c, D, carry, ovf); break;
        case 5: {                                                               // MAXM A,B / MAX A,B
            const int64_t A = c.acc[0], B = c.acc[1];
            const int64_t mb = d ? B : (B < 0 ? sx56(-B) : B);
            const int64_t ma = d ? A : (A < 0 ? sx56(-A) : A);
            const bool pass = mb - ma <= 0;
            if (pass) c.acc[1] = A;
            c.sr = pass ? (c.sr & ~kSrC) : (c.sr | kSrC);     // C: no transfer (silicon)
            break;
        }
        default: {                                                              // NOT
            const uint32_t v = ~acc1(D) & kMask24;
            D = set_acc1(D, v);
            flags_logic(c, v);
            break;
        }
        }
        return;
    default: {        // 2: X (x1:x0), 3: Y (y1:y0)
        const uint32_t hi = c.xy[jjj == 2 ? 1 : 3], lo = c.xy[jjj == 2 ? 0 : 2];
        const int64_t S = sx48(((uint64_t)hi << 24) | lo);
        const uint32_t cin = c.sr & kSrC;
        switch (o) {
        case 0: D = add56(D, S, 0, carry, ovf); sat_arith(c, D, carry, ovf); break;
        case 1: D = add56(D, S, cin, carry, ovf); sat_arith(c, D, carry, ovf); break;   // ADC
        case 4: D = sub56(D, S, 0, carry, ovf); sat_arith(c, D, carry, ovf); break;
        case 5: D = sub56(D, S, cin, carry, ovf); sat_arith(c, D, carry, ovf); break;   // SBC
        case 2:
            if (jjj == 2) {                                                     // ASR
                carry = (uint32_t)D & 1;
                D >>= 1;
                flags_arith(c, D, carry, 0);    // (asr: no saturation)
            } else {                                                            // ASL
                carry = (uint32_t)(D >> 55) & 1;
                ovf = (uint32_t)(((D >> 55) ^ (D >> 54)) & 1);
                D = sx56((int64_t)((uint64_t)D << 1));
                sat_arith(c, D, carry, ovf);
            }
            break;
        case 3: {                                                               // LSR / LSL
            uint32_t v = acc1(D);
            if (jjj == 2) { carry = v & 1; v >>= 1; }
            else { carry = (v >> 23) & 1; v = (v << 1) & kMask24; }
            D = set_acc1(D, v);
            flags_logic(c, v);
            c.sr = carry ? (c.sr | kSrC) : (c.sr & ~kSrC);
            break;
        }
        case 6:                                                                 // ABS / NEG
            if (jjj == 2 && D >= 0) { sat_arith(c, D, 0, 0, false); break; }
            ovf = D == -((int64_t)1 << 55);
            D = sx56(-D);
            sat_arith(c, D, 0, ovf, false);
            break;
        default: {                                                              // ROR / ROL
            uint32_t v = acc1(D);
            if (jjj == 2) { carry = v & 1; v = (v >> 1) | (cin << 23); }
            else { carry = (v >> 23) & 1; v = ((v << 1) | cin) & kMask24; }
            D = set_acc1(D, v);
            flags_logic(c, v);
            c.sr = carry ? (c.sr | kSrC) : (c.sr & ~kSrC);
            break;
        }
        }
        return;
    }
    }
}

// The ALU for a byte known at compile time (folds to its one operation).
DSP_FORCE_INLINE void alu_fixed(Core& c, uint32_t a) { alu(c, a); }

// ============================== Parallel moves =============================
// Sources are read (and Rn updated) before the ALU operation, destinations
// written after it, so the ALU sees the old register values.

template <class AluFn>
DSP_FORCE_INLINE void par_none_body(Core&, uint32_t, AluFn&& run_alu) { run_alu(); }

// U: 00100000 010MMRRR — address register update.
template <class AluFn>
DSP_FORCE_INLINE void par_update_body(Core& c, uint32_t op, AluFn&& run_alu) {
    calc_ea(c, (op >> 8) & 0x1F);
    run_alu();
}

// I: 001ddddd iiiiiiii — short immediate.
template <class AluFn>
DSP_FORCE_INLINE void par_imm_body(Core& c, uint32_t op, AluFn&& run_alu) {
    const uint32_t dst = (op >> 16) & 0x1F;
    const uint32_t imm = (op >> 8) & 0xFF;
    run_alu();
    if ((dst >= kRegX0 && dst <= kRegY1) || dst == kRegA || dst == kRegB)
        reg_write(c, dst, imm << 16);       // fractional: MSB aligned
    else
        reg_write(c, dst, imm);             // integer: LSB aligned
}

// R: 001000ee eeeddddd — register to register.  Register codes 0-3 are
// reserved in the DSP56300 table, but the MCPX EP program uses them
// (0x202A41, 0x202110): such a source reads 0 and such a destination drops
// the value, quietly (the result xemu gets too; the silicon's is not
// documented).
template <class AluFn>
DSP_FORCE_INLINE void par_reg_body(Core& c, uint32_t op, AluFn&& run_alu) {
    const uint32_t src = (op >> 13) & 0x1F, dst = (op >> 8) & 0x1F;
    const uint32_t v = src < kRegX0 ? 0 : reg_read(c, src);
    run_alu();
    if (dst >= kRegX0) reg_write(c, dst, v);
}

// X:/Y: 01dd?ddd W1MMMRRR (ea) or W0aaaaaa (absolute short).
template <class AluFn>
DSP_FORCE_INLINE void par_mem_body(Core& c, uint32_t op, AluFn&& run_alu) {
    const uint32_t reg = ((op >> 17) & 0x18) | ((op >> 16) & 7);
    const uint32_t space = (op >> 19) & 1;
    bool imm = false;
    const uint32_t addr = (op & 0x4000) ? calc_ea(c, (op >> 8) & 0x3F, imm) : (op >> 8) & 0x3F;
    if (op & 0x8000) {
        const uint32_t v = imm ? addr : mem_read(c, space, addr);
        run_alu();
        reg_write(c, reg, v);
    } else {
        const uint32_t v = reg_read(c, reg);
        run_alu();
        mem_write(c, space, addr, v);
    }
}

// L: 0100L0LL W1MMMRRR / W0aaaaaa — 48-bit move, high word X:, low word Y:.
template <class AluFn>
DSP_FORCE_INLINE void par_long_body(Core& c, uint32_t op, AluFn&& run_alu) {
    const uint32_t lll = ((op >> 17) & 4) | ((op >> 16) & 3);
    const uint32_t addr = (op & 0x4000) ? calc_ea(c, (op >> 8) & 0x3F) : (op >> 8) & 0x3F;
    if (op & 0x8000) {
        const uint32_t hi = mem_read(c, kSpaceX, addr), lo = mem_read(c, kSpaceY, addr);
        run_alu();
        switch (lll) {
        case 0: case 1:                                       // A10 / B10
            c.acc[lll] = set_acc0(set_acc1(c.acc[lll], hi), lo);
            break;
        case 2: c.xy[1] = hi; c.xy[0] = lo; break;            // X
        case 3: c.xy[3] = hi; c.xy[2] = lo; break;            // Y
        case 4: case 5:                                       // A / B
            c.acc[lll - 4] = sx48(((uint64_t)hi << 24) | lo);
            break;
        case 6: c.acc[0] = hi24(hi); c.acc[1] = hi24(lo); break;   // AB
        default: c.acc[1] = hi24(hi); c.acc[0] = hi24(lo); break;  // BA
        }
    } else {
        uint32_t hi, lo;
        switch (lll) {
        case 0: case 1: hi = acc1(c.acc[lll]); lo = acc0(c.acc[lll]); break;
        case 2: hi = c.xy[1]; lo = c.xy[0]; break;
        case 3: hi = c.xy[3]; lo = c.xy[2]; break;
        case 4: case 5: {
            const uint64_t v = read_acc48(c, lll - 4);
            hi = (uint32_t)(v >> 24) & kMask24;
            lo = (uint32_t)v & kMask24;
            break;
        }
        case 6: hi = read_acc24(c, 0); lo = read_acc24(c, 1); break;
        default: hi = read_acc24(c, 1); lo = read_acc24(c, 0); break;
        }
        run_alu();
        mem_write(c, kSpaceX, addr, hi);
        mem_write(c, kSpaceY, addr, lo);
    }
}

// X:R class I: 0001ffdf W0MMMRRR — X:ea <-> x0/x1/a/b, and a/b -> y0/y1.
// R:Y class I: 0001deff W1MMMRRR — a/b -> x0/x1, and Y:ea <-> y0/y1/a/b.
template <class AluFn>
DSP_FORCE_INLINE void par_xr_ry_body(Core& c, uint32_t op, AluFn&& run_alu) {
    static constexpr uint8_t kX[4] = {kRegX0, kRegX1, kRegA, kRegB};
    static constexpr uint8_t kY[4] = {kRegY0, kRegY1, kRegA, kRegB};
    const bool ry = op & 0x4000;
    const uint32_t mreg = ry ? kY[(op >> 16) & 3] : kX[(op >> 18) & 3];
    const uint32_t sacc = ry ? (op >> 19) & 1 : (op >> 17) & 1;
    const uint32_t dreg = ry ? kRegX0 + ((op >> 18) & 1) : kRegY0 + ((op >> 16) & 1);
    const uint32_t space = ry ? kSpaceY : kSpaceX;
    bool imm;
    const uint32_t addr = calc_ea(c, (op >> 8) & 0x3F, imm);
    const uint32_t v2 = read_acc24(c, sacc);
    if (op & 0x8000) {
        const uint32_t v1 = imm ? addr : mem_read(c, space, addr);
        run_alu();
        reg_write(c, mreg, v1);
    } else {
        const uint32_t v1 = reg_read(c, mreg);
        run_alu();
        mem_write(c, space, addr, v1);
    }
    reg_write(c, dreg, v2);
}

// X:R class II: 0000100d 00MMMRRR — a/b -> X:ea, x0 -> a/b.
// R:Y class II: 0000100d 10MMMRRR — a/b -> Y:ea, y0 -> a/b.
template <class AluFn>
DSP_FORCE_INLINE void par_class2_body(Core& c, uint32_t op, AluFn&& run_alu) {
    const uint32_t d = (op >> 16) & 1;
    const bool ry = op & 0x8000;
    const uint32_t addr = calc_ea(c, (op >> 8) & 0x3F);
    const uint32_t v1 = read_acc24(c, d);
    const uint32_t v2 = c.xy[ry ? 2 : 0];
    run_alu();
    mem_write(c, ry ? kSpaceY : kSpaceX, addr, v1);
    c.acc[d] = hi24(v2);
}

// XY: 1wmmeeff WrrMMRRR — X:ea and Y:ea in one instruction.
template <class AluFn>
DSP_FORCE_INLINE void par_xy_body(Core& c, uint32_t op, AluFn&& run_alu) {
    static constexpr uint8_t kMode[4] = {4, 1, 2, 3};   // (Rn), (Rn)+Nn, (Rn)-, (Rn)+
    static constexpr uint8_t kX[4] = {kRegX0, kRegX1, kRegA, kRegB};
    static constexpr uint8_t kY[4] = {kRegY0, kRegY1, kRegA, kRegB};
    const uint32_t xr = (op >> 8) & 7;
    const uint32_t yr = ((op >> 13) & 3) | ((xr & 4) ? 0u : 4u);
    const uint32_t xa = calc_ea(c, (uint32_t)(kMode[(op >> 11) & 3] << 3) | xr);
    const uint32_t ya = calc_ea(c, (uint32_t)(kMode[(op >> 20) & 3] << 3) | yr);
    const uint32_t xreg = kX[(op >> 18) & 3], yreg = kY[(op >> 16) & 3];
    const bool xw = op & 0x8000, yw = op & 0x400000;
    const uint32_t xv = xw ? mem_read(c, kSpaceX, xa) : reg_read(c, xreg);
    const uint32_t yv = yw ? mem_read(c, kSpaceY, ya) : reg_read(c, yreg);
    run_alu();
    if (xw) reg_write(c, xreg, xv); else mem_write(c, kSpaceX, xa, xv);
    if (yw) reg_write(c, yreg, yv); else mem_write(c, kSpaceY, ya, yv);
}


// The handlers (the bodies above, with the ALU operation decoded at run
// time).
inline void par_none(Core& c, uint32_t op) { par_none_body(c, op, [&] { alu(c, op); }); }
// ALU-only instructions (a fifth of a typical GP frame), one handler per ALU
// byte: the operation resolved at compile time.
template <uint32_t A> void par_none_a(Core& c, uint32_t) { alu_fixed(c, A); }
template <uint32_t... A>
constexpr std::array<Handler, 256> par_none_table(std::integer_sequence<uint32_t, A...>) {
    return { &par_none_a<A>... };
}
inline constexpr std::array<Handler, 256> kParNone = par_none_table(std::make_integer_sequence<uint32_t, 256>{});
// IFcc / IFcc.U (00100000 001UCCCC alu): the ALU operation only when cc
// holds; plain IFcc leaves the CCR as it was, IFcc.U updates it.  No move.
inline void par_ifcc(Core& c, uint32_t op) {
    if (!cond(c, (op >> 8) & 0xF)) return;
    const uint32_t ccr = c.sr & 0xFF;
    alu(c, op);
    if (!(op & 0x1000)) c.sr = (c.sr & ~0xFFu) | ccr;
}
inline void par_update(Core& c, uint32_t op) { par_update_body(c, op, [&] { alu(c, op); }); }
inline void par_imm(Core& c, uint32_t op) { par_imm_body(c, op, [&] { alu(c, op); }); }
inline void par_reg(Core& c, uint32_t op) { par_reg_body(c, op, [&] { alu(c, op); }); }
inline void par_mem(Core& c, uint32_t op) { par_mem_body(c, op, [&] { alu(c, op); }); }
inline void par_long(Core& c, uint32_t op) { par_long_body(c, op, [&] { alu(c, op); }); }
inline void par_xr_ry(Core& c, uint32_t op) { par_xr_ry_body(c, op, [&] { alu(c, op); }); }
inline void par_class2(Core& c, uint32_t op) { par_class2_body(c, op, [&] { alu(c, op); }); }
inline void par_xy(Core& c, uint32_t op) { par_xy_body(c, op, [&] { alu(c, op); }); }



// The most frequent form of X:/Y: moves, specialised at decode time: an
// (Rn)+Nn / (Rn)- / (Rn)+ / (Rn) address, a data register (x0, x1, y0, y1,
// a, b), and either no ALU operation or any.  Same steps in the same order
// as par_mem_body; the other forms use the general handler.
// One out-of-line ALU entry for the specialised handlers (not a copy each).
#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
inline void alu_op(Core& c, uint32_t op) { alu(c, op); }

template <uint32_t Reg>
DSP_FORCE_INLINE uint32_t reg_read_fixed(Core& c) {
    if constexpr (Reg >= kRegX0 && Reg <= kRegY1) return c.xy[Reg - kRegX0];
    else if constexpr (Reg == kRegA) return read_acc24(c, 0);
    else if constexpr (Reg == kRegB) return read_acc24(c, 1);
    else return reg_read(c, Reg);
}
template <uint32_t Reg>
DSP_FORCE_INLINE void reg_write_fixed(Core& c, uint32_t v) {
    v &= kMask24;
    if constexpr (Reg >= kRegX0 && Reg <= kRegY1) c.xy[Reg - kRegX0] = v;
    else if constexpr (Reg == kRegA) c.acc[0] = hi24(v);
    else if constexpr (Reg == kRegB) c.acc[1] = hi24(v);
    else reg_write(c, Reg, v);
}
template <bool Read, uint32_t Space, uint32_t Mode, uint32_t Reg, bool Move>
void par_mem_fast(Core& c, uint32_t op) {
    const uint32_t i = (op >> 8) & 7;
    const uint32_t a = c.r[i];
    if constexpr (Mode == 1) c.r[i] = agu_add(c, i, a, sx24(c.n[i]));   // (Rn)+Nn
    else if constexpr (Mode == 2) c.r[i] = agu_add(c, i, a, -1);        // (Rn)-
    else if constexpr (Mode == 3) c.r[i] = agu_add(c, i, a, 1);         // (Rn)+
    if constexpr (Read) {
        const uint32_t v = mem_read(c, Space, a);
        if constexpr (!Move) alu_op(c, op);
        reg_write_fixed<Reg>(c, v);
    } else {
        const uint32_t v = reg_read_fixed<Reg>(c);
        if constexpr (!Move) alu_op(c, op);
        mem_write(c, Space, a, v);
    }
}
inline constexpr uint8_t kFastRegs[6] = {kRegX0, kRegX1, kRegY0, kRegY1, kRegA, kRegB};
template <bool Read, uint32_t Space, uint32_t Mode, uint32_t R, bool Move>
constexpr Handler par_mem_fast_ptr() { return &par_mem_fast<Read, Space, Mode, kFastRegs[R], Move>; }
template <bool Read, uint32_t Space, uint32_t Mode, bool Move, uint32_t... R>
constexpr std::array<Handler, 6> par_mem_fast_regs(std::integer_sequence<uint32_t, R...>) {
    return { par_mem_fast_ptr<Read, Space, Mode, R, Move>()... };
}
// [read][space][mode - 1][reg slot][move]
struct ParMemFastTable {
    Handler t[2][2][4][6][2] = {};
    template <bool Read, uint32_t Space, uint32_t Mode, bool Move>
    constexpr void fill() {
        const auto regs = par_mem_fast_regs<Read, Space, Mode, Move>(std::make_integer_sequence<uint32_t, 6>{});
        for (uint32_t r = 0; r < 6; ++r) t[Read][Space][Mode - 1][r][Move] = regs[r];
    }
    template <bool Read, uint32_t Space, bool Move>
    constexpr void fill_modes() { fill<Read, Space, 1, Move>(); fill<Read, Space, 2, Move>(); fill<Read, Space, 3, Move>(); fill<Read, Space, 4, Move>(); }
    constexpr ParMemFastTable() {
        fill_modes<false, 0, false>(); fill_modes<false, 0, true>(); fill_modes<false, 1, false>(); fill_modes<false, 1, true>();
        fill_modes<true, 0, false>();  fill_modes<true, 0, true>();  fill_modes<true, 1, false>();  fill_modes<true, 1, true>();
    }
};
inline constexpr ParMemFastTable kParMemFast{};

// The specialised X:/Y: move handler for `op`, or nullptr.
inline Handler par_mem_fast_for(uint32_t op) {
    if (!(op & 0x4000)) return nullptr;                       // absolute short
    const uint32_t mode = (op >> 11) & 7;
    if (mode < 1 || mode > 4) return nullptr;
    const uint32_t reg = ((op >> 17) & 0x18) | ((op >> 16) & 7);
    uint32_t slot = 6;
    for (uint32_t k = 0; k < 6; ++k) if (kFastRegs[k] == reg) slot = k;
    if (slot == 6) return nullptr;
    return kParMemFast.t[(op >> 15) & 1][(op >> 19) & 1][mode - 1][slot][(op & 0xFF) == 0];
}

// ============================== Non-parallel instructions ==================

inline void op_unimplemented(Core& c, uint32_t op) {
    if (warn_ok(c))
        xlog::print(xlog::Level::warning, "[%s] unimplemented instruction %06X at pc=$%04X\n",
                    c.name, op, c.pc);
}

inline void raise_exception(Core& c, uint32_t vector) { c.exc_pending |= 1u << (vector / 2); }

inline void op_illegal(Core& c, uint32_t op) {
    if (warn_ok(c))
        xlog::print(xlog::Level::warning, "[%s] illegal instruction %06X at pc=$%04X\n", c.name, op, c.pc);
    raise_exception(c, kVecIllegal);
}

inline void op_nop(Core&, uint32_t) {}

// Cache/debug control with no architectural effect here.
inline void op_nop_ext(Core& c, uint32_t) { fetch_ext(c); }          // PLOCKR / PUNLOCKR
inline void op_nop_ea(Core& c, uint32_t op) { calc_ea(c, (op >> 8) & 0x3F); }   // PLOCK / PUNLOCK

inline void op_wait(Core& c, uint32_t) { c.idle = true; }            // WAIT / STOP: until the next frame

inline void op_trap(Core& c, uint32_t op) {
    if ((op & 0xF0) == 0x10 && !cond(c, op & 0xF)) return;            // TRAPcc
    raise_exception(c, kVecTrap);
}

// ADD/SUB/CMP/AND/OR/EOR #xx (6-bit) or #xxxx (long), D.
inline void op_alu_imm(Core& c, uint32_t op) {
    const bool lng = (op & 0xFFFFF0) == 0x0140C0;
    const uint32_t imm = lng ? fetch_ext(c) : (op >> 8) & 0x3F;
    const uint32_t d = (op >> 3) & 1;
    int64_t& D = c.acc[d];
    const int64_t S = lng ? hi24(imm) : (int64_t)imm << 24;
    uint32_t carry = 0, ovf = 0;
    switch (op & 7) {
    case 0: D = add56(D, S, 0, carry, ovf); sat_arith(c, D, carry, ovf); break;
    case 4: D = sub56(D, S, 0, carry, ovf); sat_arith(c, D, carry, ovf); break;
    case 5: { const int64_t r = sub56(D, S, 0, carry, ovf); flags_arith(c, r, carry, ovf); break; }
    case 6: { const uint32_t v = acc1(D) & imm; D = set_acc1(D, v); flags_logic(c, v); break; }
    case 2: { const uint32_t v = acc1(D) | imm; D = set_acc1(D, v); flags_logic(c, v); break; }
    case 3: { const uint32_t v = acc1(D) ^ imm; D = set_acc1(D, v); flags_logic(c, v); break; }
    default: op_illegal(c, op); break;
    }
}

// ANDI / ORI #xx, MR/CCR/COM/EOM.
inline void op_andi_ori(Core& c, uint32_t op) {
    const uint32_t imm = (op >> 8) & 0xFF;
    const bool is_or = op & 0x40;
    const uint32_t ee = op & 3;
    uint32_t& reg = (ee & 2) ? c.omr : c.sr;
    const uint32_t sh = (ee == 0 || ee == 3) ? 8 : 0;   // MR/EOM: bits 15:8
    const uint32_t v = imm << sh;
    if (is_or) reg |= v;
    else reg &= v | ~(0xFFu << sh);
    if (&reg == &c.sr) c.sr &= kSrWritable;
}

// Shift count source of the register forms: sss.
inline uint32_t shift_count(Core& c, uint32_t sss) {
    switch (sss & 7) {
    case 2: return acc1(c.acc[0]);
    case 3: return acc1(c.acc[1]);
    case 4: return c.xy[0];
    case 5: return c.xy[2];
    case 6: return c.xy[1];
    case 7: return c.xy[3];
    default: return 0;
    }
}

inline void do_asl_asr(Core& c, bool left, uint32_t src, uint32_t dst, uint32_t n) {
    const int64_t S = c.acc[src];
    int64_t r = S;
    uint32_t carry = 0, ovf = 0;
    n &= 0x3F;
    if (n > 56) n = 56;
    if (n != 0) {
        if (left) {
            carry = (uint32_t)((uint64_t)S >> (56 - n)) & 1;
            // V: any change of bit 55 while shifting = top n+1 bits not all
            // equal (for n = 56: all 56 bits).
            const int64_t top = n >= 55 ? S : S >> (55 - n);
            ovf = top != 0 && top != -1;
            r = sx56((int64_t)((uint64_t)S << n));
        } else {
            carry = (uint32_t)(S >> (n - 1)) & 1;
            r = S >> n;
        }
    }
    if (left) sat_arith(c, r, carry, ovf); else flags_arith(c, r, carry, ovf);
    c.acc[dst] = r;
}

inline void op_asl_asr_imm(Core& c, uint32_t op) {     // 000011000001110? SiiiiiiD
    do_asl_asr(c, op & 0x100, (op >> 7) & 1, op & 1, (op >> 1) & 0x3F);
}
inline void op_asl_asr_reg(Core& c, uint32_t op) {     // 0000110000011110 01?SsssD
    do_asl_asr(c, !(op & 0x20), (op >> 4) & 1, op & 1, shift_count(c, op >> 1));
}

inline void do_lsl_lsr(Core& c, bool left, uint32_t d, uint32_t n) {
    uint32_t v = acc1(c.acc[d]);
    uint32_t carry = 0;
    n &= 0x1F;
    if (n != 0) {
        if (n > 24) { v = 0; }
        else if (left) { carry = (v >> (24 - n)) & 1; v = (v << n) & kMask24; }
        else { carry = (v >> (n - 1)) & 1; v >>= n; }
    }
    c.acc[d] = set_acc1(c.acc[d], v);
    flags_logic(c, v);
    c.sr = carry ? (c.sr | kSrC) : (c.sr & ~kSrC);
}
inline void op_lsl_lsr_imm(Core& c, uint32_t op) {     // 0000110000011110 1?iiiiiD
    do_lsl_lsr(c, !(op & 0x40), op & 1, (op >> 1) & 0x1F);
}
inline void op_lsl_lsr_reg(Core& c, uint32_t op) {     // 0000110000011110 00?1sssD
    do_lsl_lsr(c, !(op & 0x20), op & 1, shift_count(c, op >> 1));
}

inline void op_inc_dec(Core& c, uint32_t op) {
    const uint32_t d = op & 1;
    uint32_t carry, ovf;
    c.acc[d] = (op & 2) ? sub56(c.acc[d], 1, 0, carry, ovf) : add56(c.acc[d], 1, 0, carry, ovf);
    sat_arith(c, c.acc[d], carry, ovf);
}

// DIV S,D: one non-restoring division step.
inline void op_div(Core& c, uint32_t op) {
    static constexpr uint8_t kSrc[4] = {0, 2, 1, 3};
    const uint32_t s24 = c.xy[kSrc[(op >> 4) & 3]];
    const uint32_t d = (op >> 3) & 1;
    const int64_t D = c.acc[d];
    const uint32_t sv = (uint32_t)(((D >> 55) ^ (D >> 54)) & 1);
    const int64_t sh = sx56((int64_t)(((uint64_t)D << 1) | (c.sr & kSrC)));
    const bool add = (D < 0) != ((s24 >> 23) & 1);
    const int64_t r = sx56(add ? sh + hi24(s24) : sh - hi24(s24));
    c.acc[d] = r;
    uint32_t f = c.sr & ~(kSrC | kSrV);
    if (r >= 0) f |= kSrC;
    if (sv) f |= kSrV | kSrL;
    c.sr = f;
}

// ---- Bit-field instructions (EP code has INSERT / EXTRACTU) ----------------
// Control word: width = bits 17:12, offset = bits 5:0.  Results are full
// 56-bit accumulator values; V and C cleared, N/Z/E/U from the result.

inline uint64_t bf_mask(uint32_t w) { return w >= 64 ? ~0ull : (1ull << w) - 1; }

inline void bf_extract(Core& c, uint32_t ctl, uint32_t s, uint32_t d, bool zero_fill) {
    const uint32_t w = (ctl >> 12) & 0x3F, off = ctl & 0x3F;
    const uint64_t m = bf_mask(w);
    uint64_t f = (((uint64_t)c.acc[s] & kMask56) >> off) & m;
    if (!zero_fill && w && ((f >> (w - 1)) & 1)) f |= ~m;   // EXTRACT: sign of the field
    const int64_t r = sx56((int64_t)(f & kMask56));
    c.acc[d] = r;
    c.sr &= ~(kSrV | kSrC);
    set_nzeu(c, r);
}

inline void bf_insert(Core& c, uint32_t ctl, uint32_t src, uint32_t d) {
    const uint32_t w = (ctl >> 12) & 0x3F, off = ctl & 0x3F;
    const uint64_t m = bf_mask(w);
    const uint64_t field = ((uint64_t)src & m) << off;
    const uint64_t hole = m << off;
    const int64_t r = sx56((int64_t)((((uint64_t)c.acc[d] & ~hole) | field) & kMask56));
    c.acc[d] = r;
    c.sr &= ~(kSrV | kSrC);
    set_nzeu(c, r);
}

// INSERT's S2 (qqq): a0, b0, then x0, y0, x1, y1 as for sss.
inline uint32_t insert_source(Core& c, uint32_t q) {
    q &= 7;
    if (q == 2 || q == 3) return (uint32_t)c.acc[q - 2] & kMask24;
    return shift_count(c, q);
}

inline void op_extract(Core& c, uint32_t op) {   // 0000110000011010x00sSSSD / ...11000x00s000D + #CO
    const bool imm = !(op & 0x200);
    const uint32_t ctl = imm ? fetch_ext(c) : shift_count(c, (op >> 1) & 7);
    bf_extract(c, ctl, (op >> 4) & 1, op & 1, (op & 0x80) != 0);
}

inline void op_insert(Core& c, uint32_t op) {    // 00001100000110x10qqqSSSD (+ #CO)
    const bool imm = !(op & 0x200);
    const uint32_t ctl = imm ? fetch_ext(c) : shift_count(c, (op >> 1) & 7);
    bf_insert(c, ctl, insert_source(c, (op >> 4) & 7), op & 1);
}

// MERGE S,D: D1 = S[11:0] : D1[11:0] (the manual's operation line says S[7:0];
// its text and example use 12 bits).
inline void op_merge(Core& c, uint32_t op) {
    const uint32_t d = op & 1;
    const uint32_t v = ((shift_count(c, (op >> 1) & 7) & 0xFFF) << 12) | (acc1(c.acc[d]) & 0xFFF);
    c.acc[d] = set_acc1(c.acc[d], v);
    flags_logic(c, v);
}

// CLB S,D: 9 - (leading sign bits of the 56-bit S), 0 for S = 0, as an
// integer in D1 (D0 = 0, D2 = sign).
inline void op_clb(Core& c, uint32_t op) {
    const int64_t S = c.acc[(op >> 1) & 1];
    int32_t v = 0;
    if (S != 0) {
        const uint64_t u = ((uint64_t)(S < 0 ? ~S : S) & kMask56) << 8;
        int n = 0;
        while (n < 56 && !((u << n) >> 63)) ++n;
        v = 9 - n;
    }
    const uint32_t r = (uint32_t)v & kMask24;
    c.acc[op & 1] = hi24(r);
    flags_logic(c, r);
}

// NORMF S,D: S < 0: D <<= |S| (V if bit 55 changes), else D >>= S; C kept.
inline void do_asl_asr(Core& c, bool left, uint32_t src, uint32_t dst, uint32_t n);
inline void op_normf(Core& c, uint32_t op) {
    const uint32_t sv = shift_count(c, (op >> 1) & 7);
    const bool left = (sv & 0x800000) != 0;
    const uint32_t n = (left ? (0u - sv) : sv) & 0x3F;
    const uint32_t keep_c = c.sr & kSrC;
    do_asl_asr(c, left, op & 1, op & 1, n);
    c.sr = (c.sr & ~kSrC) | keep_c;
}

// VSL S,i,L:ea: X:ea = S1, Y:ea = S0 << 1 | i.  CCR unchanged.
inline void op_vsl(Core& c, uint32_t op) {
    bool imm = false;
    const uint32_t ea = calc_ea(c, (op >> 8) & 0x3F, imm);
    const int64_t S = c.acc[(op >> 16) & 1];
    mem_write(c, kSpaceX, ea, acc1(S));
    mem_write(c, kSpaceY, ea, ((((uint32_t)S & kMask24) << 1) | ((op >> 4) & 1)) & kMask24);
}

// NORM Rn,D: one normalisation step.
inline void op_norm(Core& c, uint32_t op) {
    const uint32_t d = (op >> 3) & 1;
    const uint32_t rn = (op >> 8) & 7;
    const bool e = c.sr & kSrE, u = c.sr & kSrU, z = c.sr & kSrZ;
    int64_t D = c.acc[d];
    uint32_t carry = 0, ovf = 0;
    if (!e && u && !z) {
        carry = (uint32_t)(D >> 55) & 1;
        ovf = (uint32_t)(((D >> 55) ^ (D >> 54)) & 1);
        D = sx56((int64_t)((uint64_t)D << 1));
        c.r[rn] = (c.r[rn] - 1) & kMask24;
    } else if (e) {
        carry = (uint32_t)D & 1;
        D >>= 1;
        c.r[rn] = (c.r[rn] + 1) & kMask24;
    }
    c.acc[d] = D;
    flags_arith(c, D, carry, ovf);
}

// MPY/MPYR/MAC/MACR with a multiplicand from the op (S,#n) or the next word (MPYI..).
inline void mul_finish(Core& c, uint32_t op, int64_t p) {
    const uint32_t d = (op >> 3) & 1;
    if (op & 4) p = -p;
    uint32_t carry = 0, ovf = 0, rovf = 0;
    int64_t r = p;
    if (op & 2) r = add56(c.acc[d], p, 0, carry, ovf);
    if (op & 1) r = rnd56(c, r, rovf);
    sat_arith(c, r, 0, ovf | rovf, false, op & 1);
    c.acc[d] = r;
}
inline void op_mul_shift(Core& c, uint32_t op) {     // 00000001000sssss11QQdkoo
    static constexpr uint8_t kS[4] = {3, 0, 2, 1};   // y1, x0, y0, x1
    const uint32_t s = c.xy[kS[(op >> 4) & 3]];
    // Counts 0 and >= 24 multiply by zero (MCPX silicon, dsp56300 goldens b11).
    const uint32_t n = (op >> 8) & 0x1F;
    mul_finish(c, op, n == 0 || n >= 24 ? 0 : hi24(s) >> n);
}
inline void op_mul_imm(Core& c, uint32_t op) {       // 000000010100000111qqdkoo + #xxxxxx
    static constexpr uint8_t kS[4] = {0, 2, 1, 3};   // x0, y0, x1, y1
    const uint32_t imm = fetch_ext(c);
    mul_finish(c, op, mul_ss(imm, c.xy[kS[(op >> 4) & 3]]));
}

// QQQQ operand pairs of the su/uu multiplies and DMAC.
inline void qqqq(uint32_t q, uint32_t& a, uint32_t& b) {
    static constexpr uint8_t kQ[16][2] = {
        {0, 0}, {2, 2}, {1, 0}, {3, 2}, {0, 3}, {2, 0}, {1, 2}, {3, 1},
        {1, 1}, {3, 3}, {0, 1}, {2, 3}, {3, 0}, {0, 2}, {2, 1}, {1, 3}};
    a = kQ[q & 15][0];
    b = kQ[q & 15][1];
}

// MPY/MAC (su, uu): 0000000100100111/0 1sdkQQQQ.
inline void op_mul_su(Core& c, uint32_t op) {
    uint32_t ia, ib;
    qqqq(op, ia, ib);
    int64_t p = (op & 0x40) ? mul_uu(c.xy[ia], c.xy[ib]) : mul_su(c.xy[ia], c.xy[ib]);
    if (op & 0x10) p = -p;
    const uint32_t d = (op >> 5) & 1;
    uint32_t carry = 0, ovf = 0;
    int64_t r = p;
    if (!(op & 0x100)) r = add56(c.acc[d], p, 0, carry, ovf);   // MAC (su/uu)
    c.acc[d] = r;
    flags_arith(c, r, 0, ovf, false);
}

// DMAC: 000000010010010s 1sdkQQQQ — D>>24 +- S1*S2 (ss/su/uu).
inline void op_dmac(Core& c, uint32_t op) {
    uint32_t ia, ib;
    qqqq(op, ia, ib);
    const uint32_t ss = ((op >> 7) & 2) | ((op >> 6) & 1);
    int64_t p = ss == 0 ? mul_ss(c.xy[ia], c.xy[ib])
              : ss == 3 ? mul_uu(c.xy[ia], c.xy[ib]) : mul_su(c.xy[ia], c.xy[ib]);
    if (op & 0x10) p = -p;
    const uint32_t d = (op >> 5) & 1;
    uint32_t carry, ovf;
    int64_t r = add56(c.acc[d] >> 24, p, 0, carry, ovf);
    if (ss == 0) sat_arith(c, r, 0, ovf, false); else flags_arith(c, r, 0, ovf, false);
    c.acc[d] = r;
}

// CMPU S1,S2: 00001100000111111111gggd.  An unsigned compare of bits 47:0
// (the extension ignored, a register source zero-filled below): C is the
// borrow out of bit 47, Z a zero 48-bit difference, N bit 55 of the
// difference, V cleared (DSP56300 manual; as MCPX silicon measured by the
// dsp56300 project's difftest goldens: cmpm_cmpu, cmpu_forms,
// cmpu_ext_ignored).
inline void op_cmpu(Core& c, uint32_t op) {
    const uint32_t d = op & 1;
    constexpr uint64_t kMask48 = (1ull << 48) - 1;
    uint64_t s48;
    switch ((op >> 1) & 7) {
    case 0: s48 = (uint64_t)c.acc[d ^ 1] & kMask48; break;
    case 4: s48 = (uint64_t)c.xy[0] << 24; break;
    case 5: s48 = (uint64_t)c.xy[2] << 24; break;
    case 6: s48 = (uint64_t)c.xy[1] << 24; break;
    case 7: s48 = (uint64_t)c.xy[3] << 24; break;
    default: op_illegal(c, op); return;
    }
    const uint64_t r = ((uint64_t)c.acc[d] & kMask48) - s48;
    uint32_t f = c.sr & ~(kSrC | kSrV | kSrZ | kSrN);
    if ((r >> 48) & 1) f |= kSrC;
    if ((r & kMask48) == 0) f |= kSrZ;
    if ((r >> 55) & 1) f |= kSrN;
    c.sr = f;
}

// Tcc: transfer on condition (S1->D1, and/or Rn->Rn).
inline void op_tcc(Core& c, uint32_t op) {
    if (!cond(c, (op >> 12) & 0xF)) return;
    const bool regs_only = (op & 0x010800) == 0x000800;     // 00000010CCCC1ttt00000TTT
    if (!regs_only) {
        const uint32_t jd = (op >> 3) & 0xF;
        const uint32_t d = jd & 1;
        switch (jd >> 1) {
        case 0: c.acc[d] = c.acc[d ^ 1]; break;
        case 4: c.acc[d] = hi24(c.xy[0]); break;
        case 5: c.acc[d] = hi24(c.xy[2]); break;
        case 6: c.acc[d] = hi24(c.xy[1]); break;
        case 7: c.acc[d] = hi24(c.xy[3]); break;
        default: op_illegal(c, op); return;
        }
    }
    if (regs_only || (op & 0x010000)) c.r[op & 7] = c.r[(op >> 8) & 7];
}

// ---- Bit manipulation ----------------------------------------------------

// Operand location of the bit instructions.
struct BitLoc {
    bool     is_reg;
    uint32_t space, addr, reg;
};

// Operand of BRCLR/BRSET/BSCLR/BSSET: 0000110?10...... (ea, or aa when bit 7),
// 0000110?11...... (pp, or register when bit 7), 0000010010qqqqqq (qq).
inline BitLoc brbit_loc(Core& c, uint32_t op) {
    BitLoc l{false, (op >> 6) & 1, 0, 0};
    const uint32_t f = (op >> 8) & 0x3F;
    if ((op >> 16) == 0x04) l.addr = kQqBase + f;
    else if (((op >> 14) & 3) == 2) l.addr = (op & 0x80) ? f : calc_ea(c, f);
    else if (op & 0x80) { l.is_reg = true; l.reg = f; }
    else l.addr = kPpBase + f;
    return l;
}

inline uint32_t bit_read(Core& c, const BitLoc& l) {
    return l.is_reg ? reg_read(c, l.reg) : mem_read(c, l.space, l.addr);
}

// BCLR / BSET / BCHG / BTST.
inline void op_bit(Core& c, uint32_t op) {
    const uint32_t top = op >> 16;
    BitLoc l{false, (op >> 6) & 1, 0, 0};
    if (top == 0x01) {
        l.addr = kQqBase + ((op >> 8) & 0x3F);
    } else {
        switch ((op >> 14) & 3) {
        case 0: l.addr = (op >> 8) & 0x3F; break;
        case 1: l.addr = calc_ea(c, (op >> 8) & 0x3F); break;
        case 2: l.addr = kPpBase + ((op >> 8) & 0x3F); break;
        default: l.is_reg = true; l.reg = (op >> 8) & 0x3F; break;
        }
    }
    const bool second = (top == 0x0B) || (top == 0x01 && (op & 0x4000));   // BCHG/BTST group
    const bool hi = op & 0x20;
    const uint32_t bit = 1u << (op & 0x1F);
    const uint32_t v = bit_read(c, l);
    c.sr = (v & bit) ? (c.sr | kSrC) : (c.sr & ~kSrC);
    uint32_t nv;
    if (!second) nv = hi ? (v | bit) : (v & ~bit);            // BSET / BCLR
    else if (!hi) nv = v ^ bit;                               // BCHG
    else return;                                              // BTST
    if (l.is_reg) reg_write(c, l.reg, nv);
    else mem_write(c, l.space, l.addr, nv);
}

// JCLR / JSET / JSCLR / JSSET.
inline void op_jbit(Core& c, uint32_t op) {
    const uint32_t top = op >> 16;
    BitLoc l{false, (op >> 6) & 1, 0, 0};
    bool sub;
    if (top == 0x01) {
        l.addr = kQqBase + ((op >> 8) & 0x3F);
        sub = op & 0x4000;
    } else {
        sub = top == 0x0B;
        switch ((op >> 14) & 3) {
        case 0: l.addr = (op >> 8) & 0x3F; break;
        case 1: l.addr = calc_ea(c, (op >> 8) & 0x3F); break;
        case 2: l.addr = kPpBase + ((op >> 8) & 0x3F); break;
        default: l.is_reg = true; l.reg = (op >> 8) & 0x3F; break;
        }
    }
    const uint32_t target = fetch_ext(c);
    const bool set = (bit_read(c, l) >> (op & 0x1F)) & 1;
    if (set == ((op & 0x20) != 0)) {
        if (sub) call(c, target); else jump(c, target);
    } else {
        c.cycles++;                                   // not taken (manual A.2.6.3)
    }
}

// BRCLR / BRSET / BSCLR / BSSET.
inline void op_brbit(Core& c, uint32_t op) {
    const uint32_t top = op >> 16;
    const BitLoc l = brbit_loc(c, op);
    const bool sub = (top == 0x0D) || (top == 0x04 && (op & 0x80));
    const uint32_t disp = fetch_ext(c);
    const bool set = (bit_read(c, l) >> (op & 0x1F)) & 1;
    if (set == ((op & 0x20) != 0)) {
        if (sub) call(c, c.pc + disp); else jump(c, c.pc + disp);
    } else {
        c.cycles++;                                   // not taken (manual A.2.6.3)
    }
}

// ---- Jumps and branches --------------------------------------------------

inline void op_jmp(Core& c, uint32_t op) {
    // ea:  0000101?11MMMRRR 10000000 / 1010CCCC   (0A: JMP/Jcc, 0B: JSR/JScc)
    // abs: 00001100 0000aaaa..  JMP, 00001101 0000.. JSR, 00001110 CCCC.. Jcc, 00001111 CCCC.. JScc
    const uint32_t top = op >> 16;
    const bool is_ea = top == 0x0A || top == 0x0B;
    uint32_t target, cc;
    bool sub, conditional;
    if (is_ea) {
        sub = top & 1;
        conditional = op & 0x20;
        cc = op & 0xF;
        target = calc_ea(c, (op >> 8) & 0x3F);
    } else {
        sub = top & 1;
        conditional = top & 2;
        cc = (op >> 12) & 0xF;
        target = op & 0xFFF;
    }
    if (conditional && !cond(c, cc)) { c.cycles++; return; }   // not taken (manual A.2.6.3)
    if (sub) call(c, target); else jump(c, target);
}

inline uint32_t short_disp(uint32_t op) {   // aaaa0aaaaa, 9-bit signed
    const uint32_t v = (((op >> 6) & 0xF) << 5) | (op & 0x1F);
    return (uint32_t)((int32_t)(v << 23) >> 23);
}

// Bcc/BScc/BRA/BSR, long (+xxxx), short (xxx) and Rn forms.
inline void op_branch(Core& c, uint32_t op) {
    uint32_t disp;
    bool sub, conditional;
    uint32_t cc;
    if ((op >> 16) == 0x05) {                                 // short
        disp = short_disp(op);
        const uint32_t kind = (op >> 10) & 3;                 // 00 BScc, 01 Bcc, 10 BSR, 11 BRA
        sub = !(kind & 1);
        conditional = !(kind & 2);
        cc = (op >> 12) & 0xF;
    } else {                                                  // 00001101 0001 (1RRR | 0000) ...
        disp = (op & 0x800) ? c.r[(op >> 8) & 7] : fetch_ext(c);
        const uint32_t k = (op >> 4) & 0xF;                   // 0100 Bcc, 0000 BScc, 1100 BRA, 1000 BSR
        sub = !(k & 4);
        conditional = !(k & 8);
        cc = op & 0xF;
    }
    if (conditional && !cond(c, cc)) { c.cycles++; return; }   // not taken (manual A.2.6.3)
    if (sub) call(c, c.pc + disp); else jump(c, c.pc + disp);
}

// RTS is not a taken branch for the DO loop: a return to LA + 1 ends the
// loop's pass, as when a JSR/BSR is the loop's last instruction (as in
// xemu).  DirectSound effect code was seen to call a subroutine from a DO
// loop's last instruction and to rely on the loop going on after it.
inline void op_rts(Core& c, uint32_t) {
    uint32_t hi, lo;
    pop(c, hi, lo);
    c.npc = hi & kMask24;
}

inline void op_rti(Core& c, uint32_t) {
    uint32_t hi, lo;
    pop(c, hi, lo);
    c.sr = lo & kSrWritable;
    jump(c, hi);
}

// ---- Hardware loops -----------------------------------------------------

// DO with a count of 0 annuls the loop: no stack frame, on at LA+1 (MCPX
// silicon, dsp56300 difftest goldens; the manual's 65536 is REP's, and
// silicon does not do that either, see op_loop).
inline void start_loop(Core& c, uint32_t count, uint32_t last, bool forever) {
    if (!forever && !(count & kMask24)) {
        // The two frames are still written into the stack slots above SP
        // (silicon: they read back later), SP and SC unchanged.
        const uint32_t s1 = (c.sp + 1) & 0xF, s2 = (c.sp + 2) & 0xF;
        if (s1) { c.ssh[s1] = c.la & kMask24; c.ssl[s1] = c.lc & kMask24; }
        if (s2) { c.ssh[s2] = c.npc & kMask24; c.ssl[s2] = c.sr & kMask24; }
        c.npc = (last + 1) & kMask24;
        c.cycles += 3;                     // annulled DO (manual A.2.6.6)
        return;
    }
    push(c, c.la, c.lc);
    c.la = last & kMask24;
    if (!forever) c.lc = count & kMask24;
    push(c, c.npc, c.sr);
    c.sr |= kSrLF;
    if (forever) c.sr |= kSrFV; else c.sr &= ~kSrFV;
    if ((last & kMask24) == (c.npc & kMask24)) c.cycles++;   // one-instruction loop (manual A.2.6.5)
}

inline void end_loop(Core& c) {
    uint32_t hi, lo;
    pop(c, hi, lo);
    c.sr = (c.sr & ~(kSrLF | kSrFV)) | (lo & (kSrLF | kSrFV));
    pop(c, c.la, c.lc);
}

// DO / DOR / REP with #xxx, S:ea, S:aa or register count.
inline void op_loop(Core& c, uint32_t op) {
    uint32_t count;
    if (op & 0x80) count = ((op & 0xF) << 8) | ((op >> 8) & 0xFF);
    else switch ((op >> 14) & 3) {
        case 0: count = mem_read(c, (op >> 6) & 1, (op >> 8) & 0x3F); break;
        case 1: count = read_ea(c, (op >> 6) & 1, (op >> 8) & 0x3F); break;
        default: count = reg_read(c, (op >> 8) & 0x3F); break;
    }
    const uint32_t kind = (op >> 4) & 3;                      // 0 DO, 1 DOR, 2 REP
    if (kind == 2) {
        if (!(count & kMask24)) {                             // REP 0: the next instruction
            c.rep_count = kRepSkip;                           // is not executed at all, LC kept
            c.cycles++;                                       // annulled REP (A.2.6.6); MCPX silicon: no 65536
            return;
        }
        c.rep_saved_lc = c.lc;
        c.rep_count = count & kMask24;
        c.lc = c.rep_count;
        return;
    }
    const uint32_t ext = fetch_ext(c);
    start_loop(c, count, kind ? c.pc + ext : ext, false);
}

inline void op_do_forever(Core& c, uint32_t op) {
    const uint32_t ext = fetch_ext(c);
    start_loop(c, 0, (op & 1) ? ext : c.pc + ext, true);   // ...11 DO FOREVER, ...10 DOR FOREVER
}

inline void op_enddo(Core& c, uint32_t) { end_loop(c); }

inline void op_brkcc(Core& c, uint32_t op) {
    if (!cond(c, op & 0xF)) { c.cycles++; return; }          // not taken (manual A.2.6.3)
    const uint32_t target = c.la + 1;
    end_loop(c);
    jump(c, target);
}

// ---- Moves ---------------------------------------------------------------

// The displacement modes (Rn+xxx) / (Rn+xxxx) use the modifier Mn like
// (Rn+Nn) (DSP56300 manual Table 4-1, "Uses Mn Modifier: Yes"); Rn is not
// updated.
// MOVE X:/Y:(Rn+xxxx) <-> R: 0000101?01110RRR 1WDDDDDD.
inline void op_move_long_disp(Core& c, uint32_t op) {
    const uint32_t space = (op >> 16) & 1;
    const uint32_t i = (op >> 8) & 7;
    const uint32_t addr = agu_add(c, i, c.r[i], (int32_t)(fetch_ext(c) << 8) >> 8);
    const uint32_t reg = op & 0x3F;
    if (op & 0x40) reg_write(c, reg, mem_read(c, space, addr));
    else mem_write(c, space, addr, reg_read(c, reg));
}

// MOVE X:/Y:(Rn+xxx) <-> R: 0000001a aaaaaRRR 1a?WDDDD (7-bit offset).
inline void op_move_short_disp(Core& c, uint32_t op) {
    const uint32_t raw = (((op >> 11) & 0x3F) << 1) | ((op >> 6) & 1);
    const int32_t off = (int32_t)(raw << 25) >> 25;
    const uint32_t space = (op >> 5) & 1;
    const uint32_t i = (op >> 8) & 7;
    const uint32_t addr = agu_add(c, i, c.r[i], off);
    const uint32_t reg = op & 0xF;
    if (op & 0x10) reg_write(c, reg, mem_read(c, space, addr));
    else mem_write(c, space, addr, reg_read(c, reg));
}

// MOVEC forms. Control register = 1ddddd.
inline void op_movec(Core& c, uint32_t op) {
    const uint32_t ctl = 0x20 | (op & 0x1F);
    const uint32_t top = op >> 16;
    if (top == 0x05 && (op & 0x80)) {                         // #xx -> D1
        reg_write(c, ctl, (op >> 8) & 0xFF);
        return;
    }
    const bool w = op & 0x8000;
    if (top == 0x04) {                                         // register <-> control
        const uint32_t reg = (op >> 8) & 0x3F;
        if (w) reg_write(c, ctl, reg_read(c, reg));
        else reg_write(c, reg, reg_read(c, ctl));
        return;
    }
    const uint32_t space = (op >> 6) & 1;
    bool imm = false;
    const uint32_t addr = (op & 0x4000) ? calc_ea(c, (op >> 8) & 0x3F, imm) : (op >> 8) & 0x3F;
    if (w) reg_write(c, ctl, imm ? addr : mem_read(c, space, addr));
    else mem_write(c, space, addr, reg_read(c, ctl));
}

// MOVEM P:ea/aa <-> R.
inline void op_movem(Core& c, uint32_t op) {
    const uint32_t addr = (op & 0x4000) ? calc_ea(c, (op >> 8) & 0x3F) : (op >> 8) & 0x3F;
    const uint32_t reg = op & 0x3F;
    if (op & 0x8000) reg_write(c, reg, mem_read(c, kSpaceP, addr));
    else mem_write(c, kSpaceP, addr, reg_read(c, reg));
}

// MOVEP: peripheral (pp / qq) <-> X:/Y:ea, P:ea or register.
inline void op_movep(Core& c, uint32_t op) {
    const uint32_t top = op >> 16;
    uint32_t paddr, pspace;
    enum { kEa, kPea, kReg } kind;
    uint32_t easpace = (op >> 6) & 1;
    bool w = op & 0x8000;
    if (top == 0x08 || top == 0x09) {                         // 0000100s W1...... ??pppppp
        paddr = kPpBase + (op & 0x3F);
        pspace = top & 1;
        kind = (op & 0x80) ? kEa : (op & 0x40) ? kPea : kReg;
    } else if (top == 0x07) {                                 // 00000111 W?MMMRRR ?Sqqqqqq
        paddr = kQqBase + (op & 0x3F);
        pspace = (op & 0x4000) ? kSpaceX : kSpaceY;
        kind = kEa;
    } else if (top == 0x00) {                                 // 000000001WMMMRRR 0Sqqqqqq
        paddr = kQqBase + (op & 0x3F);
        pspace = easpace;
        kind = kPea;
        w = op & 0x4000;
    } else {                                                  // 00000100W1dddddd ?q?qqqqq
        paddr = kQqBase + (((op >> 1) & 0x20) | (op & 0x1F));
        pspace = (op & 0x80) ? kSpaceX : kSpaceY;
        kind = kReg;
    }
    if (kind == kReg) {
        const uint32_t reg = (op >> 8) & 0x3F;
        if (w) mem_write(c, pspace, paddr, reg_read(c, reg));
        else reg_write(c, reg, mem_read(c, pspace, paddr));
    } else {
        bool imm = false;
        const uint32_t addr = calc_ea(c, (op >> 8) & 0x3F, imm);
        const uint32_t space = kind == kPea ? kSpaceP : easpace;
        if (w) mem_write(c, pspace, paddr, imm ? addr : mem_read(c, space, addr));
        else mem_write(c, space, addr, mem_read(c, pspace, paddr));
    }
}

// LUA ea,D / LUA (Rn+aa),D / LRA.
inline void op_lua(Core& c, uint32_t op) {
    uint32_t v;
    const uint32_t i = (op >> 8) & 7;
    if ((op >> 14) == 0x11) {                                 // 00000100010MMRRR 000ddddd
        const int32_t nn = sx24(c.n[i]);
        static constexpr int32_t kStep[4] = {0, 0, -1, 1};
        const uint32_t mm = (op >> 11) & 3;
        v = agu_add(c, i, c.r[i], mm == 0 ? -nn : mm == 1 ? nn : kStep[mm]);
    } else {                                                  // 0000010000aaaRRR aaaadddd
        const uint32_t raw = (((op >> 11) & 7) << 4) | ((op >> 4) & 0xF);
        v = agu_add(c, i, c.r[i], (int32_t)(raw << 25) >> 25);
    }
    // LUA ea,D takes any register code ddddd (silicon: x0/y1 and a/b
    // destinations write those registers, a/b through the move path);
    // LUA (Rn+aa),D has dddd = Rn (0nnn) / Nn (1nnn).
    if ((op >> 14) == 0x11) reg_write(c, op & 0x1F, v);
    else if (op & 8) c.n[op & 7] = v; else c.r[op & 7] = v;
}

inline void op_lra(Core& c, uint32_t op) {
    // 0000010011000RRR 000ddddd (PC + Rn) or 0000010001000000 010ddddd + disp
    const uint32_t disp = ((op >> 14) & 3) == 3 ? c.r[(op >> 8) & 7] : fetch_ext(c);
    reg_write(c, op & 0x1F, c.pc + disp);
}

// ============================== Decoder ====================================

enum class Ea : uint8_t { none, rn, rn_abs, all };

// Instruction timing (DSP56300 manual Appendix A, Table A-1): T clock
// cycles, plus one for the ea modes a column marks: +pru (pre-update:
// (Rn+Nn), -(Rn)), +lab (long absolute address), +lim (long immediate).
inline constexpr uint8_t kTimePru = 1, kTimeLab = 2, kTimeLim = 4;

struct Pattern {
    const char* bits;   // 24 chars, MSB first; '0'/'1' fixed, others variable
    Handler     fn;
    Ea          ea;     // validity of the MMMRRR field at bits 13:8
    uint8_t     t;      // Table A-1 T
    uint8_t     add;    // kTime* columns that apply to the ea at bits 13:8
};

inline constexpr Pattern kPatterns[] = {
    // Arithmetic / logic with immediates
    {"0000000101iiiiii1000d000", op_alu_imm, Ea::none, 1, 0},
    {"0000000101iiiiii1000d100", op_alu_imm, Ea::none, 1, 0},
    {"0000000101iiiiii1000d101", op_alu_imm, Ea::none, 1, 0},
    {"0000000101iiiiii1000d110", op_alu_imm, Ea::none, 1, 0},
    {"0000000101iiiiii1000d010", op_alu_imm, Ea::none, 1, 0},
    {"0000000101iiiiii1000d011", op_alu_imm, Ea::none, 1, 0},
    {"00000001010000001100d000", op_alu_imm, Ea::none, 2, 0},
    {"00000001010000001100d100", op_alu_imm, Ea::none, 2, 0},
    {"00000001010000001100d101", op_alu_imm, Ea::none, 2, 0},
    {"00000001010000001100d110", op_alu_imm, Ea::none, 2, 0},
    {"00000001010000001100d010", op_alu_imm, Ea::none, 2, 0},
    {"00000001010000001100d011", op_alu_imm, Ea::none, 2, 0},
    {"00000000iiiiiiii101110EE", op_andi_ori, Ea::none, 3, 0},
    {"00000000iiiiiiii111110EE", op_andi_ori, Ea::none, 3, 0},
    {"0000110000011101SiiiiiiD", op_asl_asr_imm, Ea::none, 1, 0},
    {"0000110000011100SiiiiiiD", op_asl_asr_imm, Ea::none, 1, 0},
    {"0000110000011110010SsssD", op_asl_asr_reg, Ea::none, 1, 0},
    {"0000110000011110011SsssD", op_asl_asr_reg, Ea::none, 1, 0},
    {"000011000001111010iiiiiD", op_lsl_lsr_imm, Ea::none, 1, 0},
    {"000011000001111011iiiiiD", op_lsl_lsr_imm, Ea::none, 1, 0},
    {"00001100000111100001sssD", op_lsl_lsr_reg, Ea::none, 1, 0},
    {"00001100000111100011sssD", op_lsl_lsr_reg, Ea::none, 1, 0},
    {"00000000000000000000101d", op_inc_dec, Ea::none, 1, 0},
    {"00000000000000000000100d", op_inc_dec, Ea::none, 1, 0},
    {"000000011000000001JJd000", op_div, Ea::none, 1, 0},
    {"0000000111011RRR0001d101", op_norm, Ea::none, 5, 0},
    {"00001100000111111111gggd", op_cmpu, Ea::none, 1, 0},
    {"00000001000sssss11QQdkoo", op_mul_shift, Ea::none, 1, 0},
    {"000000010100000111qqdkoo", op_mul_imm, Ea::none, 2, 0},
    {"00000001001001111sdkQQQQ", op_mul_su, Ea::none, 1, 0},
    {"00000001001001101sdkQQQQ", op_mul_su, Ea::none, 1, 0},
    {"000000010010010s1sdkQQQQ", op_dmac, Ea::none, 1, 0},
    {"00000010CCCC00000JJJd000", op_tcc, Ea::none, 1, 0},
    {"00000011CCCC0ttt0JJJdTTT", op_tcc, Ea::none, 1, 0},
    {"00000010CCCC1ttt00000TTT", op_tcc, Ea::none, 1, 0},
    // Bit manipulation
    {"0000101001MMMRRR0S0bbbbb", op_bit, Ea::rn_abs, 2, kTimePru | kTimeLab},
    {"0000101000aaaaaa0S0bbbbb", op_bit, Ea::none, 2, 0},
    {"0000101010pppppp0S0bbbbb", op_bit, Ea::none, 2, 0},
    {"0000000100qqqqqq0S0bbbbb", op_bit, Ea::none, 2, 0},
    {"0000101011DDDDDD010bbbbb", op_bit, Ea::none, 2, 0},
    {"0000101001MMMRRR0S1bbbbb", op_bit, Ea::rn_abs, 2, kTimePru | kTimeLab},
    {"0000101000aaaaaa0S1bbbbb", op_bit, Ea::none, 2, 0},
    {"0000101010pppppp0S1bbbbb", op_bit, Ea::none, 2, 0},
    {"0000000100qqqqqq0S1bbbbb", op_bit, Ea::none, 2, 0},
    {"0000101011DDDDDD011bbbbb", op_bit, Ea::none, 2, 0},
    {"0000101101MMMRRR0S0bbbbb", op_bit, Ea::rn_abs, 2, kTimePru | kTimeLab},
    {"0000101100aaaaaa0S0bbbbb", op_bit, Ea::none, 2, 0},
    {"0000101110pppppp0S0bbbbb", op_bit, Ea::none, 2, 0},
    {"0000000101qqqqqq0S0bbbbb", op_bit, Ea::none, 2, 0},
    {"0000101111DDDDDD010bbbbb", op_bit, Ea::none, 2, 0},
    {"0000101101MMMRRR0S1bbbbb", op_bit, Ea::rn_abs, 2, kTimePru | kTimeLab},
    {"0000101100aaaaaa0S1bbbbb", op_bit, Ea::none, 2, 0},
    {"0000101110pppppp0S1bbbbb", op_bit, Ea::none, 2, 0},
    {"0000000101qqqqqq0S1bbbbb", op_bit, Ea::none, 2, 0},
    {"0000101111DDDDDD011bbbbb", op_bit, Ea::none, 2, 0},
    // Jumps on bit
    {"0000101001MMMRRR1S0bbbbb", op_jbit, Ea::rn, 4, kTimePru},
    {"0000101000aaaaaa1S0bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000101010pppppp1S0bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000000110qqqqqq1S0bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000101011DDDDDD000bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000101001MMMRRR1S1bbbbb", op_jbit, Ea::rn, 4, kTimePru},
    {"0000101000aaaaaa1S1bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000101010pppppp1S1bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000000110qqqqqq1S1bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000101011DDDDDD001bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000101101MMMRRR1S0bbbbb", op_jbit, Ea::rn, 4, kTimePru},
    {"0000101100aaaaaa1S0bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000101110pppppp1S0bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000000111qqqqqq1S0bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000101111DDDDDD000bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000101101MMMRRR1S1bbbbb", op_jbit, Ea::rn, 4, kTimePru},
    {"0000101100aaaaaa1S1bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000101110pppppp1S1bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000000111qqqqqq1S1bbbbb", op_jbit, Ea::none, 4, 0},
    {"0000101111DDDDDD001bbbbb", op_jbit, Ea::none, 4, 0},
    // Branches on bit
    {"0000110010MMMRRR0S0bbbbb", op_brbit, Ea::rn, 5, kTimePru},
    {"0000110010aaaaaa1S0bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000110011pppppp0S0bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000010010qqqqqq0S0bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000110011DDDDDD100bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000110010MMMRRR0S1bbbbb", op_brbit, Ea::rn, 5, kTimePru},
    {"0000110010aaaaaa1S1bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000110011pppppp0S1bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000010010qqqqqq0S1bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000110011DDDDDD101bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000110110MMMRRR0S0bbbbb", op_brbit, Ea::rn, 5, kTimePru},
    {"0000110110aaaaaa1S0bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000110111pppppp0S0bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000010010qqqqqq1S0bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000110111DDDDDD100bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000110110MMMRRR0S1bbbbb", op_brbit, Ea::rn, 5, kTimePru},
    {"0000110110aaaaaa1S1bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000110111pppppp0S1bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000010010qqqqqq1S1bbbbb", op_brbit, Ea::none, 5, 0},
    {"0000110111DDDDDD101bbbbb", op_brbit, Ea::none, 5, 0},
    // Jumps, branches, returns
    {"0000101011MMMRRR10000000", op_jmp, Ea::rn_abs, 3, kTimePru | kTimeLab},
    {"0000101011MMMRRR1010CCCC", op_jmp, Ea::rn_abs, 4, 0},
    {"0000101111MMMRRR10000000", op_jmp, Ea::rn_abs, 3, kTimePru | kTimeLab},
    {"0000101111MMMRRR1010CCCC", op_jmp, Ea::rn_abs, 4, 0},
    {"000011000000aaaaaaaaaaaa", op_jmp, Ea::none, 3, 0},
    {"00001110CCCCaaaaaaaaaaaa", op_jmp, Ea::none, 4, 0},
    {"000011010000aaaaaaaaaaaa", op_jmp, Ea::none, 3, 0},
    {"00001111CCCCaaaaaaaaaaaa", op_jmp, Ea::none, 4, 0},
    {"00001101000100000100CCCC", op_branch, Ea::none, 5, 0},
    {"00001101000100000000CCCC", op_branch, Ea::none, 5, 0},
    {"000011010001000011000000", op_branch, Ea::none, 4, 0},
    {"000011010001000010000000", op_branch, Ea::none, 5, 0},
    {"0000110100011RRR0100CCCC", op_branch, Ea::none, 4, 0},
    {"0000110100011RRR0000CCCC", op_branch, Ea::none, 4, 0},
    {"0000110100011RRR11000000", op_branch, Ea::none, 4, 0},
    {"0000110100011RRR10000000", op_branch, Ea::none, 4, 0},
    {"00000101CCCC01aaaa0aaaaa", op_branch, Ea::none, 4, 0},
    {"00000101CCCC00aaaa0aaaaa", op_branch, Ea::none, 4, 0},
    {"00000101000011aaaa0aaaaa", op_branch, Ea::none, 4, 0},
    {"00000101000010aaaa0aaaaa", op_branch, Ea::none, 4, 0},
    {"000000000000000000001100", op_rts, Ea::none, 3, 0},
    {"000000000000000000000100", op_rti, Ea::none, 3, 0},
    // Loops
    {"0000011001MMMRRR0S000000", op_loop, Ea::rn, 5, kTimePru},
    {"0000011000aaaaaa0S000000", op_loop, Ea::none, 5, 0},
    {"00000110iiiiiiii1000hhhh", op_loop, Ea::none, 5, 0},
    {"0000011011DDDDDD00000000", op_loop, Ea::none, 5, 0},
    {"0000011001MMMRRR0S010000", op_loop, Ea::rn, 5, kTimePru},
    {"0000011000aaaaaa0S010000", op_loop, Ea::none, 5, 0},
    {"00000110iiiiiiii1001hhhh", op_loop, Ea::none, 5, 0},
    {"0000011011DDDDDD00010000", op_loop, Ea::none, 5, 0},
    {"0000011001MMMRRR0S100000", op_loop, Ea::rn, 5, kTimePru},
    {"0000011000aaaaaa0S100000", op_loop, Ea::none, 5, 0},
    {"00000110iiiiiiii1010hhhh", op_loop, Ea::none, 5, 0},
    {"0000011011dddddd00100000", op_loop, Ea::none, 5, 0},
    {"000000000000001000000011", op_do_forever, Ea::none, 4, 0},
    {"000000000000001000000010", op_do_forever, Ea::none, 4, 0},
    {"000000000000000010001100", op_enddo, Ea::none, 1, 0},
    {"00000000000000100001CCCC", op_brkcc, Ea::none, 5, 0},
    // Moves
    {"0000101001110RRR1WDDDDDD", op_move_long_disp, Ea::none, 3, 0},
    {"0000101101110RRR1WDDDDDD", op_move_long_disp, Ea::none, 3, 0},
    {"0000001aaaaaaRRR1a0WDDDD", op_move_short_disp, Ea::none, 2, 0},
    {"0000001aaaaaaRRR1a1WDDDD", op_move_short_disp, Ea::none, 2, 0},
    {"00000101W1MMMRRR0s1ddddd", op_movec, Ea::all, 1, kTimePru | kTimeLab | kTimeLim},
    {"00000101W0aaaaaa0s1ddddd", op_movec, Ea::none, 1, 0},
    {"00000100W1eeeeee101ddddd", op_movec, Ea::none, 1, 0},
    {"00000101iiiiiiii101ddddd", op_movec, Ea::none, 1, 0},
    {"00000111W1MMMRRR10dddddd", op_movem, Ea::rn_abs, 6, kTimePru | kTimeLab},
    {"00000111W0aaaaaa00dddddd", op_movem, Ea::none, 6, 0},
    {"0000100sW1MMMRRR1Spppppp", op_movep, Ea::all, 2, kTimePru | kTimeLab},
    {"00000111W1MMMRRR0Sqqqqqq", op_movep, Ea::all, 2, kTimePru | kTimeLab},
    {"00000111W0MMMRRR1Sqqqqqq", op_movep, Ea::all, 2, kTimePru | kTimeLab},
    {"0000100sW1MMMRRR01pppppp", op_movep, Ea::rn_abs, 6, kTimePru | kTimeLab},
    {"000000001WMMMRRR0Sqqqqqq", op_movep, Ea::rn_abs, 6, kTimePru | kTimeLab},
    {"0000100sW1dddddd00pppppp", op_movep, Ea::none, 1, 0},
    {"00000100W1dddddd1q0qqqqq", op_movep, Ea::none, 1, 0},
    {"00000100W1dddddd0q1qqqqq", op_movep, Ea::none, 1, 0},
    {"00000100010MMRRR000ddddd", op_lua, Ea::none, 3, 0},
    {"0000010000aaaRRRaaaadddd", op_lua, Ea::none, 3, 0},
    {"0000010011000RRR000ddddd", op_lra, Ea::none, 3, 0},
    {"0000010001000000010ddddd", op_lra, Ea::none, 3, 0},
    // Control
    {"000000000000000000000000", op_nop, Ea::none, 1, 0},
    {"000000000000000000000101", op_illegal, Ea::none, 5, 0},
    {"000000000000000000000110", op_trap, Ea::none, 9, 0},
    {"00000000000000000001CCCC", op_trap, Ea::none, 9, 0},
    {"000000000000000010000110", op_wait, Ea::none, 10, 0},
    {"000000000000000010000111", op_wait, Ea::none, 10, 0},
    {"000000000000000010000100", op_nop, Ea::none, 7, 0},        // RESET (peripherals)
    {"000000000000001000000000", op_nop, Ea::none, 1, 0},        // DEBUG
    {"00000000000000110000CCCC", op_nop, Ea::none, 5, 0},        // DEBUGcc
    {"000000000000000000000011", op_nop, Ea::none, 1, 0},        // PFLUSH
    {"000000000000000000000001", op_nop, Ea::none, 1, 0},        // PFLUSHUN
    {"000000000000000000000010", op_nop, Ea::none, 1, 0},        // PFREE
    {"0000101111MMMRRR10000001", op_nop_ea, Ea::rn_abs, 2, kTimePru | kTimeLab},   // PLOCK
    {"0000101011MMMRRR10000001", op_nop_ea, Ea::rn_abs, 2, kTimePru | kTimeLab},   // PUNLOCK
    {"000000000000000000001111", op_nop_ext, Ea::none, 4, 0},    // PLOCKR
    {"000000000000000000001110", op_nop_ext, Ea::none, 4, 0},    // PUNLOCKR
    // Recognised but not emulated (DirectSound's code does not use them)
    {"0000110000011110000000SD", op_clb, Ea::none, 1, 0},             // CLB
    {"0000110000011010000sSSSD", op_extract, Ea::none, 1, 0},         // EXTRACT
    {"0000110000011000000s000D", op_extract, Ea::none, 2, 0},         // EXTRACT #
    {"0000110000011010100sSSSD", op_extract, Ea::none, 1, 0},         // EXTRACTU
    {"0000110000011000100s000D", op_extract, Ea::none, 2, 0},         // EXTRACTU #
    {"00001100000110110qqqSSSD", op_insert, Ea::none, 1, 0},          // INSERT
    {"00001100000110010qqq000D", op_insert, Ea::none, 2, 0},          // INSERT #
    {"00001100000110111000sssD", op_merge, Ea::none, 1, 0},           // MERGE
    {"00001100000111100010sssD", op_normf, Ea::none, 1, 0},           // NORMF
    {"0000101S11MMMRRR110i0000", op_vsl, Ea::rn_abs, 1, kTimePru | kTimeLab},           // VSL
};

inline constexpr size_t kPatternCount = sizeof(kPatterns) / sizeof(kPatterns[0]);

struct CompiledPattern {
    uint32_t mask, match;
    uint32_t fixed;      // number of fixed bits (more specific patterns first)
    Handler  fn;
    Ea       ea;
    uint8_t  t, add;
};

struct PatternTable {
    CompiledPattern p[kPatternCount];
    PatternTable() : p{} {
        for (size_t i = 0; i < kPatternCount; ++i) {
            CompiledPattern cp{0, 0, 0, kPatterns[i].fn, kPatterns[i].ea, kPatterns[i].t, kPatterns[i].add};
            for (int b = 0; b < 24; ++b) {
                const char ch = kPatterns[i].bits[b];
                if (ch == '0' || ch == '1') {
                    cp.mask |= 1u << (23 - b);
                    if (ch == '1') cp.match |= 1u << (23 - b);
                    cp.fixed++;
                }
            }
            // insertion sort by specificity
            size_t j = i;
            while (j > 0 && p[j - 1].fixed < cp.fixed) { p[j] = p[j - 1]; --j; }
            p[j] = cp;
        }
    }
};

inline bool ea_valid(Ea ea, uint32_t op) {
    const uint32_t mmm = (op >> 11) & 7, rrr = (op >> 8) & 7;
    switch (ea) {
    case Ea::rn:     return mmm != 6;
    case Ea::rn_abs: return mmm != 6 || rrr == 0;
    case Ea::all:    return mmm != 6 || rrr == 0 || rrr == 4;
    default:         return true;
    }
}

// The +pru / +lab / +lim cycle of the ea MMMRRR, where `add` marks the column.
constexpr uint32_t ea_time(uint32_t mode, uint32_t add) {
    const uint32_t mmm = (mode >> 3) & 7, rrr = mode & 7;
    if (mmm == 5 || mmm == 7) return (add & kTimePru) ? 1 : 0;
    if (mmm == 6) return (add & (rrr == 4 ? kTimeLim : kTimeLab)) ? 1 : 0;
    return 0;
}

// Clock cycles of the instruction word `op` (Table A-1: T + pru/lab/lim).
// The sequence delays of A.2 that depend on what runs (a conditional
// change of flow not taken, annulled and one-instruction loops) are added
// where they happen; REP multiplies its instruction's cycles.
inline uint32_t timing(uint32_t op) {
    op &= kMask24;
    if (op >= 0x100000) {                                     // ALU op with parallel move: T = 1
        constexpr uint32_t kAll = kTimePru | kTimeLab | kTimeLim;
        if (op & 0x800000) return 1;                          // X: and Y: (XY move)
        if (op & 0x400000) {
            if (((op >> 20) & 3) == 0 && !(op & 0x40000))     // L: (ea or aa)
                return 1 + ((op & 0x4000) ? ea_time(op >> 8, kTimePru | kTimeLab) : 0);
            return 1 + ((op & 0x4000) ? ea_time(op >> 8, kAll) : 0);   // X: or Y: (ea or aa)
        }
        if (op & 0x200000) return 1;                          // #xx, R, U, IFcc, none
        return 1 + ea_time(op >> 8, kAll);                    // X:R / R:Y
    }
    if ((op & 0xFE4000) == 0x080000) return 1 + ea_time(op >> 8, kTimePru);   // A,X:ea X0,A ...
    static const PatternTable table;
    for (const CompiledPattern& p : table.p)
        if ((op & p.mask) == p.match && ea_valid(p.ea, op))
            return p.t + (p.ea != Ea::none ? ea_time(op >> 8, p.add) : 0);
    return 5;                                                 // illegal
}

inline Handler decode(uint32_t op) {
    op &= kMask24;
    if (op >= 0x100000) {                                     // ALU op with parallel move
        if (op & 0x800000) return par_xy;
        if (op & 0x400000) {
            if (((op >> 20) & 3) == 0 && !(op & 0x40000)) return par_long;
            if (const Handler f = par_mem_fast_for(op)) return f;
            return par_mem;
        }
        if (op & 0x200000) {
            if ((op & 0x1C0000) != 0) return par_imm;
            if ((op & 0xFFFF00) == 0x200000) return kParNone[op & 0xFF];
            if ((op & 0xFFE000) == 0x204000) return par_update;
            if ((op & 0xFFE000) == 0x202000) return par_ifcc;
            return par_reg;
        }
        return par_xr_ry;                     // 0001....
    }
    if ((op & 0xFE4000) == 0x080000) return par_class2;
    static const PatternTable table;
    for (const CompiledPattern& p : table.p)
        if ((op & p.mask) == p.match && ea_valid(p.ea, op)) return p.fn;
    return op_illegal;
}

// ============================== Execution ==================================

inline void reset(Core& c) {
    c.pc = 0;
    c.npc = 0;
    c.sr = kSrReset;
    c.omr = 0;
    c.sp = 0;
    c.la = c.lc = 0;
    c.vba = c.sc = c.sz = c.ep = 0;
    for (int i = 0; i < 8; ++i) { c.r[i] = 0; c.n[i] = 0; c.m[i] = kMask24; }
    c.xy[0] = c.xy[1] = c.xy[2] = c.xy[3] = 0;
    c.acc[0] = c.acc[1] = 0;
    memset(c.ssh, 0, sizeof(c.ssh));
    memset(c.ssl, 0, sizeof(c.ssl));
    c.rep_count = 0;
    c.exc_pending = 0;
    c.fast_irq = false;
    c.idle = false;
    c.halted = false;
}

inline void invalidate_decoded(Core& c) {
    memset(c.decoded, 0, sizeof(c.decoded));
    if (c.jit.p) { jit_note_pwrite(c, 0); jit_note_pwrite(c, Core::kMaxP - 1); }
}

// Take the highest-priority pending exception.  A JSR at the vector makes it
// a long interrupt (return address and SR stacked, handler entered); any
// other instruction a fast interrupt (the two words at the vector run, then
// execution resumes where it was).
inline void service_exception(Core& c) {
    uint32_t v = 0;
    while (!((c.exc_pending >> v) & 1)) ++v;
    c.exc_pending &= ~(1u << v);
    const uint32_t vec = (c.vba + 2 * v) & kMask24;
    const uint32_t ins = vec < c.psize ? c.pmem[vec] : 0;
    const uint32_t ext = vec + 1 < c.psize ? c.pmem[vec + 1] : 0;
    bool is_jsr = true;
    uint32_t target = 0;
    if ((ins & 0xFFF000) == 0x0D0000) target = ins & 0xFFF;         // JSR xxx
    else if (ins == 0x0BF080) target = ext;                          // JSR >xxxx
    else if (ins == 0x0D1080) target = vec + ext;                    // BSR >xxxx
    else is_jsr = false;
    if (is_jsr) {
        push(c, c.pc, c.sr);
        c.sr = (c.sr & ~(kSrLF | kSrFV | kSrS0 | kSrS1 | kSrSA)) | kSrI;
        c.pc = target & kMask24;
    } else {
        c.fast_irq = true;
        c.fast_irq_ret = c.pc;
        c.fast_irq_end = vec + 2;
        c.pc = vec;
    }
}

// After an instruction: the end of a DO loop, a fast interrupt's return, a
// pending exception.
inline void step_tail(Core& c) {
    // The rare cases: in a DO loop, a fast interrupt, a pending exception.
    if (DSP_LIKELY(((c.sr & kSrLF) | c.exc_pending | uint32_t(c.fast_irq)) == 0)) return;
    if (c.sr & kSrLF) {
        // End of a DO loop: the instruction at LA completed in sequence.  One
        // loop per instruction: when an inner loop sharing LA with an outer one
        // ends, the outer one goes on past LA without its end check (MCPX
        // silicon, dsp56300 difftest bank b21).
        if (!c.branched && c.pc == ((c.la + 1) & kMask24)) {
            if (c.sr & kSrFV) c.pc = c.ssh[c.sp & 0xF];
            else if ((c.lc = (c.lc - 1) & kMask24) != 0) c.pc = c.ssh[c.sp & 0xF];
            else end_loop(c);
        }
    }
    if (c.fast_irq && c.pc == c.fast_irq_end) {
        c.fast_irq = false;
        c.pc = c.fast_irq_ret;
    }
    if (c.exc_pending && !c.fast_irq) service_exception(c);
}

// Execute one instruction.
inline void step(Core& c) {
    const uint32_t pc = c.pc;
    if (pc >= c.psize) {
        if (warn_ok(c))
            xlog::print(xlog::Level::error, "[%s] pc outside P memory: $%06X, halting\n", c.name, pc);
        c.halted = true;
        return;
    }
    const uint32_t op = c.pmem[pc];
    Handler h = c.decoded[pc];
    if (!h) { h = c.decoded[pc] = decode(op); c.dcycles[pc] = (uint8_t)timing(op); }
    c.branched = false;
    c.instructions++;
    if (c.rep_count == kRepSkip) {           // REP 0: skip it (a REP target is one word)
        c.rep_count = 0;
        c.npc = pc + 1;
    } else if (c.rep_count) {                // REP: repeat this instruction
        uint32_t n = c.rep_count;
        c.rep_count = 0;
        c.cycles += (uint64_t)n * c.dcycles[pc];
        c.instructions += n - 1;
        while (n--) {
            c.npc = pc + 1;
            h(c, op);
            c.lc = n;
        }
        c.lc = c.rep_saved_lc;
    } else {
        c.cycles += c.dcycles[pc];
        c.npc = pc + 1;
        h(c, op);
    }
    c.pc = c.npc & kMask24;
    step_tail(c);
}

// Load a 24-bit word into P memory (host side), keeping the decode cache valid.
inline void load_p(Core& c, uint32_t a, uint32_t v) {
    if (a < c.psize) { c.pmem[a] = v & kMask24; c.decoded[a] = nullptr; jit_note_pwrite(c, a); }
}

// ============================== JIT interface ==============================

// On unless XERMU_DSP_JIT=0 (and only on x86-64 hosts).
bool jit_enabled();
// The core's JIT, created on first use; null if it cannot be.
JitShared* jit_attach(Core& c);
// Run the compiled block at c.pc, if there is one that fits in `cycles_left`
// cycles.  False when the interpreter must execute the next instruction
// (no block, or the block stopped before an instruction it leaves to the
// interpreter); true after a block ran to its end, step_tail included.
// Callers check nojit[pc] first (the common "interpret" answer, inline).
bool jit_run(Core& c, uint64_t cycles_left);

// One block or one instruction (tests).
inline void jit_step(Core& c, JitShared* j, uint64_t cycles_left = ~0ull >> 1) {
    if (j && c.pc < Core::kMaxP && !j->nojit[c.pc] && jit_run(c, cycles_left)) return;
    step(c);
}

} // namespace dsp56k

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

// The DMA reports RUNNING for a few instructions after a start, then
// STOPPED; transfers themselves complete at once.  DirectSound's code polls
// for both states (xemu uses the same window).
inline constexpr uint32_t kDmaBusyInstructions = 3;

// Bootstrap: the boot ROM copies this many words from scratch offset 0 to P:0.
inline constexpr uint32_t kBootstrapWords = 0x800;
} // namespace mcpx_dsp

struct McpxDsp {
    dsp56k::Core core;

    uint32_t interrupts = 0;          // X:$FFFFC5
    uint32_t periph[0x80] = {};       // other peripheral registers (read back)
    // DMA engine
    uint32_t dma_config = 0, dma_control = 0, dma_start = 0, dma_next = 0;
    bool     dma_eol = false;
    uint32_t dma_busy = 0;            // instructions until RUNNING -> STOPPED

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
    dsp56k::reset(d.core);
}

inline void mcpx_dsp_reset(McpxDsp& d) {
    dsp56k::reset(d.core);
    d.interrupts = 0;
    d.dma_control = d.dma_config = d.dma_start = d.dma_next = 0;
    d.dma_eol = false;
    d.dma_busy = 0;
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
        dsp56k::load_p(d.core, i, w);
    }
    // After the boot, the program reads the DMA's next-descriptor and start
    // registers (X:$FFFFD4/D5) as 4000h, end of list, on both cores
    // (Emusyne hardware research, raddad772: snd_G9).  That the boot ROM's
    // own transfer leaves them so is a guess.
    d.dma_next = d.dma_start = kNodeEol;
}

inline void mcpx_dsp_dma_run(McpxDsp& d) {
    using namespace mcpx_dsp;
    dsp56k::Core& c = d.core;
    if (!(d.dma_control & kDmaRunning) || (d.dma_control & kDmaFrozen)) return;
    for (uint32_t guard = 0; !(d.dma_next & kNodeEol); ++guard) {
        if (guard >= 1024) {
            if (dsp56k::warn_ok(c))
                xlog::print(xlog::Level::warning, "[%s] DMA list does not end, stopped\n", c.name);
            break;
        }
        // Descriptor location.
        auto map = [](uint32_t a, uint32_t& space, uint32_t& addr) {
            if (a < kDmaYBase) { space = dsp56k::kSpaceX; addr = a; return true; }
            if (a < kDmaYEnd) { space = dsp56k::kSpaceY; addr = a - kDmaYBase; return true; }
            if (a >= kDmaPBase && a < kDmaPEnd) { space = dsp56k::kSpaceP; addr = a - kDmaPBase; return true; }
            return false;
        };
        uint32_t bspace, baddr;
        if (!map(d.dma_next & kNodeAddrMask, bspace, baddr)) {
            if (dsp56k::warn_ok(c))
                xlog::print(xlog::Level::warning, "[%s] DMA descriptor at bad address $%04X\n",
                            c.name, d.dma_next & kNodeAddrMask);
            break;
        }
        uint32_t w[7];
        for (uint32_t i = 0; i < 7; ++i) w[i] = dsp56k::mem_read(c, bspace, baddr + i);
        const uint32_t control = w[1], count = w[2], dsp_addr = w[3];
        uint32_t scratch_off = w[4];
        uint32_t scratch_base = w[5], scratch_size = w[6] + 1;
        d.dma_next = w[0];
        if (d.dma_next & kNodeEol) d.dma_eol = true;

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
        case 2: item_mask = dsp56k::kMask24; item_shift = 8; break;
        case 6: item_mask = dsp56k::kMask24; break;
        default:
            if (dsp56k::warn_ok(c))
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
            if (dsp56k::warn_ok(c))
                xlog::print(xlog::Level::warning, "[%s] DMA to bad DSP address $%04X\n", c.name, dsp_addr);
            continue;
        }
        const uint32_t channels = (count & 0xF) + 1;
        const uint32_t blocks = count >> 4;
        const uint32_t words = (interleave && to_guest) ? blocks * channels : count;
        const uint32_t len = words * item_size;
        uint8_t* buf = d.xfer;
        if (len > sizeof(d.xfer)) {
            if (dsp56k::warn_ok(c))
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
            } else if (dsp56k::warn_ok(c)) {
                xlog::print(xlog::Level::warning, "[%s] DMA buffer %X not handled\n", c.name, buf_id);
            }
        };

        // The DSP side all in X or Y RAM: the words directly (as mem_read
        // and mem_write would take them), else word by word.
        uint32_t* direct = nullptr;
        if (mspace == dsp56k::kSpaceX && (uint64_t)maddr + words <= std::min<uint32_t>(c.xsize, dsp56k::Core::kMaxX))
            direct = c.xmem + maddr;
        else if (mspace == dsp56k::kSpaceY && (uint64_t)maddr + words <= std::min<uint32_t>(c.ysize, dsp56k::Core::kMaxY))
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
                    put(i, dsp56k::mem_read(c, mspace, src));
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
                if (direct) direct[i] = v & dsp56k::kMask24;
                else dsp56k::mem_write(c, mspace, maddr + i, v);
            }
        }
        if (writeback) dsp56k::mem_write(c, bspace, baddr + 4, scratch_off);
        c.cycles += words;                // DMA steals bus cycles; roughly one per word
    }
}

inline void mcpx_dsp_dma_control(McpxDsp& d, uint32_t v) {
    using namespace mcpx_dsp;
    switch (v & kDmaActionMask) {
    case kDmaActionStart:
        d.dma_control = (d.dma_control | kDmaRunning) & ~kDmaStopped;
        d.dma_busy = kDmaBusyInstructions;
        break;
    case kDmaActionStop:
    case kDmaActionAbort:
        d.dma_control = (d.dma_control | kDmaStopped) & ~kDmaRunning;
        d.dma_busy = 0;
        break;
    case kDmaActionFreeze:   d.dma_control |= kDmaFrozen; break;
    case kDmaActionUnfreeze: d.dma_control &= ~kDmaFrozen; break;
    default: break;
    }
    mcpx_dsp_dma_run(d);
}

inline uint32_t mcpx_dsp_periph_read(void* user, uint32_t addr) {
    using namespace mcpx_dsp;
    auto& d = *static_cast<McpxDsp*>(user);
    switch (addr) {
    case kRegZero:       return 0;
    case kRegIrq:        return d.interrupts | (d.dma_eol ? kIrqDmaEol : 0u);
    case kRegDmaNext:    return d.dma_next;
    case kRegDmaStart:   return d.dma_start;
    case kRegDmaControl: return d.dma_control;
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
    dsp56k::Core& c = d.core;
    const uint64_t start = c.cycles;
    dsp56k::JitShared* const jit = dsp56k::jit_enabled() ? dsp56k::jit_attach(c) : nullptr;
    while (!c.idle && !c.halted && c.cycles - start < budget) {
        // Compiled blocks never write peripherals: none starts while the
        // DMA status counts down per instruction.
        if (jit && d.dma_busy == 0 && c.pc < dsp56k::Core::kMaxP && !jit->nojit[c.pc] &&
            dsp56k::jit_run(c, budget - (c.cycles - start)))
            continue;
        dsp56k::step(c);
        if (d.dma_busy && --d.dma_busy == 0)
            d.dma_control = (d.dma_control & ~kDmaRunning) | kDmaStopped;
    }
    return c.cycles - start;
}

// One audio frame: signal start of frame, wake the program and run it.
inline void mcpx_dsp_frame(McpxDsp& d, uint64_t budget) {
    d.interrupts |= mcpx_dsp::kIrqStartFrame;
    d.core.idle = false;
    d.frame_cycles = mcpx_dsp_run(d, budget);
    d.frames++;
}

} // namespace systems::xbox
