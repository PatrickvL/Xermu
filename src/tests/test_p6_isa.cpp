// The guest CPU (Pentium III) instruction set at the JIT's edges:
//   - every NOP form runs as a NOP: 90, 66 90, the multi-byte 0F 1F /0 with
//     any ModRM/SIB/displacement and with operand-size and segment-override
//     prefixes (clang pads with 66 2E 0F 1F 84 00 00 00 00 00), register
//     forms and the 0F 19..1E hint space; the memory operand is never
//     accessed, even when it points nowhere;
//   - CS: and ES: overrides on real memory accesses address flat memory,
//     like DS: (they raised #UD);
//   - the ISA filter (guest_isa_supported) admits the P6 / Pentium III
//     instructions and rejects later extensions.
// In fastmem and handlers mode.

#include "executor.hpp"
#include "insn_dispatch.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    if (!ok) { std::printf("  FAIL %s\n", what); ++g_failures; }
}

constexpr uint32_t CODE = 0x1000, DATA = 0x3000;

std::unique_ptr<Executor> make(MemoryMode mode) {
    auto e = make_test_executor();
    e->memory_mode = mode;
    if (!e->init()) return nullptr;
    e->ctx.gp[GP_ESP] = 0x8000;
    return e;
}

// Runs `form` ; mov ecx, 0x77 ; hlt at `at` with base registers pointing
// nowhere.  One executor runs every form, each on a page of its own (so
// each is translated afresh): an executor per form made the test take
// minutes under Rosetta 2.
constexpr uint32_t FORM_BASE = 0x10000, FORM_STRIDE = 0x1000;

bool runs_as_nop(Executor& e, uint32_t at, const std::vector<uint8_t>& form) {
    std::vector<uint8_t> c = form;
    for (uint8_t b : { 0xB9, 0x77, 0x00, 0x00, 0x00, 0xF4 }) c.push_back(b);
    e.load_guest(at, c.data(), c.size());
    for (int r : { GP_EAX, GP_EBX, GP_EDX, GP_ESI, GP_EDI }) e.ctx.gp[r] = 0xFFFFF000u;  // unmapped
    e.ctx.gp[GP_ECX] = 0;
    e.ctx.gp[GP_ESP] = 0x8000;
    const RunExit why = e.run(at, 100);
    return why == RunExit::halted && e.ctx.stop_reason != StopReason::invalid_opcode &&
           e.ctx.gp[GP_ECX] == 0x77 && e.ctx.eip == at + c.size() &&
           e.ctx.gp[GP_EAX] == 0xFFFFF000u && e.ctx.gp[GP_ESP] == 0x8000;
}

void test_nops(MemoryMode mode) {
    // The Intel-recommended multi-byte NOPs (SDM Vol. 2B, NOP), then the
    // same with prefixes compilers and assemblers add.
    const std::vector<std::vector<uint8_t>> base = {
        { 0x0F, 0x1F, 0x00 },                                     // nop [eax]
        { 0x0F, 0x1F, 0x40, 0x00 },                               // nop [eax+0]
        { 0x0F, 0x1F, 0x44, 0x00, 0x00 },                         // nop [eax+eax+0]
        { 0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00 },             // nop [eax+0] (disp32)
        { 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 },       // nop [eax+eax+0] (disp32)
        { 0x0F, 0x1F, 0x05, 0x00, 0x00, 0x00, 0xF0 },             // nop [0xF0000000]
        { 0x0F, 0x1F, 0x04, 0x24 },                               // nop [esp]
        { 0x0F, 0x1F, 0x44, 0x9E, 0x7F },                         // nop [esi+ebx*4+0x7F]
        { 0x0F, 0x1F, 0xC0 },                                     // nop eax (register form)
        { 0x0F, 0x1F, 0xC4 },                                     // nop esp
    };
    const std::vector<std::vector<uint8_t>> prefixes = {
        {}, { 0x66 }, { 0x2E }, { 0x66, 0x2E }, { 0x66, 0x66, 0x2E }, { 0x66, 0x66, 0x66, 0x2E },
        { 0x3E }, { 0x26 }, { 0x36 }, { 0x64 }, { 0x65 },
    };
    auto forms = make(mode);
    if (!forms) { check(false, "executor init"); return; }
    int n = 0;
    for (const auto& p : prefixes)
        for (const auto& b : base) {
            std::vector<uint8_t> f = p;
            f.insert(f.end(), b.begin(), b.end());
            char what[96];
            int at = std::snprintf(what, sizeof what, "NOP form");
            for (uint8_t x : f) at += std::snprintf(what + at, sizeof what - at, " %02X", x);
            check(runs_as_nop(*forms, FORM_BASE + n * FORM_STRIDE, f), what);
            ++n;
        }
    // One-byte and two-byte NOPs; the 0F 19..1E hint space (NOP Ev on a P6).
    for (const auto& f : std::vector<std::vector<uint8_t>>{
             { 0x90 }, { 0x66, 0x90 }, { 0x0F, 0x19, 0x00 }, { 0x0F, 0x1A, 0x40, 0x00 },
             { 0x0F, 0x1B, 0x04, 0x24 }, { 0x0F, 0x1C, 0x00 }, { 0x0F, 0x1D, 0xC0 }, { 0x0F, 0x1E, 0xC8 },
             { 0x2E, 0x0F, 0x19, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 } }) {
        check(runs_as_nop(*forms, FORM_BASE + n * FORM_STRIDE, f), "NOP / hint-space form");
        ++n;
    }
    forms->destroy();
    // A loop padded the way clang aligns loop heads, run many times.
    {
        auto e = make(mode);
        const std::vector<uint8_t> c = {
            0xB9, 0x10, 0x27, 0x00, 0x00,                               // mov ecx, 10000
            0x66, 0x2E, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, // l: nop
            0x0F, 0x1F, 0x40, 0x00,                                     //    nop
            0x40,                                                       //    inc eax
            0x49,                                                       //    dec ecx
            0x75, 0xEE,                                                 //    jnz l
            0xF4,
        };
        e->load_guest(CODE, c.data(), c.size());
        e->ctx.gp[GP_EAX] = 0;
        const RunExit why = e->run(CODE, 1'000'000);
        check(why == RunExit::halted && e->ctx.gp[GP_EAX] == 10000 && e->ctx.gp[GP_ECX] == 0,
              "a loop padded with 66 2E 0F 1F 84 / 0F 1F 40 NOPs");
        e->destroy();
    }
    std::printf("  %d NOP forms\n", n);
}

void test_segment_overrides(MemoryMode mode) {
    auto e = make(mode);
    const std::vector<uint8_t> c = {
        0x2E, 0x8B, 0x05, 0x00, 0x30, 0x00, 0x00,       // mov eax, cs:[0x3000]
        0x26, 0x89, 0x1D, 0x04, 0x30, 0x00, 0x00,       // mov es:[0x3004], ebx
        0x2E, 0x03, 0x0D, 0x08, 0x30, 0x00, 0x00,       // add ecx, cs:[0x3008]
        0x26, 0x83, 0x05, 0x0C, 0x30, 0x00, 0x00, 0x05, // add dword es:[0x300C], 5
        0x36, 0x8B, 0x15, 0x00, 0x30, 0x00, 0x00,       // mov edx, ss:[0x3000]
        0xF4,
    };
    e->load_guest(CODE, c.data(), c.size());
    const uint32_t data[4] = { 0x11111111u, 0, 0x22u, 0x30u };
    e->load_guest(DATA, data, sizeof data);
    e->ctx.gp[GP_EBX] = 0x33333333u;
    e->ctx.gp[GP_ECX] = 0x100;
    const RunExit why = e->run(CODE, 100);
    uint32_t out[4];
    std::memcpy(out, e->phys + DATA, sizeof out);
    check(why == RunExit::halted && e->ctx.stop_reason != StopReason::invalid_opcode, "CS:/ES: overrides run");
    check(e->ctx.gp[GP_EAX] == 0x11111111u && out[1] == 0x33333333u && e->ctx.gp[GP_ECX] == 0x122 &&
          out[3] == 0x35 && e->ctx.gp[GP_EDX] == 0x11111111u, "CS:/ES:/SS: address flat memory");
    e->destroy();
}

// 66h on an MMX instruction: a Pentium III (no SSE2) ignores the prefix and
// runs the MMX form, where a later CPU reads 66 0F FC as PADDB xmm (#UD on
// the guest before).  Register and memory forms, and a CR0 write that only
// flips TS keeps the trace cache.
void test_mmx_opsize_prefix(MemoryMode mode) {
    auto e = make(mode);
    const std::vector<uint8_t> c = {
        0x0F, 0x6F, 0x05, 0x00, 0x30, 0x00, 0x00,       // movq mm0, [0x3000]
        0x0F, 0x6F, 0x0D, 0x08, 0x30, 0x00, 0x00,       // movq mm1, [0x3008]
        0x66, 0x0F, 0xFC, 0xC1,                         // (66) paddb mm0, mm1
        0x66, 0x0F, 0xFD, 0x05, 0x10, 0x30, 0x00, 0x00, // (66) paddw mm0, [0x3010]
        0x66, 0x0F, 0x7E, 0xC0,                         // (66) movd eax, mm0
        0x66, 0x0F, 0x6F, 0xD0,                         // (66) movq mm2, mm0
        0x66, 0x0F, 0x7F, 0x15, 0x18, 0x30, 0x00, 0x00, // (66) movq [0x3018], mm2
        0x0F, 0x77,                                     // emms
        0xF4,
    };
    e->load_guest(CODE, c.data(), c.size());
    const uint32_t data[8] = { 0x04030201u, 0x08070605u, 0x10101010u, 0x20202020u,
                               0x00010001u, 0x00010001u, 0, 0 };
    e->load_guest(DATA, data, sizeof data);
    const RunExit why = e->run(CODE, 100);
    uint32_t out[2];
    std::memcpy(out, e->phys + DATA + 0x18, sizeof out);
    check(why == RunExit::halted && e->ctx.stop_reason != StopReason::invalid_opcode &&
          e->ctx.eip == CODE + c.size(), "66h-prefixed MMX instructions run (no #UD)");
    check(e->ctx.gp[GP_EAX] == 0x14141212u && out[0] == 0x14141212u && out[1] == 0x28282626u,
          "66h-prefixed MMX instructions compute the MMX result");
    e->destroy();

    // 66h on an SSE (XMM-only) form stays #UD: movapd xmm0, xmm1.
    e = make(mode);
    const uint8_t sse2[] = { 0x66, 0x0F, 0x28, 0xC1, 0xF4 };
    e->load_guest(CODE, sse2, sizeof sse2);
    e->run(CODE, 10);
    check(e->ctx.stop_reason == StopReason::invalid_opcode, "66 0F 28 (movapd) still #UD");
    e->destroy();
}

// A lazy-FPU kernel (nboxkrnl) sets CR0.TS on every thread switch and clears
// it with CLTS: neither may throw away the translated code.
void test_cr0_ts_keeps_traces(MemoryMode mode) {
    auto e = make(mode);
    const std::vector<uint8_t> c = {
        0xB9, 0xE8, 0x03, 0x00, 0x00,                   // mov ecx, 1000
        0x0F, 0x20, 0xC0,                               // l: mov eax, cr0
        0x83, 0xC8, 0x08,                               //    or eax, 8 (TS)
        0x0F, 0x22, 0xC0,                               //    mov cr0, eax
        0x0F, 0x06,                                     //    clts
        0x49,                                           //    dec ecx
        0x75, 0xF2,                                     //    jnz l
        0x0F, 0x20, 0xC2,                               // mov edx, cr0
        0xF4,
    };
    e->load_guest(CODE, c.data(), c.size());
    const uint32_t cr0 = e->ctx.cr0;
    check(!e->ctx.nm_checks, "no #NM checks before the guest sets TS");
    const RunExit why = e->run(CODE, 1'000'000);
    check(e->ctx.nm_checks && e->ctx.nm_trap == 0, "#NM checks on after the first TS set; TS clear now");
    char line[128];
    std::snprintf(line, sizeof line, "1000 TS set/clear: CR0 kept, %llu traces built",
                  (unsigned long long)e->traces_built);
    check(why == RunExit::halted && e->ctx.gp[GP_ECX] == 0 && e->ctx.gp[GP_EDX] == cr0 &&
          e->traces_built < 100, line);
    e->destroy();
}

// FLDCW does not end a trace (guest x87 runs on the host x87 with the guest
// control word, so a precision-control change needs no retranslation), and
// RDPMC runs at CPL 0 whatever CR4.PCE is (it returns 0 here: the counters
// are not modelled).  The FastCPU XDK sample reads PMCs.
void test_fldcw_rdpmc(MemoryMode mode) {
    auto e = make(mode);
    const std::vector<uint8_t> c = {
        0xD9, 0x2D, 0x00, 0x30, 0x00, 0x00,             // fldcw [0x3000] (PC single)
        0xD9, 0xE8,                                     // fld1
        0xD9, 0x2D, 0x02, 0x30, 0x00, 0x00,             // fldcw [0x3002] (default)
        0xDD, 0xD8,                                     // fstp st0
        0x31, 0xC9,                                     // xor ecx, ecx
        0x0F, 0x33,                                     // rdpmc
        0xF4,
    };
    e->load_guest(CODE, c.data(), c.size());
    const uint16_t cw[2] = { 0x007F, 0x037F };
    e->load_guest(DATA, cw, sizeof cw);
    e->ctx.cr4 = 0;                                     // PCE clear
    e->ctx.gp[GP_EAX] = e->ctx.gp[GP_EDX] = 0xFFFFFFFFu;
    const RunExit why = e->run(CODE, 100);
    check(why == RunExit::halted && e->ctx.stop_reason != StopReason::invalid_opcode &&
          e->ctx.eip == CODE + c.size(), "FLDCW / RDPMC (CR4.PCE clear, CPL 0) run");
    check(e->ctx.gp[GP_EAX] == 0 && e->ctx.gp[GP_EDX] == 0, "RDPMC returns 0 in EDX:EAX");
    char line[96];
    std::snprintf(line, sizeof line, "FLDCW ends no trace (%llu built)", (unsigned long long)e->traces_built);
    check(e->traces_built <= 2, line);              // to RDPMC, then after it
    e->destroy();
}

// The P6 counter MSRs keep what is written: WRMSR sets bits 31:0 and bit 31
// fills bits 39:32 (Linux's PMU probe writes one and reads it back); RDMSR
// and RDPMC read the 40 bits.  The event selects keep all 32 bits.
void test_perf_msrs(MemoryMode mode) {
    auto e = make(mode);
    const std::vector<uint8_t> c = {
        0xB9, 0xC2, 0x00, 0x00, 0x00,                   // mov ecx, 0xC2 (PERFCTR1)
        0xB8, 0xCD, 0xAB, 0x00, 0x80,                   // mov eax, 0x8000ABCD
        0x31, 0xD2,                                     // xor edx, edx
        0x0F, 0x30,                                     // wrmsr
        0x31, 0xC0,                                     // xor eax, eax
        0x0F, 0x32,                                     // rdmsr
        0x89, 0xC3,                                     // mov ebx, eax
        0x89, 0xD6,                                     // mov esi, edx
        0xB9, 0x87, 0x01, 0x00, 0x00,                   // mov ecx, 0x187 (PERFEVTSEL1)
        0xB8, 0x79, 0x00, 0x43, 0x00,                   // mov eax, 0x00430079
        0x0F, 0x30,                                     // wrmsr
        0x31, 0xC0,                                     // xor eax, eax
        0x0F, 0x32,                                     // rdmsr
        0x89, 0xC5,                                     // mov ebp, eax
        0xB9, 0x01, 0x00, 0x00, 0x00,                   // mov ecx, 1
        0x0F, 0x33,                                     // rdpmc
        0xF4,
    };
    e->load_guest(CODE, c.data(), c.size());
    const RunExit why = e->run(CODE, 100);
    check(why == RunExit::halted && e->ctx.gp[GP_EBX] == 0x8000ABCDu && e->ctx.gp[GP_ESI] == 0xFF,
          "PERFCTR1 reads back 0xFF8000ABCD");
    check(e->ctx.gp[GP_EBP] == 0x00430079u, "PERFEVTSEL1 reads back");
    check(e->ctx.gp[GP_EAX] == 0x8000ABCDu && e->ctx.gp[GP_EDX] == 0xFF, "RDPMC 1 reads PERFCTR1");
    e->destroy();
}

// RDMSR and WRMSR of an MSR the Pentium III does not implement raise #GP(0)
// with the faulting instruction as return address (Linux probes
// IA32_FEATURE_CONTROL 0x3A this way); a P6 MSR not modelled (APIC_BASE 0x1B)
// reads 0 without a fault.
void test_unknown_msr_gp(MemoryMode mode) {
    for (const uint8_t op : { uint8_t(0x32), uint8_t(0x30) }) {
        auto e = make(mode);
        const uint32_t IDT = 0x5000, HANDLER = 0x2000;
        const uint8_t gate[8] = { uint8_t(HANDLER), uint8_t(HANDLER >> 8), uint8_t(e->ctx.cs_sel),
                                  uint8_t(e->ctx.cs_sel >> 8), 0, 0x8E, 0, 0 };
        e->load_guest(IDT + 13 * 8, gate, sizeof gate);
        e->ctx.idtr_base = IDT; e->ctx.idtr_limit = 0x7FF;
        const std::vector<uint8_t> h = { 0xBF, 0x6D, 0x00, 0x00, 0x00, 0xF4 };   // mov edi, 0x6D ; hlt
        e->load_guest(HANDLER, h.data(), h.size());
        const std::vector<uint8_t> c = {
            0xB9, 0x1B, 0x00, 0x00, 0x00,               // mov ecx, 0x1B (APIC_BASE)
            0xB8, 0x55, 0x00, 0x00, 0x00,               // mov eax, 0x55
            0x0F, 0x32,                                 // rdmsr: 0
            0x89, 0xC6,                                 // mov esi, eax
            0xB9, 0x3A, 0x00, 0x00, 0x00,               // mov ecx, 0x3A (not a P6 MSR)
            0x0F, op,                                   // rdmsr / wrmsr: #GP(0)
            0xBF, 0x01, 0x00, 0x00, 0x00,               // mov edi, 1 (not reached)
            0xF4,
        };
        e->load_guest(CODE, c.data(), c.size());
        e->ctx.gp[GP_EDI] = 0;
        e->run(CODE, 100);
        uint32_t frame[2] = {};
        std::memcpy(frame, e->phys + e->ctx.gp[GP_ESP], sizeof frame);
        check(e->ctx.gp[GP_ESI] == 0, "RDMSR APIC_BASE reads 0");
        check(e->ctx.gp[GP_EDI] == 0x6D && frame[0] == 0 && frame[1] == CODE + 19,
              op == 0x32 ? "RDMSR 0x3A raises #GP(0) at the RDMSR" : "WRMSR 0x3A raises #GP(0) at the WRMSR");
        e->destroy();
    }
}

// A gate the IDT cannot give raises the CPU's fault chain (SDM Vol. 3 6.15):
// INT 40h through a not-present gate is #NP(40h*8+2); #NP's own gate missing
// makes a #DF (error 0, EIP the INT's).  With an IDT of 8 gates nothing past
// #GP's limit check is deliverable: #GP -> #DF -> triple fault, the CPU shuts
// down and the run ends.
void test_idt_fault_chain(MemoryMode mode) {
    const uint32_t IDT = 0x5000, HANDLER = 0x2000;
    const std::vector<uint8_t> h = { 0xBF, 0x08, 0x00, 0x00, 0x00, 0xF4 };   // mov edi, 8 ; hlt
    const std::vector<uint8_t> c = { 0xCD, 0x40, 0xBF, 0x01, 0x00, 0x00, 0x00, 0xF4 };   // int 40h ; mov edi, 1 ; hlt
    for (const uint16_t limit : { uint16_t(0x7FF), uint16_t(0x3F) }) {
        auto e = make(mode);
        const uint8_t gate[8] = { uint8_t(HANDLER), uint8_t(HANDLER >> 8), uint8_t(e->ctx.cs_sel),
                                  uint8_t(e->ctx.cs_sel >> 8), 0, 0x8E, 0, 0 };
        e->load_guest(IDT + 8 * 8, gate, sizeof gate);
        e->ctx.idtr_base = IDT; e->ctx.idtr_limit = limit;
        e->load_guest(HANDLER, h.data(), h.size());
        e->load_guest(CODE, c.data(), c.size());
        e->ctx.gp[GP_EDI] = 0;
        e->ctx.gp[GP_ESP] = 0x8000;
        const RunExit why = e->run(CODE, 100);
        uint32_t frame[2] = {};
        std::memcpy(frame, e->phys + e->ctx.gp[GP_ESP], sizeof frame);
        if (limit == 0x7FF)
            check(e->ctx.gp[GP_EDI] == 8 && frame[0] == 0 && frame[1] == CODE && !e->shutdown,
                  "INT 40h, gates 40h and 11 not present: #DF at the INT");
        else
            check(why == RunExit::halted && e->shutdown && e->ctx.gp[GP_EDI] == 0 &&
                  e->run(CODE, 100) == RunExit::halted && e->ctx.gp[GP_EDI] == 0,
                  "INT 40h past an 8-gate IDT: triple fault, shutdown");
        e->destroy();
    }
}

// IA32_PAT (0x277), which CPUID leaf 1 reports: reads its power-up value, keeps
// what WRMSR writes (the retail BIOS writes it before it sets up an IDT).
void test_pat_msr(MemoryMode mode) {
    auto e = make(mode);
    const std::vector<uint8_t> c = {
        0xB9, 0x77, 0x02, 0x00, 0x00,               // mov ecx, 0x277
        0x0F, 0x32,                                 // rdmsr
        0x89, 0xC6, 0x89, 0xD7,                     // mov esi, eax ; mov edi, edx
        0xB8, 0x06, 0x01, 0x07, 0x00,               // mov eax, 0x00070106
        0xBA, 0x06, 0x01, 0x07, 0x00,               // mov edx, 0x00070106
        0x0F, 0x30,                                 // wrmsr
        0x31, 0xC0, 0x31, 0xD2,                     // xor eax, eax ; xor edx, edx
        0x0F, 0x32,                                 // rdmsr
        0xF4,
    };
    e->load_guest(CODE, c.data(), c.size());
    e->run(CODE, 100);
    check(e->ctx.gp[GP_ESI] == 0x00070406 && e->ctx.gp[GP_EDI] == 0x00070406, "PAT reads its power-up value");
    check(e->ctx.gp[GP_EAX] == 0x00070106 && e->ctx.gp[GP_EDX] == 0x00070106, "PAT keeps what WRMSR wrote");
    e->destroy();
}

struct Form { const char* name; std::vector<uint8_t> bytes; bool supported; };

void test_isa_filter() {
    std::printf("ISA filter\n");
    ZydisDecoder d;
    init_guest_decoder(d);
    const std::vector<Form> forms = {
        // P6 / Pentium III: admitted.
        { "cpuid", { 0x0F, 0xA2 }, true },           { "rdtsc", { 0x0F, 0x31 }, true },
        { "rdmsr", { 0x0F, 0x32 }, true },           { "wrmsr", { 0x0F, 0x30 }, true },
        { "rdpmc", { 0x0F, 0x33 }, true },           { "sysenter", { 0x0F, 0x34 }, true },
        { "sysexit", { 0x0F, 0x35 }, true },         { "cmpxchg8b", { 0x0F, 0xC7, 0x08 }, true },
        { "ud2", { 0x0F, 0x0B }, true },             { "bswap", { 0x0F, 0xC8 }, true },
        { "xadd", { 0x0F, 0xC1, 0xC0 }, true },      { "cmpxchg", { 0x0F, 0xB1, 0xC0 }, true },
        { "wbinvd", { 0x0F, 0x09 }, true },          { "invlpg", { 0x0F, 0x01, 0x38 }, true },
        { "cmovz", { 0x0F, 0x44, 0xC1 }, true },     { "fcmovb", { 0xDA, 0xC1 }, true },
        { "fcomi", { 0xDB, 0xF1 }, true },           { "fucomip", { 0xDF, 0xE9 }, true },
        { "ffreep", { 0xDF, 0xC0 }, true },          { "lahf", { 0x9F }, true },
        { "pause", { 0xF3, 0x90 }, true },           { "salc", { 0xD6 }, true },
        { "emms", { 0x0F, 0x77 }, true },            { "movd mm", { 0x0F, 0x6E, 0xC0 }, true },
        { "fxsave", { 0x0F, 0xAE, 0x00 }, true },    { "fxrstor", { 0x0F, 0xAE, 0x08 }, true },
        { "ldmxcsr", { 0x0F, 0xAE, 0x10 }, true },   { "stmxcsr", { 0x0F, 0xAE, 0x18 }, true },
        { "sfence", { 0x0F, 0xAE, 0xF8 }, true },    { "prefetcht0", { 0x0F, 0x18, 0x08 }, true },
        { "prefetchnta", { 0x0F, 0x18, 0x00 }, true },
        { "movntq", { 0x0F, 0xE7, 0x00 }, true },    { "maskmovq", { 0x0F, 0xF7, 0xC1 }, true },
        { "pshufw", { 0x0F, 0x70, 0xC1, 0x00 }, true }, { "pavgb mm", { 0x0F, 0xE0, 0xC1 }, true },
        { "pminub mm", { 0x0F, 0xDA, 0xC1 }, true }, { "pmaxsw mm", { 0x0F, 0xEE, 0xC1 }, true },
        { "pextrw mm", { 0x0F, 0xC5, 0xC0, 0x01 }, true }, { "pinsrw mm", { 0x0F, 0xC4, 0xC0, 0x01 }, true },
        { "pmovmskb mm", { 0x0F, 0xD7, 0xC0 }, true }, { "psadbw mm", { 0x0F, 0xF6, 0xC1 }, true },
        { "pmulhuw mm", { 0x0F, 0xE4, 0xC1 }, true }, { "movaps", { 0x0F, 0x28, 0xC1 }, true },
        { "movntps", { 0x0F, 0x2B, 0x00 }, true },   { "cvtpi2ps", { 0x0F, 0x2A, 0xC1 }, true },
        { "cvttps2pi", { 0x0F, 0x2C, 0xC1 }, true }, { "shufps", { 0x0F, 0xC6, 0xC1, 0x00 }, true },
        { "comiss", { 0x0F, 0x2F, 0xC1 }, true },    { "movss", { 0xF3, 0x0F, 0x10, 0xC1 }, true },
        { "cvttss2si", { 0xF3, 0x0F, 0x2C, 0xC0 }, true }, { "rcpps", { 0x0F, 0x53, 0xC1 }, true },
        { "nop 66 2E 0F 1F 84", { 0x66, 0x2E, 0x0F, 0x1F, 0x84, 0, 0, 0, 0, 0 }, true },
        // Later extensions: #UD on a Pentium III.
        { "lfence (SSE2)", { 0x0F, 0xAE, 0xE8 }, false },
        { "mfence (SSE2)", { 0x0F, 0xAE, 0xF0 }, false },
        { "movdqa (SSE2)", { 0x66, 0x0F, 0x6F, 0xC1 }, false },
        { "paddb xmm (SSE2)", { 0x66, 0x0F, 0xFC, 0xC1 }, false },
        { "cvtsi2sd (SSE2)", { 0xF2, 0x0F, 0x2A, 0xC0 }, false },
        { "fisttp (SSE3)", { 0xDF, 0x08 }, false },
        { "popcnt", { 0xF3, 0x0F, 0xB8, 0xC0 }, false },
        { "movbe", { 0x0F, 0x38, 0xF0, 0x00 }, false },
        { "pshufb (SSSE3)", { 0x0F, 0x38, 0x00, 0xC1 }, false },
        { "prefetchw 0F 0D (3DNow!)", { 0x0F, 0x0D, 0x08 }, false },
        { "rdtscp", { 0x0F, 0x01, 0xF9 }, false },
        { "crc32 (SSE4.2)", { 0xF2, 0x0F, 0x38, 0xF1, 0xC0 }, false },
    };
    for (const Form& f : forms) {
        ZydisDecodedInstruction insn;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        const bool decoded = ZYAN_SUCCESS(ZydisDecoderDecodeFull(&d, f.bytes.data(), f.bytes.size(), &insn, ops));
        const bool ok = decoded && guest_isa_supported(insn) == f.supported;
        char what[96];
        std::snprintf(what, sizeof what, "%s %s", f.name, f.supported ? "admitted" : "rejected");
        check(ok, what);
    }
    std::printf("  %zu forms\n", forms.size());

    // decode_guest: the status every guest decode site handles.
    ZydisDecodedInstruction insn;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    GuestBytes b;
    const uint8_t add[] = { 0x01, 0xC8, 0xF4, 0xF4, 0xF4, 0xF4, 0xF4, 0xF4,
                            0xF4, 0xF4, 0xF4, 0xF4, 0xF4, 0xF4, 0xF4, 0xF4, 0xF4, 0xF4 };
    check(decode_guest(d, add, sizeof add, insn, ops, &b) == GuestDecode::ok && insn.length == 2 &&
          b.raw == add, "decode_guest: add eax, ecx ok (avail clamped to 15)");
    const uint8_t popcnt[] = { 0xF3, 0x0F, 0xB8, 0xC0 };
    check(decode_guest(d, popcnt, sizeof popcnt, insn, ops) == GuestDecode::not_p3 &&
          insn.mnemonic == ZYDIS_MNEMONIC_POPCNT, "decode_guest: popcnt not_p3 (decode kept)");
    const uint8_t addpd[] = { 0x66, 0x0F, 0x58, 0xC0 };
    check(decode_guest(d, addpd, sizeof addpd, insn, ops) == GuestDecode::not_p3, "decode_guest: 66 0F 58 not_p3");
    const uint8_t paddb[] = { 0x66, 0x0F, 0xFC, 0xC1 };
    check(decode_guest(d, paddb, sizeof paddb, insn, ops, &b) == GuestDecode::ok &&
          insn.mnemonic == ZYDIS_MNEMONIC_PADDB && b.raw == b.patched && b.patched[0] == 0x3E &&
          ZydisRegisterGetClass(ops[0].reg.value) == ZYDIS_REGCLASS_MMX, "decode_guest: 66 0F FC -> paddb mm0, mm1");
    const uint8_t cut[] = { 0x81, 0xC0, 0x01 };   // add eax, imm32 cut short
    check(decode_guest(d, cut, sizeof cut, insn, ops) == GuestDecode::undecodable, "decode_guest: cut short undecodable");
}

// MASKMOVQ stores the bytes of mm0 whose mask byte (mm1) has its top bit
// set to DS:[EDI] and leaves the rest of the qword alone (it raised #UD:
// the store's address is a hidden operand).
void test_maskmovq(MemoryMode mode) {
    auto e = make(mode);
    const std::vector<uint8_t> c = {
        0x0F, 0x6F, 0x05, 0x00, 0x30, 0x00, 0x00,   // movq mm0, [0x3000]  (data)
        0x0F, 0x6F, 0x0D, 0x08, 0x30, 0x00, 0x00,   // movq mm1, [0x3008]  (mask)
        0x0F, 0xF7, 0xC1,                           // maskmovq mm0, mm1   -> [edi]
        0x0F, 0x77,                                 // emms
        0xF4,
    };
    e->load_guest(CODE, c.data(), c.size());
    const uint64_t data[3] = { 0x8877665544332211ull, 0x80007F80FF000180ull, 0xAAAAAAAAAAAAAAAAull };
    e->load_guest(DATA, data, sizeof data);
    e->ctx.gp[GP_EDI] = DATA + 16;
    const RunExit why = e->run(CODE, 100);
    uint64_t out;
    std::memcpy(&out, e->phys + DATA + 16, sizeof out);
    check(why == RunExit::halted && e->ctx.stop_reason != StopReason::invalid_opcode &&
          e->ctx.gp[GP_EDI] == DATA + 16 && out == 0x88AAAA5544AAAA11ull, "maskmovq stores the masked bytes at [edi]");
    e->destroy();
}

} // namespace

int main() {
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        std::printf("%s\n", mode == MemoryMode::fastmem ? "fastmem" : "handlers");
        test_nops(mode);
        test_segment_overrides(mode);
        test_mmx_opsize_prefix(mode);
        test_cr0_ts_keeps_traces(mode);
        test_fldcw_rdpmc(mode);
        test_maskmovq(mode);
        test_perf_msrs(mode);
        test_unknown_msr_gp(mode);
        test_pat_msr(mode);
        test_idt_fault_chain(mode);
    }
    test_isa_filter();
    std::printf("%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
