// MCPX APU DSP56300 JIT: straight-line runs of the frequent instructions
// (data ALU operations with parallel moves) compiled to x86-64.
//
// A block starts at a P address and runs instructions in sequence until the
// first one it leaves to the interpreter (control flow, loops, peripherals,
// control registers, ...), at most kMaxWords words.  It is bit-exact with
// the interpreter in dsp56300.hpp: the same steps in the same order, the
// flags, the limiter, rounding, scaling and the AGU's modulo /
// reverse-carry modes.
//
// State stays in the Core; the block keeps SR in a host register.  Flags an
// instruction sets that a later instruction of the block sets again before
// any reads them are not computed (L and S, sticky, always are).
//
// Exits are precise.  A memory write whose address comes from an address
// register is checked before its instruction changes anything: outside X:/Y:
// RAM (peripherals, unmapped) the block stops there and the interpreter runs
// that instruction.  So blocks never write peripherals, never start DMA, and
// never write P memory.  Reads outside RAM call mem_read.
//
// Specialisation: a block is compiled for the scaling and rounding modes in
// SR and for the class (linear or not) of each Mn it uses; a guard on entry
// checks them and asks for a recompile when they differ.  Blocks are keyed
// by start address; a P write anywhere in a block drops it.  A block running
// over the end of the current DO loop (LA) is recompiled to end there, so
// the interpreter's per-instruction loop check stays exact.
//
// Thread safety: each Core owns its JIT (code buffer, blocks); a core is run
// by one thread at a time (the APU worker, or the CPU thread inline).
#include "chip/dsp/dsp563xx/dsp56300.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#define XERMU_DSP_JIT_X64 1
#include "cpu/platform.hpp"
#include "cpu/x64.hpp"
#endif

namespace chip::inline dsp::dsp563xx {

#if !XERMU_DSP_JIT_X64

bool jit_enabled() { return false; }
JitShared* jit_attach(Core&) { return nullptr; }
bool jit_run(Core&, uint64_t) { return false; }
void jit_destroy(JitShared* j) { delete j; }

#else

namespace {

using x64::Gpr;
using x64::Alu;
using x64::Cond;

constexpr uint32_t kMaxWords = 64;          // per block (instruction boundaries in a uint64_t)
constexpr uint32_t kMaxRecompiles = 8;      // guard failures before a start is left to the interpreter
constexpr size_t   kCodeBytes = 4u << 20;
constexpr uint32_t kCCR = kSrC | kSrV | kSrZ | kSrN | kSrU | kSrE;   // flags with liveness (L, S: sticky)
constexpr uint32_t kM24 = kMask24;

#ifdef _WIN32
constexpr Gpr kArg0 = x64::RCX, kArg1 = x64::RDX, kArg2 = x64::R8, kArg3 = x64::R9;
#else
constexpr Gpr kArg0 = x64::RDI, kArg1 = x64::RSI, kArg2 = x64::RDX, kArg3 = x64::RCX;
#endif

constexpr Gpr w32(Gpr g) { return Gpr{g.reg, false}; }
constexpr Gpr w64(Gpr g) { return Gpr{g.reg, true}; }

// Host registers: RBX = Core*, R12D = SR.  The move temporaries live in
// callee-saved registers (they survive helper calls); the ALU uses RAX, RCX,
// RDX, R8-R11.
constexpr Gpr kSr = x64::R12d;
constexpr Gpr kT[4] = {x64::EBP, x64::R13d, x64::R14d, x64::R15d};

#define DSP_OFF(f) static_cast<int32_t>(offsetof(Core, f))

// ---- Code assembly: a hot and a cold section, labels with rel32 fixups ----

struct Asm {
    std::vector<uint8_t> sec[2];
    int  cur = 0;
    bool dry = false;              // analysis pass: nothing is kept
    struct Lbl { int sec = -1; uint32_t pos = 0; };
    struct Fix { int sec; uint32_t at; int label; };
    std::vector<Lbl> lbls;
    std::vector<Fix> fixes;

    void emit8(uint8_t v) { if (!dry) sec[cur].push_back(v); }
    void emit32(uint32_t v) { for (int i = 0; i < 4; ++i) emit8(uint8_t(v >> (8 * i))); }
    int  label() { lbls.push_back({}); return int(lbls.size()) - 1; }
    void bind(int l) { if (!dry) lbls[l] = {cur, uint32_t(sec[cur].size())}; }
    void ref(int l) {
        if (!dry) fixes.push_back({cur, uint32_t(sec[cur].size()), l});
        emit32(0);
    }
    void jcc(Cond c, int l) { emit8(0x0F); emit8(uint8_t(0x80 | uint8_t(c))); ref(l); }
    void jmp(int l) { emit8(0xE9); ref(l); }
    size_t size() const { return sec[0].size() + sec[1].size(); }
    void reset(bool d) {
        sec[0].clear(); sec[1].clear();
        lbls.clear(); fixes.clear();
        cur = 0; dry = d;
    }
    void finish(uint8_t* dst) const {
        const uint32_t base1 = uint32_t(sec[0].size());
        memcpy(dst, sec[0].data(), sec[0].size());
        memcpy(dst + base1, sec[1].data(), sec[1].size());
        for (const Fix& f : fixes) {
            const Lbl& l = lbls[f.label];
            const int64_t target = (l.sec ? base1 : 0) + l.pos;
            const int64_t site = (f.sec ? base1 : 0) + f.at;
            const int32_t rel = int32_t(target - (site + 4));
            memcpy(dst + site, &rel, 4);
        }
    }
};

// ---- Encodings x64.hpp does not have ---------------------------------------

namespace enc {
using x64::detail::op_rr;
using x64::detail::op_mem;
using x64::detail::rex;

inline bool byte_rex(Gpr r) { return r.code() >= 4 && r.code() < 8; }   // SPL..DIL, not AH..BH

inline void op2(Asm& s, bool w, uint8_t op, uint8_t reg, uint8_t rm, bool force = false) {
    rex(s, w, reg, 0, rm, force);
    s.emit8(0x0F);
    s.emit8(op);
    s.emit8(uint8_t(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}
inline void shift(Asm& s, Gpr r, uint8_t ext, unsigned n) {
    if (n == 0) return;
    op_rr(s, r.wide, 0xC1, ext, r.code());
    s.emit8(uint8_t(n));
}
inline void shl(Asm& s, Gpr r, unsigned n) { shift(s, r, 4, n); }
inline void shr(Asm& s, Gpr r, unsigned n) { shift(s, r, 5, n); }
inline void sar(Asm& s, Gpr r, unsigned n) { shift(s, r, 7, n); }
inline void imul(Asm& s, Gpr d, Gpr r) { op2(s, d.wide, 0xAF, d.code(), r.code()); }
inline void setcc(Asm& s, Cond c, Gpr r8) { op2(s, false, uint8_t(0x90 | uint8_t(c)), 0, r8.code(), byte_rex(r8)); }
inline void movzx8(Asm& s, Gpr d, Gpr r8) { op2(s, false, 0xB6, d.code(), r8.code(), byte_rex(r8)); }
inline void cmov(Asm& s, Cond c, Gpr d, Gpr r) { op2(s, d.wide, uint8_t(0x40 | uint8_t(c)), d.code(), r.code()); }
inline void movsxd(Asm& s, Gpr d, Gpr r) { op_rr(s, true, 0x63, d.code(), r.code()); }
inline void neg(Asm& s, Gpr r) { op_rr(s, r.wide, 0xF7, 3, r.code()); }
inline void not_(Asm& s, Gpr r) { op_rr(s, r.wide, 0xF7, 2, r.code()); }
inline void alu_rm(Asm& s, Alu op, Gpr d, const x64::Mem& m) { op_mem(s, d.wide, uint8_t(uint8_t(op) * 8 + 3), d.code(), m); }
inline void add_m64(Asm& s, const x64::Mem& m, int32_t imm) { op_mem(s, true, 0x81, 0, m); s.emit32(uint32_t(imm)); }
inline void mov_m64(Asm& s, const x64::Mem& m, int32_t imm) { op_mem(s, true, 0xC7, 0, m); s.emit32(uint32_t(imm)); }
inline void bt(Asm& s, Gpr r, uint8_t bit) {
    rex(s, r.wide, 0, 0, r.code());
    s.emit8(0x0F); s.emit8(0xBA);
    s.emit8(uint8_t(0xC0 | (4 << 3) | (r.code() & 7)));
    s.emit8(bit);
}
} // namespace enc

// ---- Helpers the compiled code calls ----------------------------------------

uint32_t h_mem_read(Core* c, uint32_t space, uint32_t a) { return mem_read(*c, space, a); }
uint32_t h_agu(const Core* c, uint32_t i, uint32_t rv, int32_t off) { return agu_add_mod(*c, i, rv, off); }
void h_push(Core* c, uint32_t ret) { push(*c, ret, c->sr); }                 // JSR's push (SR stored)
void h_do(Core* c, uint32_t count, uint32_t last, uint32_t npc) {           // DO/DOR (SR stored)
    c->npc = npc;
    start_loop(*c, count, last, false);
}
uint32_t h_pop(Core* c) { uint32_t hi, lo; pop(*c, hi, lo, 3); return hi; }     // RTS

// ---- Blocks -------------------------------------------------------------------

// (core, cycles left in the budget)
using BlockFn = uint32_t (*)(Core*, uint64_t);
enum : uint32_t { kExitEnd = 0, kExitSide = 1, kExitGuard = 2, kExitBranch = 3 };
enum { kProdNone, kProdArith, kProdLogic, kProdEager };

// Stack frame of the blocks (shared by chained blocks): shadow space, the
// cycle budget at +32, a 16-byte slot per instruction for deferred flags.
constexpr int32_t kSlotBase = 48;
constexpr int32_t kFrame = kSlotBase + 16 * 64 + 8;     // 16-byte aligned after 8 pushes
// (+40: REP's counter.)  +44: set once a block's end found it iterates the
// current DO loop (cleared at each block entry).
const x64::Mem kLoopMark = x64::mem(x64::RSP, 44);

// Leave the block: PC, the cycles and instructions done, the exit code.
// `pc_reg`: the PC from a register instead of `pc` (when not RSP).
// With `chain` (the per-PC table of block entries), go on in the next
// block when step_tail would have nothing to do and the cycle budget lasts
// (the next block's entry checks the rest, as jit_run does).
void exit_seq(Asm& a, uint32_t pc, uint32_t cycles, uint32_t ins, uint32_t code, int epilogue,
              Gpr pc_reg = x64::ESP, void* const* chain = nullptr) {
    auto core = [](size_t off) { return x64::mem(x64::RBX, static_cast<int32_t>(off)); };
    const bool by_reg = pc_reg.reg != x64::Reg::rsp;
    if (by_reg) x64::mov(a, core(offsetof(Core, pc)), pc_reg);
    else x64::mov_imm32(a, core(offsetof(Core, pc)), pc);
    if (cycles) { x64::detail::op_mem(a, true, 0x81, 0, core(offsetof(Core, cycles))); a.emit32(cycles); }
    if (ins) { x64::detail::op_mem(a, true, 0x81, 0, core(offsetof(Core, instructions))); a.emit32(ins); }
    if (chain && (by_reg || pc < Core::kMaxP)) {
        const int out = a.label();
        x64::mov(a, x64::RAX, x64::mem(x64::RSP, 32));        // budget: left > cycles
        x64::alu(a, Alu::sub, x64::RAX, int32_t(cycles));
        a.jcc(Cond::be, out);
        x64::mov(a, x64::mem(x64::RSP, 32), x64::RAX);
        if (code == kExitEnd) {                               // not the end of the DO loop
            const int no_loop = a.label();
            x64::mov(a, x64::EAX, kSr);
            x64::and_(a, x64::EAX, int32_t(kSrLF));
            a.jcc(Cond::e, no_loop);
            x64::mov(a, x64::EAX, core(offsetof(Core, la)));
            x64::alu(a, Alu::add, x64::EAX, 1);
            x64::and_(a, x64::EAX, int32_t(kMask24));
            if (by_reg) x64::alu(a, Alu::cmp, x64::EAX, pc_reg);
            else x64::cmp(a, x64::EAX, int32_t(pc));
            a.jcc(Cond::e, out);
            a.bind(no_loop);
        }
        x64::mov(a, core(offsetof(Core, sr)), kSr);
        x64::movabs(a, x64::RCX, reinterpret_cast<uint64_t>(chain));
        if (by_reg) {
            x64::cmp(a, pc_reg, int32_t(Core::kMaxP));
            a.jcc(Cond::ae, out);
            x64::mov(a, x64::RAX, x64::mem(x64::RCX, w64(pc_reg), 8, 0));
        } else {
            x64::mov(a, x64::RAX, x64::mem(x64::RCX, int32_t(8 * pc)));
        }
        x64::test(a, x64::RAX, x64::RAX);
        a.jcc(Cond::e, out);
        x64::jmp(a, x64::RAX);
        a.bind(out);
    }
    x64::mov(a, x64::EAX, code);
    a.jmp(epilogue);
}

struct Block {
    BlockFn  fn = nullptr;
    uint32_t end = 0;                  // first word after the block
    uint32_t cycles_before_last = 0;   // cycles of all but the last instruction
    uint64_t bounds = 0;               // bit k: an instruction starts at start + k (0 < k < length)
};

struct JitCache : JitShared {
    Block    blocks[Core::kMaxP];
    void*    chain[Core::kMaxP];       // per start: the entry chained exits jump to (null: none)
    uint8_t  cap[Core::kMaxP];         // block length limit per start (words); 0 = kMaxWords
    uint8_t  fails[Core::kMaxP];       // guard failures per start
    uint8_t* code = nullptr;
    size_t   code_used = 0;
    bool     code_failed = false;
    Asm      as;
    // XERMU_DSP_JIT_STATS=1: counts, printed when the core goes away.
    struct Stats {
        uint64_t runs = 0, ins = 0, side = 0, guard = 0, compiles = 0, bytes = 0;
        uint64_t ends[Core::kMaxP] = {};   // block runs ending (or stopping) before this word
    };
    Stats*   stats = nullptr;
    const Core* stats_core = nullptr;
};

bool stats_wanted() {
    static const bool on = std::getenv("XERMU_DSP_JIT_STATS") != nullptr;
    return on;
}

// ---- The code generator --------------------------------------------------------

// Instruction properties found by the analysis pass.
struct InsInfo {
    uint32_t pc, words, cycles, fw, fr;
    bool exit_capable;
    int  prod_kind;
    bool prod_has_v;
    uint32_t ins;         // instructions it counts (REP #n + its instruction: 1 + n)
    uint32_t tail;        // cycles of its last interpreter step (the budget check before it)
    bool inner;           // a REP pair: an instruction boundary at pc + 1 too
    uint32_t ibr;         // a conditional branch to this pc inside the block (0: none)
    int32_t taken_delta;  // (its taken cycles minus `cycles`)
    bool terminal;
};

struct Gen {
    Asm& a;
    const Core& c;
    int msb = 47;
    bool rm = false;
    bool sm = false;                   // SR.SM: arithmetic results saturate (sat())
    bool sat_used = false;             // the code has a result sat() applies to (its value depends on SM)
    uint32_t xlim = 0, ylim = 0;

    // per instruction
    uint32_t pc = 0, op = 0;
    uint32_t words = 1, cycles = 1;
    int32_t taken_delta = 0;           // a taken branch's cycles minus `cycles` (the not-taken cost)
    uint32_t fw = 0, fr = 0;           // CCR flags written / read
    uint32_t live = kCCR;              // flags live after the instruction
    bool exit_capable = false;
    bool terminal = false;             // control flow: the block ends after it
    uint32_t ins_count = 1, tail_cycles = 0;   // (REP pairs; tail 0: all of `cycles`)
    bool rep_inner = false;
    // Deferred flags: flags only exits want are computed there, from the
    // values the producing instruction leaves in its stack slot.
    uint32_t stash_need = 0;           // flags of this instruction some exit wants (code pass)
    uint32_t slot = 0;                 // this instruction's stack slot
    int  prod_kind = kProdNone;        // how its flags are computed (analysis)
    bool prod_has_v = false;
    int side_exit = -1;
    // Conditional branches forward inside the block (BRCLR/BRSET/Bcc/Jcc to a
    // later instruction of it): the analysis pass allows them below
    // `ibr_limit` and notes the target; the code pass jumps to `internal`.
    bool allow_ibr = false;
    uint32_t ibr_limit = 0, ibr_target = 0;
    int internal = -1;
    // block position (code pass): for the exits of a taken branch
    uint32_t blk_cycles = 0, blk_ins = 0;
    int epilogue = -1;
    void* const* chain = nullptr;      // block entries (chained exits)
    // per block
    uint8_t agu_used = 0;              // Mn whose class the code depends on
    bool mode_used = false;            // the code depends on S1:S0 / RM

    Gen(Asm& as, const Core& core) : a(as), c(core) {
        msb = scale_msb(core);
        rm = (core.sr & kSrRM) != 0;
        sm = (core.sr & kSrSM) != 0;
        xlim = std::min(core.xsize, Core::kMaxX);
        ylim = std::min(core.ysize, Core::kMaxY);
    }

    void begin(uint32_t at) {
        pc = at;
        op = pword(at);
        words = 1; cycles = timing(op);                       // Table A-1, as the interpreter
        taken_delta = 0;
        fw = fr = 0;
        exit_capable = false;
        side_exit = -1;
        terminal = false;
        ins_count = 1;
        tail_cycles = 0;
        rep_inner = false;
        ibr_target = 0;
        stash_need = 0;
        prod_kind = kProdNone;
        prod_has_v = false;
        live = kCCR;
    }

    uint32_t pword(uint32_t at) const { return at < c.psize ? c.pmem[at] : 0; }
    x64::Mem stash(int32_t off) const { return x64::mem(x64::RSP, kSlotBase + int32_t(16 * slot) + off); }
    bool need(uint32_t f) const { return ((live | stash_need) & f) != 0; }
    uint32_t lim(uint32_t space) const { return space == kSpaceX ? xlim : ylim; }
    static int32_t moff(uint32_t space) { return space == kSpaceX ? DSP_OFF(xmem) : DSP_OFF(ymem); }
    bool linear(uint32_t i) const { return (c.m[i] & kM24) == kM24; }
    // Mn's value is compiled in (guarded exactly) for the modulo, multiple
    // wrap and reserved modes; reverse carry, and every non-linear Mn of a
    // start whose guards failed before (`generic_m`), call agu_add_mod.
    bool generic_m = false;
    bool exact_m(uint32_t i) const { return !linear(i) && !generic_m && (c.m[i] & kM24) != 0; }

    static x64::Mem core(int32_t off) { return x64::mem(x64::RBX, off); }
    static x64::Mem xy(uint32_t k) { return core(DSP_OFF(xy) + int32_t(4 * k)); }
    static x64::Mem acc(uint32_t d) { return core(DSP_OFF(acc) + int32_t(8 * d)); }
    static x64::Mem rreg(uint32_t i) { return core(DSP_OFF(r) + int32_t(4 * i)); }
    static x64::Mem nreg(uint32_t i) { return core(DSP_OFF(n) + int32_t(4 * i)); }

    void call(const void* fn) {
        x64::movabs(a, x64::RAX, reinterpret_cast<uint64_t>(fn));
        x64::call(a, x64::RAX);
    }

    // ---- Flags ------------------------------------------------------------

    // flags_arith: result in RAX (sign-extended 56-bit), carry 0/1 in EDX
    // when `has_c`, overflow 0/1 in R8D when `has_v`.  `def`: the flags the
    // operation sets (V cleared when it cannot overflow).
    void flags_arith(uint32_t def, bool has_c, bool has_v) {
        fw |= def;
        if (def & (kSrE | kSrU)) mode_used = true;
        prod_kind = kProdArith;
        prod_has_v = has_v;
        if (has_v) {                                   // L |= V
            x64::mov(a, x64::ECX, x64::R8d);
            enc::shl(a, x64::ECX, 6);
            x64::or_(a, kSr, x64::ECX);
        }
        if (stash_need & def) {                        // for the exits that want the flags
            x64::mov(a, stash(0), x64::RAX);
            if (has_c) x64::mov(a, stash(8), x64::EDX);
            if (has_v) x64::mov(a, stash(12), x64::R8d);
        }
        flags_arith_bits(def & live, has_c, has_v);
    }
    // The flags `m` of a flags_arith result (RAX, EDX, R8D as above).
    void flags_arith_bits(uint32_t m, bool has_c, bool has_v) {
        if (!m) return;
        x64::alu(a, Alu::and_, kSr, int32_t(~m));
        if ((m & kSrC) && has_c) x64::or_(a, kSr, x64::EDX);
        if ((m & kSrV) && has_v) {
            x64::alu(a, Alu::add, x64::R8d, x64::R8d);
            x64::or_(a, kSr, x64::R8d);
        }
        if (m & (kSrN | kSrZ)) {
            x64::test(a, x64::RAX, x64::RAX);
            if (m & kSrN) enc::setcc(a, Cond::s, x64::ECX);
            if (m & kSrZ) enc::setcc(a, Cond::e, x64::EDX);
            if (m & kSrN) {
                enc::movzx8(a, x64::ECX, x64::ECX);
                enc::shl(a, x64::ECX, 3);
                x64::or_(a, kSr, x64::ECX);
            }
            if (m & kSrZ) {
                enc::movzx8(a, x64::EDX, x64::EDX);
                enc::shl(a, x64::EDX, 2);
                x64::or_(a, kSr, x64::EDX);
            }
        }
        if (m & kSrE) {                                // bits above the MSB not all equal
            x64::mov(a, x64::RCX, x64::RAX);
            enc::sar(a, x64::RCX, unsigned(msb));
            x64::alu(a, Alu::add, x64::RCX, 1);
            x64::cmp(a, x64::RCX, 1);
            enc::setcc(a, Cond::a, x64::ECX);
            enc::movzx8(a, x64::ECX, x64::ECX);
            enc::shl(a, x64::ECX, 5);
            x64::or_(a, kSr, x64::ECX);
        }
        if (m & kSrU) {                                // MSB and the bit below it equal
            x64::mov(a, x64::RCX, x64::RAX);
            enc::shr(a, x64::RCX, unsigned(msb - 1));
            x64::alu(a, Alu::add, x64::ECX, 1);
            x64::and_(a, x64::ECX, 2);
            x64::alu(a, Alu::xor_, x64::ECX, 2);
            enc::shl(a, x64::ECX, 3);
            x64::or_(a, kSr, x64::ECX);
        }
    }

    // flags_logic: the 24-bit result in ECX; carry 0/1 in EDX when `has_c`.
    void flags_logic(bool has_c) {
        const uint32_t def = kSrN | kSrZ | kSrV | (has_c ? kSrC : 0u);
        fw |= def;
        prod_kind = kProdLogic;
        if (stash_need & def) {
            x64::mov(a, stash(0), x64::ECX);
            if (has_c) x64::mov(a, stash(8), x64::EDX);
        }
        flags_logic_bits(def & live);
    }
    // The flags `m` of a flags_logic result (ECX, EDX as above).
    void flags_logic_bits(uint32_t m) {
        if (!m) return;
        x64::alu(a, Alu::and_, kSr, int32_t(~m));
        if (m & kSrC) x64::or_(a, kSr, x64::EDX);
        if (m & kSrN) {
            x64::mov(a, x64::EAX, x64::ECX);
            enc::shr(a, x64::EAX, 20);
            x64::and_(a, x64::EAX, int32_t(kSrN));
            x64::or_(a, kSr, x64::EAX);
        }
        if (m & kSrZ) {
            x64::test(a, x64::ECX, x64::ECX);
            enc::setcc(a, Cond::e, x64::EAX);
            enc::movzx8(a, x64::EAX, x64::EAX);
            enc::shl(a, x64::EAX, 2);
            x64::or_(a, kSr, x64::EAX);
        }
    }

    // ---- Accumulator pieces -----------------------------------------------

    // dst = hi24(xy[k]) << 8 (S in the shifted domain: bit 55 at bit 63).
    void xy_shifted(Gpr dst, uint32_t k) {
        x64::mov(a, w32(dst), xy(k));
        enc::shl(a, w64(dst), 40);
        enc::sar(a, w64(dst), 8);
    }
    // dst = sx48(xy[hi]:xy[lo]) << 8.
    void pair_shifted(Gpr dst, uint32_t hi, uint32_t lo) {
        xy_shifted(dst, hi);
        x64::mov(a, x64::R9d, xy(lo));
        enc::shl(a, x64::R9, 8);
        x64::or_(a, w64(dst), x64::R9);
    }
    void acc_shifted(Gpr dst, uint32_t d) {
        x64::mov(a, w64(dst), acc(d));
        enc::shl(a, w64(dst), 8);
    }
    // r = r < 0 ? -r : r, in the shifted domain (wraps like sx56(-x)).
    void abs_shifted(Gpr r) {
        x64::mov(a, x64::R10, w64(r));
        enc::neg(a, x64::R10);
        x64::test(a, w64(r), w64(r));
        enc::cmov(a, Cond::s, w64(r), x64::R10);
    }
    // RAX (the accumulator) with A1/B1 replaced by ECX (24 bits); stored to acc(d).
    void store_acc1(uint32_t d) {
        x64::movabs(a, x64::R10, ~(uint64_t(kM24) << 24));
        x64::alu(a, Alu::and_, x64::RAX, x64::R10);
        x64::mov(a, x64::R11d, x64::ECX);
        enc::shl(a, x64::R11, 24);
        x64::or_(a, x64::RAX, x64::R11);
        x64::mov(a, acc(d), x64::RAX);
    }
    // ECX = A1/B1 of acc(d); RAX = the accumulator.
    void load_acc1(uint32_t d) {
        x64::mov(a, x64::RAX, acc(d));
        x64::mov(a, x64::RCX, x64::RAX);
        enc::shr(a, x64::RCX, 24);
        x64::and_(a, x64::ECX, int32_t(kM24));
    }

    // RAX op= RCX (shifted domain), then the arithmetic flags; stores to
    // acc(d) unless `cmp`.
    void arith(Alu op, uint32_t d, bool cmp) {
        x64::alu(a, op, x64::RAX, x64::RCX);
        finish_arith(d, cmp, kSrC | kSrV | kSrN | kSrZ | kSrE | kSrU);
    }
    // sat_arith's clamp of a result written to an accumulator (RAX,
    // sign-extended 56 bits; overflow 0/1 in R8D, which `has_v` says holds
    // it): under SR.SM, unless bits 55, 48 and 47 are equal, the result
    // clamps by bit 55 and V is set.  Blocks with such a result are
    // compiled for the SM they were found with (the block guard).
    void sat(bool rnd, bool& has_v) {
        sat_used = true;
        if (!sm) return;
        if (!has_v) { x64::alu(a, Alu::xor_, x64::R8d, x64::R8d); has_v = true; }
        const int ok = a.label();
        x64::mov(a, x64::R10, x64::RAX);
        enc::shr(a, x64::R10, 47);                            // bit 0: 47, bit 1: 48, bit 8: 55
        x64::and_(a, x64::R10d, 0x103);
        a.jcc(Cond::e, ok);
        x64::cmp(a, x64::R10d, 0x103);
        a.jcc(Cond::e, ok);
        x64::mov(a, x64::R8d, 1u);
        x64::movabs(a, x64::R11, rnd ? 0x7FFFFF000000ull : 0x7FFFFFFFFFFFull);
        x64::movabs(a, x64::RAX, ~0ull << 47);
        enc::bt(a, x64::R10d, 8);
        enc::cmov(a, Cond::ae, x64::RAX, x64::R11);           // bit 55 clear: the positive limit
        a.bind(ok);
    }
    // Host flags of the shifted add/sub in CF/OF; RAX shifted.
    void finish_arith(uint32_t d, bool cmp, uint32_t def) {
        const bool want_c = (def & kSrC) && need(kSrC);
        if (want_c) enc::setcc(a, Cond::b, x64::EDX);
        enc::setcc(a, Cond::o, x64::R8d);
        if (want_c) enc::movzx8(a, x64::EDX, x64::EDX);
        enc::movzx8(a, x64::R8d, x64::R8d);
        enc::sar(a, x64::RAX, 8);
        bool hv = true;
        if (!cmp) { sat(false, hv); x64::mov(a, acc(d), x64::RAX); }
        flags_arith(def, want_c, true);
    }

    // Round RAX (shifted domain) to the MSP; overflow 0/1 in R9D.
    void rnd_shifted() {
        mode_used = true;
        const unsigned pos = unsigned(msb - 24) + 8;          // half-LSB bit, shifted
        const uint64_t half = 1ull << pos, below = (half << 1) - 1;
        if (!rm) {                                            // convergent: a tie rounds to even
            x64::mov(a, x64::RDX, x64::RAX);
            x64::movabs(a, x64::R10, below);
            x64::alu(a, Alu::and_, x64::RDX, x64::R10);
            x64::movabs(a, x64::R11, half);
            x64::alu(a, Alu::cmp, x64::RDX, x64::R11);
            enc::setcc(a, Cond::e, x64::R10d);
        } else {
            x64::movabs(a, x64::R11, half);
        }
        x64::alu(a, Alu::add, x64::RAX, x64::R11);
        enc::setcc(a, Cond::o, x64::R9d);
        enc::movzx8(a, x64::R9d, x64::R9d);
        if (!rm) {
            enc::movzx8(a, x64::R10d, x64::R10d);
            enc::shl(a, x64::R10, pos + 1);
            enc::not_(a, x64::R10);
            x64::alu(a, Alu::and_, x64::RAX, x64::R10);
        }
        x64::movabs(a, x64::R10, ~below);
        x64::alu(a, Alu::and_, x64::RAX, x64::R10);
    }

    // ---- The data ALU (parallel instructions) -----------------------------

    static bool alu_ok(uint32_t b) { return !((b & 0xF7) == 0x04); }   // 0x04/0x0C undefined

    void alu_mul(uint32_t b) {
        static constexpr uint8_t kQ[8][2] = {
            {0, 0}, {2, 2}, {1, 0}, {3, 2}, {0, 3}, {2, 0}, {1, 2}, {3, 1}};
        const uint32_t q = (b >> 4) & 7, d = (b >> 3) & 1;
        x64::mov(a, x64::EAX, xy(kQ[q][0]));
        enc::shl(a, x64::EAX, 8);
        enc::movsxd(a, x64::RAX, x64::EAX);                   // sx24 * 256
        x64::mov(a, x64::ECX, xy(kQ[q][1]));
        enc::shl(a, x64::ECX, 8);
        enc::sar(a, x64::ECX, 8);
        enc::movsxd(a, x64::RCX, x64::ECX);
        enc::imul(a, x64::RAX, x64::RCX);
        x64::alu(a, Alu::add, x64::RAX, x64::RAX);            // product << 8
        if (b & 4) enc::neg(a, x64::RAX);
        bool has_v = false;
        if (b & 2) {                                          // MAC
            acc_shifted(x64::RDX, d);
            x64::alu(a, Alu::add, x64::RAX, x64::RDX);
            enc::setcc(a, Cond::o, x64::R8d);
            enc::movzx8(a, x64::R8d, x64::R8d);
            has_v = true;
        }
        if (b & 1) {                                          // ...R
            rnd_shifted();
            if (has_v) x64::or_(a, x64::R8d, x64::R9d);
            else x64::mov(a, x64::R8d, x64::R9d);
            has_v = true;
        }
        enc::sar(a, x64::RAX, 8);
        sat(b & 1, has_v);
        x64::mov(a, acc(d), x64::RAX);
        flags_arith(kSrV | kSrN | kSrZ | kSrE | kSrU, false, has_v);
    }

    void alu(uint32_t b) {
        b &= 0xFF;
        if (b & 0x80) { alu_mul(b); return; }
        const uint32_t jjj = (b >> 4) & 7, d = (b >> 3) & 1, o = b & 7;
        constexpr uint32_t kAll = kSrC | kSrV | kSrN | kSrZ | kSrE | kSrU;

        if (jjj >= 4) {                                       // source x0, y0, x1, y1
            static constexpr uint8_t kSrc[4] = {0, 2, 1, 3};
            const uint32_t k = kSrc[jjj - 4];
            switch (o) {
            case 0: case 4: case 5:                           // ADD / SUB / CMP
                acc_shifted(x64::RAX, d);
                xy_shifted(x64::RCX, k);
                arith(o == 0 ? Alu::add : Alu::sub, d, o == 5);
                break;
            case 1:                                           // TFR
                x64::mov(a, x64::EAX, xy(k));
                enc::shl(a, x64::RAX, 40);
                enc::sar(a, x64::RAX, 16);
                x64::mov(a, acc(d), x64::RAX);
                break;
            case 2: case 3: case 6: {                         // OR / EOR / AND
                load_acc1(d);
                enc::alu_rm(a, o == 2 ? Alu::or_ : o == 3 ? Alu::xor_ : Alu::and_, x64::ECX, xy(k));
                store_acc1(d);
                flags_logic(false);
                break;
            }
            default:                                          // CMPM
                acc_shifted(x64::RAX, d);
                abs_shifted(x64::RAX);
                xy_shifted(x64::RCX, k);
                abs_shifted(x64::RCX);
                arith(Alu::sub, d, true);
                break;
            }
            return;
        }
        const uint32_t e = d ^ 1;
        switch (jjj) {
        case 0:
            switch (o) {
            case 0: break;                                    // MOVE
            case 1:                                           // TFR
                x64::mov(a, x64::RAX, acc(e));
                x64::mov(a, acc(d), x64::RAX);
                break;
            case 2: case 6:                                   // ADDR / SUBR
                x64::mov(a, x64::RAX, acc(d));
                enc::sar(a, x64::RAX, 1);
                enc::shl(a, x64::RAX, 8);
                acc_shifted(x64::RCX, e);
                arith(o == 2 ? Alu::add : Alu::sub, d, false);
                break;
            case 3:                                           // TST
                x64::mov(a, x64::RAX, acc(d));
                flags_arith(kSrV | kSrN | kSrZ | kSrE | kSrU, false, false);
                break;
            case 5:                                           // CMP
                acc_shifted(x64::RAX, d);
                acc_shifted(x64::RCX, e);
                arith(Alu::sub, d, true);
                break;
            default:                                          // CMPM (o == 7)
                acc_shifted(x64::RAX, d);
                abs_shifted(x64::RAX);
                acc_shifted(x64::RCX, e);
                abs_shifted(x64::RCX);
                arith(Alu::sub, d, true);
                break;
            }
            return;
        case 1:
            switch (o) {
            case 0: case 4:                                   // ADD / SUB
                acc_shifted(x64::RAX, d);
                acc_shifted(x64::RCX, e);
                arith(o == 0 ? Alu::add : Alu::sub, d, false);
                break;
            case 1:                                           // RND
                acc_shifted(x64::RAX, d);
                rnd_shifted();
                x64::mov(a, x64::R8d, x64::R9d);
                enc::sar(a, x64::RAX, 8);
                { bool hv = true; sat(true, hv); }
                x64::mov(a, acc(d), x64::RAX);
                flags_arith(kSrV | kSrN | kSrZ | kSrE | kSrU, false, true);
                break;
            case 2: case 6: {                                 // ADDL / SUBL
                acc_shifted(x64::RAX, d);
                x64::alu(a, Alu::add, x64::RAX, x64::RAX);    // D << 1; OF: bit 55 != bit 54
                enc::setcc(a, Cond::o, x64::R9d);
                acc_shifted(x64::RCX, e);
                x64::alu(a, o == 2 ? Alu::add : Alu::sub, x64::RAX, x64::RCX);
                const bool want_c = need(kSrC);
                if (want_c) enc::setcc(a, Cond::b, x64::EDX);
                enc::setcc(a, Cond::o, x64::R8d);
                if (want_c) enc::movzx8(a, x64::EDX, x64::EDX);
                enc::movzx8(a, x64::R8d, x64::R8d);
                enc::movzx8(a, x64::R9d, x64::R9d);
                x64::or_(a, x64::R8d, x64::R9d);
                enc::sar(a, x64::RAX, 8);
                { bool hv = true; sat(false, hv); }
                x64::mov(a, acc(d), x64::RAX);
                flags_arith(kAll, want_c, true);
                break;
            }
            case 3: {                                         // CLR
                enc::mov_m64(a, acc(d), 0);
                const uint32_t def = kSrE | kSrN | kSrV | kSrU | kSrZ;
                fw |= def;
                prod_kind = kProdEager;
                const uint32_t m = def & live;
                if (m) {
                    x64::alu(a, Alu::and_, kSr, int32_t(~m));
                    if (m & (kSrU | kSrZ)) x64::alu(a, Alu::or_, kSr, int32_t(m & (kSrU | kSrZ)));
                }
                break;
            }
            case 5: {                                         // MAXM A,B (d = 0) / MAX A,B (d = 1)
                x64::mov(a, x64::R8, acc(0));
                x64::mov(a, x64::R9, acc(1));
                x64::mov(a, x64::RAX, x64::R8);
                x64::mov(a, x64::RCX, x64::R9);
                if (!d) {
                    for (Gpr r : {x64::RAX, x64::RCX}) {
                        x64::mov(a, x64::R10, r);
                        enc::neg(a, x64::R10);
                        enc::shl(a, x64::R10, 8);
                        enc::sar(a, x64::R10, 8);
                        x64::test(a, r, r);
                        enc::cmov(a, Cond::s, r, x64::R10);
                    }
                }
                x64::alu(a, Alu::sub, x64::RCX, x64::RAX);    // mb - ma <= 0: B = A
                enc::setcc(a, Cond::g, x64::EDX);              // C: no transfer (silicon)
                enc::cmov(a, Cond::le, x64::R9, x64::R8);
                x64::mov(a, acc(1), x64::R9);
                fw |= kSrC;
                prod_kind = kProdEager;
                if (live & kSrC) {
                    enc::movzx8(a, x64::EDX, x64::EDX);
                    x64::alu(a, Alu::and_, kSr, int32_t(~kSrC));
                    x64::or_(a, kSr, x64::EDX);
                }
                break;
            }
            default:                                          // NOT
                load_acc1(d);
                x64::alu(a, Alu::xor_, x64::ECX, int32_t(kM24));
                store_acc1(d);
                flags_logic(false);
                break;
            }
            return;
        default: {                                            // 2: X (x1:x0), 3: Y (y1:y0)
            const uint32_t hi = jjj == 2 ? 1 : 3, lo = jjj == 2 ? 0 : 2;
            switch (o) {
            case 0: case 4:                                   // ADD / SUB
                acc_shifted(x64::RAX, d);
                pair_shifted(x64::RCX, hi, lo);
                arith(o == 0 ? Alu::add : Alu::sub, d, false);
                break;
            case 1: case 5:                                   // ADC / SBC
                fr |= kSrC;
                acc_shifted(x64::RAX, d);
                pair_shifted(x64::RCX, hi, lo);
                // Carry in at bit 8: S's low byte all ones when C, then ADC/SBB.
                x64::mov(a, x64::EDX, kSr);
                x64::and_(a, x64::EDX, 1);
                enc::neg(a, x64::EDX);
                enc::movzx8(a, x64::EDX, x64::EDX);
                x64::or_(a, x64::RCX, x64::RDX);
                enc::bt(a, kSr, 0);
                arith(o == 1 ? Alu::adc : Alu::sbb, d, false);
                break;
            case 2:
                if (jjj == 2) {                               // ASR
                    x64::mov(a, x64::RAX, acc(d));
                    x64::mov(a, x64::EDX, x64::EAX);
                    x64::and_(a, x64::EDX, 1);
                    enc::sar(a, x64::RAX, 1);
                    x64::mov(a, acc(d), x64::RAX);
                    const bool want_c = true;
                    flags_arith(kAll, want_c, false);
                } else {                                      // ASL
                    acc_shifted(x64::RAX, d);
                    x64::alu(a, Alu::add, x64::RAX, x64::RAX);
                    finish_arith(d, false, kAll);
                }
                break;
            case 3:                                           // LSR / LSL
                load_acc1(d);
                x64::mov(a, x64::EDX, x64::ECX);
                if (jjj == 2) {
                    x64::and_(a, x64::EDX, 1);
                    enc::shr(a, x64::ECX, 1);
                } else {
                    enc::shr(a, x64::EDX, 23);
                    x64::alu(a, Alu::add, x64::ECX, x64::ECX);
                    x64::and_(a, x64::ECX, int32_t(kM24));
                }
                store_acc1(d);
                flags_logic(true);
                break;
            case 6:                                           // ABS / NEG
                acc_shifted(x64::RAX, d);
                x64::mov(a, x64::RDX, x64::RAX);
                enc::neg(a, x64::RDX);
                enc::setcc(a, Cond::o, x64::R8d);
                enc::movzx8(a, x64::R8d, x64::R8d);
                if (jjj == 2) {
                    x64::test(a, x64::RAX, x64::RAX);
                    enc::cmov(a, Cond::s, x64::RAX, x64::RDX);
                } else {
                    x64::mov(a, x64::RAX, x64::RDX);
                }
                enc::sar(a, x64::RAX, 8);
                { bool hv = true; sat(false, hv); }
                x64::mov(a, acc(d), x64::RAX);
                flags_arith(kSrV | kSrN | kSrZ | kSrE | kSrU, false, true);
                break;
            default:                                          // ROR / ROL
                fr |= kSrC;
                load_acc1(d);
                x64::mov(a, x64::EDX, x64::ECX);
                x64::mov(a, x64::R9d, kSr);
                x64::and_(a, x64::R9d, 1);
                if (jjj == 2) {
                    x64::and_(a, x64::EDX, 1);
                    enc::shr(a, x64::ECX, 1);
                    enc::shl(a, x64::R9d, 23);
                    x64::or_(a, x64::ECX, x64::R9d);
                } else {
                    enc::shr(a, x64::EDX, 23);
                    x64::alu(a, Alu::add, x64::ECX, x64::ECX);
                    x64::or_(a, x64::ECX, x64::R9d);
                    x64::and_(a, x64::ECX, int32_t(kM24));
                }
                store_acc1(d);
                flags_logic(true);
                break;
            }
            return;
        }
        }
    }

    // ---- Registers as move sources and destinations ---------------------------

    static bool reg_ok(uint32_t id) { return id >= kRegX0 && id < kRegR0 + 16; }   // x0..b, r0-r7, n0-n7

    // read_acc24 into tv: the limiter (L), the scaling bit (S).
    void read_acc24(uint32_t i, Gpr tv) {
        mode_used = true;
        x64::mov(a, x64::RAX, acc(i));
        x64::mov(a, x64::RCX, x64::RAX);                      // S: bits msb-1, msb-2 differ
        enc::shr(a, x64::RCX, unsigned(msb - 2));
        x64::alu(a, Alu::add, x64::ECX, 1);
        x64::and_(a, x64::ECX, 2);
        enc::shl(a, x64::ECX, 6);
        x64::or_(a, kSr, x64::ECX);
        if (msb == 48) enc::sar(a, x64::RAX, 1);
        else if (msb == 46) x64::alu(a, Alu::add, x64::RAX, x64::RAX);
        x64::mov(a, x64::RCX, x64::RAX);
        enc::sar(a, x64::RCX, 47);
        x64::alu(a, Alu::add, x64::RCX, 1);
        x64::cmp(a, x64::RCX, 1);
        const int cold = a.label(), back = a.label();
        a.jcc(Cond::a, cold);
        enc::shr(a, x64::RAX, 24);
        x64::and_(a, x64::EAX, int32_t(kM24));
        x64::mov(a, tv, x64::EAX);
        a.bind(back);
        a.cur = 1;                                            // limited: $800000 / $7FFFFF
        a.bind(cold);
        x64::alu(a, Alu::or_, kSr, int32_t(kSrL));
        x64::mov(a, x64::RAX, acc(i));
        enc::sar(a, x64::RAX, 63);
        x64::and_(a, x64::EAX, int32_t(kM24));
        x64::alu(a, Alu::xor_, x64::EAX, 0x7FFFFF);
        x64::mov(a, tv, x64::EAX);
        a.jmp(back);
        a.cur = 0;
    }

    // read_acc48 into hi/lo (L moves of A/B).
    void read_acc48(uint32_t i, Gpr hi, Gpr lo) {
        mode_used = true;
        x64::mov(a, x64::RAX, acc(i));
        x64::mov(a, x64::RCX, x64::RAX);
        enc::shr(a, x64::RCX, unsigned(msb - 2));
        x64::alu(a, Alu::add, x64::ECX, 1);
        x64::and_(a, x64::ECX, 2);
        enc::shl(a, x64::ECX, 6);
        x64::or_(a, kSr, x64::ECX);
        if (msb == 48) enc::sar(a, x64::RAX, 1);
        else if (msb == 46) x64::alu(a, Alu::add, x64::RAX, x64::RAX);
        x64::mov(a, x64::RCX, x64::RAX);
        enc::sar(a, x64::RCX, 47);
        x64::alu(a, Alu::add, x64::RCX, 1);
        x64::cmp(a, x64::RCX, 1);
        const int cold = a.label(), back = a.label();
        a.jcc(Cond::a, cold);
        x64::mov(a, lo, x64::EAX);
        x64::and_(a, lo, int32_t(kM24));
        enc::shr(a, x64::RAX, 24);
        x64::and_(a, x64::EAX, int32_t(kM24));
        x64::mov(a, hi, x64::EAX);
        a.bind(back);
        a.cur = 1;                                            // $800000:000000 / $7FFFFF:FFFFFF
        a.bind(cold);
        x64::alu(a, Alu::or_, kSr, int32_t(kSrL));
        x64::mov(a, x64::RAX, acc(i));
        enc::sar(a, x64::RAX, 63);                            // -1 / 0
        x64::mov(a, lo, x64::EAX);
        enc::not_(a, lo);
        x64::and_(a, lo, int32_t(kM24));                      // 000000 / FFFFFF
        x64::and_(a, x64::EAX, int32_t(kM24));
        x64::alu(a, Alu::xor_, x64::EAX, 0x7FFFFF);
        x64::mov(a, hi, x64::EAX);
        a.jmp(back);
        a.cur = 0;
    }

    void reg_read(uint32_t id, Gpr tv) {
        if (id >= kRegX0 && id <= kRegY1) { x64::mov(a, tv, xy(id - kRegX0)); return; }
        switch (id) {
        case kRegA0: case kRegB0:
            x64::mov(a, tv, acc(id - kRegA0));
            x64::and_(a, tv, int32_t(kM24));
            return;
        case kRegA1: case kRegB1:
            x64::mov(a, x64::RAX, acc(id - kRegA1));
            enc::shr(a, x64::RAX, 24);
            x64::and_(a, x64::EAX, int32_t(kM24));
            x64::mov(a, tv, x64::EAX);
            return;
        case kRegA2: case kRegB2:
            x64::mov(a, x64::RAX, acc(id - kRegA2));
            enc::sar(a, x64::RAX, 48);
            x64::and_(a, x64::EAX, int32_t(kM24));
            x64::mov(a, tv, x64::EAX);
            return;
        case kRegA: case kRegB:
            read_acc24(id - kRegA, tv);
            return;
        default:                                              // r0-r7, n0-n7 (destinations mask)
            x64::mov(a, tv, core((id < kRegN0 ? DSP_OFF(r) : DSP_OFF(n)) + int32_t(4 * (id & 7))));
            x64::and_(a, tv, int32_t(kM24));
            return;
        }
    }

    // tv: a 24-bit value.
    void reg_write(uint32_t id, Gpr tv) {
        if (id >= kRegX0 && id <= kRegY1) { x64::mov(a, xy(id - kRegX0), tv); return; }
        switch (id) {
        case kRegA0: case kRegB0:                             // bits 23:0
            x64::mov(a, x64::EAX, acc(id - kRegA0));
            x64::and_(a, x64::EAX, int32_t(0xFF000000u));
            x64::or_(a, x64::EAX, tv);
            x64::mov(a, acc(id - kRegA0), x64::EAX);
            return;
        case kRegA1: case kRegB1:
            x64::mov(a, x64::RAX, acc(id - kRegA1));
            x64::mov(a, x64::ECX, tv);
            store_acc1(id - kRegA1);
            return;
        case kRegA2: case kRegB2:                             // bits 55:48 from the low byte, sign-extended
            x64::mov(a, x64::RAX, acc(id - kRegA2));
            enc::shl(a, x64::RAX, 16);
            enc::shr(a, x64::RAX, 16);
            x64::mov(a, x64::ECX, tv);
            enc::shl(a, x64::RCX, 56);
            enc::sar(a, x64::RCX, 8);
            x64::or_(a, x64::RAX, x64::RCX);
            x64::mov(a, acc(id - kRegA2), x64::RAX);
            return;
        case kRegA: case kRegB:
            x64::mov(a, x64::EAX, tv);
            enc::shl(a, x64::RAX, 40);
            enc::sar(a, x64::RAX, 16);
            x64::mov(a, acc(id - kRegA), x64::RAX);
            return;
        default:
            x64::mov(a, core((id < kRegN0 ? DSP_OFF(r) : DSP_OFF(n)) + int32_t(4 * (id & 7))), tv);
            return;
        }
    }

    // ---- Effective addresses ----------------------------------------------------

    enum EaKind { kEaAgu, kEaAbs, kEaImm };
    struct EaR {
        EaKind   kind = kEaAgu;
        uint32_t value = 0;            // absolute address / immediate
        Gpr      ta{};                 // address (agu)
        bool     upd = false;          // Rn changes: new value in tn, written by commit()
        Gpr      tn{};
        uint32_t rn = 0;
    };

    // dst = Rn (value in rv) + offset under Mn.  kind: 0 -Nn, 1 +Nn, 2 -1,
    // 3 +1, 4 the constant `off`.
    void agu(Gpr dst, Gpr rv, uint32_t i, int kind, int32_t off = 0) {
        agu_used |= uint8_t(1u << i);
        if (kind == 2) { kind = 4; off = -1; }
        if (kind == 3) { kind = 4; off = 1; }
        if (linear(i)) {
            if (kind == 4) {
                x64::lea(a, dst, x64::mem(w64(rv), off));
            } else {
                if (dst.reg != rv.reg) x64::mov(a, dst, rv);
                enc::alu_rm(a, kind ? Alu::add : Alu::sub, dst, nreg(i));
            }
            x64::and_(a, dst, int32_t(kM24));
            return;
        }
        if (exact_m(i)) { agu_exact(dst, rv, i, kind, off); return; }
        x64::mov(a, kArg0, x64::RBX);
        x64::mov(a, w32(kArg1), i);
        x64::mov(a, w32(kArg2), rv);
        if (kind == 4) {
            x64::mov(a, w32(kArg3), uint32_t(off));
        } else {
            x64::mov(a, w32(kArg3), nreg(i));
            enc::shl(a, w32(kArg3), 8);
            enc::sar(a, w32(kArg3), 8);
            if (kind == 0) enc::neg(a, w32(kArg3));
        }
        call(reinterpret_cast<const void*>(&h_agu));
        x64::mov(a, dst, x64::EAX);
    }

    // agu_add_mod with Mn known (exact_m): the same steps inline.  EDX = the
    // offset (kind 0/1: -/+ sx24(Nn); 4: `off`).
    void agu_exact(Gpr dst, Gpr rv, uint32_t i, int kind, int32_t off) {
        const uint32_t mm = c.m[i] & kM24;
        if (kind == 4) x64::mov(a, x64::EDX, uint32_t(off));
        else {
            x64::mov(a, x64::EDX, nreg(i));
            enc::shl(a, x64::EDX, 8);
            enc::sar(a, x64::EDX, 8);
            if (kind == 0) enc::neg(a, x64::EDX);
        }
        if ((mm & 0xC000) == 0x8000) {                        // multiple wrap-around
            const uint32_t bs = (mm & 0x3FFF) + 1;
            x64::mov(a, x64::EAX, rv);
            x64::alu(a, Alu::add, x64::EAX, x64::EDX);
            x64::and_(a, x64::EAX, int32_t(bs - 1));
            x64::mov(a, x64::ECX, rv);
            x64::and_(a, x64::ECX, int32_t(~(bs - 1) & kM24));
            x64::or_(a, x64::EAX, x64::ECX);
            x64::mov(a, dst, x64::EAX);
            return;
        }
        if (mm > 0x7FFFFF) {                                  // reserved: no update
            if (dst.reg != rv.reg) x64::mov(a, dst, rv);
            return;
        }
        // Standard modulo (agu_add_mod): offsets >= M+1 take the helper (block
        // steps / the plain add at exactly M+1); smaller ones add and correct
        // only in the direction of travel.
        const uint32_t mod = mm + 1;
        uint32_t bs = 1;
        while (bs < mod) bs <<= 1;
        const int done = a.label(), slow = a.label(), neg = a.label();
        if (kind == 4 && off >= int32_t(mod)) {
            x64::mov(a, w32(kArg3), x64::EDX);
        } else if (kind != 4) {
            x64::cmp(a, x64::EDX, int32_t(mod));
            a.jcc(Cond::ge, slow);
        }
        if (!(kind == 4 && off >= int32_t(mod))) {
            x64::mov(a, x64::EAX, rv);
            x64::alu(a, Alu::add, x64::EAX, x64::EDX);        // r + off
            x64::mov(a, x64::ECX, rv);
            x64::and_(a, x64::ECX, int32_t(~(bs - 1) & kM24)); // lo
            x64::test(a, x64::EDX, x64::EDX);
            a.jcc(Cond::e, done);
            a.jcc(Cond::s, neg);
            x64::lea(a, x64::R8d, x64::mem(x64::RCX, int32_t(mod - 1)));
            x64::and_(a, x64::R8d, int32_t(kM24));            // hi
            x64::alu(a, Alu::cmp, x64::EAX, x64::R8d);
            a.jcc(Cond::le, done);
            x64::alu(a, Alu::sub, x64::EAX, int32_t(mod));
            a.jmp(done);
            a.bind(neg);
            x64::alu(a, Alu::cmp, x64::EAX, x64::ECX);
            a.jcc(Cond::ge, done);
            x64::alu(a, Alu::add, x64::EAX, int32_t(mod));
            if (kind != 4) a.jmp(done);
        }
        if (kind != 4 || off >= int32_t(mod)) {
            a.bind(slow);
            if (kind != 4) x64::mov(a, w32(kArg3), x64::EDX);
            x64::mov(a, w32(kArg2), rv);
            x64::mov(a, w32(kArg1), i);
            x64::mov(a, kArg0, x64::RBX);
            call(reinterpret_cast<const void*>(&h_agu));
        }
        a.bind(done);
        x64::and_(a, x64::EAX, int32_t(kM24));
        x64::mov(a, dst, x64::EAX);
    }

    // calc_ea of MMMRRR: the address in ta (or a constant).
    void ea(uint32_t mode6, Gpr ta, Gpr tn, EaR& r) {
        const uint32_t mmm = (mode6 >> 3) & 7, i = mode6 & 7;
        r = EaR{};
        r.ta = ta; r.tn = tn; r.rn = i;
        switch (mmm) {
        case 0: case 1: case 2: case 3:                       // (Rn)-Nn (Rn)+Nn (Rn)- (Rn)+
            x64::mov(a, ta, rreg(i));
            agu(tn, ta, i, int(mmm));
            r.upd = true;
            break;
        case 4:                                               // (Rn)
            x64::mov(a, ta, rreg(i));
            break;
        case 5:                                               // (Rn+Nn)
            x64::mov(a, ta, rreg(i));
            agu(ta, ta, i, 1);
            break;
        case 6:                                               // absolute / immediate
            r.kind = i == 4 ? kEaImm : kEaAbs;
            r.value = pword(pc + 1);
            words++;
            break;
        default:                                              // -(Rn)
            x64::mov(a, ta, rreg(i));
            agu(ta, ta, i, 2);
            r.upd = true;
            r.tn = ta;
            break;
        }
    }
    // An absolute short address aa.
    static EaR ea_abs(uint32_t aa) { EaR r; r.kind = kEaAbs; r.value = aa; return r; }

    void commit(const EaR& r) {
        if (r.upd) x64::mov(a, rreg(r.rn), r.tn);
    }

    // A memory write at r: in RAM, or the block stops before this
    // instruction.  False: not compilable (a constant address outside RAM).
    bool precheck(uint32_t space, const EaR& r) {
        if (r.kind != kEaAgu) return r.value < lim(space);    // an immediate mode writes to the address
        exit_capable = true;
        x64::cmp(a, r.ta, int32_t(lim(space)));
        a.jcc(Cond::ae, side_exit);
        return true;
    }

    void slow_read(uint32_t space, Gpr addr_or_none, uint32_t addr_const, Gpr tv) {
        x64::mov_imm32(a, core(DSP_OFF(pc)), pc);
        x64::mov(a, kArg0, x64::RBX);
        x64::mov(a, w32(kArg1), space);
        if (addr_or_none.reg == x64::Reg::rsp) x64::mov(a, w32(kArg2), addr_const);
        else x64::mov(a, w32(kArg2), addr_or_none);
        call(reinterpret_cast<const void*>(&h_mem_read));
        x64::mov(a, tv, x64::EAX);
    }

    void mem_read(uint32_t space, const EaR& r, Gpr tv) {
        if (r.kind == kEaImm) { x64::mov(a, tv, r.value); return; }
        if (r.kind == kEaAbs) {
            if (r.value < lim(space)) x64::mov(a, tv, core(moff(space) + int32_t(4 * r.value)));
            else slow_read(space, x64::ESP, r.value, tv);
            return;
        }
        const int cold = a.label(), back = a.label();
        x64::cmp(a, r.ta, int32_t(lim(space)));
        a.jcc(Cond::ae, cold);
        x64::mov(a, tv, x64::mem(x64::RBX, w64(r.ta), 4, moff(space)));
        a.bind(back);
        a.cur = 1;
        a.bind(cold);
        slow_read(space, r.ta, 0, tv);
        a.jmp(back);
        a.cur = 0;
    }

    void mem_write(uint32_t space, const EaR& r, Gpr tv) {
        if (r.kind != kEaAgu) x64::mov(a, core(moff(space) + int32_t(4 * r.value)), tv);
        else x64::mov(a, x64::mem(x64::RBX, w64(r.ta), 4, moff(space)), tv);
    }

    // ---- Parallel move classes (same steps, same order as the *_body) -------

    bool par_imm() {
        const uint32_t dst = (op >> 16) & 0x1F, imm = (op >> 8) & 0xFF;
        if (!reg_ok(dst)) return false;
        alu(op);
        const bool frac = (dst >= kRegX0 && dst <= kRegY1) || dst == kRegA || dst == kRegB;
        x64::mov(a, kT[0], frac ? imm << 16 : imm);
        reg_write(dst, kT[0]);
        return true;
    }

    bool par_reg() {
        const uint32_t src = (op >> 13) & 0x1F, dst = (op >> 8) & 0x1F;
        if ((src >= kRegX0 && !reg_ok(src)) || (dst >= kRegX0 && !reg_ok(dst))) return false;
        if (src < kRegX0) x64::mov(a, kT[0], 0u);
        else reg_read(src, kT[0]);
        alu(op);
        if (dst >= kRegX0) reg_write(dst, kT[0]);
        return true;
    }

    bool par_update() {
        EaR r;
        ea((op >> 8) & 0x1F, kT[0], kT[1], r);
        commit(r);
        alu(op);
        return true;
    }

    bool par_mem() {
        const uint32_t reg = ((op >> 17) & 0x18) | ((op >> 16) & 7);
        const uint32_t space = (op >> 19) & 1;
        if (!reg_ok(reg)) return false;
        EaR r;
        if (op & 0x4000) ea((op >> 8) & 0x3F, kT[0], kT[1], r);
        else r = ea_abs((op >> 8) & 0x3F);
        if (op & 0x8000) {
            commit(r);
            mem_read(space, r, kT[2]);
            alu(op);
            reg_write(reg, kT[2]);
        } else {
            if (!precheck(space, r)) return false;
            commit(r);
            reg_read(reg, kT[2]);
            alu(op);
            mem_write(space, r, kT[2]);
        }
        return true;
    }

    bool par_long() {
        const uint32_t lll = ((op >> 17) & 4) | ((op >> 16) & 3);
        EaR r;
        if (op & 0x4000) ea((op >> 8) & 0x3F, kT[0], kT[1], r);
        else r = ea_abs((op >> 8) & 0x3F);
        if (r.kind == kEaImm) r.kind = kEaAbs;                // L: always an address
        const Gpr hi = kT[2], lo = kT[3];
        if (op & 0x8000) {
            commit(r);
            mem_read(kSpaceX, r, hi);
            mem_read(kSpaceY, r, lo);
            alu(op);
            switch (lll) {
            case 0: case 1:                                   // A10 / B10
                x64::mov(a, x64::RAX, acc(lll));
                enc::shr(a, x64::RAX, 48);
                enc::shl(a, x64::RAX, 48);
                x64::mov(a, x64::ECX, hi);
                enc::shl(a, x64::RCX, 24);
                x64::or_(a, x64::RAX, x64::RCX);
                x64::mov(a, x64::ECX, lo);
                x64::or_(a, x64::RAX, x64::RCX);
                x64::mov(a, acc(lll), x64::RAX);
                break;
            case 2: x64::mov(a, xy(1), hi); x64::mov(a, xy(0), lo); break;
            case 3: x64::mov(a, xy(3), hi); x64::mov(a, xy(2), lo); break;
            case 4: case 5:                                   // A / B: sx48(hi:lo)
                x64::mov(a, x64::EAX, hi);
                enc::shl(a, x64::RAX, 40);
                enc::sar(a, x64::RAX, 16);
                x64::mov(a, x64::ECX, lo);
                x64::or_(a, x64::RAX, x64::RCX);
                x64::mov(a, acc(lll - 4), x64::RAX);
                break;
            case 6: reg_write(kRegA, hi); reg_write(kRegB, lo); break;
            default: reg_write(kRegB, hi); reg_write(kRegA, lo); break;
            }
        } else {
            if (!precheck(kSpaceX, r) || !precheck(kSpaceY, r)) return false;
            commit(r);
            switch (lll) {
            case 0: case 1: reg_read(kRegA1 + lll, hi); reg_read(kRegA0 + lll, lo); break;
            case 2: x64::mov(a, hi, xy(1)); x64::mov(a, lo, xy(0)); break;
            case 3: x64::mov(a, hi, xy(3)); x64::mov(a, lo, xy(2)); break;
            case 4: case 5: read_acc48(lll - 4, hi, lo); break;
            case 6: read_acc24(0, hi); read_acc24(1, lo); break;
            default: read_acc24(1, hi); read_acc24(0, lo); break;
            }
            alu(op);
            mem_write(kSpaceX, r, hi);
            mem_write(kSpaceY, r, lo);
        }
        return true;
    }

    bool par_xr_ry() {
        static constexpr uint8_t kX[4] = {kRegX0, kRegX1, kRegA, kRegB};
        static constexpr uint8_t kY[4] = {kRegY0, kRegY1, kRegA, kRegB};
        const bool ry = op & 0x4000;
        const uint32_t mreg = ry ? kY[(op >> 16) & 3] : kX[(op >> 18) & 3];
        const uint32_t sacc = ry ? (op >> 19) & 1 : (op >> 17) & 1;
        const uint32_t dreg = ry ? kRegX0 + ((op >> 18) & 1) : kRegY0 + ((op >> 16) & 1);
        const uint32_t space = ry ? kSpaceY : kSpaceX;
        EaR r;
        ea((op >> 8) & 0x3F, kT[0], kT[1], r);
        if (!(op & 0x8000) && !precheck(space, r)) return false;
        commit(r);
        read_acc24(sacc, kT[3]);                              // v2
        if (op & 0x8000) {
            mem_read(space, r, kT[2]);
            alu(op);
            reg_write(mreg, kT[2]);
        } else {
            reg_read(mreg, kT[2]);
            alu(op);
            mem_write(space, r, kT[2]);
        }
        reg_write(dreg, kT[3]);
        return true;
    }

    bool par_class2() {
        const uint32_t d = (op >> 16) & 1;
        const bool ry = op & 0x8000;
        const uint32_t space = ry ? kSpaceY : kSpaceX;
        EaR r;
        ea((op >> 8) & 0x3F, kT[0], kT[1], r);
        if (r.kind == kEaImm) r.kind = kEaAbs;
        if (!precheck(space, r)) return false;
        commit(r);
        read_acc24(d, kT[2]);                                 // v1
        x64::mov(a, kT[3], xy(ry ? 2 : 0));                   // v2
        alu(op);
        mem_write(space, r, kT[2]);
        reg_write(d ? kRegB : kRegA, kT[3]);
        return true;
    }

    bool par_xy() {
        static constexpr uint8_t kMode[4] = {4, 1, 2, 3};
        static constexpr uint8_t kX[4] = {kRegX0, kRegX1, kRegA, kRegB};
        static constexpr uint8_t kY[4] = {kRegY0, kRegY1, kRegA, kRegB};
        const uint32_t xr = (op >> 8) & 7;
        const uint32_t yr = ((op >> 13) & 3) | ((xr & 4) ? 0u : 4u);
        const uint32_t xreg = kX[(op >> 18) & 3], yreg = kY[(op >> 16) & 3];
        const bool xw = op & 0x8000, yw = op & 0x400000;
        EaR rx, ry;
        ea(uint32_t(kMode[(op >> 11) & 3] << 3) | xr, kT[0], kT[2], rx);
        ea(uint32_t(kMode[(op >> 20) & 3] << 3) | yr, kT[1], kT[3], ry);
        if (!xw && !precheck(kSpaceX, rx)) return false;
        if (!yw && !precheck(kSpaceY, ry)) return false;
        commit(rx);
        commit(ry);
        if (xw) mem_read(kSpaceX, rx, kT[2]); else reg_read(xreg, kT[2]);
        if (yw) mem_read(kSpaceY, ry, kT[3]); else reg_read(yreg, kT[3]);
        alu(op);
        if (xw) reg_write(xreg, kT[2]); else mem_write(kSpaceX, rx, kT[2]);
        if (yw) reg_write(yreg, kT[3]); else mem_write(kSpaceY, ry, kT[3]);
        return true;
    }

    // ---- Non-parallel instructions ------------------------------------------------

    // MOVE X:/Y:(Rn+off) <-> R (short 7-bit and long displacement forms).
    bool move_disp(bool lng) {
        uint32_t space, reg, i = (op >> 8) & 7;
        int32_t off;
        bool w;
        if (lng) {
            space = (op >> 16) & 1;
            reg = op & 0x3F;
            w = op & 0x40;
            off = int32_t(pword(pc + 1) << 8) >> 8;
            words++;
        } else {
            const uint32_t raw = (((op >> 11) & 0x3F) << 1) | ((op >> 6) & 1);
            off = int32_t(raw << 25) >> 25;
            space = (op >> 5) & 1;
            reg = op & 0xF;
            w = op & 0x10;
        }
        if (!reg_ok(reg)) return false;
        EaR r;
        r.ta = kT[0];
        x64::mov(a, kT[0], rreg(i));                          // Rn + off under Mn (Table 4-1)
        agu(kT[0], kT[0], i, 4, off);
        if (w) {
            mem_read(space, r, kT[2]);
            reg_write(reg, kT[2]);
        } else {
            precheck(space, r);
            reg_read(reg, kT[2]);
            mem_write(space, r, kT[2]);
        }
        return true;
    }

    // ADD/SUB/CMP/AND/OR/EOR #xx (6-bit) or #xxxxxx, D.
    bool alu_imm() {
        const bool lng = (op & 0xFFFFF0) == 0x0140C0;
        const uint32_t imm = lng ? pword(pc + 1) : (op >> 8) & 0x3F;
        if (lng) words++;
        const uint32_t d = (op >> 3) & 1;
        switch (op & 7) {
        case 0: case 4: case 5: {
            const int64_t sv = lng ? hi24(imm) : int64_t(imm) << 24;
            acc_shifted(x64::RAX, d);
            x64::movabs(a, x64::RCX, uint64_t(sv) << 8);
            arith((op & 7) == 0 ? Alu::add : Alu::sub, d, (op & 7) == 5);
            return true;
        }
        case 2: case 3: case 6:
            load_acc1(d);
            x64::alu(a, (op & 7) == 2 ? Alu::or_ : (op & 7) == 3 ? Alu::xor_ : Alu::and_, x64::ECX, int32_t(imm));
            store_acc1(d);
            flags_logic(false);
            return true;
        default:
            return false;
        }
    }

    bool inc_dec() {
        const uint32_t d = op & 1;
        acc_shifted(x64::RAX, d);
        x64::mov(a, x64::ECX, 256u);                          // 1 << 8
        arith((op & 2) ? Alu::sub : Alu::add, d, false);
        return true;
    }

    // LUA ea,D / LUA (Rn+aa),D.
    bool lua() {
        const uint32_t i = (op >> 8) & 7, dst = op & 7;
        if ((op >> 14) == 0x11 && !reg_ok(op & 0x1F)) return false;
        x64::mov(a, kT[0], rreg(i));
        if ((op >> 14) == 0x11) {
            agu(kT[0], kT[0], i, int((op >> 11) & 3));
        } else {
            const uint32_t raw = (((op >> 11) & 7) << 4) | ((op >> 4) & 0xF);
            agu(kT[0], kT[0], i, 4, int32_t(raw << 25) >> 25);
        }
        if ((op >> 14) == 0x11) reg_write(op & 0x1F, kT[0]);  // any register code ddddd
        else x64::mov(a, core(((op & 8) ? DSP_OFF(n) : DSP_OFF(r)) + int32_t(4 * dst)), kT[0]);
        return true;
    }

    // Jump to `skip` unless condition cc holds.
    void cond_skip(uint32_t cc, int skip) {
        static constexpr uint32_t kReads[8] = {kSrC, kSrN | kSrV, kSrZ, kSrN, kSrZ | kSrU | kSrE, kSrE, 0, kSrZ | kSrN | kSrV};
        fr |= kReads[cc & 7];
        x64::mov(a, x64::EAX, kSr);
        switch (cc & 7) {                                     // EAX != 0: the "set" form (cc | 8) holds
        case 0: x64::and_(a, x64::EAX, int32_t(kSrC)); break;
        case 1: case 7:                                       // N != V (LT), Z || N != V (LE)
            enc::shr(a, x64::EAX, 2);
            x64::alu(a, Alu::xor_, x64::EAX, kSr);
            x64::and_(a, x64::EAX, int32_t(kSrV));
            if ((cc & 7) == 7) {
                x64::mov(a, x64::ECX, kSr);
                x64::and_(a, x64::ECX, int32_t(kSrZ));
                x64::or_(a, x64::EAX, x64::ECX);
            }
            break;
        case 2: x64::and_(a, x64::EAX, int32_t(kSrZ)); break;
        case 3: x64::and_(a, x64::EAX, int32_t(kSrN)); break;
        case 4:                                               // Z || (!U && !E) (NR)
            x64::and_(a, x64::EAX, int32_t(kSrU | kSrE));
            enc::setcc(a, Cond::e, x64::EAX);
            enc::movzx8(a, x64::EAX, x64::EAX);
            x64::mov(a, x64::ECX, kSr);
            x64::and_(a, x64::ECX, int32_t(kSrZ));
            x64::or_(a, x64::EAX, x64::ECX);
            break;
        case 5: x64::and_(a, x64::EAX, int32_t(kSrE)); break;
        default: x64::and_(a, x64::EAX, int32_t(kSrL)); break;
        }
        x64::test(a, x64::EAX, x64::EAX);
        a.jcc((cc & 8) ? Cond::e : Cond::ne, skip);
    }

    // Tcc S1,D1 [S2,D2] / Tcc S2,D2.
    bool tcc() {
        const bool regs_only = (op & 0x010800) == 0x000800;
        const uint32_t jd = (op >> 3) & 0xF, d = jd & 1;
        if (!regs_only && (jd >> 1) != 0 && (jd >> 1) < 4) return false;   // illegal
        const int skip = a.label();
        cond_skip((op >> 12) & 0xF, skip);
        if (!regs_only) {
            static constexpr uint8_t kS[8] = {0, 0, 0, 0, 0, 2, 1, 3};
            if ((jd >> 1) == 0) {
                x64::mov(a, x64::RAX, acc(d ^ 1));
            } else {
                x64::mov(a, x64::EAX, xy(kS[jd >> 1]));
                enc::shl(a, x64::RAX, 40);
                enc::sar(a, x64::RAX, 16);
            }
            x64::mov(a, acc(d), x64::RAX);
        }
        if (regs_only || (op & 0x010000)) {
            x64::mov(a, x64::EAX, rreg((op >> 8) & 7));
            x64::mov(a, rreg(op & 7), x64::EAX);
        }
        a.bind(skip);
        return true;
    }

    // ASL/ASR #n (do_asl_asr with a constant count).
    bool asl_asr_imm() {
        const bool left = op & 0x100;
        const uint32_t src = (op >> 7) & 1, dst = op & 1, n = (op >> 1) & 0x3F;
        if (left && n > 54) return false;                     // (V over all 56 bits: interpreted)
        const uint32_t nn = n > 56 ? 56 : n;
        x64::mov(a, x64::RAX, acc(src));
        bool has_v = false;
        x64::alu(a, Alu::xor_, x64::EDX, x64::EDX);
        if (nn && left) {
            x64::mov(a, x64::RDX, x64::RAX);                  // C: bit 56 - n
            enc::shr(a, x64::RDX, 56 - nn);
            x64::and_(a, x64::EDX, 1);
            x64::mov(a, x64::RCX, x64::RAX);                  // V: the top n+1 bits not all equal
            enc::sar(a, x64::RCX, 55 - nn);
            x64::alu(a, Alu::add, x64::RCX, 1);
            x64::cmp(a, x64::RCX, 1);
            enc::setcc(a, Cond::a, x64::R8d);
            enc::movzx8(a, x64::R8d, x64::R8d);
            has_v = true;
            enc::shl(a, x64::RAX, nn + 8);
            enc::sar(a, x64::RAX, 8);
        } else if (nn) {
            x64::mov(a, x64::RDX, x64::RAX);
            enc::shr(a, x64::RDX, nn - 1);
            x64::and_(a, x64::EDX, 1);
            if (nn == 56) enc::sar(a, x64::RAX, 63); else enc::sar(a, x64::RAX, nn);
        }
        if (left) sat(false, has_v);
        x64::mov(a, acc(dst), x64::RAX);
        flags_arith(kSrC | kSrV | kSrN | kSrZ | kSrE | kSrU, true, has_v);
        return true;
    }

    // LSL/LSR #n.
    bool lsl_lsr_imm() {
        const bool left = !(op & 0x40);
        const uint32_t d = op & 1, n = (op >> 1) & 0x1F;
        load_acc1(d);
        x64::alu(a, Alu::xor_, x64::EDX, x64::EDX);
        if (n > 24) {
            x64::alu(a, Alu::xor_, x64::ECX, x64::ECX);
        } else if (n && left) {
            x64::mov(a, x64::EDX, x64::ECX);
            enc::shr(a, x64::EDX, 24 - n);
            x64::and_(a, x64::EDX, 1);
            enc::shl(a, x64::ECX, n);
            x64::and_(a, x64::ECX, int32_t(kM24));
        } else if (n) {
            x64::mov(a, x64::EDX, x64::ECX);
            enc::shr(a, x64::EDX, n - 1);
            x64::and_(a, x64::EDX, 1);
            enc::shr(a, x64::ECX, n);
        }
        store_acc1(d);
        flags_logic(true);
        return true;
    }

    // ---- Control flow (the last instruction of a block) -------------------------

    // A taken branch's exit, chained.  After JSR's push or RTS's pop
    // (`stacked`): a stack error pending is step_tail's turn (no chaining).
    // RTS exits as kExitEnd: a return to LA + 1 ends the DO loop's pass.
    void branch_exit(uint32_t target, Gpr treg, bool stacked, uint32_t code = kExitBranch) {
        const uint32_t cyc = blk_cycles + uint32_t(int32_t(cycles) + taken_delta);
        if (stacked) {
            const int fault = a.label();
            x64::mov(a, x64::EAX, core(DSP_OFF(exc_pending)));
            x64::test(a, x64::EAX, x64::EAX);
            a.jcc(Cond::ne, fault);
            exit_seq(a, target, cyc, blk_ins + 1, code, epilogue, treg, chain);
            a.bind(fault);
            exit_seq(a, target, cyc, blk_ins + 1, code, epilogue, treg);
            return;
        }
        exit_seq(a, target, cyc, blk_ins + 1, code, epilogue, treg, chain);
    }

    // Taken: to `target` (a constant, or the register `treg`), after JSR's
    // push when `sub`.  Not taken: on to the block's end.
    // A conditional branch forward inside the block: the analysis pass notes
    // the target; the code pass jumps there when the branch is taken.
    bool inside(bool conditional, bool sub, uint32_t target, Gpr treg) {
        if (!conditional || sub || treg.reg != x64::Reg::rsp) return false;
        if (internal >= 0) return true;
        target &= kM24;
        if (!allow_ibr || target <= pc || target >= ibr_limit) return false;
        ibr_target = target;
        return true;
    }

    void transfer(bool conditional, uint32_t cc, bool sub, uint32_t target, Gpr treg = x64::ESP) {
        if (inside(conditional, sub, target, treg)) {
            cycles++;                                         // not taken: +1 (manual A.2.6.3)
            taken_delta = -1;
            cond_skip(cc ^ 8, internal);                      // (the analysis pass: label -1, no code)
            return;
        }
        terminal = true;
        fr |= kCCR;
        const int not_taken = a.label();
        if (conditional) {                                    // not taken: +1 (manual A.2.6.3)
            cycles++;
            taken_delta = -1;
            cond_skip(cc, not_taken);
        }
        if (sub) {
            x64::mov(a, core(DSP_OFF(sr)), kSr);
            x64::mov_imm32(a, core(DSP_OFF(pc)), pc);
            x64::mov(a, kArg0, x64::RBX);
            x64::mov(a, w32(kArg1), (pc + words) & kM24);
            call(reinterpret_cast<const void*>(&h_push));
        }
        if (treg.reg != x64::Reg::rsp) x64::and_(a, treg, int32_t(kM24));
        branch_exit(target & kM24, treg, sub);
        a.bind(not_taken);
    }

    // JMP/JSR/Jcc/JScc ea or xxx.
    bool jmp() {
        const uint32_t top = op >> 16;
        if (top == 0x0A || top == 0x0B) {
            EaR r;
            ea((op >> 8) & 0x3F, kT[0], kT[1], r);
            commit(r);
            if (r.kind != kEaAgu) transfer(op & 0x20, op & 0xF, top & 1, r.value);
            else transfer(op & 0x20, op & 0xF, top & 1, 0, r.ta);
        } else {
            transfer(top & 2, (op >> 12) & 0xF, top & 1, op & 0xFFF);
        }
        return true;
    }

    // Bcc/BScc/BRA/BSR: short, long and Rn forms.
    bool branch() {
        if ((op >> 16) == 0x05) {
            const uint32_t kind = (op >> 10) & 3;
            transfer(!(kind & 2), (op >> 12) & 0xF, !(kind & 1), pc + short_disp(op));
            return true;
        }
        const uint32_t k = (op >> 4) & 0xF;
        if (op & 0x800) {                                     // PC + Rn
            x64::mov(a, kT[0], rreg((op >> 8) & 7));
            x64::alu(a, Alu::add, kT[0], int32_t(pc));
            transfer(!(k & 8), op & 0xF, !(k & 4), 0, kT[0]);
        } else {
            const uint32_t disp = pword(pc + 1);
            words++;
            transfer(!(k & 8), op & 0xF, !(k & 4), pc + disp);
        }
        return true;
    }

    bool rts() {
        terminal = true;
        fr |= kCCR;
        x64::mov_imm32(a, core(DSP_OFF(pc)), pc);
        x64::mov(a, kArg0, x64::RBX);
        call(reinterpret_cast<const void*>(&h_pop));
        x64::mov(a, kT[0], x64::EAX);
        x64::and_(a, kT[0], int32_t(kM24));
        branch_exit(0, kT[0], true, kExitEnd);
        return true;
    }

    // The bit operand of JCLR/JSET/JSCLR/JSSET (jbit) or BRCLR/BRSET/BSCLR/BSSET
    // into kT[2]; false if not compilable.
    bool bit_operand(bool br) {
        const uint32_t top = op >> 16, f = (op >> 8) & 0x3F, space = (op >> 6) & 1;
        EaR r;
        uint32_t reg = 0;
        bool is_reg = false;
        if (br) {
            if (top == 0x04) r = ea_abs(kQqBase + f);
            else if (((op >> 14) & 3) == 2) {
                if (op & 0x80) r = ea_abs(f);
                else { ea(f, kT[0], kT[1], r); commit(r); }
            } else if (op & 0x80) { is_reg = true; reg = f; }
            else r = ea_abs(kPpBase + f);
        } else if (top == 0x01) {
            r = ea_abs(kQqBase + f);
        } else {
            switch ((op >> 14) & 3) {
            case 0: r = ea_abs(f); break;
            case 1: ea(f, kT[0], kT[1], r); commit(r); break;
            case 2: r = ea_abs(kPpBase + f); break;
            default: is_reg = true; reg = f; break;
            }
        }
        if (is_reg && !reg_ok(reg)) return false;
        words++;                                              // the target / displacement
        if (is_reg) reg_read(reg, kT[2]);
        else mem_read(space, r, kT[2]);
        return true;
    }

    bool jbit(bool br) {
        const uint32_t top = op >> 16;
        const bool sub = br ? (top == 0x0D) || (top == 0x04 && (op & 0x80))
                            : top == 0x01 ? (op & 0x4000) != 0 : top == 0x0B;
        // A peripheral bit (pp, qq) is left to the interpreter: what such a
        // read gives may depend on the core's cycles (a DMA list's status),
        // which a block only brings up to date at its end.
        const uint32_t form = (op >> 14) & 3;
        if (br ? top == 0x04 || (form == 3 && !(op & 0x80)) : top == 0x01 || form == 2) return false;
        // Decide before any code: the ea form may update Rn first.
        if (!bit_operand(br)) return false;
        const uint32_t ext = pword(pc + 1);
        // Condition: bit (op & 31) of kT[2] == (op & 0x20 ? 1 : 0).
        cycles++;                                             // not taken: +1 (manual A.2.6.3)
        taken_delta = -1;
        if (inside(true, sub, br ? pc + ext : ext, x64::ESP)) {
            enc::bt(a, kT[2], uint8_t(op & 0x1F));
            a.jcc((op & 0x20) ? Cond::b : Cond::ae, internal);
            return true;
        }
        terminal = true;
        fr |= kCCR;
        const int not_taken = a.label();
        enc::bt(a, kT[2], uint8_t(op & 0x1F));
        a.jcc((op & 0x20) ? Cond::ae : Cond::b, not_taken);
        if (sub) {
            x64::mov(a, core(DSP_OFF(sr)), kSr);
            x64::mov_imm32(a, core(DSP_OFF(pc)), pc);
            x64::mov(a, kArg0, x64::RBX);
            x64::mov(a, w32(kArg1), (pc + words) & kM24);
            call(reinterpret_cast<const void*>(&h_push));
        }
        branch_exit((br ? pc + ext : ext) & kM24, x64::ESP, sub);
        a.bind(not_taken);
        return true;
    }

    // REP #xxx and the one-word instruction after it, as a host loop (the
    // interpreter: two steps, the second running the instruction n times
    // with LC counting, LC as before afterwards).  The instruction must not
    // stop the block (a write that may leave RAM) or end it; its flags are
    // all computed in the loop (each iteration may read the last's).
    bool rep_loop() {
        if (!(op & 0x80) || pc + 1 >= c.psize) return false;   // the #xxx form only
        const uint32_t count = ((op & 0xF) << 8) | ((op >> 8) & 0xFF);
        if (!count) return false;                             // REP 0 (skips): interpreted
        const uint32_t n = count;
        const uint32_t rep_pc = pc, body = pword(pc + 1), rep_op = op;
        if ((body >> 16) == 0x06 || decode(body) == op_loop) return false;   // (no REP of a loop)
        const x64::Mem counter = x64::mem(x64::RSP, 40);
        x64::mov(a, x64::EAX, core(DSP_OFF(lc)));              // the interpreter's rep_saved_lc
        x64::mov(a, core(DSP_OFF(rep_saved_lc)), x64::EAX);
        x64::mov_imm32(a, counter, n);
        const int top = a.label();
        a.bind(top);
        const uint32_t live_out = live, need_out = stash_need;
        pc = rep_pc + 1;
        op = body;
        words = 1;
        cycles = timing(body);
        live = kCCR;
        stash_need = 0;
        const bool allow = allow_ibr;
        allow_ibr = false;
        const bool ok = gen() && !ibr_target;
        allow_ibr = allow;
        const uint32_t body_cycles = cycles;
        const bool fit = ok && words == 1 && !terminal && !exit_capable;
        live = live_out;
        stash_need = need_out;
        pc = rep_pc;
        if (!fit) return false;
        x64::alu_dword(a, Alu::sub, counter, 1);
        a.jcc(Cond::ne, top);
        words = 2;
        cycles = timing(rep_op) + n * body_cycles;            // REP (Table A-1); then n x the instruction
        tail_cycles = n * body_cycles;
        ins_count = 1 + n;
        rep_inner = true;
        prod_kind = kProdEager;                               // (computed in the loop)
        return true;
    }

    // DO/DOR #xxx or S (a register): start the loop, go on in its body.
    bool do_loop() {
        const uint32_t kind = (op >> 4) & 3;                  // 0 DO, 1 DOR, 2 REP
        if (kind == 2) return rep_loop();
        if (kind > 1) return false;
        const bool by_imm = op & 0x80;
        if (!by_imm && ((op >> 14) & 3) != 3) return false;   // the memory forms: interpreted
        const uint32_t reg = (op >> 8) & 0x3F;
        if (!by_imm && !reg_ok(reg)) return false;
        terminal = true;
        fr |= kCCR;
        const uint32_t ext = pword(pc + 1);
        words++;
        if (by_imm && !(((op & 0xF) << 8) | ((op >> 8) & 0xFF))) return false;   // DO #0: interpreted
        if (by_imm) x64::mov(a, kT[0], ((op & 0xF) << 8) | ((op >> 8) & 0xFF));
        else reg_read(reg, kT[0]);
        int annul = -1;
        x64::mov(a, core(DSP_OFF(sr)), kSr);
        x64::mov_imm32(a, core(DSP_OFF(pc)), pc);
        x64::mov(a, kArg0, x64::RBX);
        x64::mov(a, w32(kArg1), kT[0]);
        x64::mov(a, w32(kArg2), (kind ? pc + ext : ext) & kM24);
        x64::mov(a, w32(kArg3), (pc + 2) & kM24);
        call(reinterpret_cast<const void*>(&h_do));
        x64::mov(a, kSr, core(DSP_OFF(sr)));
        // A stack overflow (exception pending): step_tail's turn.
        const int fault = a.label();
        x64::mov(a, x64::EAX, core(DSP_OFF(exc_pending)));
        x64::test(a, x64::EAX, x64::EAX);
        a.jcc(Cond::ne, fault);
        if (!by_imm) {                                        // a register count of 0 annuls
            annul = a.label();
            x64::mov(a, x64::EAX, kT[0]);
            x64::and_(a, x64::EAX, int32_t(kM24));
            a.jcc(Cond::e, annul);
        }
        exit_seq(a, (pc + 2) & kM24, blk_cycles + cycles, blk_ins + 1, kExitEnd, epilogue, x64::ESP, chain);
        a.bind(fault);
        exit_seq(a, (pc + 2) & kM24, blk_cycles + cycles, blk_ins + 1, kExitEnd, epilogue);
        if (annul >= 0) {                                     // count 0: h_do went on at LA+1
            a.bind(annul);
            exit_seq(a, ((kind ? pc + ext : ext) + 1) & kM24, blk_cycles + cycles, blk_ins + 1, kExitEnd, epilogue);
        }
        return true;
    }

    bool nonparallel() {
        const Handler h = decode(op);
        if (h == op_jmp) return jmp();
        if (h == op_loop) return do_loop();
        if (h == op_branch) return branch();
        if (h == op_rts) return rts();
        if (h == op_jbit) return jbit(false);
        if (h == op_brbit) return jbit(true);
        if (h == op_nop) return op == 0;
        if (h == op_move_short_disp) return move_disp(false);
        if (h == op_move_long_disp) return move_disp(true);
        if (h == op_alu_imm) return alu_imm();
        if (h == op_inc_dec) return inc_dec();
        if (h == op_lua) return lua();
        if (h == op_tcc) return tcc();
        if (h == op_asl_asr_imm) return asl_asr_imm();
        if (h == op_lsl_lsr_imm) return lsl_lsr_imm();
        return false;
    }

    // ---- One instruction ----------------------------------------------------------

    // Code for the instruction at pc; false if it is left to the interpreter.
    bool gen() {
        if (op >= 0x100000) {
            if (!alu_ok(op & 0xFF)) return false;
            if (op & 0x800000) return par_xy();
            if (op & 0x400000) {
                if (((op >> 20) & 3) == 0 && !(op & 0x40000)) return par_long();
                return par_mem();
            }
            if (op & 0x200000) {
                if ((op & 0x1C0000) != 0) return par_imm();
                if ((op & 0xFFFF00) == 0x200000) { alu(op); return true; }
                if ((op & 0xFFE000) == 0x204000) return par_update();
                if ((op & 0xFFE000) == 0x202000) return false;        // IFcc: interpreted
                return par_reg();
            }
            return par_xr_ry();
        }
        if ((op & 0xFE4000) == 0x080000) return alu_ok(op & 0xFF) && par_class2();
        return nonparallel();
    }
};

// ---- Block management -------------------------------------------------------------

void drop_block(JitCache& j, uint32_t s) { j.blocks[s].fn = nullptr; j.chain[s] = nullptr; }

void flush_all(JitCache& j) {
    for (Block& b : j.blocks) b.fn = nullptr;
    for (void*& e : j.chain) e = nullptr;
    j.code_used = 0;
}

void apply_invalidation(JitCache& j) {
    const uint32_t lo = j.inval_lo, hi = std::min<uint32_t>(j.inval_hi, Core::kMaxP - 1);
    j.inval_lo = ~0u;
    j.inval_hi = 0;
    if (lo > hi) return;
    for (uint32_t s = lo >= kMaxWords - 1 ? lo - (kMaxWords - 1) : 0; s <= hi; ++s)
        if (j.blocks[s].fn && j.blocks[s].end > lo) drop_block(j, s);
    for (uint32_t s = lo ? lo - 1 : 0; s <= hi; ++s) {
        j.nojit[s] = 0;
        j.fails[s] = 0;
        j.cap[s] = 0;
    }
}


constexpr Gpr kSaved[8] = {x64::RBX, x64::RBP, x64::RSI, x64::RDI, x64::R12, x64::R13, x64::R14, x64::R15};

// Compile the block at `start` into j.blocks[start] (left empty if the
// first instruction is not compilable).
void compile(JitCache& j, Core& c, uint32_t start) {
    Block& b = j.blocks[start];
    b.fn = nullptr;
    if (j.code_failed) return;
    if (!j.code) {
        j.code = static_cast<uint8_t*>(platform::alloc_exec(kCodeBytes));
        if (!j.code) {
            j.code_failed = true;
            xlog::print(xlog::Level::warning, "[%s] DSP JIT: no executable memory, interpreting\n", c.name);
            return;
        }
    }
    const uint32_t cap = j.cap[start] ? j.cap[start] : kMaxWords;
    const uint32_t limit = std::min(c.psize, start + cap);

    // Pass 1: which instructions, their flags and exits.
    Asm& a = j.as;
    a.reset(true);
    Gen g(a, c);
    g.generic_m = j.fails[start] >= 2;   // (Mn changed under this start before: no exact Mn)
    g.allow_ibr = true;
    g.ibr_limit = limit;
    InsInfo ins[kMaxWords];
    uint32_t n = 0;
    for (uint32_t pc = start; pc < limit && n < kMaxWords;) {
        g.begin(pc);
        if (!g.gen() || pc + g.words > limit) break;
        ins[n++] = {pc, g.words, g.cycles, g.fw, g.fr, g.exit_capable, g.prod_kind, g.prod_has_v,
                    g.ins_count, g.tail_cycles ? g.tail_cycles : g.cycles, g.rep_inner,
                    g.ibr_target, g.taken_delta, g.terminal};
        pc += g.words;
        if (g.terminal) break;
    }
    if (n == 0) return;

    // The paths through the block: a tree of nodes (an instruction on one
    // path from the start; a branch inside the block has two successors, so
    // the instructions after its target get a node, and code, per path).
    // Each node knows the path to it: the flags each exit wants come from
    // the producers on that path, the cycles and instructions before it are
    // constants.  A branch whose target is not an instruction of the block
    // (or past the node limit) ends the block there, as an exit.
    constexpr uint32_t kMaxNodes = 64;                       // (one stack slot each)
    struct Node { uint32_t i; int parent, fall, taken; bool via_taken; };
    Node nodes[kMaxNodes];
    uint32_t nn = 0;
    auto index_of = [&](uint32_t pc) -> int {
        for (uint32_t k = 0; k < n; ++k) if (ins[k].pc == pc) return int(k);
        return -1;
    };
    auto end_at = [&](uint32_t k) {                          // the branch at k exits instead
        n = k + 1;
        ins[k].ibr = 0;
        ins[k].terminal = true;
        ins[k].fr |= kCCR;
    };
    for (bool again = true; again;) {
        again = false;
        for (uint32_t k = 0; k < n; ++k)
            if (ins[k].ibr && index_of(ins[k].ibr) <= int(k)) { end_at(k); again = true; break; }
        if (again) continue;
        // Pre-order, the fall-through successor next: code in node order.
        nn = 0;
        bool full = false;
        struct Todo { uint32_t i; int parent; bool taken; };
        Todo stack[kMaxNodes * 2];
        uint32_t sp = 0;
        stack[sp++] = {0, -1, false};
        while (sp && !full) {
            const Todo t = stack[--sp];
            for (uint32_t i = t.i, first = 1; ; ++i, first = 0) {
                if (nn == kMaxNodes) { full = true; break; }
                const int k = int(nn++);
                const int parent = first ? t.parent : k - 1;
                nodes[k] = {i, parent, -1, -1, first && t.taken};
                if (parent >= 0) { if (nodes[k].via_taken) nodes[parent].taken = k; else nodes[parent].fall = k; }
                if (i + 1 >= n || ins[i].terminal) break;
                if (ins[i].ibr) {
                    if (sp == kMaxNodes * 2) { full = true; break; }
                    stack[sp++] = {uint32_t(index_of(ins[i].ibr)), k, true};
                }
            }
        }
        if (full) {                                          // too many: the last branch exits
            for (uint32_t k = n; k-- > 0;) if (ins[k].ibr) { end_at(k); break; }
            again = true;
        }
    }
    auto leaf = [&](uint32_t k) { return nodes[k].fall < 0; };

    // Per node: cycles and instructions before it on its path.
    uint32_t cyc_before[kMaxNodes], ins_before[kMaxNodes], written_before[kMaxNodes];
    uint64_t cbl_max = 0;                                    // most cycles before a path's last interpreter step
    for (uint32_t k = 0; k < nn; ++k) {
        const int p = nodes[k].parent;
        if (p < 0) { cyc_before[k] = 0; ins_before[k] = 0; written_before[k] = 0; }
        else {
            const InsInfo& pi = ins[nodes[p].i];
            cyc_before[k] = cyc_before[p] + uint32_t(int32_t(pi.cycles) + (nodes[k].via_taken ? pi.taken_delta : 0));
            ins_before[k] = ins_before[p] + pi.ins;
            written_before[k] = written_before[p] | pi.fw;
        }
        if (leaf(k)) {
            const InsInfo& li = ins[nodes[k].i];
            const uint64_t total = uint64_t(cyc_before[k]) + li.cycles;
            if (total > 0x3FFFFFFF) return;
            cbl_max = std::max<uint64_t>(cbl_max, total - li.tail);
        }
    }
    const uint32_t cycles_before_last = (uint32_t)cbl_max;

    // Liveness of the flags in the main path: what later instructions read,
    // and at the end what the block reads before writing (an in-block DO
    // loop iteration).  Exits get the rest from the deferred values.  Flags
    // without a deferred form are computed in the main path.
    // (Flags an exit wants before their producer in the block: live at the
    // end too, for the next iteration's exits.)
    uint32_t live_after[kMaxNodes] = {}, live_before[kMaxNodes] = {};
    uint32_t exposed = 0;
    for (uint32_t k = 0; k < nn; ++k)
        if (ins[nodes[k].i].exit_capable) exposed |= kCCR & ~written_before[k];
    uint32_t live_in = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t k = nn; k-- > 0;) {
            const InsInfo& in = ins[nodes[k].i];
            uint32_t live = leaf(k) ? live_in | exposed
                                    : live_before[nodes[k].fall] | (nodes[k].taken >= 0 ? live_before[nodes[k].taken] : 0u);
            if (in.prod_kind != kProdArith && in.prod_kind != kProdLogic) live |= in.fw;
            live_after[k] = live;
            live_before[k] = (live & ~in.fw) | in.fr;
        }
        live_in = live_before[0];
    }
    // Per exit (before each exit-capable instruction, and the ends), the
    // flags whose last producer on the path did not compute them.  `last`:
    // the node run last before the exit (-1: none).
    uint32_t stash_need[kMaxNodes] = {};
    struct Defer { uint32_t prod, flags; };
    auto deferred = [&](int last, Defer* out) {
        uint32_t k = 0, left = kCCR;
        for (int p = last; p >= 0 && left; p = nodes[p].parent) {
            const uint32_t w = ins[nodes[p].i].fw & left;
            if (!w) continue;
            left &= ~w;
            const uint32_t miss = w & ~live_after[p];
            if (miss) out[k++] = {uint32_t(p), miss};
        }
        return k;
    };
    for (uint32_t k = 0; k < nn; ++k) {
        int last = -2;
        if (ins[nodes[k].i].exit_capable) last = nodes[k].parent;
        Defer d[8];
        if (last != -2)
            for (uint32_t q = 0, m = deferred(last, d); q < m; ++q) stash_need[d[q].prod] |= d[q].flags;
        if (leaf(k))
            for (uint32_t q = 0, m = deferred(int(k), d); q < m; ++q) stash_need[d[q].prod] |= d[q].flags;
    }

    // Pass 2: code.
    const uint8_t agu_used = g.agu_used;
    const bool mode_used = g.mode_used;
    const bool sat_used = g.sat_used;
    a.reset(false);
    Gen e(a, c);
    e.generic_m = g.generic_m;
    // The flags deferred at an exit after node `last`.
    auto materialize = [&](int last) {
        Defer d[8];
        const uint32_t k = deferred(last, d);
        for (uint32_t q = 0; q < k; ++q) {
            const InsInfo& pi = ins[nodes[d[q].prod].i];
            e.slot = d[q].prod;
            if (pi.prod_kind == kProdArith) {
                x64::mov(a, x64::RAX, e.stash(0));
                const bool hc = d[q].flags & kSrC;
                if (hc) x64::mov(a, x64::EDX, e.stash(8));
                if (pi.prod_has_v) x64::mov(a, x64::R8d, e.stash(12));
                e.flags_arith_bits(d[q].flags, hc, pi.prod_has_v);
            } else {
                x64::mov(a, x64::ECX, e.stash(0));
                if (d[q].flags & kSrC) x64::mov(a, x64::EDX, e.stash(8));
                e.flags_logic_bits(d[q].flags);
            }
        }
    };
    const int epilogue = a.label(), epilogue_nosr = a.label(), guard_fail = a.label();
    for (Gpr r : kSaved) x64::push(a, r);
    x64::alu(a, Alu::sub, x64::RSP, kFrame);
    x64::mov(a, x64::RBX, kArg0);
    x64::mov(a, x64::mem(x64::RSP, 32), kArg1);               // cycles left
    // Chained exits enter here (same frame).  What jit_run checks before a
    // block: not over the end of the DO loop, the budget; then the guards.
    const int chain_entry = a.label(), stop = a.label();
    a.bind(chain_entry);
    x64::mov_imm32(a, kLoopMark, 0);
    uint64_t bounds = 0;
    for (uint32_t i = 0; i < n; ++i) {
        if (i) bounds |= 1ull << (ins[i].pc - start);
        if (ins[i].inner) bounds |= 1ull << (ins[i].pc + 1 - start);   // (inside a REP pair)
    }
    const uint32_t blen = ins[n - 1].pc + ins[n - 1].words - start;
    if (bounds) {
        const int no_loop = a.label();
        x64::mov(a, x64::EAX, Gen::core(DSP_OFF(sr)));
        x64::and_(a, x64::EAX, int32_t(kSrLF));
        a.jcc(Cond::e, no_loop);
        x64::mov(a, x64::EAX, Gen::core(DSP_OFF(la)));        // off = LA + 1 - start, 0 < off < length
        x64::alu(a, Alu::add, x64::EAX, 1);
        x64::and_(a, x64::EAX, int32_t(kMask24));
        x64::alu(a, Alu::sub, x64::EAX, int32_t(start));
        x64::mov(a, x64::ECX, x64::EAX);
        x64::alu(a, Alu::sub, x64::ECX, 1);
        x64::cmp(a, x64::ECX, int32_t(blen - 1));
        a.jcc(Cond::ae, no_loop);
        x64::movabs(a, x64::RCX, bounds);
        enc::op2(a, true, 0xA3, x64::RAX.code(), x64::RCX.code());   // BT RCX, RAX
        a.jcc(Cond::b, stop);
        a.bind(no_loop);
    }
    x64::mov(a, x64::RAX, x64::mem(x64::RSP, 32));
    x64::cmp(a, x64::RAX, int32_t(cycles_before_last));
    a.jcc(Cond::be, stop);
    if (mode_used || sat_used) {
        const uint32_t mask = (mode_used ? kSrS0 | kSrS1 | kSrRM : 0u) | (sat_used ? kSrSM : 0u);
        x64::mov(a, x64::EAX, Gen::core(DSP_OFF(sr)));
        x64::and_(a, x64::EAX, int32_t(mask));
        x64::cmp(a, x64::EAX, int32_t(c.sr & mask));
        a.jcc(Cond::ne, guard_fail);
    }
    for (uint32_t i = 0; i < 8; ++i) {
        if (!((agu_used >> i) & 1)) continue;
        x64::mov(a, x64::EAX, Gen::core(DSP_OFF(m) + int32_t(4 * i)));
        if (e.exact_m(i)) {                                   // exactly this Mn
            x64::and_(a, x64::EAX, int32_t(kM24));
            x64::cmp(a, x64::EAX, int32_t(c.m[i] & kM24));
            a.jcc(Cond::ne, guard_fail);
            continue;
        }
        x64::and_(a, x64::EAX, int32_t(kM24));
        x64::cmp(a, x64::EAX, int32_t(kM24));
        a.jcc(e.linear(i) ? Cond::ne : Cond::e, guard_fail);
    }
    x64::mov(a, kSr, Gen::core(DSP_OFF(sr)));
    const int body = a.label();
    a.bind(body);

    struct Side { int label; uint32_t pc, cycles, ins; int last; };
    Side sides[kMaxNodes];
    uint32_t nsides = 0;
    const uint32_t end = ins[n - 1].pc + ins[n - 1].words;
    int node_label[kMaxNodes];
    for (uint32_t k = 0; k < nn; ++k) node_label[k] = a.label();

    // The end of the current DO loop (LF, LA + 1 here) after a path's last
    // node: step_tail's work in the block.  Another iteration jumps back to
    // the loop start (within this block when it starts there and the next
    // iteration, by any path, fits the budget, else through the chain
    // table); after the last, the loop's stack entry is popped (when the
    // stack holds it: else the interpreter's turn).
    auto dec_lc = [&] {                                       // LC - 1 (a DO FOREVER pass)
        x64::mov(a, x64::ECX, Gen::core(DSP_OFF(lc)));
        x64::alu(a, Alu::sub, x64::ECX, 1);
        x64::and_(a, x64::ECX, int32_t(kMask24));
        x64::mov(a, Gen::core(DSP_OFF(lc)), x64::ECX);
    };
    auto emit_end = [&](uint32_t lf) {
        const InsInfo& li = ins[nodes[lf].i];
        const uint32_t cycles = cyc_before[lf] + li.cycles;      // this path's
        const uint32_t ntotal = ins_before[lf] + li.ins;
        const uint64_t next = uint64_t(cycles) + cbl_max;        // left > this + the next's before its last
        // Another iteration of this block itself: the main-path flags suffice.
        // The loop state the first check finds (LF, LA, the loop start on the
        // stack, FV) holds for the whole block run: no compiled instruction
        // changes it, and control flow that does leaves the block.  So after a
        // first full check (kLoopMark set), further iterations check only the
        // budget and count LC.
        if (next < 0x7FFFFFFF) {
            const int no = a.label(), fv = a.label(), full = a.label(), again = a.label();
            x64::alu_dword(a, Alu::cmp, kLoopMark, 0);
            a.jcc(Cond::e, full);
            x64::mov(a, x64::RAX, x64::mem(x64::RSP, 32));
            x64::cmp(a, x64::RAX, int32_t(next));
            a.jcc(Cond::be, no);
            x64::mov(a, x64::ECX, Gen::core(DSP_OFF(lc)));
            x64::alu(a, Alu::sub, x64::ECX, 1);
            x64::and_(a, x64::ECX, int32_t(kMask24));
            a.jcc(Cond::e, no);                                   // the last iteration
            x64::mov(a, Gen::core(DSP_OFF(lc)), x64::ECX);
            a.jmp(again);
            a.bind(full);
            x64::mov(a, x64::EAX, kSr);
            x64::and_(a, x64::EAX, int32_t(kSrLF));
            a.jcc(Cond::e, no);
            x64::mov(a, x64::EAX, Gen::core(DSP_OFF(la)));
            x64::alu(a, Alu::add, x64::EAX, 1);
            x64::and_(a, x64::EAX, int32_t(kMask24));
            x64::cmp(a, x64::EAX, int32_t(end));
            a.jcc(Cond::ne, no);
            x64::mov(a, x64::EDX, Gen::core(DSP_OFF(sp)));
            x64::and_(a, x64::EDX, 0xF);
            x64::mov(a, x64::EAX, x64::mem(x64::RBX, x64::RDX, 4, DSP_OFF(ssh)));
            x64::cmp(a, x64::EAX, int32_t(start));
            a.jcc(Cond::ne, no);
            x64::mov(a, x64::RAX, x64::mem(x64::RSP, 32));
            x64::cmp(a, x64::RAX, int32_t(next));
            a.jcc(Cond::be, no);
            const int fv_count = a.label();
            enc::bt(a, kSr, 16);                                  // FV: counts, no test
            a.jcc(Cond::b, fv_count);
            x64::mov(a, x64::ECX, Gen::core(DSP_OFF(lc)));
            x64::alu(a, Alu::sub, x64::ECX, 1);
            x64::and_(a, x64::ECX, int32_t(kMask24));
            a.jcc(Cond::e, no);                                   // the last iteration
            x64::mov(a, Gen::core(DSP_OFF(lc)), x64::ECX);
            x64::mov_imm32(a, kLoopMark, 1);                      // (FV clear: LC counts each time)
            a.bind(again);
            a.bind(fv);
            x64::alu(a, Alu::sub, x64::RAX, int32_t(cycles));
            x64::mov(a, x64::mem(x64::RSP, 32), x64::RAX);
            enc::add_m64(a, Gen::core(DSP_OFF(cycles)), int32_t(cycles));
            enc::add_m64(a, Gen::core(DSP_OFF(instructions)), int32_t(ntotal));
            a.jmp(body);
            a.bind(fv_count);
            dec_lc();
            a.jmp(fv);
            a.bind(no);
        }
        materialize(int(lf));
        const int plain = a.label(), back = a.label(), to_cpp = a.label(), other = a.label();
        x64::mov(a, x64::EAX, kSr);
        x64::and_(a, x64::EAX, int32_t(kSrLF));
        a.jcc(Cond::e, plain);
        x64::mov(a, x64::EAX, Gen::core(DSP_OFF(la)));
        x64::alu(a, Alu::add, x64::EAX, 1);
        x64::and_(a, x64::EAX, int32_t(kMask24));
        x64::cmp(a, x64::EAX, int32_t(end));
        a.jcc(Cond::ne, plain);
        x64::mov(a, x64::EDX, Gen::core(DSP_OFF(sp)));
        x64::and_(a, x64::EDX, 0xF);                          // EDX = stack pointer
        x64::mov(a, kT[0], x64::mem(x64::RBX, x64::RDX, 4, DSP_OFF(ssh)));   // loop start
        const int fv_count = a.label();
        enc::bt(a, kSr, 16);                                  // FV: counts, no test
        a.jcc(Cond::b, fv_count);
        x64::mov(a, x64::ECX, Gen::core(DSP_OFF(lc)));
        x64::alu(a, Alu::sub, x64::ECX, 1);
        x64::and_(a, x64::ECX, int32_t(kMask24));
        const int last_iter = a.label();
        a.jcc(Cond::e, last_iter);
        x64::mov(a, Gen::core(DSP_OFF(lc)), x64::ECX);
        a.bind(back);
        x64::cmp(a, kT[0], int32_t(start));                   // this block again?
        a.jcc(Cond::ne, other);
        if (next < 0x7FFFFFFF) {
            x64::mov(a, x64::RAX, x64::mem(x64::RSP, 32));
            x64::cmp(a, x64::RAX, int32_t(next));
            a.jcc(Cond::be, other);
            x64::alu(a, Alu::sub, x64::RAX, int32_t(cycles));
            x64::mov(a, x64::mem(x64::RSP, 32), x64::RAX);
            enc::add_m64(a, Gen::core(DSP_OFF(cycles)), int32_t(cycles));
            enc::add_m64(a, Gen::core(DSP_OFF(instructions)), int32_t(ntotal));
            a.jmp(body);
        }
        a.bind(other);                                        // as after a jump to the start
        x64::and_(a, kT[0], int32_t(kMask24));
        exit_seq(a, 0, cycles, ntotal, kExitBranch, epilogue, kT[0], j.chain);
        a.bind(fv_count);
        dec_lc();
        a.jmp(back);
        a.bind(last_iter);                                    // end_loop: two stack entries
        x64::cmp(a, x64::EDX, 2);
        a.jcc(Cond::b, to_cpp);
        x64::mov(a, Gen::core(DSP_OFF(lc)), x64::ECX);        // (0; the pop below replaces it)
        x64::mov(a, x64::EAX, x64::mem(x64::RBX, x64::RDX, 4, DSP_OFF(ssl)));   // SR's LF/FV back
        x64::and_(a, x64::EAX, int32_t(kSrLF | kSrFV));
        x64::alu(a, Alu::and_, kSr, int32_t(~(kSrLF | kSrFV)));
        x64::or_(a, kSr, x64::EAX);
        x64::mov(a, x64::EAX, x64::mem(x64::RBX, x64::RDX, 4, DSP_OFF(ssh) - 4));   // LA, LC
        x64::mov(a, Gen::core(DSP_OFF(la)), x64::EAX);
        x64::mov(a, x64::EAX, x64::mem(x64::RBX, x64::RDX, 4, DSP_OFF(ssl) - 4));
        x64::mov(a, Gen::core(DSP_OFF(lc)), x64::EAX);
        x64::alu(a, Alu::sub, x64::EDX, 2);
        x64::mov(a, x64::EAX, Gen::core(DSP_OFF(sp)));
        x64::and_(a, x64::EAX, int32_t(~0xFu));
        x64::or_(a, x64::EAX, x64::EDX);
        x64::mov(a, Gen::core(DSP_OFF(sp)), x64::EAX);
        x64::mov(a, x64::EAX, Gen::core(DSP_OFF(sc)));         // SC: two pops
        x64::alu(a, Alu::sub, x64::EAX, 2);
        x64::and_(a, x64::EAX, 0x1F);
        x64::mov(a, Gen::core(DSP_OFF(sc)), x64::EAX);
        // An enclosing loop ending here too goes on past LA without its end
        // check (step_tail: one loop end per instruction): leave as a branch.
        exit_seq(a, end, cycles, ntotal, kExitBranch, epilogue, x64::ESP, j.chain);
        a.bind(to_cpp);
        exit_seq(a, end, cycles, ntotal, kExitEnd, epilogue);
        a.bind(plain);
        exit_seq(a, end, cycles, ntotal, kExitEnd, epilogue, x64::ESP, j.chain);
    };

    for (uint32_t k = 0; k < nn; ++k) {
        const InsInfo& in = ins[nodes[k].i];
        a.bind(node_label[k]);
        e.begin(in.pc);
        e.live = live_after[k];
        e.stash_need = stash_need[k];
        e.slot = k;
        e.blk_cycles = cyc_before[k];
        e.blk_ins = ins_before[k];
        e.epilogue = epilogue;
        e.chain = j.chain;
        e.internal = nodes[k].taken >= 0 ? node_label[nodes[k].taken] : -1;
        if (in.exit_capable) {
            sides[nsides] = {a.label(), in.pc, cyc_before[k], ins_before[k], nodes[k].parent};
            e.side_exit = sides[nsides++].label;
        }
        e.gen();
        if (leaf(k)) emit_end(k);
    }

    a.cur = 1;
    for (uint32_t k = 0; k < nsides; ++k) {
        a.bind(sides[k].label);
        materialize(sides[k].last);
        exit_seq(a, sides[k].pc, sides[k].cycles, sides[k].ins, kExitSide, epilogue);
    }
    a.bind(stop);                                             // the interpreter goes on here
    x64::mov(a, x64::EAX, kExitSide);
    a.jmp(epilogue_nosr);
    a.bind(guard_fail);
    x64::mov(a, x64::EAX, kExitGuard);
    a.jmp(epilogue_nosr);
    a.bind(epilogue);
    x64::mov(a, Gen::core(DSP_OFF(sr)), kSr);
    a.bind(epilogue_nosr);
    x64::alu(a, Alu::add, x64::RSP, kFrame);
    for (int k = 7; k >= 0; --k) x64::pop(a, kSaved[k]);
    x64::ret(a);
    a.cur = 0;

    const size_t size = a.size();
    size_t at = (j.code_used + 15) & ~size_t(15);
    if (at + size > kCodeBytes) {                             // full: start over
        flush_all(j);
        at = 0;
    }
    a.finish(j.code + at);
    j.code_used = at + size;
    // XERMU_DSP_JIT_DUMP=<dir>: each block's code to <dir>/<start>.bin (debugging).
    if (const char* dir = std::getenv("XERMU_DSP_JIT_DUMP")) {
        char path[512];
        snprintf(path, sizeof path, "%s/%04X.bin", dir, start);
        if (FILE* f = fopen(path, "wb")) { fwrite(j.code + at, 1, size, f); fclose(f); }
    }

    if (j.stats) { j.stats->compiles++; j.stats->bytes += size; }
    b.fn = reinterpret_cast<BlockFn>(j.code + at);
    j.chain[start] = j.code + at + a.lbls[chain_entry].pos;
    b.end = end;
    b.cycles_before_last = cycles_before_last;
    b.bounds = bounds;
}

} // namespace

bool jit_enabled() {
    static const bool on = [] {
        const char* v = std::getenv("XERMU_DSP_JIT");
        return !(v && v[0] == '0' && v[1] == 0);
    }();
    return on;
}

JitShared* jit_attach(Core& c) {
    if (!c.jit.p) {
        JitCache* j = new JitCache();
        if (stats_wanted()) j->stats = new JitCache::Stats();
        j->stats_core = &c;
        c.jit.p = j;
    }
    return c.jit.p;
}

void jit_destroy(JitShared* p) {
    JitCache* j = static_cast<JitCache*>(p);
    if (JitCache::Stats* st = j->stats) {
        const Core& c = *j->stats_core;
        xlog::print(xlog::Level::info,
                    "[%s] DSP JIT: %llu block runs, %llu instructions (%.1f per run), %llu side exits, "
                    "%llu guard failures, %llu compiles (%llu bytes)\n", c.name,
                    (unsigned long long)st->runs, (unsigned long long)st->ins,
                    st->runs ? (double)st->ins / (double)st->runs : 0.0, (unsigned long long)st->side,
                    (unsigned long long)st->guard, (unsigned long long)st->compiles, (unsigned long long)st->bytes);
        for (int k = 0; k < 24; ++k) {                    // the most frequent block ends
            uint32_t best = 0;
            for (uint32_t a = 1; a < Core::kMaxP; ++a) if (st->ends[a] > st->ends[best]) best = a;
            if (!st->ends[best]) break;
            xlog::print(xlog::Level::info, "  stop before P:%04X %06X: %llu\n", best, c.pmem[best],
                        (unsigned long long)st->ends[best]);
            st->ends[best] = 0;
        }
        delete st;
    }
    if (j->code) platform::free_exec(j->code, kCodeBytes);
    delete j;
}

// The blocks are generated code, without the function-type signature
// clang's -fsanitize=function (in -fsanitize=undefined since clang 17)
// reads in front of an indirect call's target: not checked here.
#if defined(__clang__)
__attribute__((no_sanitize("function")))
#endif
bool jit_run(Core& c, uint64_t cycles_left) {
    JitCache& j = *static_cast<JitCache*>(c.jit.p);
    if (j.inval_lo <= j.inval_hi) apply_invalidation(j);
    const uint32_t pc = c.pc;
    if (pc >= c.psize || c.rep_count || c.exc_pending || c.fast_irq) return false;
    // (Only interpreted instructions (ANDI/ORI, MOVEC, RTI, bit operations
    // on SR) change SR's mode bits, so they hold for a whole block.)
    Block& b = j.blocks[pc];
    if (!b.fn) {
        compile(j, c, pc);
        if (!b.fn) { j.nojit[pc] = 1; return false; }
    }
    if (c.sr & kSrLF) {
        // The current DO loop ends inside the block: one that ends there.
        const uint32_t off = ((c.la + 1) & kMask24) - pc;
        if (off - 1 < b.end - pc - 1 && ((b.bounds >> off) & 1)) {
            j.cap[pc] = uint8_t(off);
            compile(j, c, pc);
            if (!b.fn) { j.nojit[pc] = 1; return false; }
        }
    }
    if (b.cycles_before_last >= cycles_left) return false;
    if (JitCache::Stats* st = j.stats) {
        const uint64_t i0 = c.instructions;
        const uint32_t r = b.fn(&c, cycles_left);
        st->runs++;
        st->ins += c.instructions - i0;
        if (r == kExitSide) st->side++;
        if (r == kExitGuard) st->guard++;
        else if (c.pc < Core::kMaxP) st->ends[c.pc]++;
        if (r == kExitEnd || r == kExitBranch) { c.branched = r == kExitBranch; step_tail(c); return true; }
        if (r == kExitGuard) { const uint32_t at = c.pc; drop_block(j, at); if (++j.fails[at] >= kMaxRecompiles) j.nojit[at] = 1; }
        return false;
    }
    switch (b.fn(&c, cycles_left)) {
    case kExitEnd:
        c.branched = false;
        step_tail(c);
        return true;
    case kExitBranch:                                         // a taken jump: no DO-loop end
        c.branched = true;
        step_tail(c);
        return true;
    case kExitGuard: {                                        // modes changed: recompile next time
        const uint32_t at = c.pc;                             // (a chained block's, maybe)
        drop_block(j, at);
        if (++j.fails[at] >= kMaxRecompiles) j.nojit[at] = 1;
        return false;
    }
    default:                                                  // stopped before an instruction
        return false;
    }
}

#endif // XERMU_DSP_JIT_X64

} // namespace chip::dsp563xx
