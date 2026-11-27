// Differential fuzzing of the JIT against the host CPU.
//
// Random sequences of integer instructions are run twice: natively (the
// same bytes, executed as 64-bit code) and as guest code through the
// Executor.  Afterwards the registers, the arithmetic flags and a data
// area must match.
//
// The generator only produces code that behaves identically in 32- and
// 64-bit mode: no ESP operands or stack instructions (the host stack is
// different), no short-form INC/DEC (REX prefixes in 64-bit mode), no
// [disp32] (RIP-relative in 64-bit mode).  Memory operands address the
// data area through ESI, which is never written; the data area sits at
// the same address in the host process as in guest physical memory.
//
//   test_fuzz [cases] [seed]

#include "executor.hpp"
#include "log.hpp"
#include "x64.hpp"

#include <Zydis/Zydis.h>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  define NOMINMAX
#  include <windows.h>
#else
#  include <sys/mman.h>
#endif

namespace {

constexpr uint32_t CODE_PA   = 0x1000;
constexpr uint32_t DATA_PA   = 0x0020'0800;  // also the host address of the native copy
constexpr uint32_t DATA_SIZE = 4096;
constexpr uint32_t COUNTER   = DATA_PA + DATA_SIZE;  // loop counters, out of reach of random accesses
constexpr uint32_t ESI_VALUE = DATA_PA + DATA_SIZE / 2;  // a page boundary
// With paging, the page at ESI_VALUE maps to this (non-contiguous) frame, so
// accesses across ESI_VALUE take the page-straddling path.
constexpr uint32_t SPLIT_FRAME = 0x0030'5000;
constexpr uint32_t NATIVE_MAP  = DATA_PA & ~0xFFFu;     // host mapping: two pages
static_assert(ESI_VALUE % 4096 == 0, "the data area straddles a page boundary at ESI");
constexpr int      DISP_MAX  = 1500;          // |disp| keeps every access inside the data area
constexpr uint32_t ARITH_FLAGS = 0x8D5;       // OF SF ZF AF PF CF
constexpr int      SKIP = 77;                 // ctest SKIP_RETURN_CODE

// Registers: indices 0-7 = EAX ECX EDX EBX ESP EBP ESI EDI.
struct State {
    uint32_t gp[8];
    uint32_t eflags;
    uint32_t eip = 0;  // guest only: where execution stopped
};

// ---------------------------------------------------------------------------
// Generator
// ---------------------------------------------------------------------------

using Bytes = std::vector<uint8_t>;

class Gen {
public:
    explicit Gen(uint64_t seed) : rng_(seed) {}

    uint32_t below(uint32_t n) { return uint32_t(rng_() % n); }
    bool     chance(int pct)   { return below(100) < uint32_t(pct); }
    uint32_t u32()             { return uint32_t(rng_()); }

    // Interesting immediates: small, boundaries, random.
    uint32_t imm() {
        static const uint32_t special[] = { 0, 1, 2, 31, 32, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000,
                                            0xFFFF, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF };
        return chance(50) ? special[below(sizeof special / sizeof *special)] : u32();
    }

    // A register the instruction may write (32/16-bit forms): not ESP/ESI.
    uint8_t dst() { static const uint8_t r[] = { 0, 1, 2, 3, 5, 7 }; return r[below(6)]; }
    // A register the instruction may read: not ESP.
    uint8_t src() { static const uint8_t r[] = { 0, 1, 2, 3, 5, 6, 7 }; return r[below(7)]; }

    // ModRM (+SIB+disp) for a memory operand inside the data area.
    void mem(Bytes& b, uint8_t regfield, int size) {
        const int lo = -DISP_MAX, hi = DISP_MAX - size;
        // A fifth of the accesses start just below ESI, i.e. cross the page
        // boundary there.
        const int32_t d = chance(20) ? -int32_t(below(uint32_t(size))) - (size > 1 ? 1 : 0)
                                     : lo + int32_t(below(uint32_t(hi - lo)));
        switch (below(5)) {
        case 0:  // [esi]
            b.push_back(uint8_t(0x00 | (regfield << 3) | 6));
            break;
        case 1:  // [esi + disp8]
            b.push_back(uint8_t(0x40 | (regfield << 3) | 6));
            b.push_back(uint8_t(int8_t(d >= -128 && d < 128 ? d : d % 128)));
            break;
        case 2:  // [esi + disp32]
            b.push_back(uint8_t(0x80 | (regfield << 3) | 6));
            put32(b, uint32_t(d));
            break;
        case 3:  // SIB [esi + disp8], no index
            b.push_back(uint8_t(0x44 | (regfield << 3)));
            b.push_back(uint8_t(0x20 | 6));
            b.push_back(uint8_t(int8_t(d % 128)));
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

    static void put16(Bytes& b, uint16_t v) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); }
    static void put32(Bytes& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i))); }
    void immz(Bytes& b, int size) {
        const uint32_t v = imm();
        if (size == 1) b.push_back(uint8_t(v));
        else if (size == 2) put16(b, uint16_t(v));
        else put32(b, v);
    }

    // One instruction (or a short construct).
    Bytes insn(int depth = 0) {
        Bytes b;
        const int size = chance(15) ? 2 : chance(20) ? 1 : 4;
        auto prefix = [&] { if (size == 2) b.push_back(0x66); };
        const uint8_t w = size == 1 ? 0 : 1;  // opcode width bit

        switch (below(depth ? 22 : 24)) {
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
                rm(b, src(), s, true, false);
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
            b.push_back(0x0F);
            if (chance(50)) {
                if (chance(20)) { b.insert(b.begin(), 0x66); b.push_back(uint8_t(0x40 + below(16))); rm(b, dst(), 2, false); }
                else { b.push_back(uint8_t(0x40 + below(16))); rm(b, dst(), 4, false); }
            } else {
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
            rm(b, regfield(size, true), size, true);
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
                const uint8_t base = uint8_t(below(8)), index = src();
                b.push_back(uint8_t((below(4) << 6) | ((index == 4 ? 5 : index) << 3) | (base == 4 ? 3 : base)));
                if (mod == 0 && base == 5) put32(b, u32());
            } else {
                uint8_t base = src();
                if (mod == 0 && base == 5) base = 3;  // [disp32] is RIP-relative in 64-bit mode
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
            if (chance(70)) {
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

private:
    std::mt19937_64 rng_;
};

// ---------------------------------------------------------------------------
// Native execution
// ---------------------------------------------------------------------------

struct Sink {
    uint8_t* p;
    size_t n = 0;
    void emit8(uint8_t v)   { p[n++] = v; }
    void emit32(uint32_t v) { std::memcpy(p + n, &v, 4); n += 4; }
};

class Native {
public:
    bool init() {
#ifdef _WIN32
        code_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, CODE_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
        void* d = VirtualAlloc(reinterpret_cast<void*>(uintptr_t(NATIVE_MAP)), 2 * DATA_SIZE,
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        data_ = d ? static_cast<uint8_t*>(d) + (DATA_PA - NATIVE_MAP) : nullptr;
#else
        void* c = mmap(nullptr, CODE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        code_ = c == MAP_FAILED ? nullptr : static_cast<uint8_t*>(c);
#  ifdef MAP_FIXED_NOREPLACE
        const int fixed = MAP_FIXED_NOREPLACE;
#  else
        const int fixed = 0;
#  endif
        void* d = mmap(reinterpret_cast<void*>(uintptr_t(NATIVE_MAP)), 2 * DATA_SIZE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | fixed, -1, 0);
        data_ = d == MAP_FAILED ? nullptr : static_cast<uint8_t*>(d) + (DATA_PA - NATIVE_MAP);
#endif
        return code_ && data_ == reinterpret_cast<uint8_t*>(uintptr_t(DATA_PA));
    }

    uint8_t* data() { return data_; }

    // Run `seq` with the given state; returns the state afterwards.
    // The call through a pointer to generated code is exempt from clang's
    // -fsanitize=function, which reads a type signature in front of the
    // callee; the code also starts 16 bytes in, so that read stays mapped.
#if defined(__clang__)
    __attribute__((no_sanitize("function")))
#endif
    State run(const Bytes& seq, const State& in) {
        using namespace x64;
        uint8_t* const entry = code_ + 16;
        std::memset(code_, 0xCC, 16);
        Sink s{entry};
        static const Gpr saved[] = { RBX, RBP, RSI, RDI, R12, R13, R14, R15 };
        for (Gpr r : saved) push(s, r);
#ifdef _WIN32
        mov(s, R15, RCX);
#else
        mov(s, R15, RDI);
#endif
        mov(s, EAX, mem(R15, offsetof(State, eflags)));
        push(s, RAX);
        popfq(s);
        static const Gpr g32[] = { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };
        for (int i = 0; i < 8; ++i)
            if (i != 4) mov(s, g32[i], mem(R15, int32_t(4 * i)));
        std::memcpy(entry + s.n, seq.data(), seq.size());
        s.n += seq.size();
        for (int i = 0; i < 8; ++i)
            if (i != 4) mov(s, mem(R15, int32_t(4 * i)), g32[i]);
        pushfq(s);
        pop(s, RAX);
        mov(s, mem(R15, offsetof(State, eflags)), EAX);
        for (int i = 7; i >= 0; --i) pop(s, saved[i]);
        ret(s);

        State out = in;
        reinterpret_cast<void (*)(State*)>(entry)(&out);
        return out;
    }

private:
    static constexpr size_t CODE_BYTES = 1 << 16;
    uint8_t* code_ = nullptr;
    uint8_t* data_ = nullptr;
};

// ---------------------------------------------------------------------------
// Guest execution
// ---------------------------------------------------------------------------

enum class Mode { fastmem, handlers, paging };
const char* mode_name(Mode m) {
    return m == Mode::fastmem ? "fastmem" : m == Mode::handlers ? "handlers" : "paging";
}

struct Guest {
    std::unique_ptr<Executor> owner = std::make_unique<Executor>();  // too big for the stack
    Executor& exec = *owner;
    Mode mode = Mode::fastmem;
    uint32_t hlt_eip = 0;  // address of the final HLT

    uint32_t high_pa() const { return mode == Mode::paging ? SPLIT_FRAME : ESI_VALUE; }

    bool init(Mode m) {
        mode = m;
        exec.xbox = false;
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

    State run(const Bytes& seq, const State& in, const uint8_t* data_in, uint8_t* data_out) {
        Bytes code;
        if (mode == Mode::paging) {
            // mov eax, 0x10000 / mov cr3, eax / mov eax, cr0 /
            // or eax, 0x80000000 / mov cr0, eax
            const uint8_t pg[] = { 0xB8, 0x00, 0x00, 0x01, 0x00, 0x0F, 0x22, 0xD8, 0x0F, 0x20, 0xC0,
                                   0x0D, 0x00, 0x00, 0x00, 0x80, 0x0F, 0x22, 0xC0 };
            code.insert(code.end(), pg, pg + sizeof pg);
            code.push_back(0x68); Gen::put32(code, in.eflags);    // push flags
            code.push_back(0x9D);                                 // popfd
            code.push_back(0xB8); Gen::put32(code, in.gp[0]);     // mov eax, init
        }
        code.insert(code.end(), seq.begin(), seq.end());
        hlt_eip = CODE_PA + uint32_t(code.size());
        code.push_back(0xF4);  // hlt

        exec.ctx.cr0 = 0x11;  // PE; paging (if any) is turned on by the code
        exec.ctx.cr4 = 0;
        exec.load_guest(CODE_PA, code.data(), code.size());
        // Data area (and the loop counters after it): with paging, the part
        // from ESI_VALUE on lives at SPLIT_FRAME.
        const uint32_t low = ESI_VALUE - DATA_PA;
        exec.load_guest(DATA_PA, data_in, low);
        exec.load_guest(high_pa(), data_in + low, DATA_SIZE + 16 - low);
        for (int i = 0; i < 8; ++i) exec.ctx.gp[i] = in.gp[i];
        exec.ctx.gp[4] = 0x80000;
        exec.ctx.eflags = in.eflags;
        exec.run(CODE_PA, 100'000);

        State out;
        for (int i = 0; i < 8; ++i) out.gp[i] = exec.ctx.gp[i];
        out.eflags = exec.ctx.eflags;
        out.eip = exec.ctx.eip;
        std::memcpy(data_out, exec.ram + DATA_PA, low);
        std::memcpy(data_out + low, exec.ram + high_pa(), DATA_SIZE - low);
        return out;
    }
};

// ---------------------------------------------------------------------------

void disassemble(const Bytes& seq) {
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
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
    Bytes data;  // DATA_SIZE + counter area

    Bytes code() const {
        Bytes b;
        for (const Bytes& i : insns) b.insert(b.end(), i.begin(), i.end());
        return b;
    }
};

// A flat image for `test_runner --generic <file>` (loaded at CODE_PA) that
// sets up the registers and flags, runs the case and halts; the data area
// is included.  The JIT result is what matters (EAX is not a pass/fail code).
void write_repro(const char* path, const Case& c) {
    Bytes img;
    img.push_back(0x68); Gen::put32(img, c.init.eflags);   // push flags
    img.push_back(0x9D);                                   // popfd
    for (int i = 0; i < 8; ++i) {
        if (i == 4) continue;
        img.push_back(uint8_t(0xB8 + i)); Gen::put32(img, c.init.gp[i]);  // mov r32, imm
    }
    const Bytes seq = c.code();
    img.insert(img.end(), seq.begin(), seq.end());
    img.push_back(0xF4);
    img.resize(DATA_PA - CODE_PA, 0);
    img.insert(img.end(), c.data.begin(), c.data.end());
    if (FILE* f = std::fopen(path, "wb")) {
        std::fwrite(img.data(), 1, img.size(), f);
        std::fclose(f);
    }
}

// Run one case natively and as guest code; describe the first difference.
bool check(Native& native, Guest& guest, const Case& c, bool report) {
    const Bytes seq = c.code();
    static const bool trace = std::getenv("XERMU_FUZZ_TRACE") != nullptr;
    if (const char* repro = std::getenv("XERMU_FUZZ_REPRO")) write_repro(repro, c);
    if (trace) {
        std::printf("-- case: init");
        for (int i = 0; i < 8; ++i) std::printf(" %08X", c.init.gp[i]);
        std::printf(" %08X\n", c.init.eflags);
        disassemble(seq);
    }
    std::memcpy(native.data(), c.data.data(), c.data.size());
    const State want = native.run(seq, c.init);
    Bytes want_data(native.data(), native.data() + DATA_SIZE);

    Bytes got_data(DATA_SIZE);
    const State got = guest.run(seq, c.init, c.data.data(), got_data.data());

    bool ok = true;
    if (got.eip != guest.hlt_eip && got.eip != guest.hlt_eip + 1) {
        ok = false;
        if (report) std::printf("  jit stopped at EIP %08X (final HLT at %08X)\n", got.eip, guest.hlt_eip);
    }
    static const char* names[] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
    for (int i = 0; i < 8; ++i) {
        if (i == 4 || want.gp[i] == got.gp[i]) continue;
        ok = false;
        if (report) std::printf("  %s: native %08X  jit %08X\n", names[i], want.gp[i], got.gp[i]);
    }
    if ((want.eflags ^ got.eflags) & ARITH_FLAGS) {
        ok = false;
        if (report) std::printf("  eflags: native %08X  jit %08X (arith mask %03X)\n",
                                want.eflags, got.eflags, ARITH_FLAGS);
    }
    for (uint32_t i = 0; i < DATA_SIZE; ++i) {
        if (want_data[i] == got_data[i]) continue;
        ok = false;
        if (report) std::printf("  data[esi%+d]: native %02X  jit %02X\n",
                                int(DATA_PA + i - ESI_VALUE), want_data[i], got_data[i]);
        break;
    }
    return ok;
}

// Drop instructions while the case still fails.
Case minimise(Native& native, Guest& guest, Case c) {
    for (size_t i = 0; i < c.insns.size();) {
        Case t = c;
        t.insns.erase(t.insns.begin() + i);
        if (!t.insns.empty() && !check(native, guest, t, false)) c = t;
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
        std::printf("test_fuzz: cannot map the data area at 0x%08X; skipped\n", DATA_PA);
        return SKIP;
    }

    const char* first_env = std::getenv("XERMU_FUZZ_FIRST");  // skip the cases before this one
    const int first = first_env ? std::atoi(first_env) : 0;
    int failures = 0;
    for (Mode mode : { Mode::fastmem, Mode::handlers, Mode::paging }) {
        Guest guest;
        if (!guest.init(mode)) {
            std::printf("test_fuzz: executor init failed (%s)\n", mode_name(mode));
            return 1;
        }
        Gen gen(seed);
        int mode_failures = 0;
        for (int n = 0; n < cases; ++n) {
            Case c;
            for (int i = int(1 + gen.below(30)); i > 0; --i) c.insns.push_back(gen.insn());
            for (int i = 0; i < 8; ++i) c.init.gp[i] = gen.chance(30) ? gen.imm() : gen.u32();
            c.init.gp[6] = ESI_VALUE;
            c.init.gp[4] = 0;
            c.init.eflags = 0x202 | (gen.u32() & ARITH_FLAGS);
            c.data.resize(DATA_SIZE + 16);
            for (uint32_t i = 0; i < DATA_SIZE; ++i) c.data[i] = uint8_t(gen.u32());

            if (n < first) continue;
            if (check(native, guest, c, false)) continue;
            ++failures;
            if (++mode_failures > 5) continue;
            const Case m = minimise(native, guest, c);
            std::printf("FAIL %s, case %d (seed 0x%" PRIx64 "):\n", mode_name(mode), n, seed);
            disassemble(m.code());
            std::printf("  initial: eax=%08X ecx=%08X edx=%08X ebx=%08X ebp=%08X edi=%08X eflags=%08X\n",
                        m.init.gp[0], m.init.gp[1], m.init.gp[2], m.init.gp[3], m.init.gp[5], m.init.gp[7],
                        m.init.eflags);
            check(native, guest, m, true);
        }
        std::printf("test_fuzz %-8s: %d cases, %d failures\n", mode_name(mode), cases, mode_failures);
        guest.exec.destroy();
    }
    return failures ? 1 : 0;
}
