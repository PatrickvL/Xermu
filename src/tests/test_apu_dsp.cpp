// ---------------------------------------------------------------------------
// test_apu_dsp.cpp — Unit test for the MCPX APU DSP56300 core and its glue.
//
// Small hand-assembled DSP56300 programs exercise the data ALU (add/sub,
// logic, shifts, MPY/MAC/rounding, DIV), parallel moves (ordering against
// the ALU, limiting, XY and L moves), hardware loops (DO, nested DO, REP),
// the system stack (JSR/RTS, SSH), modulo and reverse-carry addressing,
// and the MCPX glue: DMA between DSP memory and scratch memory, bootstrap,
// and the frame start / idle handshake; and APU frames on the APU thread
// against frames run inline.
// ---------------------------------------------------------------------------

#include "chip/sound/mcpx_apu/mcpx_apu.hpp"
#include "systems/microsoft/xbox/device_clock.hpp"
#include "chip/sound/mcpx_apu/mcpx_dsp.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <vector>

using namespace systems::xbox;
using namespace chip::dsp563xx;
using namespace chip;

// An APU on the machine's device clock.
static std::unique_ptr<McpxApu> make_apu() {
    auto a = std::make_unique<McpxApu>();
    a->tick_hz = DEVICE_TICKS_PER_SECOND;
    return a;
}

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, ...) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
           fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } \
} while (0)

// ---- A tiny assembler for the encodings used below ------------------------

// 5-bit parallel-move register numbers.
enum : uint32_t { X0 = 4, X1, Y0, Y1, A0, B0, A2, B2, A1, B1, A, B, R0 = 16, N0 = 24 };

struct Prog {
    std::vector<uint32_t> w;
    uint32_t here() const { return (uint32_t)w.size(); }
    Prog& op(uint32_t a) { w.push_back(a & 0xFFFFFF); return *this; }
    Prog& op(uint32_t a, uint32_t b) { op(a); return op(b); }

    // move #xxxxxx,D (long immediate, X: field)
    Prog& movei(uint32_t reg, uint32_t v) {
        return op(0x40F400 | ((reg & 0x18) << 17) | ((reg & 7) << 16), v);
    }
    // move #xx,D (short immediate) with an ALU op
    Prog& movei8(uint32_t reg, uint32_t imm, uint32_t alu_op = 0) {
        return op(0x200000 | (reg << 16) | ((imm & 0xFF) << 8) | alu_op);
    }
    Prog& alu(uint32_t alu_op) { return op(0x200000 | alu_op); }
    // X:/Y: move with an ea mode (MMMRRR); w=1 memory -> register
    Prog& movem_ea(uint32_t reg, uint32_t space, uint32_t mode, uint32_t w, uint32_t alu_op = 0) {
        return op(0x404000 | ((reg & 0x18) << 17) | ((reg & 7) << 16) | (space << 19) |
                  (w << 15) | (mode << 8) | alu_op);
    }
    // X:/Y: move with an absolute short address
    Prog& movem_aa(uint32_t reg, uint32_t space, uint32_t aa, uint32_t w, uint32_t alu_op = 0) {
        return op(0x400000 | ((reg & 0x18) << 17) | ((reg & 7) << 16) | (space << 19) |
                  (w << 15) | (aa << 8) | alu_op);
    }
    // move S,D (register to register)
    Prog& mover(uint32_t src, uint32_t dst, uint32_t alu_op = 0) {
        return op(0x200000 | (src << 13) | (dst << 8) | alu_op);
    }
    Prog& update(uint32_t mm, uint32_t rn) { return op(0x204000 | (mm << 11) | (rn << 8)); }
    Prog& movec_imm(uint32_t ctl, uint32_t imm) { return op(0x0500A0 | (imm << 8) | ctl); }
    Prog& do_imm(uint32_t n, uint32_t la) { return op(0x060080 | ((n & 0xFF) << 8) | ((n >> 8) & 0xF), la); }
    Prog& rep_imm(uint32_t n) { return op(0x0600A0 | ((n & 0xFF) << 8) | ((n >> 8) & 0xF)); }
    Prog& jsr(uint32_t a) { return op(0x0D0000 | a); }
    Prog& jmp(uint32_t a) { return op(0x0C0000 | a); }
    Prog& jcc(uint32_t cc, uint32_t a) { return op(0x0E0000 | (cc << 12) | a); }
    Prog& rts() { return op(0x00000C); }
    Prog& nop() { return op(0x000000); }
};

// ALU opcodes
enum : uint32_t {
    kTstA = 0x03, kTfrAB = 0x09, kAddBA = 0x10, kRndA = 0x11, kAddlBA = 0x12, kClrA = 0x13,
    kNotA = 0x17, kClrB = 0x1B, kAsrA = 0x22, kLsrA = 0x23, kAbsA = 0x26, kRorA = 0x27,
    kAslA = 0x32, kLslA = 0x33, kNegA = 0x36, kRolA = 0x37,
    kAddX0A = 0x40, kOrX0A = 0x42, kEorX0A = 0x43, kSubX0A = 0x44, kCmpX0A = 0x45, kAndX0A = 0x46,
    kMpyX0Y0A = 0xD0, kMacX0Y0A = 0xD2, kMacrX0Y0A = 0xD3, kMacNegX0Y0A = 0xD6,
};

// Condition codes
enum : uint32_t { kCcNE = 2, kCcEQ = 10, kCcLT = 9, kCcGE = 1 };

// A WAIT after the program: compiled blocks (XERMU_DSP_JIT) stop there.
static std::unique_ptr<Core> load(const Prog& p) {
    auto c = std::make_unique<Core>();
    reset(*c);
    for (uint32_t i = 0; i < p.w.size(); ++i) load_p(*c, i, p.w[i]);
    load_p(*c, p.here(), 0x000086);
    return c;
}

// Run until the PC falls off the end of the program: compiled blocks and
// the interpreter, or the interpreter alone with XERMU_DSP_JIT=0.
static void run(Core& c, const Prog& p, int max_steps = 100000) {
    JitShared* j = jit_enabled() ? jit_attach(c) : nullptr;
    for (int i = 0; i < max_steps && c.pc < p.here() && !c.halted; ++i) jit_step(c, j);
    CHECK(c.pc == p.here(), "program did not finish (pc=$%04X)", c.pc);
}

// ---- Tests ----------------------------------------------------------------

static void test_alu() {
    Prog p;
    p.movei(X0, 0x400000)           // 0.5
     .movei(A, 0x200000)            // 0.25
     .alu(kAddX0A);                 // 0.75
    auto c = load(p);
    run(*c, p);
    CHECK(acc1(c->acc[0]) == 0x600000 && acc2(c->acc[0]) == 0, "add x0,a: a1=%06X", acc1(c->acc[0]));
    CHECK(!(c->sr & (kSrN | kSrZ | kSrV | kSrC)), "add flags %06X", c->sr);

    Prog q;
    q.movei(X0, 0x400000).movei(A, 0x200000).alu(kSubX0A);   // -0.25
    c = load(q);
    run(*c, q);
    CHECK(c->acc[0] == hi24(0xE00000), "sub x0,a: a=%014llX", (unsigned long long)c->acc[0]);
    CHECK((c->sr & kSrN) && !(c->sr & kSrZ), "sub sets N: %06X", c->sr);
    CHECK(c->sr & kSrC, "sub borrow sets C: %06X", c->sr);

    // Logic on A1 only; shifts and rotates.
    Prog r;
    r.movei(X0, 0x0F0F0F).movei(A, 0x00FF00)
     .alu(kAndX0A)                  // 000F00
     .movei(X0, 0x800001).alu(kOrX0A)    // 800F01
     .alu(kLslA)                    // 001E02, C=1
     .alu(kRolA)                    // 003C05, C=0
     .alu(kNotA);                   // FFC3FA
    c = load(r);
    run(*c, r);
    CHECK(acc1(c->acc[0]) == 0xFFC3FA, "logic chain: a1=%06X", acc1(c->acc[0]));
    CHECK(acc2(c->acc[0]) == 0 && acc0(c->acc[0]) == 0, "logic leaves a2/a0: a=%014llX",
          (unsigned long long)c->acc[0]);
    CHECK((c->sr & kSrN) && !(c->sr & kSrC), "logic flags %06X", c->sr);

    // ASL overflow into the extension; TST; NEG; ABS.
    Prog s;
    s.movei(A, 0x600000).alu(kAslA);      // 0.75*2 = 1.5: extension in use
    c = load(s);
    run(*c, s);
    CHECK(c->acc[0] == (int64_t)0xC00000 << 24, "asl a: a=%014llX", (unsigned long long)c->acc[0]);
    CHECK((c->sr & kSrE) && !(c->sr & kSrV), "asl uses the extension, no 56-bit overflow: %06X", c->sr);

    Prog t;
    t.movei(A, 0x200000).alu(kNegA).alu(kAbsA).alu(kAsrA);
    c = load(t);
    run(*c, t);
    CHECK(c->acc[0] == hi24(0x100000), "neg/abs/asr: a=%014llX", (unsigned long long)c->acc[0]);

    // CMP and conditional jump: cmp x0,a with a == x0 -> EQ.
    Prog u;
    u.movei(X0, 0x123456).movei(A, 0x123456).alu(kCmpX0A);
    const uint32_t j = u.here();
    u.jcc(kCcEQ, j + 2).movei8(B1, 0x11).movei8(B1, 0x22);    // skipped / landed
    c = load(u);
    run(*c, u);
    CHECK(acc1(c->acc[1]) == 0x22, "jeq taken: b1=%06X", acc1(c->acc[1]));
}

// CMPU: unsigned compare of bits 47:0, the extension ignored (A is set
// negative here, FF:800000:000000; MCPX silicon compares 800000 as unsigned).
// Expected flags as measured on MCPX silicon (dsp56300 difftest golden
// cmpu_forms): C and N on an unsigned borrow, nothing otherwise.
static void test_cmpu() {
    struct Case { uint32_t op; uint32_t flags; const char* what; } cases[] = {
        {0x0C1FF1, kSrC | kSrN, "cmpu a,b"},  {0x0C1FF0, 0, "cmpu b,a"}, {0x0C1FFC, 0, "cmpu x1,a"},
        {0x0C1FFB, kSrC | kSrN, "cmpu y0,b"}, {0x0C1FFF, 0, "cmpu y1,b"}, {0x0C1FF8, kSrZ, "cmpu x0,a (equal)"},
    };
    for (const Case& k : cases) {
        Prog p;
        p.movei(A, 0x800000).movei(B, 0x400000).movei(X0, 0x800000).movei(X1, 0x400000).movei(Y0, 0xC00000)
         .movei(Y1, 0x000001).op(0x0000B9 /* andi #0,ccr */).op(k.op);
        auto c = load(p);
        run(*c, p);
        CHECK((c->sr & (kSrC | kSrV | kSrZ | kSrN)) == k.flags, "%s: CCR %02X", k.what, c->sr & 0xFF);
    }
}

// ---- MCPX silicon behaviours (own programs; the rules were observed on real
// MCPX GP silicon by the dsp56300 project's difftest goldens and are checked
// against them by test_apu_dsp_silicon when XERMU_DSP56300_GOLDENS is set) ----

static Prog& lua(Prog& p, uint32_t mm, uint32_t rn, uint32_t d) { return p.op(0x044000 | (mm << 11) | (rn << 8) | d); }
static Prog& movec_long(Prog& p, uint32_t ctl, uint32_t v) { return p.op(0x05F420 | ctl, v); }   // movec #xxxxxx,D

static void test_silicon_agu() {
    enum : uint32_t { kMinusN = 0, kPlusN = 1, kMinus = 2, kPlus = 3 };
    // LUA ea,D writes any register code: x1, and b through the move path.
    Prog p;
    p.movei(R0 + 1, 0x000123).movei(R0 + 2, 0xA00000);
    lua(p, kPlus, 1, X1);
    lua(p, kMinus, 2, B);
    auto c = load(p);
    run(*c, p);
    CHECK(c->xy[1] == 0x000124 && c->r[1] == 0x000123, "lua ->x1: x1=%06X r1=%06X", c->xy[1], c->r[1]);
    CHECK(c->acc[1] == sx56((int64_t)0xFF9FFFFF000000ull), "lua ->b: b=%014llX", (unsigned long long)(c->acc[1] & kMask56));

    // Standard modulo (M=5, buffer $300-$305): wrap only in the direction of
    // travel, whole block steps first for N > M+1, a plain add for N = M+1.
    Prog q;
    q.movec_imm(0x03 /* m3 */, 5).movei(R0 + 3, 0x000306);
    lua(q, kPlus, 3, R0 + 4);                  // outside the buffer: + wraps
    lua(q, kMinus, 3, R0 + 5);                 // - does not
    q.movei(R0 + 3, 0x000301).movei(N0 + 3, 21);
    lua(q, kPlusN, 3, R0 + 6);
    lua(q, kMinusN, 3, R0 + 7);
    q.movec_imm(0x02 /* m2 */, 3).movei(R0 + 2, 0x000401).movei(N0 + 2, 4);
    lua(q, kPlusN, 2, N0 + 4);
    c = load(q);
    run(*c, q);
    CHECK(c->r[4] == 0x301 && c->r[5] == 0x305, "modulo outside: %06X %06X", c->r[4], c->r[5]);
    CHECK(c->r[6] == 0x310 && c->r[7] == 0x2F2, "modulo |N| > M+1: %06X %06X", c->r[6], c->r[7]);
    CHECK(c->n[4] == 0x405, "modulo N = M+1: %06X", c->n[4]);

    // Reverse carry (M=0): r' = rev(rev(r) +- rev(|N|)), also for (Rn)- and -Nn.
    Prog r;
    r.movec_imm(0x00 /* m0 */, 0).movei(R0, 0x000040).movei(N0, 4);
    lua(r, kPlus, 0, R0 + 1);
    lua(r, kMinus, 0, R0 + 2);
    lua(r, kMinusN, 0, R0 + 4);
    lua(r, kPlusN, 0, R0 + 5);
    c = load(r);
    run(*c, r);
    CHECK(c->r[1] == 0x41 && c->r[2] == 0x41, "rev (r)+/(r)-: %06X %06X", c->r[1], c->r[2]);
    CHECK(c->r[4] == 0x47 && c->r[5] == 0x44, "rev -N/+N: %06X %06X", c->r[4], c->r[5]);

    // Multiple wrap-around: any M with bits 15:14 = 10 ($018000: block size 1).
    Prog m;
    movec_long(m, 0x04 /* m4 */, 0x008007);
    m.movei(R0 + 4, 0x001235).movei(N0 + 4, 5);
    lua(m, kPlusN, 4, R0 + 5);
    movec_long(m, 0x04, 0x018000);
    lua(m, kPlusN, 4, R0 + 6);
    c = load(m);
    run(*c, m);
    CHECK(c->r[5] == 0x001232 && c->r[6] == 0x001235, "multi-wrap: %06X %06X", c->r[5], c->r[6]);
}

// Rules from the DSP56300 manual where the silicon goldens have no case
// (found by lockstep fuzzing against another DSP56300 emulator).
static void test_manual_rules() {
    // SM checks three result bits, 55 / 48 / 47 (manual 3.2.3, Table 3-1):
    // $81:800000:000000 (all three set) is kept; $01:000000:000000 clamps.
    Prog p;
    movec_long(p, 0x19 /* sr */, 0xD00300);       // SM on
    p.movei(X0, 0).alu(kClrA).movei(A2, 0x81).movei(A1, 0x800000).alu(kAddX0A)
     .op(0x20001B)                                 // clr b
     .movei(B2, 0x01).op(0x200048);                // add x0,b
    movec_long(p, 0x19, 0xC00300);                // SM off
    auto c = load(p);
    run(*c, p);
    CHECK((c->acc[0] & kMask56) == 0x81800000000000ull, "sm 3-bit keep: a=%014llX", (unsigned long long)(c->acc[0] & kMask56));
    CHECK(c->acc[1] == 0x7FFFFFFFFFFF, "sm 3-bit clamp: b=%014llX", (unsigned long long)(c->acc[1] & kMask56));

    // (Rn+xxx) and (Rn+xxxx) use Mn (manual Table 4-1): M2 = 7, buffer $300-$307.
    Prog q;
    q.movec_imm(0x02 /* m2 */, 7).movei(R0 + 2, 0x000306)
     .op(0x020AD4)                                 // move x:(r2+3),x0
     .movei(R0 + 2, 0x000301)
     .op(0x0A72C5, 0xFFFFFE);                      // move x:(r2-2),x1
    c = load(q);
    c->xmem[0x301] = 0x111111; c->xmem[0x309] = 0x999999;
    c->xmem[0x307] = 0x777777; c->xmem[0x2FF] = 0x222222;
    run(*c, q);
    CHECK(c->xy[0] == 0x111111, "short disp modulo: x0=%06X", c->xy[0]);
    CHECK(c->xy[1] == 0x777777 && c->r[2] == 0x301, "long disp modulo: x1=%06X r2=%06X", c->xy[1], c->r[2]);
}

// Cycle counts: the DSP56300 manual's Table A-1 (T, +pru for (Rn+Nn) and
// -(Rn), +lab for a long absolute address, +lim for a long immediate) and
// the A.2.6 sequence delays modelled: a conditional change of flow not
// taken +1, an annulled REP +1 / DO +3, a one-instruction DO loop +1.
// Each program runs to its end (taken branches target the end), with the
// interpreter and with compiled blocks.
static void test_timing() {
    struct Case { const char* name; std::vector<uint32_t> w; uint64_t cycles; uint32_t x0; };
    const Case cases[] = {
        {"nop", {0x000000}, 1, 0},
        {"move x:(r0)+,x0", {0x44D800}, 1, 0},
        {"move x:(r0+n0),x0 (+pru)", {0x44E800}, 2, 0},
        {"move x:-(r0),x0 (+pru)", {0x44F800}, 2, 0},
        {"move x:$000100,x0 (+lab)", {0x44F000, 0x000100}, 2, 0},
        {"move #$123456,x0 (+lim)", {0x44F400, 0x123456}, 2, 0},
        {"move x:$10,x0", {0x449000}, 1, 0},
        {"add #$12,a", {0x015280}, 1, 0},
        {"add #$123456,a", {0x0140C0, 0x123456}, 2, 0},
        {"andi #$fe,ccr", {0x00FEB9}, 3, 0},
        {"move x:(r2+3),x0", {0x020AD4}, 2, 0},
        {"move x:(r2-2),x1", {0x0A72C5, 0xFFFFFE}, 3, 0},
        {"jmp $1", {0x0C0001}, 3, 0},
        {"jmp (r0) [r0=1]", {0x60F400, 0x000003, 0x0AE080}, 2 + 3, 0},
        {"jmp $2 (long, +lab)", {0x0AF080, 0x000002}, 4, 0},
        {"jcc $1 taken", {0x0E0001}, 4, 0},
        {"jcs $1 not taken", {0x0E8001}, 5, 0},
        {"bra +1", {0x050C01}, 4, 0},
        {"bcc +2 (long) taken", {0x0D1040, 0x000002}, 5, 0},
        {"bcs +2 (long) not taken", {0x0D1048, 0x000002}, 6, 0},
        {"jclr #0,x0,$2 taken", {0x0AC400, 0x000002}, 4, 0},
        {"jset #0,x0,$2 not taken", {0x0AC420, 0x000002}, 5, 0},
        {"brclr #0,x0,+2 taken", {0x0CC480, 0x000002}, 5, 0},
        {"brset #0,x0,+2 not taken", {0x0CC4A0, 0x000002}, 6, 0},
        {"lua (r0)+,r1", {0x045811}, 3, 0},
        {"bset #0,x:(r0)", {0x0A6020}, 2, 0},
        {"bset #0,x:(r0+n0) (+pru)", {0x0A6820}, 3, 0},
        {"norm r0,a", {0x01D815}, 5, 0},
        {"movem p:(r0),x0", {0x07E084}, 6, 0},
        {"rep #3; nop", {0x0603A0, 0x000000}, 5 + 3, 0},
        {"rep #0; nop (annulled)", {0x0600A0, 0x000000}, 5 + 1, 0},
        {"do #2 over two nops", {0x060280, 0x000003, 0x000000, 0x000000}, 5 + 2 * 2, 0},
        {"do #2 over one nop (+1)", {0x060280, 0x000002, 0x000000}, 5 + 1 + 2, 0},
        {"do x0 with x0=0 (annulled, +3)", {0x06C400, 0x000002, 0x000000}, 5 + 3, 0},
    };
    for (const Case& k : cases) {
        for (int jit = 0; jit < 2; ++jit) {
            if (jit && !jit_enabled()) continue;
            Prog p;
            for (uint32_t w : k.w) p.op(w);
            auto c = load(p);
            c->xy[0] = k.x0;
            JitShared* j = jit ? jit_attach(*c) : nullptr;
            for (int i = 0; i < 1000 && c->pc < p.here() && !c->halted; ++i) jit_step(*c, j);
            CHECK(c->pc == p.here() && c->cycles == k.cycles, "timing %s (%s): %llu cycles, want %llu (pc %X)", k.name,
                  jit ? "jit" : "interp", (unsigned long long)c->cycles, (unsigned long long)k.cycles, c->pc);
        }
    }
}

// The GP's cycles per pass of hardware loops of known bodies, as measured on
// a console (Emusyne hardware research, raddad772: snd_T, kernel 1.0.5838.1;
// TSC ticks over 100000 passes in units of one NOP, 7.50 ns = 1 / 133.3 MHz).
// The bodies are the probe's (tests/sound/sound.h, sd_t_body), each ended by
// the NOP at the loop's last address; jumps go to the next instruction.
static void test_silicon_pass_cycles() {
    enum Kind { kWords, kJmp, kJcs, kJclr, kPoll };
    struct Row { const char* name; Kind kind; std::vector<uint32_t> w; int n; uint64_t cycles; };
    const Row rows[] = {
        {"nop15", kWords, {0x000000}, 15, 16},
        {"xy16", kWords, {0xF0B900}, 16, 17},              // move x:(r1)+,x0 y:(r5)+,y0
        {"mac16", kWords, {0x2000D2}, 16, 17},             // mac x0,y0,a
        {"macxy16", kWords, {0xF0B9D2}, 16, 17},
        {"move#long16", kWords, {0x44F400, 0x123456}, 16, 33},
        {"xram16", kWords, {0x44D900}, 16, 17},            // move x:(r1)+,x0
        {"mix16", kWords, {0x44DA00}, 16, 17},             // move x:(r2)+,x0 (X:$1400)
        {"c00-16", kWords, {0x44DB00}, 16, 17},            // move x:(r3)+,x0 (X:$C00)
        {"yram16", kWords, {0x4EDD00}, 16, 17},            // move y:(r5)+,y0
        {"xwrite16", kWords, {0x445900}, 16, 17},          // move x0,x:(r1)+
        {"mixwrite16", kWords, {0x445A00}, 16, 17},
        {"pmove16", kWords, {0x07DC84}, 16, 97},           // move p:(r4)+,x0
        {"do8x2nop", kWords, {0x060880, 0x000000, 0x000000, 0x000000}, 1, 22},  // LA patched below
        {"rep16nop", kWords, {0x0610A0, 0x000000}, 1, 22},
        {"jmp16", kJmp, {}, 16, 49},
        {"jcc-not16", kJcs, {}, 16, 81},                   // jcs, carry clear
        {"jclr-io-16", kJclr, {}, 16, 67},                 // jclr #7,x:$ffffc5 (taken)
        {"movep-io16", kWords, {0x084405}, 16, 17},        // movep x:$ffffc5,x0
        {"jsr-rts8", kWords, {0x0D003E}, 8, 50},           // jsr $3e (an rts there)
        {"agu8", kWords, {0x209000, 0x45E000}, 8, 41},     // move x0,r0 / move x:(r0),x1
        {"acc-store8", kWords, {0x2000D2, 0x218500}, 8, 25},  // mac x0,y0,a / move a1,x1
        {"div16", kWords, {0x018040}, 16, 17},             // div x0,a
        {"poll8", kPoll, {}, 8, 43},                       // inc b / jclr #7,x:$ffffc5
        {"long16", kWords, {0x42D900}, 16, 17},            // move l:(r1)+,x
        {"add#16", kWords, {0x0140C8, 0x000001}, 16, 33},  // add #1,b
    };
    constexpr uint32_t kOrg = 0x40;
    auto cycles_for = [](const Row& row, uint32_t passes) {
        Prog p;
        while (p.here() < kOrg) p.nop();
        p.w[0] = 0x0C0000 | kOrg;                          // jmp to the program
        p.w[0x3E] = 0x00000C;                              // rts
        p.movei(R0 + 1, 0x300).movei(R0 + 5, 0x300).movei(R0 + 2, 0x1400).movei(R0 + 3, 0xC00).movei(R0 + 4, 0x40);
        for (uint32_t m = 1; m <= 5; ++m) p.op(0x05F420 | m, 15);   // movec #15,m1..m5
        p.movei(X0, 0x300).movei(Y0, 0x100).alu(kClrB).alu(kClrA);
        p.op(0x060080 | ((passes & 0xFF) << 8) | ((passes >> 8) & 0xF), 0);   // do #passes,LA
        const uint32_t la_word = p.here() - 1, body = p.here();
        for (int i = 0; i < row.n; ++i) {
            switch (row.kind) {
            case kWords: for (uint32_t w : row.w) p.op(w); break;
            case kJmp: p.jmp(p.here() + 1); break;
            case kJcs: p.jcc(8, p.here() + 1); break;
            case kJclr: p.op(0x0A8587, p.here() + 2); break;
            case kPoll: p.op(0x000009); p.op(0x0A8587, p.here() + 2); break;
            }
        }
        if (!strcmp(row.name, "do8x2nop")) p.w[body + 1] = body + 3;
        p.nop();
        p.w[la_word] = p.here() - 1;
        auto c = load(p);
        run(*c, p, 400000);
        return c->cycles;
    };
    // Not modelled yet: the pipeline interlocks (an address register written
    // by a move and used for an address by the next instruction: +3; an
    // accumulator an ALU op wrote moved out by the next: +1), and a taken
    // JCLR (+2 a pass) or RTS (+1) to the loop's last address.  A row in
    // this list that matches fails too, so the list only shrinks.
    const char* const known[] = {"jclr-io-16", "jsr-rts8", "agu8", "acc-store8", "poll8"};
    for (const Row& row : rows) {
        const uint64_t per_pass = (cycles_for(row, 2000) - cycles_for(row, 1000)) / 1000;
        bool is_known = false;
        for (const char* k : known) is_known |= !strcmp(k, row.name);
        CHECK((per_pass == row.cycles) != is_known, "snd_T %s: %llu cycles a pass, console %llu%s", row.name,
              (unsigned long long)per_pass, (unsigned long long)row.cycles, is_known ? " (listed as known)" : "");
    }
    // The frame budget at the DSPs' clock: 133.3 MHz over 1500 frames a second.
    CHECK(make_apu()->gp_cycles_per_frame == 88888, "GP cycles a frame %llu",
          (unsigned long long)make_apu()->gp_cycles_per_frame);
}

static void test_silicon_loops() {
    // REP #0: the next instruction is not executed at all; LC and CCR kept.
    Prog p;
    p.alu(kClrA).movei(X0, 1).movec_imm(0x1F /* lc */, 0x55).rep_imm(0).alu(kAddX0A);
    auto c = load(p);
    run(*c, p);
    CHECK(c->acc[0] == 0 && c->lc == 0x55 && (c->sr & kSrZ), "rep #0: a=%llX lc=%X sr=%06X",
          (unsigned long long)c->acc[0], c->lc, c->sr);

    // DO #0 / DO x0 (= 0) annul the loop: on at LA+1, no frame left.
    Prog q;
    q.alu(kClrA).do_imm(0, 3).op(0x000008).nop()          // 0-3
     .movei(X0, 0).op(0x06C400, 9).op(0x000008).nop();    // 4-9
    c = load(q);
    run(*c, q);
    CHECK(c->acc[0] == 0 && (c->sp & 0xF) == 0 && !(c->sr & kSrLF) && c->sc == 0,
          "do #0 / do x0=0: a=%llX sp=%X sr=%06X", (unsigned long long)c->acc[0], c->sp, c->sr);

    // Nested loops sharing LA: when the inner one ends the outer one goes on
    // past LA (one loop end per instruction); ENDDO then ends it.
    Prog r;
    r.alu(kClrA).do_imm(3, 6).do_imm(2, 6).nop().op(0x000008)         // 0-6: inc a at LA
     .op(0x00008C);                                                     // 7: enddo
    c = load(r);
    run(*c, r);
    CHECK(acc0(c->acc[0]) == 2 && (c->sp & 0xF) == 0 && !(c->sr & kSrLF), "shared LA: a0=%u sp=%X sr=%06X",
          acc0(c->acc[0]), c->sp, c->sr);

    // SC counts pushes and pops: an unbalanced movec x0,ssh leaves 1.
    Prog s;
    s.do_imm(2, 3).nop().nop().op(0x04C4BC);                         // movec x0,ssh
    c = load(s);
    run(*c, s);
    CHECK(c->sc == 1 && (c->sp & 0xF) == 1, "sc: %X sp=%X", c->sc, c->sp);
}

// DO loops whose last instructions the DSP56300 manual restricts: the
// console's results for 31 programs (Emusyne hardware research, raddad772:
// snd_G10; the programs follow the probe's sd_l_program, GPL-2.0-or-later).
// Each program counts its passes in r3 and stores at X:$80-$9F: $80 passes,
// $81 r4 (a side target's, a subroutine's or a repeated move's count),
// $85 AF7E50 past the loop with LC, SP, SR, LA at $86, $87, $8C, $8D;
// $90 5D5D5D at the side target with LC, SP, SR, LA, r3 at $91-$95; $8E a
// runaway (more than 12 passes); $8F an exception; $9F D0D0D0 the end.
// "NO END": the console never got to the end (X:$80-$9F stay 0).
namespace g10 {
enum { kX0 = 4, kA = 14, kR0 = 16 };
enum { kGE = 1, kGT = 7, kLT = 9 };
constexpr uint32_t kEnd = 0x98, kSide = 0xA0, kSub = 0xB8, kAfter = 0xC0, kRunaway = 0xE0;
enum { JGE_LA, JLT_LA, JMP_LA, JMP_LA1, JLT_LA1, JMP2_LA, JSR_LA1, JCLR_LA, JSET_LA, ENDDO_LA,
       ENDDO_LA1, ENDDO_LA2, REP_LA1, REP_LA, BRK_LA, BRK_LA1, NEST_LA, NEST_LA1, LC_LA1, LC_LA,
       BLT_LA, IMM_LA, RTS_LA, INTO_LA, TOP_LA, FOREVER, ONE_WORD, ZERO, REP_ZERO, SSH_LA1,
       JMP_LA2, kCount };
// The console's X:$80-$9F per case ("v*n" = n words v); "" = NO END.
const char* const kResult[kCount] = {
    "5 0*4 AF7E50 AB12 0*5 C00319 C0 0*17 D0D0D0",
    "1*2 0*3 AF7E50 4 2 0*4 C08319 108 0*2 5D5D5D 4 2 C08319 108 1 0*9 D0D0D0",
    "1*2 0*3 AF7E50 4 2 0*4 C08319 108 0*2 5D5D5D 4 2 C08319 108 1 0*9 D0D0D0",
    "1*2 0*3 AF7E50 5 2 0*4 C08319 109 0*2 5D5D5D 5 2 C08319 109 1 0*9 D0D0D0",
    "1*2 0*3 AF7E50 5 2 0*4 C08319 109 0*2 5D5D5D 5 2 C08319 109 1 0*9 D0D0D0",
    "1*2 0*3 AF7E50 4 2 0*4 C08319 109 0*2 5D5D5D 4 2 C08319 109 1 0*9 D0D0D0",
    "5*2 0*3 AF7E50 AB12 0*5 C00319 C0 0*17 D0D0D0",
    "1*2 0*3 AF7E50 4 2 0*4 C08319 109 0*2 5D5D5D 4 2 C08319 109 1 0*9 D0D0D0",
    "5 0*4 AF7E50 AB12 0*5 C00319 C0 0*17 D0D0D0",
    "",
    "",
    "1 0*4 AF7E50 AB12 0*5 C00319 C0 0*17 D0D0D0",
    "5 F 0*3 AF7E50 AB12 0*5 C00319 C0 0*17 D0D0D0",
    "D 0*4 AF7E50 1 2 0*4 C08310 108 1 0*16 D0D0D0",
    "1 0*4 AF7E50 AB12 0*5 C00319 C0 0*17 D0D0D0",
    "",
    "1 3 0*3 AF7E50 5 2 0*4 C08319 10A 0*17 D0D0D0",
    "5 F 0*3 AF7E50 AB12 0*5 C00319 C0 0*17 D0D0D0",
    "1 0*4 AF7E50 AB12 0*5 C00319 C0 0*17 D0D0D0",
    "2 0*4 AF7E50 1 0*5 C00319 C0 0*17 D0D0D0",
    "1*2 0*3 AF7E50 4 2 0*4 C08319 108 0*2 5D5D5D 4 2 C08319 108 1 0*9 D0D0D0",
    "5 0*4 AF7E50 AB12 0*5 C00319 C0 0*17 D0D0D0",
    "2 0*4 AF7E50 3 1 0*4 C08319 118 0*17 D0D0D0",
    "5*2 0*3 AF7E50 AB12 0*5 C00319 C0 0*17 D0D0D0",
    "D 0*4 AF7E50 AB12 0*5 C00310 C0 1 0*16 D0D0D0",
    "1 0*4 AF7E50 AB11 2 0*4 C18319 10B 0*17 D0D0D0",
    "5 0*4 AF7E50 AB12 0*5 C00314 C0 0*17 D0D0D0",
    "0*5 AF7E50 AB12 0*5 C00314 C0 0*17 D0D0D0",
    "0*5 AF7E50 AB12 0*5 C00314 C0 0*17 D0D0D0",
    "2 0*2 C0 0 AF7E50 3 0*5 C08319 10A 0*17 D0D0D0",
    "1*2 0*3 AF7E50 5 2 0*4 C08319 10A 0*2 5D5D5D 5 2 C08319 10A 1 0*9 D0D0D0",
};

struct Builder {
    uint32_t p[0x800];
    unsigned n = 0;
    void w(uint32_t v) { p[n++] = v & 0xFFFFFF; }
    void w2(uint32_t a, uint32_t b) { w(a); w(b); }
    static uint32_t rb(int r) { return 0x400000u | uint32_t(r & 0x18) << 17 | uint32_t(r & 7) << 16; }
    void imm(int r, uint32_t v) { w2(rb(r) | 0xF400, v); }            // move #v,r
    void stx(int r, uint32_t a) { w2(rb(r) | 0x7000, a); }            // move r,x:a
    void setx(uint32_t a, uint32_t v) { imm(kX0, v); stx(kX0, a); }
    void save(uint32_t ctl, uint32_t a) { w2(0x057000 | ctl, a); }    // movec ctl,x:a
    void mv(int to, int from) { w(0x200000u | uint32_t(from) << 13 | uint32_t(to) << 8); }
    void bump(int rn) { w(0x205800u | uint32_t(rn) << 8); }           // move (rn)+
    void cmpi(uint32_t v) { w2(0x0140C5, v); }                        // cmp #v,a
    void j(int cc, unsigned t) { w(0x0E0000u | uint32_t(cc) << 12 | (t & 0xFFF)); }
    void jmp(unsigned t) { w(0x0C0000u | (t & 0xFFF)); }
};

inline void build(Builder& b, int v) {
    for (uint32_t& x : b.p) x = 0x0C0000 | kEnd;
    for (unsigned k = 0; k < 0x40; ++k) b.p[k] = 0;
    b.p[0] = 0x0C0040;                         // reset: jmp $40
    b.p[2] = 0x0D0030;                         // stack error: jsr $30
    b.p[4] = 0x0D0038;                         // illegal instruction: jsr $38
    const uint32_t h[2][5] = {{0x44F400, 0x5E5E5E, 0x447000, 0x8F, 0x0C0000 | kEnd},
                              {0x44F400, 0x11EE60, 0x447000, 0x8F, 0x0C0000 | kEnd}};
    for (unsigned k = 0; k < 5; ++k) { b.p[0x30 + k] = h[0][k]; b.p[0x38 + k] = h[1][k]; }
    b.n = 0x40;
    b.w2(0x05F439, 0xC00300);                  // SR as at reset
    b.w2(0x05F43F, 0xAB12); b.w2(0x05F43E, kAfter);   // LC, LA
    b.w(0x330000); b.w(0x340000);              // r3 = r4 = 0
    b.w2(0x05F423, 0xFFFFFF); b.w2(0x05F424, 0xFFFFFF);
    b.w(0x20001B);                             // clr b
    b.jmp(0x100);
    b.n = kEnd; b.setx(0x9F, 0xD0D0D0); b.jmp(b.n);
    b.n = kSide; b.bump(4); b.setx(0x90, 0x5D5D5D);
    b.save(0x3F, 0x91); b.save(0x3B, 0x92); b.save(0x39, 0x93); b.save(0x3E, 0x94);
    b.stx(kR0 + 3, 0x95); b.jmp(kAfter);
    b.n = kSub; b.bump(4); b.w(0x00000C);
    b.n = kAfter; b.setx(0x85, 0xAF7E50);
    b.save(0x3F, 0x86); b.save(0x3B, 0x87); b.save(0x39, 0x8C); b.save(0x3E, 0x8D);
    b.stx(kR0 + 3, 0x80); b.stx(kR0 + 4, 0x81); b.jmp(kEnd);
    b.n = kRunaway; b.setx(0x8E, 1); b.jmp(kAfter);
    b.n = 0x100;
    unsigned loop_at = 0;
    if (v == RTS_LA) { b.w(0x0D0110); b.jmp(kAfter); b.n = 0x110; }   // the loop in a subroutine
    if (v == REP_ZERO) { b.w(0x062220); b.bump(4); b.jmp(kAfter); return; }   // rep x:$22 (0)
    if (v == FOREVER) b.w2(0x000203, 0);       // do forever
    else if (v == ZERO) b.w2(0x062200, 0);     // do x:$22 (0)
    else b.w2(0x060580, 0);                    // do #5
    loop_at = b.n - 1;
    const unsigned top = b.n;
    b.bump(3);
    if (v != ONE_WORD) {
        b.mv(kA, kR0 + 3); b.cmpi(12); b.j(kGT, kRunaway); b.w(0);
        unsigned inner = 0;
        switch (v) {
        case JGE_LA:   b.j(kGE, kSide); break;
        case JLT_LA:   b.j(kLT, kSide); break;
        case JMP_LA:   b.jmp(kSide); break;
        case JMP_LA1:  b.jmp(kSide); b.w(0); break;
        case JMP_LA2:  b.jmp(kSide); b.w(0); b.w(0); break;
        case JLT_LA1:  b.j(kLT, kSide); b.w(0); break;
        case JMP2_LA:  b.w2(0x0AF080, kSide); break;
        case JSR_LA1:  b.w(0x0D0000 | kSub); b.w(0); break;
        case JCLR_LA:  b.w2(0x0A2280, kSide); break;            // jclr #0,x:$22
        case JSET_LA:  b.w2(0x0A22A0, kSide); break;
        case ENDDO_LA: b.w(0x00008C); break;
        case ENDDO_LA1: b.w(0x00008C); b.w(0); break;
        case ENDDO_LA2: b.w(0x00008C); b.w(0); b.w(0); break;
        case REP_LA1:  b.w(0x0603A0); b.bump(4); break;
        case REP_LA:   b.w(0x0603A0); break;
        case BRK_LA:   b.w(0x000219); break;                    // brklt
        case BRK_LA1:  b.w(0x000219); b.w(0); break;
        case NEST_LA:  b.w2(0x060380, 0); inner = b.n - 1; b.bump(4); b.p[inner] = b.n - 1; break;
        case NEST_LA1: b.w2(0x060380, 0); inner = b.n - 1; b.bump(4); b.p[inner] = b.n - 1; b.w(0); break;
        case LC_LA1:   b.w2(0x05F43F, 1); b.w(0); break;
        case LC_LA:    b.w2(0x05F43F, 1); break;
        case BLT_LA: {
            const uint32_t d = (kSide - b.n) & 0x1FF;
            b.w(0x059400 | ((d >> 5) & 15) << 6 | (d & 31));
            break;
        }
        case IMM_LA:   b.imm(kX0, 0x123456); break;
        case RTS_LA:   b.w(0x00000C); break;
        case INTO_LA:  b.jmp(b.n + 2); b.w(0); b.bump(4); break;
        case TOP_LA:   b.jmp(top); break;
        case FOREVER:  b.w2(0x0140C5, 5); b.w(0x000217); b.w(0); break;   // cmp #5,a / brkgt / nop
        case ZERO:     b.w(0); break;
        case SSH_LA1:  b.save(0x3C, 0x83); b.w(0); break;       // movec ssh,x:$83 at LA-2, LA-1
        default: break;
        }
    }
    b.p[loop_at] = b.n - 1;
    if (v == REP_LA) b.bump(4);
    if (v == ENDDO_LA || v == ENDDO_LA1 || v == ENDDO_LA2) b.w(0);
    b.jmp(kAfter);
}

inline std::vector<uint32_t> expand(const char* s) {
    std::vector<uint32_t> out;
    while (*s) {
        char* e;
        const uint32_t v = (uint32_t)strtoul(s, &e, 16);
        unsigned count = 1;
        if (*e == '*') count = (unsigned)strtoul(e + 1, &e, 10);
        out.insert(out.end(), count, v);
        s = *e ? e + 1 : e;
    }
    out.resize(32, 0);
    return out;
}
} // namespace g10

static void test_silicon_loop_ends() {
    using namespace g10;
    const char* const names[kCount] = {
        "jcc not taken at LA", "jcc taken at LA", "jmp at LA", "jmp at LA-1", "jcc taken at LA-1",
        "2-word jmp ending at LA", "jsr at LA-1", "jclr taken ending at LA", "jset not taken ending at LA",
        "enddo at LA", "enddo at LA-1", "enddo at LA-2", "rep at LA-1", "rep at LA", "brk taken at LA",
        "brk taken at LA-1", "two loops, one LA", "inner LA = outer LA-1", "LC = 1 written at LA-2,-1",
        "LC = 1 written ending at LA", "bcc taken at LA", "2-word move ending at LA", "rts at LA", "jmp to LA",
        "jmp to the top at LA", "do forever, brk at LA-1", "one-word body", "count 0", "rep 0",
        "ssh read at LA-1", "jmp at LA-2"};
    // Not modelled yet (the list only shrinks): a taken jump, branch or RTS
    // at LA steps LC and leaves the loop when it runs out, the jump still
    // taken (JSR at LA keeps xemu's rule, which DirectSound relies on, see
    // op_rts); ENDDO at LA or LA-1 and a taken BRK at LA-1 hang the core;
    // REP or an LC write at LA, and SSH read at LA-1, act late.
    bool kKnown[kCount] = {};
    for (int v : {JLT_LA, JMP_LA, JMP2_LA, JCLR_LA, BLT_LA, RTS_LA, TOP_LA, ENDDO_LA, ENDDO_LA1, BRK_LA1,
                  REP_LA, LC_LA, FOREVER, SSH_LA1})
        kKnown[v] = true;
    for (int v = 0; v < kCount; ++v) {
        auto d = std::make_unique<McpxDsp>();
        mcpx_dsp_init(*d, "GP", 0x1800, 0x800, 0x1000);
        Builder b;
        build(b, v);
        for (uint32_t a = 0; a < 0x800; ++a) load_p(d->core, a, b.p[a]);
        mcpx_dsp_run(*d, 20000);
        const std::vector<uint32_t> want = expand(kResult[v]);
        std::string got;
        bool same = true;
        for (uint32_t k = 0; k < 32; ++k) {
            const uint32_t x = d->core.xmem[0x80 + k];
            same &= x == want[k];
            char t[12];
            snprintf(t, sizeof t, " %X", x);
            got += t;
        }
        CHECK(same != kKnown[v], "snd_G10 %s: X:80-9F%s (console: %s)%s", names[v], got.c_str(),
              *kResult[v] ? kResult[v] : "NO END", kKnown[v] ? ": now the same, drop it from kKnown" : "");
    }
}

// WAIT, RESET and STOP on the GP (Emusyne hardware research, raddad772:
// snd_G11): X:$12 is 1 before the instruction, 2 past it; then the program
// counts frames in X:$11.  WAIT stops the core (X:$12 1, no frames), also
// as the frame wait; RESET and STOP go on (X:$12 2, frames counted).
static void test_silicon_wait_stop() {
    using namespace g10;
    const uint32_t words[] = {0x000086, 0x000084, 0x000086, 0x000087};
    const char* const names[] = {"WAIT once", "RESET once", "WAIT as the frame wait", "STOP once"};
    for (int v = 0; v < 4; ++v) {
        auto d = std::make_unique<McpxDsp>();
        mcpx_dsp_init(*d, "GP", 0x1800, 0x800, 0x1000);
        Builder b;
        for (uint32_t& x : b.p) x = 0;
        b.setx(0x12, 1);
        if (v == 2) b.w2(0x08F485, 2);         // movep #2,x:$ffffc5 (clear the frame start)
        b.w(words[v]);
        b.w(0);
        b.setx(0x12, 2);
        const unsigned top = b.n;
        b.w2(0x0A8581, b.n);                   // jclr #1,x:$ffffc5,*: wait for a frame start
        b.w(0x0A8521);                         // bset #1,x:$ffffc5: clear it
        b.w2(Builder::rb(kA) | 0xF000, 0x11); b.w2(0x0140C0, 1); b.stx(kA, 0x11);   // X:$11 += 1
        b.w2(0x08F484, 1);                     // movep #1,x:$ffffc4: frame done
        b.jmp(top);
        for (uint32_t a = 0; a < b.n; ++a) load_p(d->core, a, b.p[a]);
        for (int f = 0; f < 8; ++f) mcpx_dsp_frame(*d, 88888);
        const bool stops = words[v] == 0x000086;
        const uint32_t x12 = d->core.xmem[0x12], x11 = d->core.xmem[0x11];
        CHECK(stops ? x12 == 1 && x11 == 0 : x12 == 2 && x11 >= 7, "snd_G11 %s: X:12 %X frames %X", names[v], x12, x11);
    }
}

static void test_silicon_alu() {
    // SM: saturation at 48 bits, the rounding rail for MPYR, V and L set.
    Prog p;
    movec_long(p, 0x19 /* sr */, 0xD00300);       // SM on
    p.movei(A, 0x7FFFFF).movei(X0, 0x7FFFFF).alu(kAddX0A)
     .movei(X0, 0x800000).movei(Y0, 0x800000).alu(0xD9)   // mpyr x0,y0,b
     .op(0x0457B9);                               // movec sr,r7
    movec_long(p, 0x19, 0xC00300);                // SM off
    auto c = load(p);
    run(*c, p);
    CHECK(c->acc[0] == 0x7FFFFFFFFFFF, "sm add: a=%014llX", (unsigned long long)(c->acc[0] & kMask56));
    CHECK(c->acc[1] == 0x7FFFFF000000, "sm mpyr: b=%014llX", (unsigned long long)(c->acc[1] & kMask56));
    CHECK((c->r[7] & (kSrV | kSrL | kSrSM)) == (kSrV | kSrL | kSrSM), "sm flags: sr=%06X", c->r[7]);

    // IFcc: the operation only if cc holds, CCR untouched; IFcc.U updates it.
    Prog q;
    q.alu(kClrA).movei(X0, 1)
     .op(0x202A40)                                 // add x0,a ifeq
     .op(0x202240)                                 // add x0,a ifne (Z still set: skipped)
     .op(0x203A40);                                // add x0,a ifeq.u
    c = load(q);
    run(*c, q);
    CHECK(c->acc[0] == hi24(2) && !(c->sr & kSrZ), "ifcc: a=%014llX sr=%06X", (unsigned long long)c->acc[0], c->sr);

    // MAX: C set when no transfer happens.
    Prog r;
    r.movei(A, 0x100000).movei(B, 0x200000).alu(0x1D);   // max a,b
    c = load(r);
    run(*c, r);
    CHECK(c->acc[1] == hi24(0x200000) && (c->sr & kSrC), "max: b=%014llX sr=%06X", (unsigned long long)c->acc[1], c->sr);

    // Multiply-with-shift by #0: a zero product (mpy) / D unchanged (mac).
    Prog m;
    m.movei(Y1, 0x400000).movei(A, 0x123456).movei(B, 0x111111)
     .op(0x0100C0)                                 // mpy y1,#0,a
     .op(0x0100CA);                                // mac y1,#0,b
    c = load(m);
    run(*c, m);
    CHECK(c->acc[0] == 0 && c->acc[1] == hi24(0x111111), "mul #0: a=%014llX b=%014llX",
          (unsigned long long)c->acc[0], (unsigned long long)c->acc[1]);
}

static void test_bitfield() {
    Prog p;
    p.movei(A, 0x123456).movei(A0, 0x789ABC)
     .op(0x0C1881, 0x008008)                       // extractu #$008008,a,b: 8 bits at 8
     .movei(X0, 0x0000CD).alu(kClrA)
     .op(0x0C1940, 0x008008);                  // insert #$008008,x0,a: 8 bits at 8
    auto c = load(p);
    run(*c, p);
    CHECK(c->acc[1] == 0x9A, "extractu: b=%014llX", (unsigned long long)c->acc[1]);
    CHECK(c->acc[0] == 0xCD00, "insert: a=%014llX", (unsigned long long)c->acc[0]);

    Prog q;
    q.movei(A, 0x123456).movei(A0, 0x789ABC)
     .movei(X0, 0x000ABC).movei(A, 0x123456).movei(A0, 0)
     .op(0x0C1B88)                                 // merge x0,a
     .movei(B, 0x000100).op(0x0C1E03);             // clb b,b
    c = load(q);
    run(*c, q);
    CHECK(acc1(c->acc[0]) == 0xABC456 && (c->sr & kSrN), "merge: a1=%06X", acc1(c->acc[0]));
    CHECK(acc1(c->acc[1]) == 0xFFFFF2 && c->acc[1] < 0, "clb: b=%014llX", (unsigned long long)(c->acc[1] & kMask56));

    Prog r;
    r.movei(A, 0x123456).movei(A0, 0x789ABC).op(0x0C1801, 0x008008);   // extract: sign of $9A
    c = load(r);
    run(*c, r);
    CHECK(c->acc[1] == -0x66, "extract: b=%014llX", (unsigned long long)(c->acc[1] & kMask56));

    // NORMF x0,a (x0 < 0: shift left by |x0|), C kept; VSL a,1,(r0)+.
    Prog s;
    s.op(0x0001F9)                                 // ori #$01,ccr
     .movei(A, 0x000010).movei(X0, 0xFFFFFE).op(0x0C1E28)               // normf x0,a
     .movei(B, 0x400000).movei(B0, 0x123456).movei(R0, 0x20).op(0x0BD8D0);  // vsl b,1,(r0)+
    c = load(s);
    run(*c, s);
    CHECK(c->acc[0] == hi24(0x40) && (c->sr & kSrC), "normf: a=%014llX sr=%06X", (unsigned long long)c->acc[0], c->sr);
    CHECK(c->xmem[0x20] == 0x400000 && c->ymem[0x20] == 0x2468AD && c->r[0] == 0x21, "vsl: %06X %06X r0=%06X",
          c->xmem[0x20], c->ymem[0x20], c->r[0]);
}

static void test_mac() {
    Prog p;
    p.movei(X0, 0x400000).movei(Y0, 0x400000)
     .alu(kMpyX0Y0A)                // 0.25
     .alu(kMacX0Y0A)                // 0.5
     .alu(kMacX0Y0A)                // 0.75
     .alu(kMacNegX0Y0A);            // 0.5
    auto c = load(p);
    run(*c, p);
    CHECK(c->acc[0] == hi24(0x400000), "mpy/mac: a=%014llX", (unsigned long long)c->acc[0]);

    // -1 * -1 = +1: needs the extension, E set, no overflow.
    Prog q;
    q.movei(X0, 0x800000).movei(Y0, 0x800000).alu(kMpyX0Y0A);
    c = load(q);
    run(*c, q);
    CHECK(c->acc[0] == (int64_t)0x800000 << 24, "-1*-1: a=%014llX", (unsigned long long)c->acc[0]);
    CHECK((c->sr & kSrE) && !(c->sr & kSrV), "-1*-1 flags %06X", c->sr);

    // MACR convergent rounding: a tie rounds to even.
    Prog r;
    r.movei(X0, 0x400000).movei(Y0, 0x000001)   // product = 2^-24 = half an LSB of a1
     .movei(A, 0x000001)                        // a1 odd
     .alu(kMacrX0Y0A)                           // 1 + 0.5 -> 2 (even)
     .movei(B, 0x000002).alu(kMacrX0Y0A | 8);   // b: 2 + 0.5 -> 2 (even)
    c = load(r);
    run(*c, r);
    CHECK(c->acc[0] == hi24(0x000002), "macr tie up: a=%014llX", (unsigned long long)c->acc[0]);
    CHECK(c->acc[1] == hi24(0x000002), "macr tie down: b=%014llX", (unsigned long long)c->acc[1]);

    // RND with two's-complement rounding (SR.RM) rounds a tie up.
    Prog s;
    s.movei(A, 0x000002).movei(A0, 0x800000)
     .movei(X0, kSrReset | kSrRM).op(0x04C4B9)    // movec x0,sr (RM)
     .alu(kRndA);
    c = load(s);
    run(*c, s);
    CHECK(c->acc[0] == hi24(0x000003), "rnd (RM): a=%014llX", (unsigned long long)c->acc[0]);

    // DIV: 0.25 / 0.5 = 0.5, 24 steps under REP; quotient in a0.
    Prog t;
    t.movei(A, 0x200000).movei(X0, 0x400000)
     .op(0x00FEB9)                  // andi #$fe,ccr (clear C)
     .rep_imm(24)
     .op(0x018040);                 // div x0,a
    c = load(t);
    run(*c, t);
    CHECK(acc0(c->acc[0]) == 0x400000, "div: a0=%06X", acc0(c->acc[0]));
}

static void test_moves() {
    // The ALU reads x0 before the parallel move overwrites it.
    Prog p;
    p.movei(X0, 0x100000).movei(R0, 0).movei(A, 0)
     .movem_ea(X0, kSpaceX, 0x18 /* (r0)+ */, 1, kAddX0A);
    auto c = load(p);
    c->xmem[0] = 0x200000;
    run(*c, p);
    CHECK(c->acc[0] == hi24(0x100000), "pre-ALU source: a=%014llX", (unsigned long long)c->acc[0]);
    CHECK(c->xy[0] == 0x200000 && c->r[0] == 1, "move result x0=%06X r0=%X", c->xy[0], c->r[0]);

    // Limiting: a = +2.0 moved to x0 gives $7FFFFF and sets L.
    Prog q;
    q.movei8(A2, 0x01).mover(A, X0).movem_aa(A, kSpaceY, 5, 0);
    c = load(q);
    run(*c, q);
    CHECK(c->xy[0] == 0x7FFFFF, "limited x0=%06X", c->xy[0]);
    CHECK(c->ymem[5] == 0x7FFFFF, "limited y:5=%06X", c->ymem[5]);
    CHECK(c->sr & kSrL, "limit sets L: %06X", c->sr);

    // Short immediates: fractional to data registers, integer to others.
    Prog r;
    r.movei8(X1, 0x12).movei8(N0 + 3, 0x34).movei8(B, 0x80);
    c = load(r);
    run(*c, r);
    CHECK(c->xy[1] == 0x120000 && c->n[3] == 0x34, "short imm x1=%06X n3=%06X", c->xy[1], c->n[3]);
    CHECK(c->acc[1] == hi24(0x800000), "short imm b=%014llX", (unsigned long long)c->acc[1]);

    // XY move with MAC: mac x0,y0,a x:(r0)+,x0 y:(r4)+,y0, twice.
    Prog s;
    s.movei(R0, 0).movei(R0 + 4, 0).alu(kClrA).op(0xF098D2).op(0xF098D2);
    c = load(s);
    c->xmem[0] = c->xmem[1] = 0x400000;
    c->ymem[0] = c->ymem[1] = 0x400000;
    run(*c, s);
    CHECK(c->acc[0] == hi24(0x200000), "xy mac: a=%014llX", (unsigned long long)c->acc[0]);
    CHECK(c->r[0] == 2 && c->r[4] == 2, "xy updates r0=%X r4=%X", c->r[0], c->r[4]);

    // L move: a -> L:$10, then L:$10 -> b (a10 form keeps b2).
    Prog t;
    t.movei(A, 0x123456).movei(A0, 0x789ABC)
     .op(0x481000)                  // move a,l:$10   (0100L0LL W0aaaaaa, LLL=100)
     .op(0x419000);                 // move l:$10,b10 (LLL=001, W=1)
    c = load(t);
    run(*c, t);
    CHECK(c->xmem[0x10] == 0x123456 && c->ymem[0x10] == 0x789ABC, "l move out x=%06X y=%06X",
          c->xmem[0x10], c->ymem[0x10]);
    CHECK(acc1(c->acc[1]) == 0x123456 && acc0(c->acc[1]) == 0x789ABC, "l move in b=%014llX",
          (unsigned long long)c->acc[1]);
    // Reserved register codes 0-3 in a register-to-register move, as the EP
    // program uses them: 0x202A41 (move <1>,a2 with ALU $41) reads 0 into a2;
    // 0x202110 (move <1>,<1> with add b,a) only runs the ALU.  No warnings.
    Prog u;
    u.movei8(A2, 0x05).movei(B, 0x100000).movei(A, 0x200000)
     .op(0x202110)
     .op(0x202A41 & ~0xFFu);        // move <1>,a2 alone (ALU byte 0: plain move)
    c = load(u);
    const uint32_t budget = c->warn_budget;
    run(*c, u);
    CHECK(acc1(c->acc[0]) == 0x300000, "reserved-code move still runs the ALU: a=%014llX",
          (unsigned long long)c->acc[0]);
    CHECK(acc2(c->acc[0]) == 0, "reserved source reads 0 into a2: a=%014llX", (unsigned long long)c->acc[0]);
    CHECK(c->warn_budget == budget, "reserved codes do not warn (budget %u -> %u)", budget, c->warn_budget);
}

static void test_loops() {
    // Nested DO: 3 x 4 increments.
    Prog p;
    p.alu(kClrA)                    // 0
     .do_imm(3, 6)                  // 1-2
     .do_imm(4, 5)                  // 3-4
     .op(0x000008)                  // 5: inc a
     .nop();                        // 6
    auto c = load(p);
    run(*c, p);
    CHECK(acc0(c->acc[0]) == 12, "nested do: a0=%u", acc0(c->acc[0]));
    CHECK(!(c->sr & kSrLF) && (c->sp & 0xF) == 0, "loops unwound: sr=%06X sp=%X", c->sr, c->sp);

    // REP restores LC.
    Prog q;
    q.alu(kClrA).movec_imm(0x1F /* lc */, 0x77).rep_imm(10).op(0x000008);
    c = load(q);
    run(*c, q);
    CHECK(acc0(c->acc[0]) == 10, "rep: a0=%u", acc0(c->acc[0]));
    CHECK(c->lc == 0x77, "rep restores lc=%X", c->lc);

    // DO with a two-instruction body and the count from a register.
    Prog r;
    r.alu(kClrA).alu(kClrB).movei(X0, 5)
     .op(0x06C400, 0)               // do x0,end  (0000011011DDDDDD00000000; LA patched below)
     .op(0x000008)                  // inc a
     .op(0x000009);                 // inc b   (end)
    r.w[r.here() - 3] = r.here() - 1;
    c = load(r);
    run(*c, r);
    CHECK(acc0(c->acc[0]) == 5 && acc0(c->acc[1]) == 5, "do x0: a0=%u b0=%u",
          acc0(c->acc[0]), acc0(c->acc[1]));

    // ENDDO / BRKcc: leave a loop early once a reaches 3.
    Prog s;
    s.alu(kClrA).movei(X0, 0x000003);
    const uint32_t d = s.here();
    s.do_imm(100, d + 6)            // body d+2 .. d+6
     .op(0x000008)                  // d+2: inc a
     .mover(A0, B1)                 // d+3: b1 = a0
     .op(0x0140CD, 3)               // d+4: cmp #3,b
     .op(0x00021A);                 // d+6: brkeq
    c = load(s);
    run(*c, s);
    CHECK(acc0(c->acc[0]) == 3, "brkcc: a0=%u", acc0(c->acc[0]));
    CHECK(!(c->sr & kSrLF) && (c->sp & 0xF) == 0, "brkcc unwound: sr=%06X sp=%X", c->sr, c->sp);

    // A subroutine call as the loop's last instruction: the return to LA + 1
    // ends the pass (DirectSound effect code was seen to need it).  JSR xxx at LA,
    // then BSR >xxxx with its extension word at LA.
    Prog t;
    t.alu(kClrA).alu(kClrB)         // 0-1
     .do_imm(4, 5)                  // 2-3
     .op(0x000009)                  // 4: inc b
     .jsr(7)                        // 5: jsr sub
     .jmp(9)                        // 6
     .op(0x000008)                  // 7: sub: inc a
     .rts();                        // 8
    c = load(t);
    run(*c, t);
    CHECK(acc0(c->acc[0]) == 4 && acc0(c->acc[1]) == 4, "jsr at la: a0=%u b0=%u",
          acc0(c->acc[0]), acc0(c->acc[1]));
    CHECK(!(c->sr & kSrLF) && (c->sp & 0xF) == 0, "jsr at la unwound: sr=%06X sp=%X", c->sr, c->sp);

    Prog u;
    u.alu(kClrA).alu(kClrB)         // 0-1
     .do_imm(3, 6)                  // 2-3
     .op(0x000009)                  // 4: inc b
     .op(0x0D1080, 9 - 5)           // 5-6: bsr sub (pc-relative)
     .jmp(11)                       // 7
     .nop()                         // 8
     .op(0x000008)                  // 9: sub: inc a
     .rts();                        // 10
    c = load(u);
    run(*c, u);
    CHECK(acc0(c->acc[0]) == 3 && acc0(c->acc[1]) == 3, "bsr at la: a0=%u b0=%u",
          acc0(c->acc[0]), acc0(c->acc[1]));
    CHECK(!(c->sr & kSrLF) && (c->sp & 0xF) == 0, "bsr at la unwound: sr=%06X sp=%X", c->sr, c->sp);

    // More calls at LA (the manual gives no guarantee for a change of flow
    // at LA-2..LA; reported needed by Tomb Raider Legend): JScc taken and
    // not taken, JSR (Rn), and a subroutine that runs a DO loop of its own.
    for (const uint32_t cc : {kCcNE, kCcEQ}) {
        Prog v;
        v.alu(kClrA).alu(kClrB)         // 0-1
         .do_imm(5, 5)                  // 2-3
         .op(0x000009)                  // 4: inc b (b != 0)
         .op(0x0F0000 | (cc << 12) | 7) // 5: jscc sub
         .jmp(9)                        // 6
         .op(0x000008)                  // 7: sub: inc a
         .rts();                        // 8
        c = load(v);
        run(*c, v);
        const uint32_t want = cc == kCcNE ? 5 : 0;
        CHECK(acc0(c->acc[0]) == want && acc0(c->acc[1]) == 5, "jscc(%u) at la: a0=%u b0=%u", cc,
              acc0(c->acc[0]), acc0(c->acc[1]));
        CHECK(!(c->sr & kSrLF) && (c->sp & 0xF) == 0, "jscc(%u) at la unwound: sr=%06X sp=%X", cc, c->sr, c->sp);
    }
    Prog w;
    w.alu(kClrA).alu(kClrB)             // 0-1
     .movei(R0, 9)                      // 2-3: r0 = sub
     .do_imm(3, 7)                      // 4-5
     .op(0x000009)                      // 6: inc b
     .op(0x0BE080)                      // 7: jsr (r0)
     .jmp(11)                           // 8
     .op(0x000008)                      // 9: sub: inc a
     .rts();                            // 10
    c = load(w);
    run(*c, w);
    CHECK(acc0(c->acc[0]) == 3 && acc0(c->acc[1]) == 3, "jsr (r0) at la: a0=%u b0=%u",
          acc0(c->acc[0]), acc0(c->acc[1]));
    CHECK(!(c->sr & kSrLF) && (c->sp & 0xF) == 0, "jsr (r0) at la unwound: sr=%06X sp=%X", c->sr, c->sp);
    Prog x;
    x.alu(kClrA).alu(kClrB)             // 0-1
     .do_imm(3, 5)                      // 2-3: outer loop
     .op(0x000009)                      // 4: inc b
     .jsr(7)                            // 5: jsr sub
     .jmp(12)                           // 6
     .do_imm(2, 10)                     // 7-8: sub: inner loop, 2 passes
     .nop()                             // 9
     .op(0x000008)                      // 10: inc a
     .rts();                            // 11
    c = load(x);
    run(*c, x);
    CHECK(acc0(c->acc[0]) == 6 && acc0(c->acc[1]) == 3, "loop in a sub called at la: a0=%u b0=%u",
          acc0(c->acc[0]), acc0(c->acc[1]));
    CHECK(!(c->sr & kSrLF) && (c->sp & 0xF) == 0, "loop in a sub called at la unwound: sr=%06X sp=%X",
          c->sr, c->sp);
}

static void test_stack() {
    // jsr sub1; sub1: jsr sub2; rts; sub2: movec sp,x0; rts
    Prog p;
    p.jsr(3)                        // 0
     .jmp(8)                        // 1
     .nop()                         // 2
     .jsr(5)                        // 3: sub1
     .rts()                         // 4
     .op(0x0444BB)                  // 5: sub2: movec sp,x0
     .rts()                         // 6
     .nop();                        // 7
    auto c = load(p);
    for (int i = 0; i < 100 && c->pc != 8; ++i) step(*c);
    CHECK(c->pc == 8, "call chain returned, pc=$%X", c->pc);
    CHECK(c->xy[0] == 2, "sp in sub2 = %X", c->xy[0]);
    CHECK((c->sp & 0xF) == 0, "sp balanced = %X", c->sp);

    // SSH as a data stack: push x1, pop into y1.
    Prog q;
    q.movei(X1, 0xABCDEF).op(0x04C5BC).op(0x0447BC);
    c = load(q);
    run(*c, q);
    CHECK(c->xy[3] == 0xABCDEF && (c->sp & 0xF) == 0, "ssh push/pop y1=%06X sp=%X", c->xy[3], c->sp);

    // Underflow sets SE/UF.
    Prog r;
    r.op(0x0447BC);                 // movec ssh,y1 with an empty stack
    c = load(r);
    c->warn_budget = 0;
    step(*c);
    CHECK((c->sp & (kSpSE | kSpUF)) == (kSpSE | kSpUF), "underflow sp=%X", c->sp);
    // Taken 8 stream words after the MOVEC: seven NOPs run, the eighth is the saved PC.
    for (int i = 0; i < 7; ++i) step(*c);
    CHECK(c->pc == kVecStackError && c->fault_left < 0, "stack error vectored, pc=$%X", c->pc);
}

static void test_addressing() {
    // Modulo 4 at base $10: (r0)+ five times wraps to $11.
    Prog p;
    p.movei8(R0, 0x10).movec_imm(0x00 /* m0 */, 3);
    for (int i = 0; i < 5; ++i) p.update(3, 0);
    auto c = load(p);
    run(*c, p);
    CHECK(c->r[0] == 0x11, "modulo (r0)+: r0=%X", c->r[0]);

    // Modulo 5 with (r0)+n0, n0 = 3: 20 -> 23 -> 21 -> 24 -> 22 (buffer $20..$24).
    Prog q;
    q.movei8(R0, 0x20).movei8(N0, 3).movec_imm(0x00, 4);
    for (int i = 0; i < 4; ++i) q.update(1, 0);
    c = load(q);
    run(*c, q);
    CHECK(c->r[0] == 0x22, "modulo (r0)+n0: r0=%X", c->r[0]);

    // (r0)- below the base wraps to the top.
    Prog r;
    r.movei8(R0, 0x10).movec_imm(0x00, 3).update(2, 0);
    c = load(r);
    run(*c, r);
    CHECK(c->r[0] == 0x13, "modulo (r0)-: r0=%X", c->r[0]);

    // Reverse carry (m0 = 0), n0 = 4: 0, 4, 2, 6, 1 (8-point FFT order).
    Prog s;
    s.movei8(R0, 0).movei8(N0, 4).movec_imm(0x00, 0);
    for (int i = 0; i < 4; ++i) s.update(1, 0);
    c = load(s);
    run(*c, s);
    CHECK(c->r[0] == 1, "reverse carry: r0=%X", c->r[0]);

    // Linear by default; (Rn+Nn) does not update Rn.
    Prog t;
    t.movei8(R0 + 1, 0x30).movei8(N0 + 1, 2).movem_ea(X0, kSpaceX, 0x29 /* (r1+n1) */, 1);
    c = load(t);
    c->xmem[0x32] = 0x5A5A5A;
    run(*c, t);
    CHECK(c->xy[0] == 0x5A5A5A && c->r[1] == 0x30, "(r1+n1): x0=%06X r1=%X", c->xy[0], c->r[1]);
}

// The GP's mix buffer is the top 0x400 words of its X RAM (X:$0C00-$0FFF)
// and is also visible at X:$1400-$17FF, the window the DMA descriptors
// read.  Black's GP microcode writes its final speaker mix at the RAM
// address and copies it out through the window: one backing store.
static void test_mixbuf_alias() {
    for (int jit = 0; jit < 2; ++jit) {
        if (jit && !jit_enabled()) continue;
        Prog p;
        p.movei(X0, 0x123456)
         .movem_ea(X0, kSpaceX, 0x30, 0).op(papu::GP_MIXBUF_X + 0x20)   // write the window
         .movem_ea(A, kSpaceX, 0x30, 1).op(papu::GP_MIXBUF_RAM + 0x20)  // read RAM
         .movem_ea(X0, kSpaceX, 0x30, 1).op(papu::GP_MIXBUF_X + 0x40);  // read the window
        auto c = load(p);
        c->xsize = papu::GP_XMEM_WORDS;
        c->xalias_addr = papu::GP_MIXBUF_X;
        c->xalias_base = papu::GP_MIXBUF_RAM;
        c->xalias_size = papu::GP_MIXBUF_WORDS;
        c->xmem[papu::GP_MIXBUF_RAM + 0x40] = 0x654321;
        run(*c, p);
        const char* mode = jit ? "jit" : "interp";
        CHECK(c->xmem[papu::GP_MIXBUF_RAM + 0x20] == 0x123456,
              "%s: window write lands in RAM: %06X", mode, c->xmem[papu::GP_MIXBUF_RAM + 0x20]);
        CHECK(acc1(c->acc[0]) == 0x123456, "%s: RAM read: a1=%06X", mode, acc1(c->acc[0]));
        CHECK(c->xy[0] == 0x654321, "%s: window read: x0=%06X", mode, c->xy[0]);
        CHECK(mem_read(*c, kSpaceX, papu::GP_MIXBUF_X + 0x20) == 0x123456, "%s: mem_read window", mode);
    }
}

// ---- MCPX glue -----------------------------------------------------------

static uint8_t g_scratch[0x10000];

static void scratch_rw(void*, uint8_t* buf, uint32_t addr, uint32_t len, bool to_guest) {
    if (addr + len > sizeof(g_scratch)) { g_fail++; fprintf(stderr, "FAIL scratch range\n"); return; }
    if (to_guest) memcpy(g_scratch + addr, buf, len);
    else memcpy(buf, g_scratch + addr, len);
}

// What the hardware probe reads back (Emusyne hardware research, raddad772):
// a booted core's DMA next and start registers 4000h (snd_G9), FECTL bits
// 18:16 as ones (snd_frames).
static void test_read_back() {
    auto d = std::make_unique<McpxDsp>();
    mcpx_dsp_init(*d, "GP", 0x1800, 0x800, 0x1000);
    mcpx_dsp_bootstrap(*d);
    CHECK(mcpx_dsp_periph_read(d.get(), mcpx_dsp::kRegDmaNext) == 0x4000 &&
              mcpx_dsp_periph_read(d.get(), mcpx_dsp::kRegDmaStart) == 0x4000,
          "after the boot: X:FFFFD4 %06X D5 %06X", mcpx_dsp_periph_read(d.get(), mcpx_dsp::kRegDmaNext),
          mcpx_dsp_periph_read(d.get(), mcpx_dsp::kRegDmaStart));
    auto apu = make_apu();
    apu_write(papu::FECTL, 0x100F, 4, apu.get());
    CHECK(apu_read(papu::FECTL, 4, apu.get()) == 0x7100F, "FECTL reads %X",
          apu_read(papu::FECTL, 4, apu.get()));
}

// A program waiting for its DMA list on a self-branching BRCLR: the passes
// counted at once (mcpx_dsp_run) give the same cycles, instructions and
// state as running them one by one (step() outside a run counts nothing
// ahead); also when the run's budget ends inside the wait.
static void test_dma_poll_ahead() {
    for (const uint64_t budget : {100000ull, 3000ull}) {
        std::unique_ptr<McpxDsp> d[2];
        for (int k = 0; k < 2; ++k) {
            d[k] = std::make_unique<McpxDsp>();
            McpxDsp& m = *d[k];
            mcpx_dsp_init(m, "GP", 0x1800, 0x800, 0x1000);
            m.scratch_rw = scratch_rw;
            const uint32_t desc[7] = {mcpx_dsp::kNodeEol, 0x9E2, 1024, 0x200, 0, 0, 0xFFFF};
            for (uint32_t i = 0; i < 7; ++i) m.core.xmem[0x100 + i] = desc[i];
            const uint32_t prog[] = {0x08F494, 0x000100,     // movep #$100,x:$ffffd4
                                     0x08F496, 0x000001,     // movep #1,x:$ffffd6 (start)
                                     0x0CC507, 0x000000,     // brclr #7,x:$ffffc5,*
                                     0x08F484, 0x000001,     // movep #1,x:$ffffc4 (idle)
                                     0x0C0008};              // jmp *
            for (uint32_t i = 0; i < 9; ++i) load_p(m.core, i, prog[i]);
        }
        mcpx_dsp_run(*d[0], budget);
        Core& b = d[1]->core;
        while (!b.idle && b.cycles < budget) step(b);
        const Core& a = d[0]->core;
        CHECK(a.cycles == b.cycles && a.instructions == b.instructions && a.pc == b.pc && a.idle == b.idle &&
                  b.instructions > 500,
              "poll ahead (budget %llu): cycles %llu/%llu instructions %llu/%llu pc %X/%X", (unsigned long long)budget,
              (unsigned long long)a.cycles, (unsigned long long)b.cycles, (unsigned long long)a.instructions,
              (unsigned long long)b.instructions, a.pc, b.pc);
    }
}

static void test_glue() {
    auto d = std::make_unique<McpxDsp>();
    mcpx_dsp_init(*d, "GP", 0x1800, 0x800, 0x1000);
    d->scratch_rw = scratch_rw;
    memset(g_scratch, 0, sizeof(g_scratch));

    // Scratch -> X:$200, four 24-bit words, then X:$200 -> scratch $40.
    // Format 2 keeps a word in the high three bytes of 32 bits (snd_rings).
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t v = 0xAA000000u | (0x111111u * (i + 1));
        memcpy(g_scratch + 0x10 + i * 4, &v, 4);
    }
    const uint32_t desc[7] = {mcpx_dsp::kNodeEol, 0x9E0 /* scratch, 24-bit, read */, 4, 0x200, 0x10, 0, 0xFFFF};
    for (uint32_t i = 0; i < 7; ++i) d->core.xmem[0x100 + i] = desc[i];
    mcpx_dsp_periph_write(d.get(), mcpx_dsp::kRegDmaNext, 0x100);
    mcpx_dsp_periph_write(d.get(), mcpx_dsp::kRegDmaControl, mcpx_dsp::kDmaActionStart);
    CHECK(d->core.xmem[0x200] == 0xAA1111 && d->core.xmem[0x203] == 0xAA4444,
          "dma read X:200=%06X X:203=%06X", d->core.xmem[0x200], d->core.xmem[0x203]);
    // The data moved at the start; the list runs for its time (snd_G3: a
    // block of 4 words in takes about 270 cycles), then reports its end.
    const uint64_t done = mcpx_dsp::kDmaStartCycles + mcpx_dsp::dma_block_cycles(false, 4, 4);
    CHECK(done == 10 + 269, "4 words in: %llu cycles", (unsigned long long)done);
    d->core.cycles += done - 1;
    CHECK(!(mcpx_dsp_periph_read(d.get(), mcpx_dsp::kRegIrq) & mcpx_dsp::kIrqDmaEol) &&
              (mcpx_dsp_periph_read(d.get(), mcpx_dsp::kRegDmaControl) & mcpx_dsp::kDmaRunning),
          "dma running, no end of list yet");
    d->core.cycles += 1;
    CHECK(mcpx_dsp_periph_read(d.get(), mcpx_dsp::kRegIrq) & mcpx_dsp::kIrqDmaEol, "dma eol flag");
    CHECK(mcpx_dsp_periph_read(d.get(), mcpx_dsp::kRegDmaControl) & mcpx_dsp::kDmaStopped, "dma stopped");
    // Time the core idled between frames counts: a list started before the
    // idle is done when the next frame starts.
    {
        const uint32_t ldesc[7] = {mcpx_dsp::kNodeEol, 0x9E2, 1024, 0x200, 0x10, 0, 0xFFFF};
        for (uint32_t i = 0; i < 7; ++i) d->core.xmem[0x100 + i] = ldesc[i];
        mcpx_dsp_periph_write(d.get(), mcpx_dsp::kRegIrq, mcpx_dsp::kIrqDmaEol);
        mcpx_dsp_periph_write(d.get(), mcpx_dsp::kRegDmaNext, 0x100);
        mcpx_dsp_periph_write(d.get(), mcpx_dsp::kRegDmaControl, mcpx_dsp::kDmaActionStart);
        CHECK(mcpx_dsp_dma_left(*d) == 10 + 4992, "1024 words out: %llu cycles", (unsigned long long)mcpx_dsp_dma_left(*d));
        d->core.idle = true;
        d->frame_cycles = 1000;
        d->idle_credit += 88888 - d->frame_cycles;   // as mcpx_dsp_frame credits it
        CHECK(mcpx_dsp_dma_left(*d) == 0 && (mcpx_dsp_periph_read(d.get(), mcpx_dsp::kRegIrq) & mcpx_dsp::kIrqDmaEol),
              "the list ran on while the core idled");
    }

    d->core.xmem[0x101] = 0x9E2;    // direction: DSP -> scratch
    d->core.xmem[0x104] = 0x40;
    mcpx_dsp_periph_write(d.get(), mcpx_dsp::kRegDmaNext, 0x100);
    mcpx_dsp_periph_write(d.get(), mcpx_dsp::kRegDmaControl, mcpx_dsp::kDmaActionStart);
    uint32_t w;
    memcpy(&w, g_scratch + 0x4C, 4);
    CHECK(w == 0xAA444400, "dma write scratch[4C]=%08X", w);

    // Interleaved, 16-bit, DSP -> scratch: 2 channels of 3 words each at
    // X:$300 (channel-major) go out frame by frame (L R L R L R), the top
    // 16 bits of each word; the same from P memory (word by word).
    for (uint32_t src : {0x300u, mcpx_dsp::kDmaPBase + 0x300u}) {
        for (uint32_t i = 0; i < 6; ++i) {
            const uint32_t v = 0x10000u * (i + 1) + 0x12u * i;
            if (src < mcpx_dsp::kDmaYBase) d->core.xmem[0x300 + i] = v;
            else d->core.pmem[0x300 + i] = v;
        }
        const uint32_t idesc[7] = {mcpx_dsp::kNodeEol, 0x5E3 /* scratch, 16-bit, write, interleaved */,
                                   (3u << 4) | 1u /* 3 blocks, 2 channels */, src, 0x80, 0, 0xFFFF};
        for (uint32_t i = 0; i < 7; ++i) d->core.xmem[0x100 + i] = idesc[i];
        memset(g_scratch + 0x80, 0, 12);
        mcpx_dsp_periph_write(d.get(), mcpx_dsp::kRegDmaNext, 0x100);
        mcpx_dsp_periph_write(d.get(), mcpx_dsp::kRegDmaControl, mcpx_dsp::kDmaActionStart);
        bool ok = true;
        for (uint32_t b = 0; b < 3; ++b)
            for (uint32_t ch = 0; ch < 2; ++ch) {
                uint16_t h;
                memcpy(&h, g_scratch + 0x80 + (b * 2 + ch) * 2, 2);
                const uint32_t k = ch * 3 + b;
                ok &= h == (uint16_t)((0x10000u * (k + 1) + 0x12u * k) >> 8);
            }
        CHECK(ok, "interleaved 16-bit DMA from %s", src < mcpx_dsp::kDmaYBase ? "X" : "P");
    }

    // Circular scratch in whole dwords (snd_rings): a ring given as base
    // $1002, 30 bytes holds 8 words at $1000 (size (29 | 3) + 1); ten words
    // written from offset 0 wrap, the offset written back is 2 words.
    {
        memset(g_scratch + 0x1000, 0, 0x40);
        for (uint32_t i = 0; i < 10; ++i) d->core.xmem[0x400 + i] = 0x010101u * (i + 1);
        const uint32_t cdesc[7] = {mcpx_dsp::kNodeEol, 0x9D2 /* circular, 24-bit, write, write back */, 10,
                                   0x400, 0, 0x1002, 30 - 1};
        for (uint32_t i = 0; i < 7; ++i) d->core.xmem[0x100 + i] = cdesc[i];
        mcpx_dsp_periph_write(d.get(), mcpx_dsp::kRegDmaNext, 0x100);
        mcpx_dsp_periph_write(d.get(), mcpx_dsp::kRegDmaControl, mcpx_dsp::kDmaActionStart);
        const uint32_t want[9] = {0x090909, 0x0A0A0A, 0x030303, 0x040404, 0x050505, 0x060606, 0x070707, 0x080808, 0};
        bool ok = true;
        for (uint32_t i = 0; i < 9; ++i) {
            uint32_t v;
            memcpy(&v, g_scratch + 0x1000 + i * 4, 4);
            ok &= v == want[i] << 8;
        }
        CHECK(ok && d->core.xmem[0x104] == 8, "circular ring in whole dwords, offset %X", d->core.xmem[0x104]);
    }

    // Bootstrap: a program in scratch at offset 0 runs from P:0.  It waits
    // for the start of a frame, acknowledges it, increments X:$10, goes idle,
    // and loops.
    Prog p;
    p.op(0x0A8581, 0)               // 0: jclr #1,x:$ffffc5,0
     .op(0x0A8521)                  // 2: bset #1,x:$ffffc5 (write 1 to clear)
     .alu(kClrA)                    // 3: clr a
     .movem_aa(A0, kSpaceX, 0x10, 1)// 4: move x:$10,a0
     .op(0x000008)                  // 5: inc a
     .movem_aa(A0, kSpaceX, 0x10, 0)// 6: move a0,x:$10
     .op(0x0A8420)                  // 7: bset #0,x:$ffffc4 (idle)
     .jmp(0);                       // 8
    for (uint32_t i = 0; i < p.here(); ++i) memcpy(g_scratch + i * 4, &p.w[i], 4);
    mcpx_dsp_reset(*d);
    mcpx_dsp_bootstrap(*d);
    // Before a frame starts the program spins on the start bit.
    mcpx_dsp_run(*d, 200);
    CHECK(d->core.xmem[0x10] == 0, "no work before frame start");
    for (int f = 0; f < 3; ++f) mcpx_dsp_frame(*d, 10000);
    CHECK(d->core.xmem[0x10] == 3, "three frames ran: X:10=%X", d->core.xmem[0x10]);
    CHECK(d->core.idle && d->frame_cycles < 100, "idle after work, %llu cycles",
          (unsigned long long)d->frame_cycles);
}

// ---- APU frames on the APU thread ----------------------------------------
// A synthetic DirectSound-like workload: a GP program that, each frame,
// counts in X:$10 and DMAs the count to scratch $810 (a command word) and
// four words to output FIFO 0; four voices in the 2D list, two of them
// inactive, so the front end traps on idle voices; and a "CPU" that acks the
// traps, turns voices off now and then, polls and writes the GP's memory.
// Run with frames inline (deterministic) and on the APU thread, the
// guest-visible state must be the same at every device tick.  (The CPU's
// writes to voice memory wait for the frame job: a voice-list scan racing
// them, as the hardware's does, could see either value.)

namespace {

constexpr uint32_t kRamSize   = 0x100000;
constexpr uint32_t kGpsTable  = 0x10000, kGpsPages = 0x20000;   // scratch: 4 pages
constexpr uint32_t kGpfTable  = 0x11000, kGpfPages = 0x30000;   // FIFOs: 2 pages
constexpr uint32_t kVoices    = 0x40000;
constexpr uint32_t kNotifiers = 0x48000;

struct ApuRig {
    std::vector<uint8_t>       ram = std::vector<uint8_t>(kRamSize);
    std::unique_ptr<McpxApu>  apu = make_apu();
    DeviceEventQueue           events;
    bool                       irq = false;
    uint32_t                   traps = 0;
    DeviceTime                 now = 0;

    void w32(uint32_t pa, uint32_t v) { memcpy(ram.data() + pa, &v, 4); }
    uint32_t r32(uint32_t pa) const { uint32_t v; memcpy(&v, ram.data() + pa, 4); return v; }
    void reg_w(uint32_t off, uint32_t v) { apu_write(off, v, 4, apu.get()); }
    uint32_t reg_r(uint32_t off) { return apu_read(off, 4, apu.get()); }

    explicit ApuRig(bool threaded) {
        apu->mem = {ram.data(), kRamSize};
        apu->irq = {[](void* u, unsigned, bool level) { static_cast<ApuRig*>(u)->irq = level; }, this, 5};
        apu_start_thread(*apu, &events, threaded);

        // Scatter-gather tables.
        for (uint32_t i = 0; i < 4; ++i) w32(kGpsTable + i * 8, kGpsPages + i * 0x1000);
        for (uint32_t i = 0; i < 2; ++i) w32(kGpfTable + i * 8, kGpfPages + i * 0x1000);
        reg_w(papu::GPSADDR, kGpsTable);
        reg_w(papu::GPSMAXSGE, 3);
        reg_w(papu::GPFADDR, kGpfTable);
        reg_w(papu::GPFMAXSGE, 1);
        reg_w(papu::GPOFBASE0, 0);
        reg_w(papu::GPOFEND0, 0x100);
        reg_w(papu::GPOFCUR0, 0);

        // The GP program, at scratch 0 for the boot ROM.
        Prog p;
        p.op(0x0A8581, 0)                   // 0: jclr #1,x:$ffffc5,0 (frame start)
         .op(0x0A8521)                      // 2: bset #1,x:$ffffc5 (ack)
         .alu(kClrA)                        // 3: clr a
         .movem_aa(A0, kSpaceX, 0x10, 1)    // 4: move x:$10,a0
         .op(0x000008)                      // 5: inc a
         .movem_aa(A0, kSpaceX, 0x10, 0)    // 6: move a0,x:$10
         .movei(X0, 0x100)                  // 7: move #$100,x0
         .movem_ea(X0, kSpaceX, 0x30, 0).op(mcpx_dsp::kRegDmaNext)     // move x0,x:$ffffd4
         .movei(X0, mcpx_dsp::kDmaActionStart)
         .movem_ea(X0, kSpaceX, 0x30, 0).op(mcpx_dsp::kRegDmaControl)  // move x0,x:$ffffd6
         .op(0x0A8420)                      // bset #0,x:$ffffc4 (idle)
         .jmp(0);
        for (uint32_t i = 0; i < p.here(); ++i) w32(kGpsPages + i * 4, p.w[i]);

        // DMA descriptors (through the GP window): X:$10 -> scratch $810,
        // then X:$10..$13 -> output FIFO 0.
        const uint32_t d0[7] = {0x108, 0x9E2, 1, 0x10, 0x810, 0, 0xFFFF};
        const uint32_t d1[7] = {mcpx_dsp::kNodeEol, 0x802, 4, 0x10, 0, 0, 0};
        for (uint32_t i = 0; i < 7; ++i) {
            reg_w(papu::GP_BASE + papu::GPXMEM + (0x100 + i) * 4, d0[i]);
            reg_w(papu::GP_BASE + papu::GPXMEM + (0x108 + i) * 4, d1[i]);
        }
        reg_w(papu::GP_BASE + papu::GPRST, papu::GPRST_GPRST | papu::GPRST_GPDSPRST);

        // Voices 0-3 in the 2D list; 1 and 3 inactive.
        for (uint32_t v = 0; v < 4; ++v) {
            w32(kVoices + v * pavs::VOICE_SIZE + pavs::TAR_PITCH_LINK, v == 3 ? pavs::NULL_HANDLE : v + 1);
            w32(kVoices + v * pavs::VOICE_SIZE + pavs::PAR_STATE, (v & 1) ? 0 : pavs::PAR_STATE_ACTIVE);
        }
        reg_w(papu::VPVADDR, kVoices);
        reg_w(papu::FENADDR, kNotifiers);
        reg_w(papu::TVL2D, 0);
        reg_w(papu::TVL3D, pavs::NULL_HANDLE);
        reg_w(papu::TVLMP, pavs::NULL_HANDLE);
        reg_w(papu::FETFORCE1, papu::FETFORCE1_SE2FE_IDLE_VOICE);
        reg_w(papu::IEN, papu::ISTS_GINTSTS | papu::ISTS_FETINTSTS);
        reg_w(papu::SECTL, papu::SECTL_XCNTMODE);
    }
    ~ApuRig() { apu_stop_thread(*apu); }

    // One device tick, as hw_tick_callback does it, then the CPU's part.
    void tick() {
        ++now;
        if (events.has_due(now)) events.commit(now);
        apu_device_tick(*apu, now);
        if (events.has_due(now)) events.commit(now);
        // The CPU: take a front-end trap (relink the idle voice as active,
        // ack, resume); every 700 ticks turn voice 2 off; every 100 ticks
        // poll the GP's count and post a command word to X:$20.
        if ((reg_r(papu::FECTL) & papu::FECTL_FEMETHMODE) == papu::FECTL_FEMETHMODE_TRAPPED) {
            ++traps;
            const uint32_t v = reg_r(papu::FEDECPARAM) & 0xFFFF;
            if (traps % 3 == 0) {
                apu_wait_frame_job(*apu);
                w32(kVoices + v * pavs::VOICE_SIZE + pavs::PAR_STATE, pavs::PAR_STATE_ACTIVE);
            }
            reg_w(papu::ISTS, papu::ISTS_FETINTSTS);
            reg_w(papu::FECTL, 0);
        }
        if (now % 700 == 0) {
            apu_wait_frame_job(*apu);
            reg_w(pavs::VP_BASE + nv1ba0::VOICE_OFF, 2);
        }
        if (now % 100 == 0) {
            const uint32_t count = reg_r(papu::GP_BASE + papu::GPXMEM + 0x10 * 4);
            reg_w(papu::GP_BASE + papu::GPXMEM + 0x20 * 4, count + (uint32_t)now);
        }
    }

    // What the guest can see now.
    std::vector<uint32_t> visible() {
        std::vector<uint32_t> s;
        for (uint32_t off : {papu::ISTS, papu::FECTL, papu::FEDECMETH, papu::FEDECPARAM,
                             papu::XGSCNT, papu::GPOFCUR0, papu::CVL2D, papu::NVL2D})
            s.push_back(apu->reg(off));
        s.push_back(irq ? 1u : 0u);
        s.push_back(traps);
        s.push_back((uint32_t)apu->idle_queue.size());
        // Guest RAM the GP's DMA writes: its scratch command word and the
        // FIFO 0 buffer (which the AC'97 reads on the CPU thread).
        s.push_back(r32(kGpsPages + 0x810));
        for (uint32_t i = 0; i < 0x100; i += 4) s.push_back(r32(kGpfPages + i));
        return s;
    }
};

} // namespace

static void test_threads() {
    constexpr int kTicks = 20000;   // ~42 frames
    ApuRig det(false), thr(true);
    CHECK(!det.apu->worker.threaded() && thr.apu->worker.threaded(), "rig modes");
    int first_diff = -1;
    uint32_t xgscnt_at_954 = ~0u, xgscnt_at_955 = ~0u;
    for (int t = 1; t <= kTicks; ++t) {
        det.tick();
        thr.tick();
        if (t == 954) xgscnt_at_954 = det.apu->reg(papu::XGSCNT);
        if (t == 955) xgscnt_at_955 = det.apu->reg(papu::XGSCNT);
        if (first_diff < 0 && det.visible() != thr.visible()) first_diff = t;
    }
    CHECK(first_diff < 0, "threaded state differs from deterministic from tick %d", first_diff);
    // The first frame starts at tick 478 and is visible commit_lag_ticks (one frame)
    // later.
    CHECK(xgscnt_at_954 == 0 && xgscnt_at_955 == papu::FRAME_SAMPLES,
          "first frame committed at tick 955: XGSCNT %u then %u", xgscnt_at_954, xgscnt_at_955);
    apu_wait_frame_job(*thr.apu);
    CHECK(det.traps > 10, "front end trapped on idle voices (%u traps)", det.traps);
    const uint32_t count = det.apu->gp.core.xmem[0x10];
    CHECK(count > 20 && count == thr.apu->gp.core.xmem[0x10], "GP ran in the frames the SE did not stall: %u / %u",
          count, thr.apu->gp.core.xmem[0x10]);
    CHECK(det.r32(kGpsPages + 0x810) == thr.r32(kGpsPages + 0x810) && det.r32(kGpsPages + 0x810) != 0,
          "GP command word in scratch: %X / %X", det.r32(kGpsPages + 0x810), thr.r32(kGpsPages + 0x810));
    CHECK(memcmp(det.ram.data() + kGpfPages, thr.ram.data() + kGpfPages, 0x100) == 0 &&
          det.apu->reg(papu::GPOFCUR0) != 0, "FIFO 0 contents and pointer (%X)", det.apu->reg(papu::GPOFCUR0));
    CHECK(det.apu->gp.core.xmem[0x20] == thr.apu->gp.core.xmem[0x20], "GP command word from the CPU");
}

// The sample counter (XGSCNT) counts each sample at 48 kHz, not 32 at a
// time per frame (Emusyne hardware research, raddad772: snd_voice_off waits
// for a sample within a frame, and a counter that jumps by frames hung it).
static void test_xgscnt_per_sample() {
    ApuRig rig(false);
    rig.reg_w(papu::TVL2D, pavs::NULL_HANDLE);   // no voices: the front end never traps
    uint32_t prev = rig.reg_r(papu::XGSCNT), steps = 0, jumps = 0;
    for (int t = 0; t < 4 * 478; ++t) {
        rig.tick();
        const uint32_t now = rig.reg_r(papu::XGSCNT);
        if (now != prev) ++steps;
        if (now < prev || now - prev > 1) ++jumps;
        prev = now;
    }
    CHECK(jumps == 0 && steps == prev && prev >= 3 * papu::FRAME_SAMPLES,
          "XGSCNT counts one sample at a time: %u samples in %u steps, %u jumps", prev, steps, jumps);
    // Stopped mid-frame (SECTL mode 0, snd_A13_modes): it stays where it is.
    for (int t = 0; t < 200; ++t) rig.tick();
    const uint32_t at_stop = rig.reg_r(papu::XGSCNT);
    rig.reg_w(papu::SECTL, 0);
    for (int t = 0; t < 2 * 478; ++t) rig.tick();
    CHECK(at_stop % papu::FRAME_SAMPLES != 0 && rig.reg_r(papu::XGSCNT) == at_stop,
          "a stopped counter keeps its count: %u, then %u", at_stop, rig.reg_r(papu::XGSCNT));
}

// The CPU halts and resumes a trapped front end (as DirectSound does after
// each report, and when it sets the APU up again): the resume does not trap
// within the write, so DirectSound's read-back right after it sees the front
// end running (a trap there was written back and kept it trapped for good).
// The queued idle voices are kept and the next one traps at the next device
// tick (the last voice of a linked group has to be reached).
static void test_fe_resume_traps_at_next_tick() {
    ApuRig rig(false);
    auto trapped = [&] {
        return (rig.reg_r(papu::FECTL) & papu::FECTL_FEMETHMODE) == papu::FECTL_FEMETHMODE_TRAPPED;
    };
    auto device_tick = [&] {
        ++rig.now;
        if (rig.events.has_due(rig.now)) rig.events.commit(rig.now);
        apu_device_tick(*rig.apu, rig.now);
        if (rig.events.has_due(rig.now)) rig.events.commit(rig.now);
    };
    for (int t = 0; t < 5000 && !trapped(); ++t) device_tick();
    const size_t queued = rig.apu->idle_queue.size();
    CHECK(trapped() && queued != 0, "trapped with idle voices queued (%zu)", queued);
    rig.reg_w(papu::ISTS, papu::ISTS_FETINTSTS);
    rig.reg_w(papu::FECTL, papu::FECTL_FEMETHMODE_HALTED);
    rig.reg_w(papu::FECTL, 0);
    CHECK(!trapped() && rig.apu->idle_queue.size() == queued, "resume after a halt: FECTL %X, %zu queued",
          rig.reg_r(papu::FECTL), rig.apu->idle_queue.size());
    device_tick();
    CHECK(trapped() && rig.apu->idle_queue.size() < queued, "the next queued voice traps at the next tick (%zu left)",
          rig.apu->idle_queue.size());
}

// A frame's idle voices are reported one trap at a time; a queued voice the
// CPU unlinks (or turns on again) while it takes an earlier one's trap is
// not reported afterwards: the SE walks the lists as they are in memory.
static void test_idle_report_after_unlink() {
    for (int relink = 0; relink < 2; ++relink) {
        ApuRig rig(false);
        auto trapped = [&] {
            return (rig.reg_r(papu::FECTL) & papu::FECTL_FEMETHMODE) == papu::FECTL_FEMETHMODE_TRAPPED;
        };
        for (int t = 0; t < 5000 && !trapped(); ++t) {
            ++rig.now;
            if (rig.events.has_due(rig.now)) rig.events.commit(rig.now);
            apu_device_tick(*rig.apu, rig.now);
            if (rig.events.has_due(rig.now)) rig.events.commit(rig.now);
        }
        // Voices 0-3 linked in order, 1 and 3 inactive: 1 trapped, 3 queued.
        CHECK(trapped() && (rig.reg_r(papu::FEDECPARAM) & 0xFFFF) == 1 && rig.apu->idle_queue.size() == 1 &&
                  rig.apu->idle_queue.front() == 3,
              "voice 1 trapped, voice 3 queued (param %X, %zu queued)", rig.reg_r(papu::FEDECPARAM),
              rig.apu->idle_queue.size());
        if (relink) rig.w32(kVoices + 3 * pavs::VOICE_SIZE + pavs::PAR_STATE, pavs::PAR_STATE_ACTIVE);
        else rig.w32(kVoices + 2 * pavs::VOICE_SIZE + pavs::TAR_PITCH_LINK, pavs::NULL_HANDLE);   // unlink 3
        rig.reg_w(papu::ISTS, papu::ISTS_FETINTSTS);
        rig.reg_w(papu::FECTL, 0);
        // The next device tick takes the queued voice (and runs the frames
        // owed, whose scan may report voice 1 again: it is still idle).
        apu_device_tick(*rig.apu, ++rig.now);
        CHECK(!(trapped() && (rig.reg_r(papu::FEDECPARAM) & 0xFFFF) == 3),
              "%s voice 3 not reported after the resume (FECTL %X, param %X)", relink ? "re-activated" : "unlinked",
              rig.reg_r(papu::FECTL), rig.reg_r(papu::FEDECPARAM));
    }
}

// XERMU_APU_GP_DUMP's records: the rig's GP DMAs X:$10 to scratch $810 and
// X:$10..$13 to output FIFO 0 every frame.
static void test_gp_dump() {
    ApuRig rig(false);
    rig.apu->gp_dump.file = std::tmpfile();
    CHECK(rig.apu->gp_dump.file != nullptr, "tmpfile");
    if (!rig.apu->gp_dump.file) return;
    rig.apu->gp.dma_trace = apu_gp_dma_trace;
    for (int t = 0; t < 20000; ++t) rig.tick();
    apu_wait_frame_job(*rig.apu);
    FILE* f = rig.apu->gp_dump.file;
    std::rewind(f);
    uint32_t head[8], recs = 0, scratch = 0, fifo = 0, last_frame = 0, count = 0;
    bool frames_ok = true;
    while (std::fread(head, sizeof(head), 1, f) == 1) {
        std::vector<int32_t> w(head[7]);
        if (head[7] && std::fread(w.data(), 4, head[7], f) != head[7]) break;
        ++recs;
        if (head[0] < last_frame) frames_ok = false;
        last_frame = head[0];
        if (head[1] == 0xF && head[2] == 0x10 && head[4] == 0x810 && head[6] == 4 && head[7] == 1) {
            if (scratch && (uint32_t)w[0] != count + 1) frames_ok = false;   // the GP's count, +1 a frame
            count = (uint32_t)w[0];
            ++scratch;
        }
        if (head[1] == 0 && head[2] == 0x10 && head[7] == 4) ++fifo;
    }
    CHECK(recs > 10 && recs == scratch + fifo && scratch == fifo,
          "dump records: %u (scratch %u, FIFO %u)", recs, scratch, fifo);
    CHECK(frames_ok, "records in frame order, the count rising by one");
}

// A FIFO the CPU repositions while a frame is in flight: the frame's output
// goes where the FIFO is at the commit (not at the stale position, where it
// would be played and then overwritten) and the pointer advances from there.
static void test_fifo_moved_in_flight() {
    for (int threaded = 0; threaded < 2; ++threaded) {
        ApuRig rig(threaded != 0);
        // Frame 1 starts at tick 478 and is committed at 955.
        while (rig.now < 600) rig.tick();
        rig.reg_w(papu::GPOFCUR0, 0x80);
        while (rig.now < 955) rig.tick();
        CHECK(rig.r32(kGpfPages + 0x80) == 0x100 && rig.r32(kGpfPages + 0x00) == 0 &&
                  rig.apu->reg(papu::GPOFCUR0) == 0x90,
              "%s: frame output at the moved FIFO position: [80]=%X [00]=%X cur=%X",
              threaded ? "threaded" : "inline", rig.r32(kGpfPages + 0x80), rig.r32(kGpfPages + 0x00),
              rig.apu->reg(papu::GPOFCUR0));
        CHECK(rig.r32(kGpsPages + 0x810) == 0x100, "%s: scratch write at the commit: %X",
              threaded ? "threaded" : "inline", rig.r32(kGpsPages + 0x810));
    }
}

// ---- An effect send through a GP reverb ---------------------------------
// No title run so far sent a voice to an effect bin, so this is the only
// check of the path a GP reverb uses: a voice routed to effect bin 6 only,
// a GP program of our own (a feedback comb filter, the building block of
// reverbs) that reads the bin, keeps its delay line in circular scratch
// memory with separate read and write descriptors (offsets written back,
// the 200-sample ring wrapping inside a 32-sample transfer) and writes the
// result to output FIFO 0: y[n] = x[n] + 0.5 y[n - 200].  Inline and on the
// APU thread.

namespace {

constexpr uint32_t kRvVoices = 0x40000, kRvNotifiers = 0x48000, kRvSge = 0x50000;
constexpr uint32_t kRvBuf = 0x60000;                 // the voice's sample page
constexpr uint32_t kRvDelay = 200;                   // delay line, samples
constexpr uint32_t kRvRing = 0x2000;                 // its scratch base
constexpr uint32_t kRvBin = 6;                       // the effect bin
constexpr uint32_t kRvFrames = 30;

struct ReverbRig : ApuRig {
    std::vector<uint32_t> bin_in, bin0;              // per frame: bin 6 and bin 0 as the GP got them

    static void hook(void* u, McpxApu& apu) {
        auto* r = static_cast<ReverbRig*>(u);
        for (uint32_t i = 0; i < 32; ++i) {
            r->bin_in.push_back(apu.gp.core.xmem[papu::GP_MIXBUF_RAM + kRvBin * 32 + i]);
            r->bin0.push_back(apu.gp.core.xmem[papu::GP_MIXBUF_RAM + i]);
        }
    }

    explicit ReverbRig(bool threaded) : ApuRig(threaded) {
        // ApuRig's setup, then a GP program and a voice of our own.
        reg_w(papu::GP_BASE + papu::GPRST, 0);
        reg_w(papu::FETFORCE1, 0);
        apu->mix_hook = hook;
        apu->mix_user = this;
        reg_w(papu::GPOFEND0, 0x1000);
        reg_w(papu::GPOFCUR0, 0);
        for (uint32_t i = 0; i < 0x2000; i += 4) w32(kGpfPages + i, 0);

        Prog p;
        auto store = [&](uint32_t reg, uint32_t addr) { p.movem_ea(reg, kSpaceX, 0x30, 0).op(addr); };
        p.op(0x0A8581, 0)                    // 0: jclr #1,x:$ffffc5,0 (frame start)
         .op(0x0A8521);                      // 2: bset #1,x:$ffffc5 (ack)
        p.movei(X0, 0x100); store(X0, mcpx_dsp::kRegDmaNext);          // delay line -> X:$200
        p.movei(X0, mcpx_dsp::kDmaActionStart); store(X0, mcpx_dsp::kRegDmaControl);
        p.movei(R0 + 0, papu::GP_MIXBUF_X + kRvBin * 32)                // r0: the effect bin
         .movei(R0 + 1, 0x200)                                          // r1: delayed samples
         .movei(R0 + 2, 0x240)                                          // r2: output
         .movei(Y0, 0x400000);                                          // feedback 0.5
        const uint32_t loop = p.here();
        p.do_imm(32, 0)
         .movem_ea(A, kSpaceX, 0x18, 1)      // move x:(r0)+,a
         .movem_ea(X0, kSpaceX, 0x19, 1)     // move x:(r1)+,x0
         .alu(kMacrX0Y0A)                    // macr x0,y0,a
         .movem_ea(A, kSpaceX, 0x1A, 0);     // move a,x:(r2)+
        p.w[loop + 1] = p.here() - 1;
        p.movei(X0, 0x108); store(X0, mcpx_dsp::kRegDmaNext);          // output -> delay line, FIFO 0
        p.movei(X0, mcpx_dsp::kDmaActionStart); store(X0, mcpx_dsp::kRegDmaControl);
        p.op(0x0A8420)                       // bset #0,x:$ffffc4 (idle)
         .jmp(0);
        for (uint32_t i = 0; i < p.here(); ++i) w32(kGpsPages + i * 4, p.w[i]);
        for (uint32_t i = 0; i < kRvDelay; ++i) w32(kGpsPages + kRvRing + i * 4, 0);

        // Descriptors: circular scratch ($E), 24-bit in 32, offsets written
        // back; read X:$200 <- ring, then write X:$240 -> ring, X:$240 -> FIFO 0.
        const uint32_t ring_last = kRvDelay * 4 - 1;
        const uint32_t rd[7] = {mcpx_dsp::kNodeEol, 0x9D0, 32, 0x200, 0, kRvRing, ring_last};
        const uint32_t wr[7] = {0x110, 0x9D2, 32, 0x240, 0, kRvRing, ring_last};
        const uint32_t ff[7] = {mcpx_dsp::kNodeEol, 0x802, 32, 0x240, 0, 0, 0};
        for (uint32_t i = 0; i < 7; ++i) {
            reg_w(papu::GP_BASE + papu::GPXMEM + (0x100 + i) * 4, rd[i]);
            reg_w(papu::GP_BASE + papu::GPXMEM + (0x108 + i) * 4, wr[i]);
            reg_w(papu::GP_BASE + papu::GPXMEM + (0x110 + i) * 4, ff[i]);
        }
        reg_w(papu::GP_BASE + papu::GPRST, papu::GPRST_GPRST | papu::GPRST_GPDSPRST);

        // Voice 64: a 16-bit one-shot buffer holding one impulse of 0.5 at
        // sample 0, output 0 at full level to bin 6, the other outputs off.
        const int16_t imp = 16384;
        memcpy(ram.data() + kRvBuf, &imp, 2);
        reg_w(papu::VPVADDR, kRvVoices);
        reg_w(papu::VPSGEADDR, kRvSge);
        reg_w(papu::FENADDR, kRvNotifiers);
        reg_w(papu::TVL2D, pavs::NULL_HANDLE);
        auto m = [&](uint32_t method, uint32_t arg) { apu_fe_method(*apu, method, arg); };
        m(nv1ba0::SET_CURRENT_INBUF_SGE, 0);
        m(nv1ba0::SET_CURRENT_INBUF_SGE_OFFSET, kRvBuf);
        using namespace apu_vp;
        m(nv1ba0::SET_CURRENT_VOICE, 64);
        m(nv1ba0::SET_VOICE_CFG_VBIN, kRvBin | (31u << 5) | (31u << 10) | (31u << 16) | (31u << 21) | (31u << 26));
        m(nv1ba0::SET_VOICE_CFG_FMT, (fmt::CS_B16 << fmt::CONTAINER_SHIFT) | (fmt::SS_S16 << fmt::SAMPLE_SIZE_SHIFT) |
                                         31u | (31u << 5));
        m(nv1ba0::SET_VOICE_TAR_VOLA, (0u << 4) | (0xFFFu << 20) | 0xF000F);
        m(nv1ba0::SET_VOICE_TAR_VOLB, 0xFFFFFFFFu);
        m(nv1ba0::SET_VOICE_TAR_VOLC, 0xFFFFFFFFu);
        m(nv1ba0::SET_VOICE_CFG_BUF_BASE, 0);
        m(nv1ba0::SET_VOICE_CFG_BUF_LBO, 0);
        m(nv1ba0::SET_VOICE_CFG_BUF_EBO, 2047);
        m(nv1ba0::SET_VOICE_TAR_PITCH, 0);
        m(nv1ba0::SET_ANTECEDENT_VOICE, 0x10000);
        m(nv1ba0::VOICE_ON, 64);
    }

    void device_tick() {
        ++now;
        if (events.has_due(now)) events.commit(now);
        apu_device_tick(*apu, now);
        if (events.has_due(now)) events.commit(now);
    }
};

int32_t s24(uint32_t w) { return (int32_t)(w << 8) >> 8; }

} // namespace

static void test_reverb_send() {
    std::vector<int32_t> out[2];
    for (int threaded = 0; threaded < 2; ++threaded) {
        const char* mode = threaded ? "threaded" : "inline";
        ReverbRig rig(threaded != 0);
        for (int t = 0; t < 40000 && rig.apu->reg(papu::XGSCNT) < kRvFrames * 32; ++t) rig.device_tick();
        apu_wait_frame_job(*rig.apu);
        const uint32_t n = kRvFrames * 32;
        CHECK(rig.apu->reg(papu::XGSCNT) == n, "%s: %u frames ran", mode, rig.apu->reg(papu::XGSCNT) / 32);
        if (rig.bin_in.size() < n) { CHECK(false, "%s: %zu bin samples", mode, rig.bin_in.size()); continue; }

        // The voice reached the effect bin, and only it: one impulse of 0.5.
        uint32_t nonzero = 0, at = 0;
        bool dry_silent = true;
        for (uint32_t i = 0; i < n; ++i) {
            if (rig.bin_in[i]) { ++nonzero; at = i; }
            dry_silent &= rig.bin0[i] == 0;
        }
        CHECK(nonzero == 1 && rig.bin_in[at] == 0x400000, "%s: bin 6 holds one impulse (%u nonzero, %06X at %u)",
              mode, nonzero, rig.bin_in[at], at);
        CHECK(dry_silent, "%s: nothing in bin 0", mode);

        // The FIFO output against the comb filter computed here
        // (x + y/2, rounded half up: no ties arise from this input).
        std::vector<int32_t> want(n);
        for (uint32_t i = 0; i < n; ++i) {
            const int64_t acc = ((int64_t)s24(rig.bin_in[i]) * 2) + (i >= kRvDelay ? want[i - kRvDelay] : 0);
            want[i] = (int32_t)((acc + 1) >> 1);
        }
        uint32_t bad = 0, first_bad = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const int32_t got = s24(rig.r32(kGpfPages + i * 4) >> 8);   // format 2: high three bytes
            out[threaded].push_back(got);
            if (got != want[i] && !bad++) first_bad = i;
        }
        CHECK(bad == 0, "%s: output differs from the comb filter at %u samples (first %u: %06X, want %06X)",
              mode, bad, first_bad, (uint32_t)out[threaded][first_bad] & 0xFFFFFF, (uint32_t)want[first_bad] & 0xFFFFFF);
        // Echoes: 0.5, 0.25, 0.125, ... every 200 samples.
        bool echoes = at + 4 * kRvDelay < n;
        for (uint32_t k = 0; at + k * kRvDelay < n; ++k) echoes &= out[threaded][at + k * kRvDelay] == (0x400000 >> k);
        CHECK(echoes, "%s: echoes halve every %u samples", mode, kRvDelay);
        CHECK(rig.apu->reg(papu::GPOFCUR0) == n * 4, "%s: FIFO 0 advanced to %X", mode, rig.apu->reg(papu::GPOFCUR0));
        // Both descriptors' offsets written back: 30 x 128 bytes around the 800-byte ring.
        const uint32_t off = (kRvFrames * 128) % (kRvDelay * 4);
        CHECK(rig.apu->gp.core.xmem[0x104] == off && rig.apu->gp.core.xmem[0x10C] == off,
              "%s: ring offsets %X %X, want %X", mode, rig.apu->gp.core.xmem[0x104], rig.apu->gp.core.xmem[0x10C], off);
    }
    CHECK(out[0] == out[1], "inline and threaded output match");
}

// ---- Voice play positions -------------------------------------------------

// Voices advance through their buffers and stream segment lists per frame
// at their pitch, without producing samples.
static void test_voice_positions() {
    auto apu = make_apu();
    std::vector<uint8_t> ram(0x100000);
    apu->mem = {ram.data(), (uint32_t)ram.size()};
    constexpr uint32_t kVoices = 0x10000, kSsl = 0x20000, kNotifiers = 0x30000;
    apu->reg(papu::VPVADDR) = kVoices;
    apu->reg(papu::VPSSLADDR) = kSsl;
    apu->reg(papu::FENADDR) = kNotifiers;
    apu->reg(papu::SECTL) = 0x08;                   // sample counter running
    for (uint32_t l = 0; l < 3; ++l) apu->reg(papu::TVL2D + l * 0x0C) = pavs::NULL_HANDLE;
    auto m = [&](uint32_t method, uint32_t arg) { apu_fe_method(*apu, method, arg); };
    auto field = [&](uint32_t v, uint32_t off) {
        uint32_t x; memcpy(&x, ram.data() + kVoices + v * pavs::VOICE_SIZE + off, 4); return x;
    };
    auto cbo = [&](uint32_t v) { return field(v, pavs::PAR_OFFSET) & pavs::OFFSET_MASK; };
    auto notified = [&](uint32_t v, uint32_t n) { return ram[kNotifiers + 16 * (2 + v * 4 + n) + 15]; };
    auto voice_on = [&](uint32_t v) { m(nv1ba0::SET_ANTECEDENT_VOICE, 0x10000); m(nv1ba0::VOICE_ON, v); };

    // Voice 0: looping buffer, samples 0..63, loop back to 4, pitch 0
    // (32 samples a frame).
    m(nv1ba0::SET_CURRENT_VOICE, 0);
    m(nv1ba0::SET_VOICE_CFG_VBIN + pavs::CFG_FMT, pavs::FMT_LOOP);
    m(nv1ba0::SET_VOICE_CFG_BUF_LBO, 4);
    m(nv1ba0::SET_VOICE_CFG_BUF_EBO, 63);
    voice_on(0);
    // Voice 1: one-shot buffer, samples 0..40, pitch +1 octave (64 a frame).
    m(nv1ba0::SET_CURRENT_VOICE, 1);
    m(nv1ba0::SET_VOICE_CFG_BUF_EBO, 40);
    m(nv1ba0::SET_VOICE_TAR_PITCH, 4096u << 16);
    voice_on(1);
    // Voice 2: persistent stream, SSL A = segments 0-1 (40 samples each),
    // SSL B = segment 2 (100 samples).
    m(nv1ba0::SET_CURRENT_VOICE, 2);
    m(nv1ba0::SET_VOICE_CFG_VBIN + pavs::CFG_FMT, pavs::FMT_STREAM | pavs::FMT_PERSIST);
    m(nv1ba0::SET_CURRENT_SSL, 0);
    const uint32_t lens[3] = {40, 40, 100};
    for (uint32_t i = 0; i < 3; ++i) {
        m(nv1ba0::SET_SSL_SEGMENT_OFFSET + 8 * i, 0x40000 + i * 0x1000);
        m(nv1ba0::SET_SSL_SEGMENT_OFFSET + 8 * i + 4, lens[i]);
    }
    m(nv1ba0::SET_VOICE_SSL_A, (0u << 8) | 2);
    m(nv1ba0::SET_VOICE_SSL_B, (2u << 8) | 1);
    voice_on(2);

    apu_frame(*apu);
    CHECK(cbo(0) == 32 && cbo(2) == 32, "frame 1: cbo0=%u cbo2=%u", cbo(0), cbo(2));
    CHECK(!(field(1, pavs::PAR_STATE) & pavs::PAR_STATE_ACTIVE) && cbo(1) == 40 && notified(1, 0),
          "one-shot buffer ends at EBO with its notifier: cbo=%u state=%08X", cbo(1), field(1, pavs::PAR_STATE));
    CHECK(apu->reg(papu::ISTS) & papu::ISTS_FEVINTSTS, "voice notifier interrupt");
    apu_frame(*apu);
    CHECK(cbo(0) == 4, "looping buffer wraps to LBO: cbo=%u", cbo(0));
    CHECK(cbo(2) == 24 && apu->voice_pos[2].ssl_seg == 1, "stream into segment 1: cbo=%u seg=%u",
          cbo(2), apu->voice_pos[2].ssl_seg);
    CHECK(!notified(2, 0), "SSL A not done yet");
    apu_frame(*apu);
    CHECK(notified(2, pavs::NOTIFIER_SSLA_DONE) && apu->voice_pos[2].ssl_index == 1 && cbo(2) == 16,
          "SSL A done, SSL B playing: index=%u cbo=%u", apu->voice_pos[2].ssl_index, cbo(2));
    CHECK(field(2, pavs::PAR_STATE) & pavs::PAR_STATE_ACTIVE, "stream still active");
    CHECK(cbo(0) == 36, "loop continues: cbo=%u", cbo(0));

    // The completion contract DirectSound's stream service relies on
    // (Rayman Arena's DSound, 0x174931/0x173417): a notifier record's status
    // byte (offset 15) reads 1 when its SSL is done; DirectSound sets it
    // back to 0x80 (in progress) when it has handled it, and the next
    // completion of that SSL writes 1 again.  SSL A is notifier 0, SSL B 1.
    ram[kNotifiers + 16 * (2 + 2 * 4 + 0) + 15] = 0x80;     // DirectSound handled SSL A
    for (int f = 0; f < 3; ++f) apu_frame(*apu);            // 16 + 96 > 100: SSL B done
    CHECK(notified(2, pavs::NOTIFIER_SSLB_DONE) == 1 && apu->voice_pos[2].ssl_index == 0,
          "SSL B done: notifier 1 = %02X, back to SSL A", notified(2, pavs::NOTIFIER_SSLB_DONE));
    CHECK(notified(2, pavs::NOTIFIER_SSLA_DONE) == 0x80, "SSL A's handled status untouched: %02X",
          notified(2, pavs::NOTIFIER_SSLA_DONE));
    ram[kNotifiers + 16 * (2 + 2 * 4 + 1) + 15] = 0x80;     // DirectSound handled SSL B
    for (int f = 0; f < 3; ++f) apu_frame(*apu);            // SSL A (2 x 40) done again
    CHECK(notified(2, pavs::NOTIFIER_SSLA_DONE) == 1 && notified(2, pavs::NOTIFIER_SSLB_DONE) == 0x80,
          "SSL A done again: notifier 0 = %02X, notifier 1 = %02X",
          notified(2, pavs::NOTIFIER_SSLA_DONE), notified(2, pavs::NOTIFIER_SSLB_DONE));
}

// A DSP released from reset runs its program at once, until it idles: the
// program's initialisation is done before the first frame, which then runs
// its frame work.
static void test_run_from_reset() {
    std::vector<uint8_t> ram(kRamSize);
    auto apu = make_apu();
    apu->mem = {ram.data(), kRamSize};
    auto w32 = [&](uint32_t pa, uint32_t v) { memcpy(ram.data() + pa, &v, 4); };
    auto reg_w = [&](uint32_t off, uint32_t v) { apu_write(off, v, 4, apu.get()); };
    for (uint32_t i = 0; i < 4; ++i) w32(kGpsTable + i * 8, kGpsPages + i * 0x1000);
    reg_w(papu::GPSADDR, kGpsTable);
    reg_w(papu::GPSMAXSGE, 3);
    // Init: X:$20 = 1, idle; then per frame: ack, X:$21 += 1, idle.
    Prog p;
    p.alu(kClrA)                        // 0: clr a
     .op(0x000008)                      // 1: inc a
     .movem_aa(A0, kSpaceX, 0x20, 0)    // 2: move a0,x:$20
     .op(0x0A8420)                      // 3: bset #0,x:$ffffc4 (idle)
     .op(0x0A8581, 4)                   // 4: jclr #1,x:$ffffc5,4 (frame start)
     .op(0x0A8521)                      // 6: bset #1,x:$ffffc5 (ack)
     .alu(kClrA)                        // 7: clr a
     .movem_aa(A0, kSpaceX, 0x21, 1)    // 8: move x:$21,a0
     .op(0x000008)                      // 9: inc a
     .movem_aa(A0, kSpaceX, 0x21, 0)    // 10: move a0,x:$21
     .op(0x0A8420)                      // 11: bset #0,x:$ffffc4 (idle)
     .jmp(4);
    for (uint32_t i = 0; i < p.here(); ++i) w32(kGpsPages + i * 4, p.w[i]);
    reg_w(papu::GP_BASE + papu::GPRST, papu::GPRST_GPRST | papu::GPRST_GPDSPRST);
    CHECK(apu->gp.core.xmem[0x20] == 1 && apu->gp.core.xmem[0x21] == 0 && apu->gp.core.idle,
          "GP ran its initialisation at reset: X:20=%X X:21=%X", apu->gp.core.xmem[0x20], apu->gp.core.xmem[0x21]);
    reg_w(papu::SECTL, papu::SECTL_XCNTMODE);
    apu_frame(*apu);
    CHECK(apu->gp.core.xmem[0x21] == 1, "the first frame runs the frame work: X:21=%X", apu->gp.core.xmem[0x21]);
}

// The EP's program comes from the boot ROM's copy of EP scratch memory, as
// the GP's does.  Seen in Halo (HLE, stereo): DirectSound writes nothing
// into EP P memory through the register window before it starts the EP
// (P:$000-$7FF all zero), and with the EP's bootstrap skipped the EP ran
// zeros, its output FIFO cursor stood still and PCM out carried silence
// (the host fell back to the GP's rings).  With it, the EP's program ran,
// idled every run and moved the cursor.  (A lead said only the GP
// bootstraps: rejected by that run.)
static void test_ep_bootstrap() {
    std::vector<uint8_t> ram(kRamSize);
    auto apu = make_apu();
    apu->mem = {ram.data(), kRamSize};
    auto w32 = [&](uint32_t pa, uint32_t v) { memcpy(ram.data() + pa, &v, 4); };
    auto reg_w = [&](uint32_t off, uint32_t v) { apu_write(off, v, 4, apu.get()); };
    for (uint32_t i = 0; i < 4; ++i) w32(kGpsTable + i * 8, kGpsPages + i * 0x1000);
    reg_w(papu::EPSADDR, kGpsTable);
    reg_w(papu::EPSMAXSGE, 3);
    Prog p;
    p.alu(kClrA)                        // 0: clr a
     .op(0x000008)                      // 1: inc a
     .movem_aa(A0, kSpaceX, 0x20, 0)    // 2: move a0,x:$20
     .op(0x0A8420)                      // 3: bset #0,x:$ffffc4 (idle)
     .jmp(4);                           // 4
    for (uint32_t i = 0; i < p.here(); ++i) w32(kGpsPages + i * 4, p.w[i]);
    reg_w(papu::EP_BASE + papu::EPRST, papu::GPRST_GPRST | papu::GPRST_GPDSPRST);
    CHECK(apu->ep.core.pmem[0] == p.w[0] && apu->ep.core.pmem[3] == p.w[3],
          "EP P memory loaded from EP scratch at reset: P:0=%06X", apu->ep.core.pmem[0]);
    CHECK(apu->ep.core.xmem[0x20] == 1 && apu->ep.core.idle, "EP ran its program from reset: X:20=%X",
          apu->ep.core.xmem[0x20]);
}

// EP Y:$800-$FFF is the EP's data ROM: DirectSound's EP program in the
// surround and Dolby Digital modes reads tables there (seen: Y:$800-$FC9
// in Halo, HLE) and writes none.  Reads give the ROM's words, zeros with
// no dump given; writes are dropped; nothing is reported as an access
// outside memory.  Interpreter and compiled code alike.
static void test_ep_yrom() {
    auto apu = make_apu();
    Core& c = apu->ep.core;
    c.warn_budget = 1;                  // an access outside memory would use it up
    Prog p;
    p.movei(R0, 0x800)                  // r0 = $800
     .movei(R0 + 1, 0xFC9)              // r1 = $FC9
     .movem_ea(X0, kSpaceY, 0x20, 1)    // move y:(r0),x0
     .movem_ea(Y0, kSpaceY, 0x21, 1)    // move y:(r1),y0
     .movei(X1, 0x123456)
     .movem_ea(X1, kSpaceY, 0x20, 0)    // move x1,y:(r0) (dropped)
     .movem_ea(Y1, kSpaceY, 0x20, 1);   // move y:(r0),y1
    auto run_ep = [&] {
        reset(c);
        for (uint32_t i = 0; i < p.here(); ++i) load_p(c, i, p.w[i]);
        load_p(c, p.here(), 0x000086);
        run(c, p);
    };
    run_ep();
    CHECK(c.xy[0] == 0 && c.xy[2] == 0 && c.xy[3] == 0, "EP data ROM without a dump reads 0: %06X %06X %06X",
          c.xy[0], c.xy[2], c.xy[3]);
    CHECK(c.warn_budget == 1, "EP data ROM accesses are not outside memory");

    // A synthetic dump (word i = i * 3 + 7, with junk in the top byte).
    std::error_code ec;   // not /tmp or mkstemp: Windows has neither
    const std::string path_s = (std::filesystem::temp_directory_path(ec) /
        ("xermu_test_ep_yrom_" + std::to_string(std::random_device{}()))).string();
    const char* path = path_s.c_str();
    FILE* f = std::fopen(path, "wb");
    CHECK(f != nullptr, "temporary file");
    if (!f) return;
    for (uint32_t i = 0; i < papu::EP_YROM_WORDS; ++i) {
        const uint32_t v = 0xAB000000u | (i * 3 + 7);
        fwrite(&v, 4, 1, f);
    }
    fclose(f);
    CHECK(apu_ep_yrom_load(*apu, path), "EP data ROM loads");
    run_ep();
    CHECK(c.xy[0] == 7 && c.xy[2] == 0x7C9 * 3 + 7, "EP data ROM reads: Y:800=%06X Y:FC9=%06X", c.xy[0], c.xy[2]);
    CHECK(c.xy[3] == 7, "a write to the EP data ROM is dropped: Y:800=%06X", c.xy[3]);
    CHECK(c.warn_budget == 1, "EP data ROM accesses are not outside memory (dump loaded)");

    // A file of another size is refused and the ROM kept.
    f = fopen(path, "ab");
    if (f) { fputc(0, f); fclose(f); }
    CHECK(!apu_ep_yrom_load(*apu, path) && apu->ep.core.yrom && apu->ep.core.yrom[0] == 7,
          "EP data ROM of the wrong size refused");
    remove(path);
    // The GP has no such ROM: its Y space ends at its RAM.
    CHECK(apu->gp.core.yrom_size == 0, "GP has no Y data ROM");
}

// Without a dump of the EP's data ROM, an EP program that reads it and
// never idles is parked after EP_STUCK_RUNS EP runs, until EPRST is
// written again; with a dump, or without ROM reads, it keeps running.
static void test_ep_parking() {
    for (int variant = 0; variant < 3; ++variant) {   // 0: ROM reads, no dump; 1: with a dump; 2: no ROM reads
        std::vector<uint8_t> ram(kRamSize);
        auto apu = make_apu();
        apu->mem = {ram.data(), kRamSize};
        apu->ep.core.warn_budget = 0;
        std::vector<uint32_t> rom(papu::EP_YROM_WORDS, 1);
        if (variant == 1) { apu->ep_yrom = rom; apu->ep.core.yrom = apu->ep_yrom.data(); }
        auto w32 = [&](uint32_t pa, uint32_t v) { memcpy(ram.data() + pa, &v, 4); };
        auto reg_w = [&](uint32_t off, uint32_t v) { apu_write(off, v, 4, apu.get()); };
        for (uint32_t i = 0; i < 4; ++i) w32(kGpsTable + i * 8, kGpsPages + i * 0x1000);
        reg_w(papu::EPSADDR, kGpsTable);
        reg_w(papu::EPSMAXSGE, 3);
        Prog p;
        p.movei(R0, variant == 2 ? 0x10 : 0x800)   // 0-1
         .movem_ea(X0, kSpaceY, 0x20, 1)           // 2: move y:(r0),x0
         .jmp(2);                                  // 3: forever, never idle
        for (uint32_t i = 0; i < p.here(); ++i) w32(kGpsPages + i * 4, p.w[i]);
        const uint32_t run = papu::GPRST_GPRST | papu::GPRST_GPDSPRST;
        reg_w(papu::EP_BASE + papu::EPRST, run);
        reg_w(papu::SECTL, papu::SECTL_XCNTMODE);
        auto frames = [&](uint32_t n) { for (uint32_t i = 0; i < n; ++i) apu_frame(*apu); };
        frames(papu::EP_FRAME_DIV * (papu::EP_STUCK_RUNS + 2));
        const uint64_t ran = apu->ep.frames;
        if (variant == 0) {
            CHECK(apu->ep_parked && ran == papu::EP_STUCK_RUNS, "stuck EP parked after %u runs: ran %llu",
                  papu::EP_STUCK_RUNS, (unsigned long long)ran);
            reg_w(papu::EP_BASE + papu::EPRST, 0);
            reg_w(papu::EP_BASE + papu::EPRST, run);
            CHECK(!apu->ep_parked, "EPRST unparks the EP");
            frames(papu::EP_FRAME_DIV);
            CHECK(apu->ep.frames > ran, "the EP runs again after EPRST: %llu", (unsigned long long)apu->ep.frames);
        } else {
            CHECK(!apu->ep_parked && ran == papu::EP_STUCK_RUNS + 2, "EP %s not parked: ran %llu",
                  variant == 1 ? "with a dump" : "without ROM reads", (unsigned long long)ran);
        }
    }
}

int main() {
    test_alu();
    test_cmpu();
    test_silicon_agu();
    test_manual_rules();
    test_timing();
    test_silicon_pass_cycles();
    test_silicon_loops();
    test_silicon_loop_ends();
    test_silicon_wait_stop();
    test_silicon_alu();
    test_bitfield();
    test_mac();
    test_moves();
    test_loops();
    test_stack();
    test_addressing();
    test_mixbuf_alias();
    test_glue();
    test_dma_poll_ahead();
    test_read_back();
    test_run_from_reset();
    test_ep_bootstrap();
    test_ep_yrom();
    test_ep_parking();
    test_threads();
    test_xgscnt_per_sample();
    test_fe_resume_traps_at_next_tick();
    test_idle_report_after_unlink();
    test_gp_dump();
    test_fifo_moved_in_flight();
    test_voice_positions();
    test_reverb_send();
    printf("test_apu_dsp: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
