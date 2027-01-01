// Differential fuzzing of the JIT against the host CPU.
//
// Random instruction sequences run twice: natively and as guest code
// through the Executor.  Afterwards the registers (with ESP), the flags, the
// x87/SSE state and the data and stack pages must match.
//
// Code, data and stack sit at the same low addresses in this process and in
// guest memory, so even return addresses pushed by CALL agree.
//
// On Linux the native run uses a 32-bit code segment (selector 0x23): a
// 64-bit stub far-returns into 32-bit code that loads the state, runs the
// sequence and saves the state, so the full 32-bit instruction set can be
// generated, including the stack, string instructions and short INC/DEC.
// Elsewhere the sequence runs as 64-bit code, and the generator sticks to
// instructions that behave the same in both modes (no stack, no ESP, no
// string instructions, no short INC/DEC, no [disp32]).
//
// Both runs must execute on the same kind of host core: the JIT runs most
// instructions as themselves, and the flags x86 leaves undefined (OF after
// a multi-bit SHLD/SHRD/ROR, ZF after IMUL, ...) differ between the
// performance and efficiency cores of a hybrid CPU.  On such a CPU the test
// keeps itself on the cores of the type it starts on.
//
// Memory operands address the data area through ESI, which stays fixed
// (string instructions save and restore it), or the stack through ESP.
//
//   test_fuzz [cases] [seed]
// Environment: XERMU_FUZZ_TRACE (print every case), XERMU_FUZZ_FIRST=n
// (skip the cases before n), XERMU_FUZZ_REPRO=file (test_runner image of
// each case; load at 0x200000).

#include "executor.hpp"
#include "log.hpp"
#include "x64.hpp"
#include "insn_dispatch.hpp"
#include "test_executor.hpp"

#include <Zydis/Zydis.h>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <vector>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#else
#  include <sys/mman.h>
#endif
#ifdef __linux__
#  include <sched.h>
#  if defined(__x86_64__) || defined(__i386__)
#    include <cpuid.h>
#  endif
#endif

#if defined(__linux__) && defined(__x86_64__)
#  define FUZZ_COMPAT32 1   // native runs in a 32-bit code segment
#else
#  define FUZZ_COMPAT32 0
#endif

namespace {

// ---- address layout (identical natively and in the guest) -----------------
constexpr uint32_t REGION      = 0x0020'0000;  // start of everything below
constexpr uint32_t PROLOGUE    = 0x0020'0000;  // repro images: setup code
constexpr uint32_t DATA_PA     = 0x0020'0800;
constexpr uint32_t DATA_SIZE   = 4096;
constexpr uint32_t ESI_VALUE   = DATA_PA + DATA_SIZE / 2;   // a page boundary
constexpr uint32_t COUNTER     = DATA_PA + DATA_SIZE;       // loop counters
constexpr uint32_t STACK_PAGE  = 0x0020'2000;               // compared
constexpr uint32_t STACK_INIT  = 0x0020'2C00;               // initial ESP
constexpr uint32_t STATE_PA    = 0x0020'3000;               // native harness state
constexpr uint32_t HOST_FX     = 0x0020'3400;               // native: host FXSAVE
constexpr uint32_t HOST_RSP    = 0x0020'3600;               // native: host RSP
constexpr uint32_t HARNESS_SP  = 0x0020'3F00;               // native: harness stack
constexpr uint32_t CODE_PA     = 0x0021'0000;               // the sequence
constexpr uint32_t STUB_PA     = 0x0021'8000;               // native entry/exit
constexpr uint32_t REGION_END  = 0x0022'0000;
// With paging, the page at ESI_VALUE maps to this frame, so accesses across
// ESI_VALUE take the page-straddling path.
constexpr uint32_t SPLIT_FRAME = 0x0030'5000;
static_assert(ESI_VALUE % 4096 == 0, "the data area straddles a page boundary at ESI");

constexpr int      DISP_MAX    = 1500;   // |disp| keeps every access inside the data area
constexpr uint32_t ARITH_FLAGS = 0x8D5;  // OF SF ZF AF PF CF
constexpr uint32_t CMP_FLAGS   = ARITH_FLAGS | 0x400;  // and DF
constexpr int      SKIP        = 77;     // ctest SKIP_RETURN_CODE

// Registers: indices 0-7 = EAX ECX EDX EBX ESP EBP ESI EDI.
struct alignas(16) State {
    uint32_t gp[8];
    uint32_t eflags;
    uint32_t eip = 0;           // guest only: where execution stopped
    uint8_t  pad[24];
    alignas(16) uint8_t fx[512];  // FXSAVE image
};
static_assert(offsetof(State, fx) % 16 == 0);

using Bytes = std::vector<uint8_t>;
void put16(Bytes& b, uint16_t v) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); }
void put32(Bytes& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i))); }

// ---------------------------------------------------------------------------
// Generator
// ---------------------------------------------------------------------------

class Gen {
public:
    Gen(uint64_t seed, bool compat) : rng_(seed), compat_(compat) {}

    uint32_t below(uint32_t n) { return uint32_t(rng_() % n); }
    bool     chance(int pct)   { return below(100) < uint32_t(pct); }
    uint32_t u32()             { return uint32_t(rng_()); }
    uint64_t u64()             { return rng_(); }

    // Interesting immediates: small, boundaries, random.
    uint32_t imm() {
        static const uint32_t special[] = { 0, 1, 2, 31, 32, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000,
                                            0xFFFF, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF };
        return chance(50) ? special[below(sizeof special / sizeof *special)] : u32();
    }

    // A register the instruction may write (32/16-bit forms): not ESP/ESI.
    uint8_t dst() { static const uint8_t r[] = { 0, 1, 2, 3, 5, 7 }; return r[below(6)]; }
    // A register the instruction may read: ESP only with the 32-bit harness.
    uint8_t src() {
        static const uint8_t r[] = { 0, 1, 2, 3, 5, 6, 7, 4 };
        return r[below(compat_ ? 8 : 7)];
    }

    // ModRM (+SIB+disp) for a memory operand in the data area (or, with the
    // 32-bit harness, sometimes the stack above ESP).  `align` > 1 makes
    // the address a multiple of it.
    void mem(Bytes& b, uint8_t regfield, int size, int align = 1) {
        // [esp + disp8], 0..0x80 (not inside CALL bodies / PUSHAD blocks,
        // where it could overwrite the return address or the saved ESI)
        if (compat_ && !no_stack_ && align == 1 && chance(15)) {
            b.push_back(uint8_t(0x44 | (regfield << 3)));
            b.push_back(0x24);
            b.push_back(uint8_t(below(0x80)));
            return;
        }
        const int lo = -DISP_MAX, hi = DISP_MAX - size;
        // A fifth of the accesses start just below ESI, i.e. cross the page
        // boundary there.
        int32_t d = chance(20) ? -int32_t(below(uint32_t(size))) - (size > 1 ? 1 : 0)
                               : lo + int32_t(below(uint32_t(hi - lo)));
        if (align > 1) d &= ~(align - 1);
        switch (below(5)) {
        case 0:  // [esi + disp32]
        case 1:
            b.push_back(uint8_t(0x80 | (regfield << 3) | 6));
            put32(b, uint32_t(d));
            break;
        case 2:  // [esi + disp8]
            if (d < -128 || d > 127) d = align > 1 ? 0 : d % 128;
            b.push_back(uint8_t(0x40 | (regfield << 3) | 6));
            b.push_back(uint8_t(int8_t(d)));
            break;
        case 3:  // [esi] (SIB form)
            b.push_back(uint8_t(0x04 | (regfield << 3)));
            b.push_back(uint8_t(0x20 | 6));
            break;
        default:  // SIB [disp32], no base and no index (absolute in both modes)
            b.push_back(uint8_t(0x04 | (regfield << 3)));
            b.push_back(0x25);
            put32(b, ESI_VALUE + uint32_t(d));
            break;
        }
    }

    // r/m operand: a register (`writes`: the instruction writes it) or memory.
    void rm(Bytes& b, uint8_t regfield, int size, bool writes, bool allow_mem = true) {
        if (allow_mem && chance(45)) { mem(b, regfield, size); return; }
        uint8_t r = size == 1 ? uint8_t(below(8)) : writes ? dst() : src();
        b.push_back(uint8_t(0xC0 | (regfield << 3) | r));
    }
    uint8_t regfield(int size, bool writes) {
        return size == 1 ? uint8_t(below(8)) : writes ? dst() : src();
    }
    void immz(Bytes& b, int size) {
        const uint32_t v = imm();
        if (size == 1) b.push_back(uint8_t(v));
        else if (size == 2) put16(b, uint16_t(v));
        else put32(b, v);
    }

    // xmm r/m operand: an XMM register or memory of `size` bytes.
    void xrm(Bytes& b, uint8_t reg, int size, int align = 1) {
        if (chance(40)) mem(b, reg, size, align);
        else b.push_back(uint8_t(0xC0 | (reg << 3) | below(8)));
    }

    // An SSE/MMX instruction the guest CPU has (TARGET_SSE): the forms below
    // include SSE2, which the guest must reject with #UD rather than run.
    Bytes sse() {
        static ZydisDecoder dec = [] { ZydisDecoder d; init_guest_decoder(d); return d; }();
        for (;;) {
            Bytes b = sse_any();
            ZydisDecodedInstruction insn;
            ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
            if (ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, b.data(), b.size(), &insn, ops)) &&
                guest_isa_supported(insn))
                return b;
        }
    }

    Bytes sse_any() {
        Bytes b;
        const uint8_t x = uint8_t(below(8));
        auto op = [&](std::initializer_list<uint8_t> pfx_op) { b.insert(b.end(), pfx_op); };
        switch (below(14)) {
        case 0: {  // unaligned 16-byte moves
            static const uint8_t pfx[] = { 0x00, 0x66, 0xF3 };
            const uint8_t p = pfx[below(3)];
            if (p) b.push_back(p);
            const bool store = chance(50);
            b.push_back(0x0F);
            b.push_back(p == 0xF3 ? (store ? 0x7F : 0x6F) : (store ? 0x11 : 0x10));
            xrm(b, x, 16);
            break;
        }
        case 1: {  // aligned moves (MOVAPS / MOVDQA)
            const bool dq = chance(50), store = chance(50);
            if (dq) b.push_back(0x66);
            b.push_back(0x0F);
            b.push_back(dq ? (store ? 0x7F : 0x6F) : (store ? 0x29 : 0x28));
            xrm(b, x, 16, 16);
            break;
        }
        case 2: {  // MOVSS / MOVSD
            const bool sd = chance(50);
            op({ uint8_t(sd ? 0xF2 : 0xF3), 0x0F, uint8_t(chance(50) ? 0x10 : 0x11) });
            xrm(b, x, sd ? 8 : 4);
            break;
        }
        case 3: {  // MOVD / MOVQ
            switch (below(4)) {
            case 0: op({ 0x66, 0x0F, 0x6E }); rm(b, x, 4, false); break;       // movd xmm, r/m32
            case 1: op({ 0x66, 0x0F, 0x7E }); rm(b, x, 4, true); break;        // movd r/m32, xmm
            case 2: op({ 0xF3, 0x0F, 0x7E }); xrm(b, x, 8); break;             // movq xmm, xmm/m64
            default: op({ 0x66, 0x0F, 0xD6 }); xrm(b, x, 8); break;            // movq xmm/m64, xmm
            }
            break;
        }
        case 4: case 5: {  // float arithmetic: ps/pd (aligned) or ss/sd
            static const uint8_t ops[] = { 0x58, 0x59, 0x5C, 0x5E, 0x51, 0x5D, 0x5F, 0x54, 0x55, 0x56, 0x57 };
            const uint8_t o = ops[below(sizeof ops)];
            const int kind = int(below(o >= 0x54 ? 2 : 4));  // logic ops: packed only
            static const uint8_t pfx[] = { 0x00, 0x66, 0xF3, 0xF2 };
            if (pfx[kind]) b.push_back(pfx[kind]);
            op({ 0x0F, o });
            xrm(b, x, kind == 2 ? 4 : kind == 3 ? 8 : 16, kind < 2 ? 16 : 1);
            break;
        }
        case 6: case 7: {  // integer SIMD (66 0F xx)
            static const uint8_t ops[] = { 0xFE, 0xFA, 0xD4, 0xEF, 0xDB, 0xEB, 0x74, 0x64, 0xF5,
                                           0xD5, 0x60, 0x67, 0xDF, 0xFC, 0xE5, 0xF4 };
            op({ 0x66, 0x0F, ops[below(sizeof ops)] });
            xrm(b, x, 16, 16);
            break;
        }
        case 8: {  // shuffles and immediate shifts
            switch (below(4)) {
            case 0: op({ 0x66, 0x0F, 0x70 }); xrm(b, x, 16, 16); b.push_back(uint8_t(u32())); break;  // pshufd
            case 1: op({ 0x0F, 0xC6 }); xrm(b, x, 16, 16); b.push_back(uint8_t(u32())); break;        // shufps
            case 2: op({ 0x66, 0x0F, 0x72, uint8_t(0xF0 | x), uint8_t(below(40)) }); break;          // pslld
            default: op({ 0x66, 0x0F, 0x73, uint8_t(0xD8 | x), uint8_t(below(20)) }); break;         // psrldq
            }
            break;
        }
        case 9: {  // conversions
            switch (below(6)) {
            case 0: op({ 0x0F, 0x5A }); xrm(b, x, 8); break;                    // cvtps2pd
            case 1: op({ 0x66, 0x0F, 0x5B }); xrm(b, x, 16, 16); break;         // cvtps2dq
            case 2: op({ 0xF3, 0x0F, 0xE6 }); xrm(b, x, 8); break;              // cvtdq2pd
            case 3: op({ 0xF3, 0x0F, 0x2A }); rm(b, x, 4, false); break;        // cvtsi2ss xmm, r/m32
            case 4: op({ 0xF2, 0x0F, 0x2D }); b.push_back(0); b.pop_back();      // cvtsd2si r32, xmm/m64
                    if (chance(50)) mem(b, dst(), 8); else b.push_back(uint8_t(0xC0 | (dst() << 3) | below(8)));
                    break;
            default: op({ 0xF3, 0x0F, 0x2C });                                   // cvttss2si r32, xmm/m32
                    if (chance(50)) mem(b, dst(), 4); else b.push_back(uint8_t(0xC0 | (dst() << 3) | below(8)));
                    break;
            }
            break;
        }
        case 10: {  // compares (UCOMISS/COMISD set EFLAGS)
            switch (below(3)) {
            case 0: op({ 0x0F, 0x2E }); xrm(b, x, 4); break;
            case 1: op({ 0x66, 0x0F, 0x2F }); xrm(b, x, 8); break;
            default: op({ 0x0F, 0xC2 }); xrm(b, x, 16, 16); b.push_back(uint8_t(below(8))); break;
            }
            break;
        }
        case 11: {  // masks to a GPR
            if (chance(50)) op({ 0x66, 0x0F, 0xD7 }); else op({ 0x0F, 0x50 });
            b.push_back(uint8_t(0xC0 | (dst() << 3) | below(8)));
            break;
        }
        default: {  // MOVLPS/MOVHPS loads and stores
            op({ 0x0F, uint8_t(0x12 + (chance(50) ? 0 : 4) + (chance(50) ? 1 : 0)) });
            mem(b, x, 8);
            break;
        }
        }
        return b;
    }

    Bytes x87() {
        Bytes b;
        const uint8_t i = uint8_t(below(8));
        switch (below(12)) {
        case 0: { static const uint8_t c[] = { 0xE8, 0xE9, 0xEB, 0xEC, 0xED, 0xEE };  // constants
                  b = { 0xD9, c[below(6)] }; break; }
        case 1: b = { 0xD9, uint8_t(0xC0 | i) }; break;                         // fld st(i)
        case 2: b = { 0xDD, uint8_t(0xD8 | i) }; break;                         // fstp st(i)
        case 3: b = { 0xD9, uint8_t(0xC8 | i) }; break;                         // fxch
        case 4: { static const uint8_t base[] = { 0xC0, 0xC8, 0xE0, 0xE8, 0xF0, 0xF8 };
                  static const uint8_t esc[] = { 0xD8, 0xDC, 0xDE };
                  b = { esc[below(3)], uint8_t(base[below(6)] | i) }; break; }  // arith (p)
        case 5: { static const uint8_t f[] = { 0xE0, 0xE1, 0xFA, 0xFC, 0xE4, 0xE5, 0xFD, 0xF8, 0xF0 };
                  b = { 0xD9, f[below(9)] }; break; }                            // unary
        case 6: case 7: {                                                        // memory forms
            struct M { uint8_t esc, reg; int size; };
            static const M forms[] = {
                { 0xD9, 0, 4 }, { 0xDD, 0, 8 }, { 0xDB, 5, 10 }, { 0xD9, 2, 4 }, { 0xDD, 3, 8 },
                { 0xDB, 7, 10 }, { 0xDF, 5, 8 }, { 0xDB, 0, 4 }, { 0xDF, 0, 2 }, { 0xDB, 2, 4 },
                { 0xDF, 7, 8 }, { 0xD8, 0, 4 }, { 0xDC, 1, 8 }, { 0xDA, 4, 4 }, { 0xD8, 3, 4 },
                { 0xD9, 7, 2 }, { 0xDD, 7, 2 } };
            const M& m = forms[below(sizeof forms / sizeof *forms)];
            b.push_back(m.esc);
            mem(b, m.reg, m.size);
            break;
        }
        case 8: b = { uint8_t(chance(50) ? 0xDB : 0xDF), uint8_t((chance(50) ? 0xF0 : 0xE8) | i) }; break;  // fcomi / fucomip
        case 9: b = { 0xDF, 0xE0 }; break;                                       // fnstsw ax
        case 10: b = { 0xDB, 0xE3 }; break;                                      // fninit
        default: b = { 0xD9, uint8_t(0xC0 | i) }; break;
        }
        return b;
    }

    // Stack, call and string constructs (32-bit harness only).
    Bytes stack(int depth) {
        Bytes b;
        switch (below(10)) {
        case 0: b.push_back(uint8_t(0x50 + src())); break;                        // push r32
        case 1: b.push_back(uint8_t(0x58 + dst())); break;                        // pop r32
        case 2: if (chance(50)) { b.push_back(0x6A); b.push_back(uint8_t(imm())); }
                else { b.push_back(0x68); put32(b, imm()); } break;              // push imm
        case 3: b.push_back(0xFF); mem(b, 6, 4); break;                           // push m32
        case 4: b.push_back(0x8F); mem(b, 0, 4); break;                           // pop m32
        case 5: {                                                                 // call a local function
            Bytes body;
            for (int n = int(1 + below(3)); n > 0; --n) {
                Bytes x = depth < 2 ? stack_neutral(depth + 1) : Bytes{ 0x90 };
                body.insert(body.end(), x.begin(), x.end());
            }
            const bool pop4 = chance(30);
            if (pop4) { b.push_back(0x6A); b.push_back(uint8_t(imm())); }        // push an argument
            body.push_back(pop4 ? 0xC2 : 0xC3);
            if (pop4) put16(body, 4);                                            // ret 4
            b.push_back(0xE8); put32(b, 2);                                       // call +2 (over the jmp)
            if (body.size() > 127) return Bytes{ 0x90 };
            b.push_back(0xEB); b.push_back(uint8_t(body.size()));                // jmp over the body
            b.insert(b.end(), body.begin(), body.end());
            break;
        }
        case 6: b = { 0x60 };                                                     // pushad ... popad
                if (depth < 2) { Bytes x = stack_neutral(depth + 1); b.insert(b.end(), x.begin(), x.end()); }
                b.push_back(0x61); break;
        case 7: b = { 0x9C, uint8_t(0x58 + dst()) }; break;                       // pushfd; pop r32
        case 8: {                                                                 // ESP arithmetic
            const int8_t d = int8_t(4 * (int(below(9)) - 4));
            switch (below(7)) {
            case 6: b = { 0x8D, 0x44, 0x24, uint8_t(d), 0x94, 0x94 }; break;      // lea eax,[esp+d]; xchg esp,eax x2
            case 0: b = { 0x83, 0xC4, uint8_t(d) }; break;                        // add esp, d
            case 1: b = { 0x83, 0xEC, uint8_t(d) }; break;                        // sub esp, d
            case 2: b = { uint8_t(chance(50) ? 0x44 : 0x4C) }; break;             // inc/dec esp
            case 3: b = { 0x66, uint8_t(chance(50) ? 0x44 : 0x4C) }; break;       // inc/dec sp
            case 4: b = { 0x8D, 0x64, 0x24, uint8_t(d) }; break;                  // lea esp, [esp + d]
            default: b = { 0x66, 0x83, 0xC4, uint8_t(d) }; break;                 // add sp, d
            }
            break;
        }
        default: {                                                                // string instruction
            // push esi; push edi; lea edi, [esi+d1]; lea esi, [esi+d2];
            // mov ecx, n; [std]; [rep] op; [cld]; mov ebp, esi; mov edx, edi;
            // pop edi; pop esi
            const bool down = chance(25);
            const int32_t d1 = int32_t(below(1600)) - 800, d2 = int32_t(below(1600)) - 800;
            b = { 0x56, 0x57, 0x8D, 0xBE }; put32(b, uint32_t(d1));
            b.push_back(0x8D); b.push_back(0xB6); put32(b, uint32_t(d2));
            b.push_back(0xB9); put32(b, below(17));
            if (down) b.push_back(0xFD);
            static const uint8_t ops[] = { 0xA4, 0xA5, 0xAA, 0xAB, 0xAC, 0xAD, 0xA6, 0xA7, 0xAE, 0xAF };
            const uint8_t o = ops[below(10)];
            const uint8_t rep = (o == 0xA6 || o == 0xA7 || o == 0xAE || o == 0xAF)
                                    ? uint8_t(chance(50) ? 0xF3 : 0xF2) : 0xF3;
            if (chance(80)) b.push_back(rep);
            if (chance(20) && (o & 1)) b.push_back(0x66);   // word forms
            b.push_back(o);
            if (down) b.push_back(0xFC);
            b.insert(b.end(), { 0x89, 0xF5, 0x89, 0xFA, 0x5F, 0x5E });
            break;
        }
        }
        return b;
    }

    // One instruction (or a short construct).
    Bytes insn(int depth = 0) {
        Bytes b;
        const int size = chance(15) ? 2 : chance(20) ? 1 : 4;
        auto prefix = [&] { if (size == 2) b.push_back(0x66); };
        const uint8_t w = size == 1 ? 0 : 1;  // opcode width bit

        const uint32_t kinds = depth ? 22 : 24;
        const uint32_t pick = below(kinds + 6);
        if (pick >= kinds) {
            switch (pick - kinds) {
            case 0: case 1: return sse();
            case 2: case 3: return x87();
            default:
                if (compat_ && !no_stack_) {
                    if (chance(15)) return Bytes{ uint8_t((chance(50) ? 0x40 : 0x48) + dst()) };  // short inc/dec
                    return stack(depth);
                }
                return sse();
            }
        }

        switch (pick) {
        case 0: case 1: case 2: {  // ALU r/m, reg  |  ALU reg, r/m
            const uint8_t op = uint8_t(below(8));
            const bool writes = op != 7;
            prefix();
            if (chance(50)) {
                b.push_back(uint8_t(op * 8 + w));
                const uint8_t r = regfield(size, false);
                rm(b, r, size, writes);
            } else {
                b.push_back(uint8_t(op * 8 + 2 + w));
                const uint8_t r = regfield(size, writes);
                rm(b, r, size, false);
            }
            break;
        }
        case 3: case 4: {  // ALU r/m, imm
            const uint8_t op = uint8_t(below(8));
            prefix();
            const bool imm8 = size != 1 && chance(50);
            b.push_back(size == 1 ? 0x80 : imm8 ? 0x83 : 0x81);
            rm(b, op, size, op != 7);
            if (imm8) b.push_back(uint8_t(imm())); else immz(b, size);
            break;
        }
        case 5: {  // ALU eAX, imm
            prefix();
            b.push_back(uint8_t(below(8) * 8 + 4 + w));
            immz(b, size);
            break;
        }
        case 6: {  // TEST
            prefix();
            switch (below(3)) {
            case 0: b.push_back(uint8_t(0x84 + w)); rm(b, regfield(size, false), size, false); break;
            case 1: b.push_back(uint8_t(0xA8 + w)); immz(b, size); break;
            default: b.push_back(uint8_t(0xF6 + w)); rm(b, 0, size, false); immz(b, size); break;
            }
            break;
        }
        case 7: {  // NOT NEG MUL IMUL (one operand)
            prefix();
            b.push_back(uint8_t(0xF6 + w));
            rm(b, uint8_t(2 + below(4)), size, true);
            break;
        }
        case 8: {  // IMUL two/three operand
            const int s = size == 1 ? 4 : size;
            if (s == 2) b.push_back(0x66);
            switch (below(3)) {
            case 0: b.push_back(0x0F); b.push_back(0xAF); rm(b, dst(), s, false); break;
            case 1: b.push_back(0x6B); rm(b, dst(), s, false); b.push_back(uint8_t(imm())); break;
            default: b.push_back(0x69); rm(b, dst(), s, false); immz(b, s); break;
            }
            break;
        }
        case 9: {  // shifts and rotates
            prefix();
            const uint8_t op = uint8_t(below(8));
            switch (below(3)) {
            case 0: b.push_back(uint8_t(0xC0 + w)); rm(b, op, size, true); b.push_back(uint8_t(below(40))); break;
            case 1: b.push_back(uint8_t(0xD0 + w)); rm(b, op, size, true); break;
            default: b.push_back(uint8_t(0xD2 + w)); rm(b, op, size, true); break;  // by CL
            }
            break;
        }
        case 10: {  // SHLD / SHRD
            const int s = size == 1 ? 4 : size;
            if (s == 2) b.push_back(0x66);
            const bool by_cl = chance(50);
            b.push_back(0x0F);
            b.push_back(uint8_t((chance(50) ? 0xA4 : 0xAC) + (by_cl ? 1 : 0)));
            rm(b, src(), s, true);
            if (!by_cl) b.push_back(uint8_t(below(40)));
            break;
        }
        case 11: {  // BT BTS BTR BTC, BSF BSR
            const int s = size == 1 ? 4 : size;
            if (s == 2) b.push_back(0x66);
            b.push_back(0x0F);
            switch (below(3)) {
            case 0: {  // register bit offset: register destination only
                static const uint8_t ops[] = { 0xA3, 0xAB, 0xB3, 0xBB };
                b.push_back(ops[below(4)]);
                b.push_back(uint8_t(0xC0 | (src() << 3) | dst()));
                break;
            }
            case 1:
                b.push_back(0xBA);
                rm(b, uint8_t(4 + below(4)), s, true);
                b.push_back(uint8_t(below(64)));
                break;
            default:
                b.push_back(uint8_t(chance(50) ? 0xBC : 0xBD));
                rm(b, dst(), s, false);
                break;
            }
            break;
        }
        case 12: {  // MOVZX / MOVSX
            const bool word_src = chance(40);
            const int s = word_src ? 4 : (chance(25) ? 2 : 4);
            if (s == 2) b.push_back(0x66);
            b.push_back(0x0F);
            b.push_back(uint8_t((chance(50) ? 0xB6 : 0xBE) + (word_src ? 1 : 0)));
            rm(b, dst(), word_src ? 2 : 1, false);
            break;
        }
        case 13: {  // CMOVcc / SETcc
            if (chance(50)) {
                const bool word = chance(20);
                if (word) b.push_back(0x66);
                b.push_back(0x0F);
                b.push_back(uint8_t(0x40 + below(16)));
                rm(b, dst(), word ? 2 : 4, false);
            } else {
                b.push_back(0x0F);
                b.push_back(uint8_t(0x90 + below(16)));
                rm(b, 0, 1, true);
            }
            break;
        }
        case 14: {  // XCHG XADD CMPXCHG (both operands written)
            prefix();
            switch (below(3)) {
            case 0: b.push_back(uint8_t(0x86 + w)); break;
            case 1: b.push_back(0x0F); b.push_back(uint8_t(0xC0 + w)); break;
            default: b.push_back(0x0F); b.push_back(uint8_t(0xB0 + w)); break;
            }
            b.push_back(0);  // placeholder for ModRM: the reg field is written too
            b.pop_back();
            if (chance(45)) mem(b, size == 1 ? uint8_t(below(8)) : dst(), size);
            else b.push_back(uint8_t(0xC0 | ((size == 1 ? below(8) : dst()) << 3) |
                                     (size == 1 ? below(8) : dst())));
            break;
        }
        case 15: {  // MOV
            prefix();
            switch (below(4)) {
            case 0: b.push_back(uint8_t(0x88 + w)); rm(b, regfield(size, false), size, true); break;
            case 1: b.push_back(uint8_t(0x8A + w)); rm(b, regfield(size, true), size, false); break;
            case 2: b.push_back(uint8_t(0xC6 + w)); rm(b, 0, size, true); immz(b, size); break;
            default:
                b.push_back(uint8_t((size == 1 ? 0xB0 + below(8) : 0xB8 + dst())));
                immz(b, size);
                break;
            }
            break;
        }
        case 16: {  // LEA with arbitrary addressing (no memory access)
            const int s = chance(20) ? 2 : 4;
            if (s == 2) b.push_back(0x66);
            b.push_back(0x8D);
            const uint8_t r = dst();
            const uint8_t mod = uint8_t(below(3));
            if (chance(50)) {  // SIB
                b.push_back(uint8_t((mod << 6) | (r << 3) | 4));
                uint8_t base = uint8_t(below(8)), index = src();
                if (index == 4) index = 5;
                if (!compat_ && base == 4) base = 3;
                b.push_back(uint8_t((below(4) << 6) | (index << 3) | base));
                if (mod == 0 && base == 5) put32(b, u32());
            } else {
                uint8_t base = src();
                if (base == 4) base = 3;                    // rm=4 means SIB
                if (mod == 0 && base == 5) base = 3;        // [disp32] is RIP-relative in 64-bit mode
                b.push_back(uint8_t((mod << 6) | (r << 3) | base));
            }
            if (mod == 1) b.push_back(uint8_t(u32()));
            if (mod == 2) put32(b, u32());
            break;
        }
        case 17: {  // BSWAP, CWDE/CDQ/CBW/CWD, flag instructions
            switch (below(4)) {
            case 0: b.push_back(0x0F); b.push_back(uint8_t(0xC8 + dst())); break;
            case 1: if (chance(30)) b.push_back(0x66); b.push_back(uint8_t(0x98 + below(2))); break;
            case 2: { static const uint8_t f[] = { 0xF5, 0xF8, 0xF9 }; b.push_back(f[below(3)]); break; }
            default: b.push_back(uint8_t(0x9E + below(2))); break;  // SAHF / LAHF
            }
            break;
        }
        case 18: {  // INC / DEC (long forms)
            prefix();
            b.push_back(uint8_t(0xFE + w));
            rm(b, uint8_t(below(2)), size, true);
            break;
        }
        case 19: case 20: case 21: {  // more memory read-modify-write with ADC/SBB
            const uint8_t op = chance(50) ? 2 : 3;
            prefix();
            b.push_back(uint8_t(op * 8 + w));
            mem(b, regfield(size, false), size);
            break;
        }
        case 22: {  // Jcc over the next instruction
            Bytes next = insn(depth + 1);
            if (next.size() < 128 && chance(70)) {
                b.push_back(uint8_t(0x70 + below(16)));
                b.push_back(uint8_t(next.size()));
            } else {
                b.push_back(0x0F);
                b.push_back(uint8_t(0x80 + below(16)));
                put32(b, uint32_t(next.size()));
            }
            b.insert(b.end(), next.begin(), next.end());
            break;
        }
        default: {  // a short loop: counter in memory, random body
            const uint32_t slot = COUNTER + 4 * below(4);
            b.push_back(0xC7); b.push_back(0x04); b.push_back(0x25); put32(b, slot);  // mov dword [slot], n
            put32(b, 1 + below(5));
            const size_t top = b.size();
            for (int i = int(1 + below(4)); i > 0; --i) {
                Bytes body = insn(depth + 1);
                b.insert(b.end(), body.begin(), body.end());
            }
            b.push_back(0x83); b.push_back(0x2C); b.push_back(0x25); put32(b, slot);  // sub dword [slot], 1
            b.push_back(1);
            const int32_t back = int32_t(top) - int32_t(b.size() + 6);
            b.push_back(0x0F); b.push_back(0x85); put32(b, uint32_t(back));             // jnz top
            break;
        }
        }
        return b;
    }

    // Initial FPU/SSE state (FXSAVE image): exceptions masked, random
    // rounding, random register contents and tags.
    void fpu(uint8_t* fx) {
        std::memset(fx, 0, 512);
        const uint16_t fcw = uint16_t(0x037F | ((u32() & 3) << 10) | ((u32() & 1) ? 0x200 : 0));
        const uint16_t fsw = uint16_t((u32() & 7) << 11);
        std::memcpy(fx + 0, &fcw, 2);
        std::memcpy(fx + 2, &fsw, 2);
        fx[4] = uint8_t(u32());                                  // abridged tags
        const uint32_t mxcsr = 0x1F80 | ((u32() & 3) << 13) | (chance(20) ? 0x8040 : 0);
        std::memcpy(fx + 24, &mxcsr, 4);
        for (int i = 0; i < 8; ++i) {
            uint8_t* st = fx + 32 + 16 * i;
            uint64_t mant = u64();
            uint16_t se = uint16_t(u32());
            if (chance(70)) {                                    // a normal number
                mant |= 1ull << 63;
                se = uint16_t((se & 0x8000) | (0x3FFF - 40 + below(80)));
            }
            std::memcpy(st, &mant, 8);
            std::memcpy(st + 8, &se, 2);
        }
        for (int i = 0; i < 8; ++i) {
            uint8_t* x = fx + 160 + 16 * i;
            for (int j = 0; j < 4; ++j) {
                uint32_t v = u32();
                if (chance(50)) {                                // a moderate float
                    const float f = float(int32_t(v % 2001) - 1000) / float(1 + below(64));
                    std::memcpy(&v, &f, 4);
                }
                std::memcpy(x + 4 * j, &v, 4);
            }
        }
    }

private:
    // Instructions inside CALL bodies and PUSHAD/POPAD must leave ESP alone.
    Bytes stack_neutral(int depth) {
        const bool was = no_stack_;
        no_stack_ = true;
        Bytes b = insn(depth);
        no_stack_ = was;
        return b;
    }

    std::mt19937_64 rng_;
    bool compat_;
    bool no_stack_ = false;
};

// On a hybrid CPU, keep this thread on the CPUs of the core type it runs on
// now (see the top).  Returns how many CPUs it may run on, 0 if all of them
// (one core type), PIN_UNKNOWN if the host cannot tell the core types
// apart, -1 on failure.
constexpr int PIN_UNKNOWN = -2;

#if defined(__linux__) && (defined(__x86_64__) || defined(__i386__))
// CPUs of a sysfs cpu list ("0-11", "0-3,8-11") into `set`; false without
// the file.
bool read_cpu_list(const char* path, cpu_set_t& set) {
    FILE* f = std::fopen(path, "r");
    if (!f) return false;
    CPU_ZERO(&set);
    int lo = 0, hi = 0;
    for (;;) {
        if (std::fscanf(f, "%d", &lo) != 1) break;
        hi = lo;
        if (std::fscanf(f, "-%d", &hi) != 1) hi = lo;
        for (int c = lo; c <= hi && c < CPU_SETSIZE; ++c)
            if (c >= 0) CPU_SET(c, &set);
        if (std::fgetc(f) != ',') break;
    }
    std::fclose(f);
    return true;
}
#endif

int pin_to_core_type() {
#if defined(_WIN32)
    // Looked up at run time: MinGW headers declare it only for
    // _WIN32_WINNT >= 0x0A00, and Windows before 10 lacks it.
    using CpuSetInfoFn = BOOL (WINAPI*)(SYSTEM_CPU_SET_INFORMATION*, ULONG, ULONG*, HANDLE, ULONG);
    const auto cpu_set_info = reinterpret_cast<CpuSetInfoFn>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetSystemCpuSetInformation")));
    if (!cpu_set_info) return PIN_UNKNOWN;
    ULONG len = 0;
    cpu_set_info(nullptr, 0, &len, GetCurrentProcess(), 0);
    if (!len) return PIN_UNKNOWN;
    std::vector<uint8_t> buf(len);
    auto* const first = reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buf.data());
    if (!cpu_set_info(first, len, &len, GetCurrentProcess(), 0)) return PIN_UNKNOWN;
    PROCESSOR_NUMBER pn;
    GetCurrentProcessorNumberEx(&pn);
    // The current CPU's EfficiencyClass, then the CPUs of that class in its
    // processor group (a hard affinity: CPU sets are only a preference).
    int cls = -1, total = 0;
    for (ULONG off = 0; off < len;) {
        const auto* e = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf.data() + off);
        if (!e->Size) break;
        if (e->Type == CpuSetInformation) {
            ++total;
            if (e->CpuSet.Group == pn.Group && e->CpuSet.LogicalProcessorIndex == pn.Number)
                cls = e->CpuSet.EfficiencyClass;
        }
        off += e->Size;
    }
    if (cls < 0) return PIN_UNKNOWN;
    GROUP_AFFINITY ga{};
    ga.Group = pn.Group;
    int same = 0, n = 0;
    for (ULONG off = 0; off < len;) {
        const auto* e = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf.data() + off);
        if (!e->Size) break;
        if (e->Type == CpuSetInformation && e->CpuSet.EfficiencyClass == cls) {
            ++same;
            if (e->CpuSet.Group == pn.Group) {
                ga.Mask |= KAFFINITY(1) << e->CpuSet.LogicalProcessorIndex;
                ++n;
            }
        }
        off += e->Size;
    }
    if (same == total) return 0;               // one core type
    return SetThreadGroupAffinity(GetCurrentThread(), &ga, nullptr) ? n : -1;
#elif defined(__linux__)
    const int cur = sched_getcpu();
    if (cur < 0 || cur >= CPU_SETSIZE) return -1;
    cpu_set_t set;
    CPU_ZERO(&set);
#  if defined(__x86_64__) || defined(__i386__)
    // Intel hybrid: the perf PMUs list the P-cores and the E-cores.
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (!__get_cpuid_count(7, 0, &a, &b, &c, &d) || !(d & (1u << 15))) return 0;   // CPUID: not hybrid
    if (!(read_cpu_list("/sys/devices/cpu_core/cpus", set) && CPU_ISSET(cur, &set)) &&
        !(read_cpu_list("/sys/devices/cpu_atom/cpus", set) && CPU_ISSET(cur, &set)))
        return PIN_UNKNOWN;
#  else
    // Elsewhere the core types differ in cpu_capacity (within 10%: one type).
    auto capacity = [](int cpu) {
        const std::string path = "/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/cpu_capacity";
        long v = -1;
        if (FILE* f = std::fopen(path.c_str(), "r")) {
            if (std::fscanf(f, "%ld", &v) != 1) v = -1;
            std::fclose(f);
        }
        return v;
    };
    const long cap = capacity(cur);
    if (cap <= 0) return PIN_UNKNOWN;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        const long v = capacity(cpu);
        if (v >= 0 && (v > cap ? v - cap : cap - v) * 10 <= cap) CPU_SET(cpu, &set);
    }
#  endif
    cpu_set_t allowed;
    if (sched_getaffinity(0, sizeof allowed, &allowed) != 0) return -1;
    int n = 0, total = 0;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed)) continue;
        ++total;
        if (CPU_ISSET(cpu, &set)) ++n; else CPU_CLR(cpu, &allowed);
    }
    if (n == total) return 0;                  // one core type
    return sched_setaffinity(0, sizeof allowed, &allowed) == 0 ? n : -1;
#else
    return 0;
#endif
}

// ---------------------------------------------------------------------------
// Native execution
// ---------------------------------------------------------------------------

struct Sink {
    uint8_t* p;
    size_t n = 0;
    void emit8(uint8_t v)   { p[n++] = v; }
    void emit32(uint32_t v) { std::memcpy(p + n, &v, 4); n += 4; }
    void bytes(std::initializer_list<uint8_t> b) { for (uint8_t v : b) emit8(v); }
};

class Native {
public:
    bool init() {
        // Everything from REGION to REGION_END, at that address.
        const size_t len = REGION_END - REGION;
#ifdef _WIN32
        void* p = VirtualAlloc(reinterpret_cast<void*>(uintptr_t(REGION)), len,
                               MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
#else
#  ifdef MAP_FIXED_NOREPLACE
        const int fixed = MAP_FIXED_NOREPLACE;
#  else
        const int fixed = 0;
#  endif
        void* p = mmap(reinterpret_cast<void*>(uintptr_t(REGION)), len, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS | fixed, -1, 0);
        if (p == MAP_FAILED) p = nullptr;
#endif
        return p == reinterpret_cast<void*>(uintptr_t(REGION));
    }

    static uint8_t* at(uint32_t addr) { return reinterpret_cast<uint8_t*>(uintptr_t(addr)); }
    static State& state() { return *reinterpret_cast<State*>(at(STATE_PA)); }

    // Run `seq` from `in` (registers, flags, FPU image); returns the state
    // afterwards.  The call into generated code is exempt from clang's
    // -fsanitize=function (it reads a signature in front of the callee).
#if defined(__clang__)
    __attribute__((no_sanitize("function")))
#endif
    State run(const Bytes& seq, const State& in) {
        state() = in;
        std::memcpy(at(CODE_PA), seq.data(), seq.size());
        uint8_t* end = at(CODE_PA) + seq.size();
#if FUZZ_COMPAT32
        build_compat_stub();
        // After the sequence: JMP to the 32-bit epilogue.
        end[0] = 0xE9;
        const int32_t rel = int32_t(epilogue32_ - (CODE_PA + uint32_t(seq.size()) + 5));
        std::memcpy(end + 1, &rel, 4);
#else
        build_long_stub(seq.size());
        (void)end;
#endif
        reinterpret_cast<void (*)()>(at(STUB_PA))();
        return state();
    }

private:
    uint32_t epilogue32_ = 0;

    // 64-bit entry -> 32-bit prologue -> sequence -> 32-bit epilogue ->
    // 64-bit exit.  All addressing is absolute (everything is below 2 GB).
    void build_compat_stub() {
        Sink s{at(STUB_PA)};
        auto abs32 = [&](uint32_t a) { s.emit32(a); };
        // ---- 64-bit entry
        s.bytes({ 0x53, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57 });  // push rbx rbp r12-r15
        s.bytes({ 0x48, 0x89, 0x24, 0x25 }); abs32(HOST_RSP);                     // mov [HOST_RSP], rsp
        s.bytes({ 0x0F, 0xAE, 0x04, 0x25 }); abs32(HOST_FX);                      // fxsave [HOST_FX]
        const uint32_t code32 = STUB_PA + 0x100;
        s.bytes({ 0x6A, 0x23 });                                                  // push 0x23 (32-bit CS)
        s.emit8(0x68); abs32(code32);                                             // push code32
        s.bytes({ 0x48, 0xCB });                                                  // retfq
        // ---- 32-bit prologue
        s.n = 0x100;
        s.emit8(0xBC); abs32(HARNESS_SP);                                         // mov esp, HARNESS_SP
        // 64-bit processes run with null DS/ES, which fault in 32-bit mode:
        // load the user data selector (SS already holds it).
        s.bytes({ 0x6A, 0x2B, 0x1F, 0x6A, 0x2B, 0x07 });                          // push 0x2b; pop ds; (es)
        s.bytes({ 0xFF, 0x35 }); abs32(STATE_PA + offsetof(State, eflags));       // push dword [eflags]
        s.emit8(0x9D);                                                            // popfd
        s.bytes({ 0x0F, 0xAE, 0x0D }); abs32(STATE_PA + offsetof(State, fx));     // fxrstor [fx]
        for (int r = 0; r < 8; ++r) {                                             // mov r32, [gp + 4r]
            if (r == 4) continue;
            s.bytes({ 0x8B, uint8_t(0x05 | (r << 3)) }); abs32(STATE_PA + 4 * r);
        }
        s.bytes({ 0x8B, 0x25 }); abs32(STATE_PA + 16);                            // mov esp, [gp + 16]
        s.emit8(0xE9); s.emit32(uint32_t(int32_t(CODE_PA - (STUB_PA + uint32_t(s.n) + 4))));
        // ---- 32-bit epilogue
        s.n = 0x200;
        epilogue32_ = STUB_PA + 0x200;
        for (int r = 0; r < 8; ++r) {                                             // mov [gp + 4r], r32
            s.bytes({ 0x89, uint8_t(0x05 | (r << 3)) }); abs32(STATE_PA + 4 * r);
        }
        s.emit8(0xBC); abs32(HARNESS_SP);                                         // mov esp, HARNESS_SP
        s.emit8(0x9C);                                                            // pushfd
        s.bytes({ 0x8F, 0x05 }); abs32(STATE_PA + offsetof(State, eflags));       // pop dword [eflags]
        s.bytes({ 0x0F, 0xAE, 0x05 }); abs32(STATE_PA + offsetof(State, fx));     // fxsave [fx]
        const uint32_t exit64 = STUB_PA + 0x300;
        s.bytes({ 0x6A, 0x33 });                                                  // push 0x33 (64-bit CS)
        s.emit8(0x68); abs32(exit64);                                             // push exit64
        s.emit8(0xCB);                                                            // retf
        // ---- 64-bit exit
        s.n = 0x300;
        s.bytes({ 0x48, 0x8B, 0x24, 0x25 }); abs32(HOST_RSP);                     // mov rsp, [HOST_RSP]
        s.bytes({ 0x0F, 0xAE, 0x0C, 0x25 }); abs32(HOST_FX);                      // fxrstor [HOST_FX]
        s.emit8(0xFC);                                                            // cld
        s.bytes({ 0x41, 0x5F, 0x41, 0x5E, 0x41, 0x5D, 0x41, 0x5C, 0x5D, 0x5B });  // pop r15-r12 rbp rbx
        s.emit8(0xC3);
    }

    // The sequence as 64-bit code (no stack instructions are generated).
    void build_long_stub(size_t seq_len) {
        using namespace x64;
        Sink s{at(STUB_PA)};
        static const Gpr saved[] = { RBX, RBP, RSI, RDI, R12, R13, R14, R15 };
        for (Gpr r : saved) push(s, r);
        movabs(s, R15, STATE_PA);
        fxsave_host(s);
        mov(s, EAX, mem(R15, offsetof(State, eflags)));
        push(s, RAX);
        popfq(s);
        s.bytes({ 0x41, 0x0F, 0xAE, 0x8F }); s.emit32(offsetof(State, fx));      // fxrstor [r15 + fx]
        static const Gpr g32[] = { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };
        for (int i = 0; i < 8; ++i)
            if (i != 4) mov(s, g32[i], mem(R15, int32_t(4 * i)));
        // JMP to the sequence; it continues at the code after it.
        s.emit8(0xE9);
        s.emit32(uint32_t(int32_t(CODE_PA - (STUB_PA + uint32_t(s.n) + 4))));
        Sink t{at(CODE_PA + uint32_t(seq_len))};
        for (int i = 0; i < 8; ++i)
            if (i != 4) mov(t, mem(R15, int32_t(4 * i)), g32[i]);
        pushfq(t);
        pop(t, RAX);
        mov(t, mem(R15, offsetof(State, eflags)), EAX);
        t.bytes({ 0x41, 0x0F, 0xAE, 0x87 }); t.emit32(offsetof(State, fx));      // fxsave [r15 + fx]
        t.bytes({ 0x0F, 0xAE, 0x0C, 0x25 }); t.emit32(HOST_FX);                  // fxrstor [HOST_FX]
        t.emit8(0xFC);                                                            // cld
        for (int i = 7; i >= 0; --i) pop(t, saved[i]);
        ret(t);
    }
    static void fxsave_host(Sink& s) { s.bytes({ 0x0F, 0xAE, 0x04, 0x25 }); s.emit32(HOST_FX); }
};

// ---------------------------------------------------------------------------
// Guest execution
// ---------------------------------------------------------------------------

enum class Mode { fastmem, handlers, paging };
const char* mode_name(Mode m) {
    return m == Mode::fastmem ? "fastmem" : m == Mode::handlers ? "handlers" : "paging";
}

// Guest physical address of a region address (paging maps one page apart).
uint32_t guest_pa(Mode m, uint32_t addr) {
    if (m == Mode::paging && (addr & ~0xFFFu) == ESI_VALUE) return SPLIT_FRAME + (addr & 0xFFF);
    return addr;
}

struct Guest {
    std::unique_ptr<Executor> owner = make_test_executor();  // too big for the stack
    Executor& exec = *owner;
    Mode mode = Mode::fastmem;
    uint32_t hlt_eip = 0;  // address of the final HLT

    bool init(Mode m) {
        mode = m;
        exec.set_machine_options(false);
        if (m == Mode::handlers) exec.memory_mode = MemoryMode::handlers;
        if (!exec.init()) return false;
        if (m == Mode::paging) {
            // Identity map the first 4 MB with 4 KB pages, except the page at
            // ESI_VALUE, which maps to SPLIT_FRAME.
            const uint32_t pd = 0x10000, pt = 0x11000;
            std::vector<uint32_t> table(1024, 0);
            table[0] = pt | 3;
            exec.load_guest(pd, table.data(), 4096);
            for (uint32_t i = 0; i < 1024; ++i) table[i] = (i << 12) | 3;
            table[ESI_VALUE >> 12] = SPLIT_FRAME | 3;
            exec.load_guest(pt, table.data(), 4096);
        }
        return true;
    }

    void load(uint32_t addr, const uint8_t* src, uint32_t len) {
        for (uint32_t done = 0; done < len;) {        // page by page (paging remaps one)
            const uint32_t a = addr + done;
            const uint32_t chunk = std::min(len - done, 0x1000 - (a & 0xFFF));
            exec.load_guest(guest_pa(mode, a), src + done, chunk);
            done += chunk;
        }
    }
    void read(uint32_t addr, uint8_t* dst, uint32_t len) {
        for (uint32_t done = 0; done < len;) {
            const uint32_t a = addr + done;
            const uint32_t chunk = std::min(len - done, 0x1000 - (a & 0xFFF));
            std::memcpy(dst + done, exec.ram + guest_pa(mode, a), chunk);
            done += chunk;
        }
    }

    State run(const Bytes& seq, const State& in, const uint8_t* data_in, const uint8_t* stack_in,
              uint8_t* data_out, uint8_t* stack_out) {
        Bytes code(seq);
        hlt_eip = CODE_PA + uint32_t(code.size());
        code.push_back(0xF4);  // hlt
        load(CODE_PA, code.data(), uint32_t(code.size()));
        load(DATA_PA, data_in, DATA_SIZE + 16);
        load(STACK_PAGE, stack_in, 4096);
        std::memcpy(exec.ctx.guest_fpu, in.fx, 512);

        exec.ctx.cr0 = 0x11;  // PE; paging (if any) is turned on by the prologue
        exec.ctx.cr4 = 0;
        for (int i = 0; i < 8; ++i) exec.ctx.gp[i] = in.gp[i];
        exec.ctx.eflags = in.eflags;
        uint32_t entry = CODE_PA;
        if (mode == Mode::paging) {
            // mov eax, 0x10000 / mov cr3, eax / mov eax, cr0 / or eax, 1 << 31 /
            // mov cr0, eax / push flags / popfd / mov eax, init / jmp CODE_PA
            // (run on a scratch stack; ESP is set from ctx afterwards by the
            // run loop? no: restore it explicitly) / mov esp, init
            Bytes pg = { 0xB8, 0x00, 0x00, 0x01, 0x00, 0x0F, 0x22, 0xD8, 0x0F, 0x20, 0xC0,
                         0x0D, 0x00, 0x00, 0x00, 0x80, 0x0F, 0x22, 0xC0 };
            pg.push_back(0x68); put32(pg, in.eflags);
            pg.push_back(0x9D);
            pg.push_back(0xB8); put32(pg, in.gp[0]);
            pg.push_back(0xBC); put32(pg, in.gp[4]);
            const uint32_t at = 0x1000;
            pg.push_back(0xE9); put32(pg, CODE_PA - (at + uint32_t(pg.size()) + 4));
            exec.load_guest(at, pg.data(), pg.size());
            exec.ctx.gp[4] = 0x80000;  // scratch stack for the prologue
            entry = at;
        }
        exec.run(entry, 200'000);

        State out;
        for (int i = 0; i < 8; ++i) out.gp[i] = exec.ctx.gp[i];
        out.eflags = exec.ctx.eflags;
        out.eip = exec.ctx.eip;
        std::memcpy(out.fx, exec.ctx.guest_fpu, 512);
        read(DATA_PA, data_out, DATA_SIZE);
        read(STACK_PAGE, stack_out, 4096);
        return out;
    }
};

// ---------------------------------------------------------------------------

void disassemble(const Bytes& seq) {
    ZydisDecoder dec;
    init_guest_decoder(dec);
    size_t off = 0;
    while (off < seq.size()) {
        ZydisDecodedInstruction insn;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, seq.data() + off, seq.size() - off, &insn, ops))) {
            std::printf("    %04zx  (undecodable)\n", off);
            return;
        }
        std::printf("    %04zx  ", off);
        for (size_t i = 0; i < 12; ++i) {
            if (i < insn.length) std::printf("%02X", seq[off + i]);
            else std::printf("  ");
        }
        std::printf("  %s\n", ZydisMnemonicGetString(insn.mnemonic));
        off += insn.length;
    }
}

struct Case {
    std::vector<Bytes> insns;
    State init;
    Bytes data;   // DATA_SIZE + counter area
    Bytes stack;  // the stack page

    Bytes code() const {
        Bytes b;
        for (const Bytes& i : insns) b.insert(b.end(), i.begin(), i.end());
        return b;
    }
};

// A flat image of the region for `test_runner --generic <file> 200000`:
// setup code at 0x200000 loads the registers and flags and jumps to the
// sequence (the FPU state is not reproduced).  EAX is not a pass/fail code.
void write_repro(const char* path, const Case& c) {
    Bytes img(CODE_PA - REGION, 0);
    Bytes pro;
    pro.push_back(0x68); put32(pro, c.init.eflags);      // push flags
    pro.push_back(0x9D);                                 // popfd
    for (int i = 0; i < 8; ++i) { pro.push_back(uint8_t(0xB8 + i)); put32(pro, c.init.gp[i]); }
    pro.push_back(0xE9); put32(pro, CODE_PA - (PROLOGUE + uint32_t(pro.size()) + 4));
    std::copy(pro.begin(), pro.end(), img.begin());
    std::copy(c.data.begin(), c.data.end(), img.begin() + (DATA_PA - REGION));
    std::copy(c.stack.begin(), c.stack.end(), img.begin() + (STACK_PAGE - REGION));
    const Bytes seq = c.code();
    img.insert(img.end(), seq.begin(), seq.end());
    img.push_back(0xF4);
    if (FILE* f = std::fopen(path, "wb")) {
        std::fwrite(img.data(), 1, img.size(), f);
        std::fclose(f);
    }
}

// The differences check() finds, for printing later: a failure that does not
// happen again on the minimised case still shows what differed.
struct Report {
    std::string text;
    void operator()(const char* fmt, ...) {
        char line[256];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(line, sizeof line, fmt, ap);
        va_end(ap);
        text += line;
    }
};

// Compare the FPU/SSE parts of two FXSAVE images that do not hold addresses
// (FIP/FDP/FOP do).
bool fpu_equal(const uint8_t* a, const uint8_t* b, Report* report) {
    struct Part { int off, len; const char* name; };
    static const Part parts[] = { { 0, 2, "fcw" }, { 2, 2, "fsw" }, { 4, 1, "ftw" }, { 24, 4, "mxcsr" } };
    bool ok = true;
    for (const Part& p : parts) {
        if (std::memcmp(a + p.off, b + p.off, p.len) == 0) continue;
        ok = false;
        if (report) {
            uint32_t va = 0, vb = 0;
            std::memcpy(&va, a + p.off, p.len);
            std::memcpy(&vb, b + p.off, p.len);
            (*report)("  %s: native %X  jit %X\n", p.name, va, vb);
        }
    }
    for (int i = 0; i < 8; ++i) {
        if (std::memcmp(a + 32 + 16 * i, b + 32 + 16 * i, 10) == 0) continue;
        ok = false;
        if (report) (*report)("  st%d differs\n", i);
    }
    for (int i = 0; i < 8; ++i) {
        if (std::memcmp(a + 160 + 16 * i, b + 160 + 16 * i, 16) == 0) continue;
        ok = false;
        if (report) {
            uint64_t na[2], ja[2];
            std::memcpy(na, a + 160 + 16 * i, 16);
            std::memcpy(ja, b + 160 + 16 * i, 16);
            (*report)("  xmm%d: native %016" PRIX64 "%016" PRIX64 "  jit %016" PRIX64 "%016" PRIX64 "\n",
                      i, na[1], na[0], ja[1], ja[0]);
        }
    }
    return ok;
}

// Run one case natively and as guest code; describe the differences.
bool check(Native& native, Guest& guest, const Case& c, Report* report = nullptr) {
    const Bytes seq = c.code();
    static const bool trace = std::getenv("XERMU_FUZZ_TRACE") != nullptr;
    if (const char* repro = std::getenv("XERMU_FUZZ_REPRO")) write_repro(repro, c);
    if (trace) {
        std::printf("-- case: init");
        for (int i = 0; i < 8; ++i) std::printf(" %08X", c.init.gp[i]);
        std::printf(" %08X\n", c.init.eflags);
        disassemble(seq);
    }
    std::memcpy(Native::at(DATA_PA), c.data.data(), c.data.size());
    std::memcpy(Native::at(STACK_PAGE), c.stack.data(), 4096);
    const State want = native.run(seq, c.init);
    const Bytes want_data(Native::at(DATA_PA), Native::at(DATA_PA) + DATA_SIZE);
    const Bytes want_stack(Native::at(STACK_PAGE), Native::at(STACK_PAGE) + 4096);

    Bytes got_data(DATA_SIZE), got_stack(4096);
    const State got = guest.run(seq, c.init, c.data.data(), c.stack.data(), got_data.data(), got_stack.data());

    bool ok = true;
    if (got.eip != guest.hlt_eip && got.eip != guest.hlt_eip + 1) {
        ok = false;
        if (report) (*report)("  jit stopped at EIP %08X (final HLT at %08X)\n", got.eip, guest.hlt_eip);
    }
    static const char* names[] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
    for (int i = 0; i < 8; ++i) {
        if (want.gp[i] == got.gp[i]) continue;
        ok = false;
        if (report) (*report)("  %s: native %08X  jit %08X\n", names[i], want.gp[i], got.gp[i]);
    }
    if ((want.eflags ^ got.eflags) & CMP_FLAGS) {
        ok = false;
        if (report) (*report)("  eflags: native %08X  jit %08X (mask %03X)\n", want.eflags, got.eflags, CMP_FLAGS);
    }
    for (uint32_t i = 0; i < DATA_SIZE; ++i) {
        if (want_data[i] == got_data[i]) continue;
        ok = false;
        if (report) (*report)("  data[esi%+d]: native %02X  jit %02X\n",
                              int(DATA_PA + i - ESI_VALUE), want_data[i], got_data[i]);
        break;
    }
    for (uint32_t i = 0; i < 4096; ++i) {
        if (want_stack[i] == got_stack[i]) continue;
        ok = false;
        if (report) (*report)("  stack[%08X]: native %02X  jit %02X\n", STACK_PAGE + i, want_stack[i], got_stack[i]);
        break;
    }
    if (!fpu_equal(want.fx, got.fx, report)) ok = false;
    return ok;
}

// Drop instructions while the case still fails.
Case minimise(Native& native, Guest& guest, Case c) {
    for (size_t i = 0; i < c.insns.size();) {
        Case t = c;
        t.insns.erase(t.insns.begin() + i);
        if (!t.insns.empty() && !check(native, guest, t)) c = t;
        else ++i;
    }
    return c;
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // Guest exceptions are expected while minimising; keep the rest.
    xlog::set_handler([](xlog::Level, const char* line, void*) {
        if (std::strncmp(line, "[exec]", 6) != 0) std::fprintf(stderr, "%s\n", line);
    });
    const int cases = argc > 1 ? std::atoi(argv[1]) : 3000;
    const uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 0) : 0x5845524D;

    Native native;
    if (!native.init()) {
        std::printf("test_fuzz: cannot map 0x%08X-0x%08X; skipped\n", REGION, REGION_END);
        return SKIP;
    }
    std::printf("test_fuzz: native runs as %s code\n", FUZZ_COMPAT32 ? "32-bit" : "64-bit");
    const int pinned = pin_to_core_type();
    if (pinned > 0) std::printf("test_fuzz: hybrid CPU; runs on the %d CPUs of one core type\n", pinned);
    if (pinned == PIN_UNKNOWN)
        std::printf("test_fuzz: the host does not tell the core types apart; not pinned (on a hybrid CPU, undefined flags may differ)\n");
    else if (pinned < 0)
        std::printf("test_fuzz: cannot keep to one core type; on a hybrid CPU, undefined flags may differ\n");

    const char* first_env = std::getenv("XERMU_FUZZ_FIRST");  // skip the cases before this one
    const int first = first_env ? std::atoi(first_env) : 0;
    int failures = 0;
    for (Mode mode : { Mode::fastmem, Mode::handlers, Mode::paging }) {
        Guest guest;
        if (!guest.init(mode)) {
            std::printf("test_fuzz: executor init failed (%s)\n", mode_name(mode));
            return 1;
        }
        Gen gen(seed, FUZZ_COMPAT32 != 0);
        int mode_failures = 0;
        for (int n = 0; n < cases; ++n) {
            Case c;
            for (int i = int(1 + gen.below(30)); i > 0; --i) c.insns.push_back(gen.insn());
            for (int i = 0; i < 8; ++i) c.init.gp[i] = gen.chance(30) ? gen.imm() : gen.u32();
            c.init.gp[6] = ESI_VALUE;
            c.init.gp[4] = STACK_INIT;
            c.init.eflags = 0x202 | (gen.u32() & ARITH_FLAGS);
            gen.fpu(c.init.fx);
            c.data.resize(DATA_SIZE + 16);
            for (uint32_t i = 0; i < DATA_SIZE; ++i) c.data[i] = uint8_t(gen.u32());
            c.stack.resize(4096);
            for (uint32_t i = 0; i < 4096; ++i) c.stack[i] = uint8_t(gen.u32());

            if (n < first) continue;
            Report first_diff;
            if (check(native, guest, c, &first_diff)) continue;
            ++failures;
            if (++mode_failures > 5) continue;
            const Case m = minimise(native, guest, c);
            std::printf("FAIL %s, case %d (seed 0x%" PRIx64 "), minimised:\n", mode_name(mode), n, seed);
            disassemble(m.code());
            std::printf("  initial: eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X edi=%08X eflags=%08X\n",
                        m.init.gp[0], m.init.gp[1], m.init.gp[2], m.init.gp[3], m.init.gp[4], m.init.gp[5],
                        m.init.gp[7], m.init.eflags);
            Report again;
            if (check(native, guest, m, &again)) {
                // The differences are the original case's: show it too.
                std::printf("  the minimised case passes when run again; the original case (same initial state):\n");
                disassemble(c.code());
                std::printf("  its first run differed in:\n%s", first_diff.text.c_str());
            } else {
                std::printf("%s", again.text.c_str());
            }
        }
        std::printf("test_fuzz %-8s: %d cases, %d failures\n", mode_name(mode), cases, mode_failures);
        guest.exec.destroy();
    }
    return failures ? 1 : 0;
}
