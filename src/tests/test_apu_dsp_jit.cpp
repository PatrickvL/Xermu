// ---------------------------------------------------------------------------
// test_apu_dsp_jit.cpp — Differential test of the MCPX APU DSP JIT.
//
// Random DSP56300 programs run on two copies of a randomised core: one on
// the interpreter alone, one through the JIT (compiled blocks, the
// interpreter for the rest), each for the same cycle budget.  Afterwards
// the whole core state must match: memories, registers, flags, stack, loop
// state, cycle and instruction counts, and the sequence of peripheral
// accesses.
//
// Programs mix random parallel-move instructions (every class, every ALU
// operation), non-parallel instructions that do not change control flow
// (some of them change the scaling mode or a modifier register, which the
// compiled code is specialised on), DO loops (nested) and REP.  Address
// registers point into X:/Y: RAM, sometimes at the peripherals or beyond
// RAM; modifiers are linear, modulo, reverse-carry or multiple-wrap.  A
// second run after rewriting a P word checks that compiled blocks follow
// P-memory writes.
//
//   test_apu_dsp_jit [cases] [seed] [case]
// With a case number, only that case runs, with the cores' diagnostics.
// ---------------------------------------------------------------------------

#include "systems/microsoft/xbox/apu_dsp.hpp"
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

using namespace systems::xbox;
using namespace systems::xbox::dsp56k;

namespace {

// Peripheral accesses, recorded per core.  Reads return a value that depends
// on how many reads came before, so their number and order must match too.
struct Periph {
    std::vector<uint64_t> log;
    uint32_t reads = 0;
    Core* core = nullptr;          // X:$FFFFC4 bit 0 idles it, as on the MCPX
};
uint32_t periph_read(void* user, uint32_t addr) {
    auto* p = static_cast<Periph*>(user);
    p->log.push_back((uint64_t)addr << 32 | 0x80000000u | p->reads);
    return (addr * 2654435761u + p->reads++ * 40503u) & kMask24;
}
void periph_write(void* user, uint32_t addr, uint32_t val) {
    auto* p = static_cast<Periph*>(user);
    p->log.push_back((uint64_t)addr << 32 | val);
    if (addr == 0xFFFFC4 && (val & 1) && p->core) p->core->idle = true;
}

constexpr uint32_t kVba = 0x800;     // exception vectors: NOPs, so exceptions are fast interrupts

// splitmix64: seeding is free (a std::mt19937_64 fills 312 words per case)
// and each number costs a few instructions; the case setup fills all of X
// and Y memory with it.
struct Rng {
    uint64_t state;
    explicit Rng(uint64_t seed) : state(seed) {}
    uint64_t g() {
        uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    uint32_t u32() { return (uint32_t)g(); }
    uint32_t below(uint32_t n) { return (uint32_t)(g() % n); }
    bool chance(uint32_t pct) { return below(100) < pct; }
};

bool allowed_nonparallel(uint32_t op) {
    const Handler h = decode(op);
    if (h == op_alu_imm || h == op_asl_asr_imm || h == op_asl_asr_reg || h == op_lsl_lsr_imm ||
        h == op_lsl_lsr_reg || h == op_inc_dec || h == op_div || h == op_norm || h == op_cmpu ||
        h == op_mul_shift || h == op_mul_imm || h == op_mul_su || h == op_dmac || h == op_tcc ||
        h == op_lua || h == op_nop || h == par_class2 || h == op_move_short_disp)
        return true;
    if (h == op_andi_ori) {
        // Not LF (MR bit 7 = SR bit 15) or the sixteen-bit / reserved MR bits.
        const uint32_t ee = op & 3, imm = (op >> 8) & 0xFF;
        if (ee == 0) return (op & 0x40) ? !(imm & 0xA0) : (imm & 0xA0) == 0xA0;
        return true;
    }
    if (h == op_move_long_disp) return (op & 0x3F) < 0x20;
    if (h == op_movec) {                       // to/from M registers only
        if ((op & 0x1F) >= 8) return false;
        if ((op >> 16) == 0x04) return ((op >> 8) & 0x3F) < 0x20 && ((op >> 8) & 0x3F) >= 4;
        return true;
    }
    return false;
}

// Words of a straight-line instruction: run it once on a scratch core.
uint32_t words_of(uint32_t op) {
    static Core* scratch = new Core();
    reset(*scratch);
    scratch->pmem[0] = op;
    scratch->pmem[1] = 0;
    scratch->decoded[0] = scratch->decoded[1] = nullptr;
    scratch->warn_budget = 0;
    step(*scratch);
    return scratch->pc;
}

// A random parallel-move instruction (any class, any ALU byte).
uint32_t random_parallel(Rng& r) {
    uint32_t op = 0x100000 + r.below(0x1000000 - 0x100000);
    // More of the common forms: (Rn)+ / (Rn)+Nn / (Rn) / (Rn)- moves, MAC, ADD.
    if (r.chance(30)) op = (op & ~0x7FC000u) | 0x404000 | (r.below(4) << 11 | 0x800);
    if (r.chance(20)) op = (op & ~0xFFu) | (0x80 | r.below(0x80));
    return op;
}

// A well-formed common instruction (DSP kernels): an X:/Y: move between a
// data register and (Rn)+ / (Rn)- / (Rn)+Nn / (Rn), or an XY move, with a
// defined ALU operation or none.
uint32_t random_common(Rng& r) {
    static constexpr uint8_t kRegs[6] = {4, 5, 6, 7, 14, 15};   // x0 x1 y0 y1 a b
    uint32_t alu;
    do alu = r.chance(30) ? 0 : r.below(256); while ((alu & 0xF7) == 0x04);
    if (r.chance(70)) {
        const uint32_t reg = kRegs[r.below(6)];
        return 0x404000 | (reg & 0x18) << 17 | (reg & 7) << 16 | r.below(2) << 19 | r.below(2) << 15 |
               (1 + r.below(4)) << 11 | r.below(8) << 8 | alu;
    }
    return 0x800000 | r.below(0x800000 >> 8) << 8 | alu;    // XY (its modes are all register modes)
}

uint32_t random_nonparallel(Rng& r) {
    for (;;) {
        const uint32_t op = r.below(0x100000);
        if (allowed_nonparallel(op)) return op;
    }
}

struct Program {
    std::vector<uint32_t> w;
    std::vector<uint32_t> singles;   // one-word instructions (may be rewritten)
    std::vector<uint32_t> all;       // instruction starts of the main program, any depth
    void op(uint32_t v) { w.push_back(v & kMask24); }
};

// An instruction and its extension word, if it has one.
void emit_insn(Rng& r, Program& p, uint32_t op) {
    if (words_of(op) == 1) p.singles.push_back((uint32_t)p.w.size());
    p.op(op);
    if (words_of(op) == 2) p.op(r.chance(70) ? r.below(0x1800) : r.u32());
}

// Control flow: forward branches inside a body (to one of its later
// instruction starts), calls to subroutines after the program.
enum FixKind { kAbs12, kExtAbs, kShort, kExtRel };
struct Fix { uint32_t at, pc; FixKind kind; int sub; };   // sub >= 0: to subroutine `sub`

void patch(Program& p, const Fix& f, uint32_t target) {
    const uint32_t d = (target - f.pc) & kMask24;
    switch (f.kind) {
    case kAbs12: p.w[f.at] |= target & 0xFFF; break;
    case kExtAbs: p.w[f.at + 1] = target; break;
    case kExtRel: p.w[f.at + 1] = d; break;
    case kShort: p.w[f.at] |= ((d >> 5) & 0xF) << 6 | (d & 0x1F); break;
    }
}

constexpr int kSubs = 3;

// A branch or call; `sub`: to a subroutine (else forward in this body).
void emit_flow(Rng& r, Program& p, std::vector<Fix>& fixes, bool sub) {
    const uint32_t at = (uint32_t)p.w.size(), cc = r.below(16), b = r.below(24), sp = r.below(2);
    const int target_sub = sub ? (int)r.below(kSubs) : -1;
    switch (r.below(sub ? 4 : 9)) {
    case 0: p.op(sub ? 0x0D0000 : 0x0C0000); fixes.push_back({at, at, kAbs12, target_sub}); break;        // JSR / JMP xxx
    case 1: p.op((sub ? 0x0F0000 : 0x0E0000) | cc << 12); fixes.push_back({at, at, kAbs12, target_sub}); break;  // JScc / Jcc
    case 2: p.op(sub ? 0x050800 : (r.chance(50) ? 0x050C00 : 0x050400 | cc << 12));                        // BSR / BRA / Bcc short
            fixes.push_back({at, at, kShort, target_sub}); break;
    case 3: p.op(sub ? 0x0D1080 : (r.chance(50) ? 0x0D10C0 : 0x0D1040 | cc)); p.op(0);                      // BSR / BRA / Bcc long
            fixes.push_back({at, at, kExtRel, target_sub}); break;
    case 4: p.op(0x0A0080 | r.below(64) << 8 | sp << 6 | (r.chance(50) ? 0x20 : 0) | b); p.op(0);           // JCLR/JSET aa
            fixes.push_back({at, at, kExtAbs, -1}); break;
    case 5: {                                                                                              // JCLR/JSET ea
        uint32_t mode;
        do mode = r.below(8); while (mode == 6);
        p.op(0x0A4080 | (mode << 3 | r.below(8)) << 8 | sp << 6 | (r.chance(50) ? 0x20 : 0) | b); p.op(0);
        fixes.push_back({at, at, kExtAbs, -1}); break;
    }
    case 6: p.op(0x0AC000 | (4 + r.below(28)) << 8 | (r.chance(50) ? 0x20 : 0) | b); p.op(0);                // JCLR/JSET reg
            fixes.push_back({at, at, kExtAbs, -1}); break;
    case 7: p.op(0x0A8080 | r.below(64) << 8 | sp << 6 | (r.chance(50) ? 0x20 : 0) | b); p.op(0);           // JCLR/JSET pp
            fixes.push_back({at, at, kExtAbs, -1}); break;
    default: p.op(0x0C8080 | r.below(64) << 8 | sp << 6 | (r.chance(50) ? 0x20 : 0) | b); p.op(0);          // BRCLR/BRSET aa
            fixes.push_back({at, at, kExtRel, -1}); break;
    }
}

// `subs`: calls to patch to the subroutines (null inside subroutines: no calls, no loops).
void gen_body(Rng& r, Program& p, int depth, uint32_t n, std::vector<Fix>* calls, bool kernel = false) {
    std::vector<uint32_t> starts;                              // later instruction starts at this level
    std::vector<Fix> fixes;                                    // forward branches of this level
    for (uint32_t i = 0; i < n; ++i) {
        starts.push_back((uint32_t)p.w.size());
        if (calls) p.all.push_back((uint32_t)p.w.size());
        const uint32_t k = kernel ? 0 : r.below(100);
        if (kernel) {
            emit_insn(r, p, random_common(r));
        } else if (k < 64) {
            emit_insn(r, p, random_parallel(r));
        } else if (k < 80) {
            emit_insn(r, p, random_nonparallel(r));
        } else if (k < 86) {
            emit_flow(r, p, fixes, false);
        } else if (k < 88 && calls) {
            emit_flow(r, p, *calls, true);
        } else if (k < 93 && depth < 2 && calls) {             // DO/DOR #n or n-register, body
            const uint32_t len = 1 + r.below(8);
            // Sometimes two loops ending at the same LA (the outer one's body
            // is the inner loop).
            const bool shared = depth == 0 && r.chance(25);
            uint32_t at[2], kinds[2];
            for (int l = 0; l < (shared ? 2 : 1); ++l) {
                at[l] = (uint32_t)p.w.size();
                kinds[l] = r.below(2);                         // DO / DOR
                if (r.chance(30)) p.op(0x06C000 | (0x18 + r.below(8)) << 8 | kinds[l] << 4);   // n0-n7
                else p.op(0x060080 | ((1 + r.below(4)) << 8) | kinds[l] << 4);
                p.op(0);                                       // LA, patched
            }
            gen_body(r, p, depth + (shared ? 2 : 1), len, calls, r.chance(40));
            for (int l = 0; l < (shared ? 2 : 1); ++l) {
                const uint32_t la = (uint32_t)p.w.size() - 1;
                p.w[at[l] + 1] = kinds[l] ? la - at[l] : la;
            }
        } else if (k < 96) {                                   // REP #n, one-word instruction
            uint32_t op;
            do op = r.chance(70) ? random_parallel(r) : random_nonparallel(r);
            while (words_of(op) != 1);
            p.op(0x0600A0 | ((1 + r.below(5)) << 8));
            p.singles.push_back((uint32_t)p.w.size());
            p.op(op);
        } else {
            p.op(0);                                           // NOP
        }
    }
    // At the top level the end (the WAIT) is a target too.  A DO body (or a
    // subroutine) ends in a NOP, so every branch has a target inside: a jump
    // past LA would leave the loop running elsewhere.
    starts.push_back((uint32_t)p.w.size());
    if (depth > 0) p.op(0);
    for (const Fix& f : fixes) {
        std::vector<uint32_t> later;
        // From the top level, sometimes into a DO body (code then runs both
        // outside and inside its loop).
        const bool anywhere = depth == 0 && r.chance(30);
        for (uint32_t s2 : anywhere ? p.all : starts) if (s2 > f.at) later.push_back(s2);
        if (later.empty()) later.push_back(starts.back());
        patch(p, f, later[r.below((uint32_t)later.size())]);
    }
}

void randomise(Rng& r, Core& c) {
    reset(c);
    for (uint32_t i = 0; i < Core::kMaxX; ++i) c.xmem[i] = r.u32() & kMask24;
    for (uint32_t i = 0; i < Core::kMaxY; ++i) c.ymem[i] = r.u32() & kMask24;
    for (auto& v : c.xy) v = r.u32() & kMask24;
    for (auto& v : c.acc) v = sx56((int64_t)r.g());
    if (r.chance(20)) c.acc[r.below(2)] = sx56((int64_t)(r.u32() & kMask24) << 24);
    for (uint32_t i = 0; i < 8; ++i) {
        const uint32_t k = r.below(100);
        // (Just below the end of X:/Y: RAM: a loop walks out of it.)
        c.r[i] = k < 63 ? r.below(0x1800) : k < 69 ? 0x1800 - 1 - r.below(6) : k < 75 ? 0x800 - 1 - r.below(6) : k < 85 ? 0xFFFF80 + r.below(0x80) : k < 95 ? r.below(0x4000) : r.u32() & kMask24;
        c.n[i] = r.chance(70) ? r.below(16) : r.u32() & kMask24;
        const uint32_t m = r.below(100);
        c.m[i] = m < 55 ? kMask24 : m < 75 ? r.below(64) : m < 85 ? 0 : m < 92 ? 0x8000 | ((1u << r.below(10)) - 1) : r.u32() & kMask24;
    }
    c.sr = (r.u32() & 0xFF) | (r.below(3) << 10) | (r.chance(30) ? kSrRM : 0u) | (r.chance(30) ? kSrSM : 0u) | kSrI;
    c.omr = 0;
    c.vba = kVba;
}

// Every architectural field (not the decode cache, the JIT or the name).
bool same(const Core& a, const Core& b, char* what, size_t n) {
#define CMP(f) if (memcmp(&a.f, &b.f, sizeof(a.f)) != 0) { snprintf(what, n, "%s", #f); return false; }
    CMP(xmem) CMP(ymem) CMP(pmem) CMP(pc) CMP(xy) CMP(acc) CMP(r) CMP(n) CMP(m) CMP(sr) CMP(omr)
    CMP(sp) CMP(la) CMP(lc) CMP(vba) CMP(sc) CMP(sz) CMP(ep) CMP(ssh) CMP(ssl) CMP(rep_count)
    CMP(rep_saved_lc) CMP(exc_pending) CMP(fast_irq) CMP(fast_irq_end) CMP(fast_irq_ret)
    CMP(cycles) CMP(instructions) CMP(idle) CMP(halted) CMP(warn_budget)
#undef CMP
    return true;
}

uint64_t g_jit_ins = 0, g_all_ins = 0;

void run_interp(Core& c, uint64_t budget) {
    const uint64_t start = c.cycles;
    while (!c.idle && !c.halted && c.cycles - start < budget) step(c);
}

Core* g_ref = nullptr;            // XERMU_FUZZ_DIAG: an interpreter core stepped along (lock-step)
bool g_diverged = false;

bool same(const Core& a, const Core& b, char* what, size_t n);
void dump(const Core& a, const Core& b);

void run_jit(Core& c, uint64_t budget) {
    JitShared* j = jit_attach(c);
    const uint64_t start = c.cycles;
    while (!c.idle && !c.halted && c.cycles - start < budget) {
        const uint64_t i0 = c.instructions;
        const uint32_t pc0 = c.pc;
        const bool ran = j && c.pc < Core::kMaxP && !j->nojit[c.pc] && jit_run(c, budget - (c.cycles - start));
        g_jit_ins += c.instructions - i0;
        if (!ran) step(c);
        if (g_ref && !g_diverged) {
            while (g_ref->instructions < c.instructions && !g_ref->idle) step(*g_ref);
            char w[64];
            if (!same(*g_ref, c, w, sizeof w)) {
                g_diverged = true;
                fprintf(stderr, "DIAG: %s differs after %s at P:%04X (instructions %llu -> %llu)\n", w,
                        ran ? "a block" : "a step", pc0, (unsigned long long)i0, (unsigned long long)c.instructions);
                dump(*g_ref, c);
            }
        }
    }
}

void dump(const Core& a, const Core& b) {
    fprintf(stderr, "  pc %04X/%04X sr %06X/%06X cycles %" PRIu64 "/%" PRIu64 " ins %" PRIu64 "/%" PRIu64 "\n",
            a.pc, b.pc, a.sr, b.sr, a.cycles, b.cycles, a.instructions, b.instructions);
    fprintf(stderr, "  sp %X/%X la %X/%X lc %X/%X rep %X/%X saved %X/%X\n", a.sp, b.sp, a.la, b.la, a.lc, b.lc,
            a.rep_count, b.rep_count, a.rep_saved_lc, b.rep_saved_lc);
    for (int i = 0; i < 2; ++i)
        fprintf(stderr, "  acc%d %014" PRIX64 " / %014" PRIX64 "\n", i, (uint64_t)a.acc[i] & kMask56, (uint64_t)b.acc[i] & kMask56);
    for (int i = 0; i < 4; ++i) fprintf(stderr, "  xy%d %06X / %06X\n", i, a.xy[i], b.xy[i]);
    for (int i = 0; i < 8; ++i)
        fprintf(stderr, "  r%d %06X/%06X n%d %06X/%06X m%d %06X\n", i, a.r[i], b.r[i], i, a.n[i], b.n[i], i, a.m[i]);
    for (uint32_t i = 0; i < Core::kMaxX; ++i)
        if (a.xmem[i] != b.xmem[i]) { fprintf(stderr, "  X:%04X %06X / %06X\n", i, a.xmem[i], b.xmem[i]); break; }
    for (uint32_t i = 0; i < Core::kMaxY; ++i)
        if (a.ymem[i] != b.ymem[i]) { fprintf(stderr, "  Y:%04X %06X / %06X\n", i, a.ymem[i], b.ymem[i]); break; }
}

} // namespace

// Directed: a DO loop whose block iterates in itself and writes through
// (r0)+n0: to X: RAM, then to the idle register, so the block stops before
// that write in its second iteration and the DSP idles after it, with the
// flags of the first iteration's ADD.  Run for every budget.
// Then a block ending in a REP pair (its last interpreter step: all of
// the repeated instruction).
int sweep_budgets(const uint32_t* prog, uint32_t len, const char* name) {
    auto init = std::make_unique<Core>(), ci = std::make_unique<Core>(), cj = std::make_unique<Core>();
    reset(*init);
    for (uint32_t i = 0; i < len; ++i) init->pmem[i] = prog[i];
    invalidate_decoded(*init);
    init->r[0] = 1;
    init->n[0] = 0xFFFFC3;                           // 1 + n0 = $FFFFC4
    init->xy[0] = 0x600001;
    init->acc[0] = hi24(0x300000);
    init->vba = kVba;
    init->warn_budget = 0;
    int fails = 0;
    char what[64];
    Periph pi, pj;
    for (uint64_t budget = 1; budget < 64; ++budget) {
        *ci = *init;
        *cj = *init;
        pi = Periph{};
        pj = Periph{};
        pi.core = ci.get();
        pj.core = cj.get();
        for (Core* c : {ci.get(), cj.get()}) { c->periph_read = periph_read; c->periph_write = periph_write; }
        ci->periph_user = &pi;
        cj->periph_user = &pj;
        run_interp(*ci, budget);
        run_jit(*cj, budget);
        if (!same(*ci, *cj, what, sizeof what)) {
            fprintf(stderr, "FAIL %s budget sweep at %llu: %s differs\n", name, (unsigned long long)budget, what);
            dump(*ci, *cj);
            ++fails;
        }
    }
    return fails;
}

int sweep_budgets() {
    const uint32_t do_prog[] = {0x060480, 0x000004,  // do #4,$4
                                0x444800,            // move x0,x:(r0)+n0
                                0x200040,            // add x0,a
                                0x000000,            // $4: nop
                                0x000086};           // wait
    const uint32_t rep_prog[] = {0x200040,           // add x0,a
                                 0x0605A0,           // rep #5
                                 0x200040,           //   add x0,a
                                 0x000086};          // wait
    const uint32_t jsr_prog[] = {0x0D0000};          // jsr $0: chained to itself until the stack overflows
    const uint32_t rts_prog[] = {0x00000C};          // rts with SP 0: underflow, to SSH0 = 0 (itself)
    return sweep_budgets(do_prog, 6, "DO") + sweep_budgets(rep_prog, 4, "REP") + sweep_budgets(jsr_prog, 1, "JSR") +
           sweep_budgets(rts_prog, 1, "RTS");
}

// Under Rosetta 2 (an x86-64 build on Apple silicon) each compiled block is
// translated again, which makes a case several times dearer: fewer cases
// by default there.
static bool under_rosetta() {
#if defined(__APPLE__)
    int translated = 0;
    size_t size = sizeof(translated);
    return sysctlbyname("sysctl.proc_translated", &translated, &size, nullptr, 0) == 0 && translated == 1;
#else
    return false;
#endif
}

int main(int argc, char** argv) {
    const int cases = argc > 1 ? atoi(argv[1]) : under_rosetta() ? 2500 : 10000;
    const uint64_t seed = argc > 2 ? strtoull(argv[2], nullptr, 0) : 1;
    const int only = argc > 3 ? atoi(argv[3]) : -1;
    xlog::set_level(only >= 0 ? xlog::Level::info : xlog::Level::error);
    auto ci = std::make_unique<Core>(), cj = std::make_unique<Core>(), init = std::make_unique<Core>();
    Periph pi, pj;
    int fails = only >= 0 ? 0 : sweep_budgets();
    const int first = std::getenv("XERMU_FUZZ_FIRST") ? atoi(std::getenv("XERMU_FUZZ_FIRST")) : 0;   // (bisecting)
    for (int t = only >= 0 ? only : first; t < (only >= 0 ? only + 1 : cases) && fails < 5; ++t) {
        Rng r(seed * 1000003u + (uint64_t)t);
        Program p;
        std::vector<Fix> calls;
        gen_body(r, p, 0, 4 + r.below(60), &calls);
        p.op(0x000086);                                        // WAIT: done
        uint32_t sub_at[kSubs];
        for (int k = 0; k < kSubs; ++k) {                      // subroutines: straight code, RTS
            sub_at[k] = (uint32_t)p.w.size();
            gen_body(r, p, 1, 1 + r.below(6), nullptr);
            p.op(0x00000C);
        }
        for (const Fix& f : calls) patch(p, f, sub_at[f.sub]);
        randomise(r, *init);
        for (uint32_t i = 0; i < p.w.size(); ++i) init->pmem[i] = p.w[i];
        invalidate_decoded(*init);
        const uint64_t budget = r.chance(40) ? 1 + r.below(300) : 100000;
        bool ok = true;
        char what[64] = "";
        for (int phase = 0; phase < 2 && ok; ++phase) {
            if (phase == 0) {
                *ci = *init;
                *cj = *init;
                pi = Periph{};
                pj = Periph{};
                ci->periph_read = cj->periph_read = periph_read;
                ci->periph_write = cj->periph_write = periph_write;
                ci->periph_user = &pi;
                cj->periph_user = &pj;
                pi.core = ci.get();
                pj.core = cj.get();
            } else {                                           // rewrite a P word, run again
                if (p.singles.empty()) break;
                const uint32_t at = p.singles[r.below((uint32_t)p.singles.size())];
                uint32_t v;
                do v = random_parallel(r); while (words_of(v) != 1);
                load_p(*ci, at, v);
                load_p(*cj, at, v);
                for (Core* c : {ci.get(), cj.get()}) { c->pc = 0; c->idle = false; c->sr &= ~(kSrLF | kSrFV); c->sp = 0; }
            }
            if (only >= 0) fprintf(stderr, "-- interpreter\n");
            std::unique_ptr<Core> ref;
            if (std::getenv("XERMU_FUZZ_DIAG")) {
                ref = std::make_unique<Core>();
                *ref = *ci;
                static Periph pr;
                pr = Periph{};
                pr.core = ref.get();
                ref->periph_user = &pr;
                g_ref = ref.get();
                g_diverged = false;
            }
            run_interp(*ci, budget);
            if (only >= 0) fprintf(stderr, "-- JIT\n");
            const uint64_t before = cj->instructions;
            run_jit(*cj, budget);
            g_all_ins += cj->instructions - before;
            g_ref = nullptr;
            if (!same(*ci, *cj, what, sizeof what)) ok = false;
            else if (pi.log != pj.log) { snprintf(what, sizeof what, "peripheral accesses"); ok = false; }
            if (!ok) {
                fprintf(stderr, "FAIL case %d (seed %" PRIu64 ") phase %d: %s differs\n", t, seed, phase, what);
                dump(*ci, *cj);
                fprintf(stderr, "  program:");
                for (size_t i = 0; i < p.w.size(); ++i) fprintf(stderr, "%s%06X", i % 12 ? " " : "\n   ", p.w[i]);
                fprintf(stderr, "\n");
                ++fails;
            }
        }
    }
    printf("test_apu_dsp_jit: %d cases, %d failed; %.1f%% of instructions in compiled blocks\n",
           cases, fails, g_all_ins ? 100.0 * (double)g_jit_ins / (double)g_all_ins : 0.0);
    return fails ? 1 : 0;
}
