// test_cycle_cost: cycle time's Pentium III costs (src/cpu/cycle_cost.hpp):
// rows of Intel's Table C-1 and Agner Fog's tables, the taken-branch cycle,
// and a trace's busiest unit (FMUL one every two cycles, FDIV not pipelined,
// one taken branch per two cycles) against its slots.
#include "cycle_cost.hpp"
#include <cstdio>
#include <initializer_list>
#include <vector>

static int failures = 0;
static uint32_t last = 0;   // the value the last helper returned (printed on a failure)
#define CHECK(c, what) do { const bool ok_ = (c); std::printf("  %-60s %s", what, ok_ ? "ok\n" : "FAIL"); \
                            if (!ok_) { std::printf(" (got %u)\n", last); ++failures; } } while (0)

// The cycles of a trace made of these instructions (32-bit code, bytes in order).
static uint32_t trace_cycles(std::initializer_list<std::vector<uint8_t>> insns) {
    ZydisDecoder d;
    ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    p6_cost::TraceCycles t;
    uint32_t c = 0;
    for (const auto& b : insns) {
        ZydisDecodedInstruction in;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&d, b.data(), b.size(), &in, ops))) return ~0u;
        const uint32_t now = t.add(in, ops);
        if (now < c) return ~0u;   // not monotonic
        c = now;
    }
    return last = c;
}

// One pass of a loop made of these instructions (TraceCycles::loop_cycles).
static uint32_t loop_cycles(std::initializer_list<std::vector<uint8_t>> insns) {
    ZydisDecoder d;
    ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    p6_cost::TraceCycles t;
    for (const auto& b : insns) {
        ZydisDecodedInstruction in;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&d, b.data(), b.size(), &in, ops))) return ~0u;
        t.add(in, ops);
    }
    return last = t.loop_cycles();
}

static uint32_t slots(std::vector<uint8_t> b) {
    ZydisDecoder d;
    ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    ZydisDecodedInstruction in;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&d, b.data(), b.size(), &in, ops))) return ~0u;
    return last = p6_slots(in, ops);
}

int main() {
    const std::vector<uint8_t> add_rr = {0x01, 0xD8};          // add eax, ebx
    const std::vector<uint8_t> mov_rr = {0x89, 0xD8};          // mov eax, ebx: no chain
    const std::vector<uint8_t> fmul1 = {0xDC, 0xC9}, fmul2 = {0xDC, 0xCA},   // fmul st(i), st0:
                               fmul3 = {0xDC, 0xCB}, fmul4 = {0xDC, 0xCC};   // independent
    const std::vector<uint8_t> fmul   = {0xD8, 0xC9};          // fmul st0, st1
    const std::vector<uint8_t> fdiv   = {0xD8, 0xF1};          // fdiv st0, st1
    std::printf("Table C-1 rows (µops = slots):\n");
    CHECK(slots(add_rr) == 1, "ADD r16/32,rm16/32: 1");
    CHECK(slots({0x03, 0x03}) == 2, "ADD r16/32,m16/32: 2");
    CHECK(slots({0x01, 0x03}) == 4, "ADD m16/32,r16/32: 4");
    CHECK(slots({0x89, 0x03}) == 2, "MOV m16/32,r16/32: 2");
    CHECK(slots({0x8B, 0x03}) == 1, "MOV r16/32,m16/32: 1");
    CHECK(slots({0x50}) == 3, "PUSH r16/32: 3");
    CHECK(slots({0xD1, 0xD0}) == 2, "RCL rm16/32,1: 2");
    CHECK(slots({0x0F, 0xBF, 0x03}) == 1, "MOVSX r16/32,m16: 1");
    CHECK(slots(fmul) == 1, "FMUL ST(i): 1 (the unit time is the trace's)");
    CHECK(slots({0x58}) == 2, "POP r16/32: 2");
    CHECK(slots({0x0F, 0x49, 0xC3}) == 2, "CMOVNS r,r: 2, as every CMOVcc r,r (Agner)");
    CHECK(slots({0x11, 0x03}) == 6, "ADC m,r: 6 (Agner)");
    CHECK(slots({0xFB}) == 17, "STI: 17 (Agner)");
    CHECK(slots({0x9C}) == 16, "PUSHFD: 16 (Agner)");
    CHECK(slots({0xC1, 0xD0, 0x05}) == 8, "RCL r,imm8: 8 (Agner, r8 form)");
    CHECK(slots({0x0F, 0xA3, 0x03}) == 8, "BT m,r: 8 (Agner)");
    CHECK(slots({0xDF, 0x33}) == 169, "FBSTP m80: 169 (Agner)");
    CHECK(slots({0xCD, 0x2D}) == 90, "INT imm8: 30 cycles, a gate transfer (estimate)");
    CHECK(slots({0xFF, 0xD0}) == 8, "CALL r: 5 µops (Agner) + 1 cycle");
    CHECK(slots({0xFF, 0x10}) == 11, "CALL m32 (near): 8 µops (Agner) + 1 cycle");
    CHECK(slots({0xFF, 0x18}) == 37, "CALL m16:32 (far): 34 µops (Agner) + 1 cycle");
    CHECK(slots({0xC2, 0x08, 0x00}) == 8, "RET imm16: 5 µops (Agner) + 1 cycle");
    CHECK(slots({0x0F, 0xB1, 0xD8}) == 5, "CMPXCHG r,r: 5 (nand2mario)");
    CHECK(slots({0xA5}) == 6, "MOVSD: 6 (Agner)");
    CHECK(slots({0xAD}) == 2, "LODSD: 2 (Agner)");
    CHECK(slots({0x61}) == 10, "POPAD: 10 (Agner)");
    CHECK(slots({0x0F, 0x31}) == 31, "RDTSC: 31 (Agner)");
    CHECK(slots({0xDA, 0x03}) == 7, "FIADD m32: 7 (Agner)");
    CHECK(slots({0x0F, 0xAE, 0x03}) == 116, "FXSAVE: 116 (Agner)");
    CHECK(slots({0x0F, 0xAE, 0x13}) == 45, "LDMXCSR: 15 cycles (Agner reciprocal throughput)");
    CHECK(slots({0xF3, 0xAE}) == 36, "REP SCASB: the 12-cycle start (elements in the helper)");
    std::printf("Taken branches (p.1-6):\n");
    CHECK(slots({0x75, 0xFB}) == 4, "JNZ backward: 1 µop + 1 cycle");
    CHECK(slots({0x75, 0x05}) == 1, "JNZ forward: 1 µop");
    CHECK(slots({0xC3}) == 7, "RET near: 4 µops + 1 cycle");
    CHECK(slots({0xE2, 0xFE}) == 14, "LOOP backward: 11 µops (Agner) + 1 cycle");
    std::printf("Traces:\n");
    CHECK(trace_cycles({mov_rr, mov_rr, mov_rr, mov_rr, mov_rr, mov_rr, mov_rr, mov_rr}) == 3,
          "8 MOV r,r: 8 slots = 3 cycles");
    CHECK(trace_cycles({{0xFF, 0x0C, 0x24}, {0x75, 0xFB}}) == 3, "dec [esp] / jnz back: 8 slots = 3 (no wait for the branch)");
    CHECK(trace_cycles({{0x39, 0xD8}, {0x75, 0x05}}) == 1, "cmp / jnz forward: 1 cycle (the branch is predicted)");
    CHECK(loop_cycles({{0xFF, 0x0C, 0x24}, {0x75, 0xFB}}) == 3, "... as a loop: 8 slots = 3 cycles per pass");
    CHECK(trace_cycles({fmul1, mov_rr, mov_rr, fmul2, mov_rr, mov_rr, fmul3, mov_rr, mov_rr, fmul4, mov_rr, mov_rr}) == 8,
          "4 FMUL among 8 MOV r,r: the multiplier, 8 cycles");
    CHECK(trace_cycles({fmul1, mov_rr, mov_rr, mov_rr, mov_rr, mov_rr, mov_rr, mov_rr, mov_rr, mov_rr, mov_rr, mov_rr,
                        mov_rr, mov_rr, mov_rr, mov_rr, mov_rr, mov_rr}) == 6,
          "1 FMUL among 17 MOV r,r: the slots, 6 cycles");
    CHECK(trace_cycles({fmul1, fmul2}) == 4, "2 FMUL: 4 cycles");
    CHECK(trace_cycles({fmul, fmul}) == 6, "2 dependent FMUL: latency 5, 6 cycles");
    CHECK(trace_cycles({fdiv, add_rr, add_rr, add_rr}) == 32, "FDIV + 3 ALU ops: the divider, 32 cycles");
    CHECK(trace_cycles({{0xDC, 0xF9}, fmul2}) == 32, "FDIV + independent FMUL: different units, 32 cycles");
    CHECK(trace_cycles({{0xD9, 0xFA}}) == 58, "FSQRT: 58 cycles at 53-bit precision (estimate)");
    CHECK(trace_cycles({{0xF6, 0xF3}}) == 12, "DIV r8: 12 cycles (Agner)");
    CHECK(trace_cycles({{0x66, 0xF7, 0xF3}}) == 21, "DIV r16: 21 cycles (Agner)");
    CHECK(trace_cycles({{0xF7, 0xF3}, mov_rr}) == 37, "DIV r32 + MOV r,r: 37 cycles (Agner)");
    CHECK(trace_cycles({{0x75, 0xFE}}) == 2, "JNZ to itself: 2 cycles per iteration");
    const std::vector<uint8_t> jmp = {0xEB, 0x00};             // jmp short (followed)
    CHECK(trace_cycles({jmp, jmp, jmp}) == 6, "3 taken JMPs: one per 2 cycles, 6 (slots 4)");
    std::printf("Memory ports (Agner ch. 6.6: one load, one store per cycle):\n");
    const std::vector<uint8_t> load = {0x8B, 0x03}, store = {0x89, 0x01};   // mov eax,[ebx] / mov [ecx],eax
    CHECK(trace_cycles({load, load, load}) == 3, "3 loads: port 2, 3 cycles (slots 1)");
    CHECK(trace_cycles({store, store, store}) == 3, "3 stores: ports 3 and 4, 3 cycles (slots 2)");
    CHECK(trace_cycles({load, {0x89, 0x11}, {0x89, 0xFE}}) == 2, "load + store + MOV r,r: slots 4, 2 cycles");
    CHECK(trace_cycles({{0x50}, {0x53}, {0x58}, {0x5B}}) == 4, "2 PUSH + 2 POP: 10 slots, 4 cycles");
    CHECK(trace_cycles({{0x0F, 0x28, 0x03}}) == 2, "MOVAPS xmm,m128: two loads, 2 cycles");
    CHECK(trace_cycles({{0x0F, 0x10, 0x03}}) == 4, "MOVUPS xmm,m128: four loads, 4 cycles (Agner)");
    CHECK(trace_cycles({{0x0F, 0x11, 0x03}}) == 4, "MOVUPS m128,xmm: 9 µops, four stores, 4 cycles (Agner)");
    std::printf("4-1-1 decoder (Agner ch. 6.2, 245127 p.2-16):\n");
    // cmovz r, ebx: 2 µops, no chain
    const std::vector<uint8_t> cm_a = {0x0F, 0x44, 0xC3}, cm_c = {0x0F, 0x44, 0xCB}, cm_d = {0x0F, 0x44, 0xD3},
                               cm_si = {0x0F, 0x44, 0xF3}, cm_di = {0x0F, 0x44, 0xFB}, cm_bp = {0x0F, 0x44, 0xEB};
    CHECK(trace_cycles({cm_a, cm_c, cm_d, cm_si, cm_di, cm_bp}) == 6, "6 CMOVcc r,r: D0 each, 6 cycles (slots 4)");
    CHECK(trace_cycles({cm_a, {0x89, 0xD9}, {0x89, 0xDA}, cm_si, {0x89, 0xDF}, {0x89, 0xDD}}) == 3,
          "(CMOVcc + 2 MOV) x2: 2 decode cycles, slots 8 = 3");
    const std::vector<uint8_t> lea8 = {0x3E, 0x8D, 0x84, 0x8B, 0x00, 0x01, 0x00, 0x00};   // 8 bytes, 1 µop
    CHECK(trace_cycles({lea8, lea8, lea8}) == 3, "3 single-µop 8-byte LEAs: one per cycle (slots 1)");
    CHECK(trace_cycles({{0x66, 0x05, 0x34, 0x12}}) == 4, "ADD AX,imm16: 1 + 3 length-changing prefix (estimate)");
    CHECK(trace_cycles({{0x66, 0x83, 0xC0, 0x12}}) == 1, "ADD AX,imm8: no penalty");
    CHECK(trace_cycles({{0x0F, 0x31}}) == 11, "RDTSC: 31 µops from the MSROM, 1 + 9 decode cycles (slots 11)");
    std::printf("Dependency chains (245127 Table 1-1, Agner latencies):\n");
    const std::vector<uint8_t> imul_aa = {0x0F, 0xAF, 0xC0};   // imul eax, eax
    const std::vector<uint8_t> dec_ecx = {0x49}, jnz_back = {0x75, 0xFB};
    CHECK(trace_cycles({imul_aa, imul_aa, imul_aa}) == 9, "3 dependent IMULs: started at 0, 4, 8: 9 cycles");
    CHECK(trace_cycles({{0x0F, 0xAF, 0xC3}, {0x0F, 0xAF, 0xCB}, {0x0F, 0xAF, 0xD3}}) == 1, "3 independent IMULs: 1 cycle");
    CHECK(trace_cycles({{0x8B, 0x00}, {0x8B, 0x00}, {0x8B, 0x00}}) == 7, "3 chained loads (mov eax,[eax]): started at 0, 3, 6: 7");
    CHECK(trace_cycles({{0xD8, 0xC1}, {0xD8, 0xC1}, {0xD8, 0xC1}}) == 7, "3 dependent FADDs: started at 0, 3, 6: 7");
    CHECK(trace_cycles({{0xD8, 0xC1}, {0xD9, 0xC9}, {0xD8, 0xC2}}) == 1, "FADD ST0,ST1; FXCH; FADD ST0,ST2: renamed, 1 cycle");
    CHECK(trace_cycles({{0xD8, 0xC1}, {0xD9, 0xC9}, {0xD8, 0xC1}}) == 4, "FADD ST0,ST1; FXCH; FADD ST0,ST1: the sum moved, 4");
    CHECK(trace_cycles({{0x50}, {0x50}, {0x50}, {0x50}}) == 4, "4 PUSHes: the ESP chain, one per cycle: 4");
    CHECK(loop_cycles({imul_aa, dec_ecx, jnz_back}) == 4, "loop: IMUL EAX,EAX carries 4 cycles per pass");
    CHECK(trace_cycles({imul_aa, dec_ecx, jnz_back}) == 2, "... a single pass: 2 (the IMUL overlaps)");
    CHECK(loop_cycles({{0x8B, 0x06}, {0x83, 0xC6, 0x04}, dec_ecx, jnz_back}) == 3,
          "loop: load, ADD ESI,4, DEC, JNZ: slots 7 = 3 (the load overlaps passes)");
    std::printf("SSE (Agner µops, ports 0 and 1):\n");
    const std::vector<uint8_t> addps = {0x0F, 0x58, 0xC1};     // addps xmm0, xmm1 (port 1)
    const std::vector<uint8_t> mulps = {0x0F, 0x59, 0xD3};     // mulps xmm2, xmm3 (port 0)
    const std::vector<uint8_t> addss = {0xF3, 0x0F, 0x58, 0xC1};
    const std::vector<uint8_t> mulss = {0xF3, 0x0F, 0x59, 0xD3};
    CHECK(slots(addps) == 2, "ADDPS xmm,xmm: 2 µops");
    CHECK(slots({0x0F, 0x58, 0x03}) == 4, "ADDPS xmm,m128: 4 µops");
    CHECK(slots({0xF3, 0x0F, 0x11, 0x03}) == 2, "MOVSS m32,xmm: 2 µops");
    CHECK(trace_cycles({addps, mulps}) == 2, "ADDPS + MULPS: different ports, 2 cycles");
    CHECK(trace_cycles({addps, mov_rr, mov_rr, mov_rr, mov_rr}) == 2, "ADDPS + 4 MOV r,r: 6 slots, 2 cycles");
    CHECK(trace_cycles({addps, {0x0F, 0x58, 0xD1}, {0x0F, 0x58, 0xD9}, {0x0F, 0x58, 0xE1}}) == 8,
          "4 independent ADDPS: port 1, 8 cycles");
    CHECK(trace_cycles({addps, addps, addps, addps}) == 10, "4 dependent ADDPS: latency 3, started at 0, 3, 6, 9: 10");
    CHECK(trace_cycles({addss, mulss, {0xF3, 0x0F, 0x58, 0xE1}, {0xF3, 0x0F, 0x59, 0xEB},
                        {0xF3, 0x0F, 0x58, 0xF1}, {0xF3, 0x0F, 0x59, 0xFB}}) == 3, "3 ADDSS + 3 MULSS, independent: 3 cycles");
    CHECK(trace_cycles({{0xF3, 0x0F, 0x5E, 0xC1}, mulss}) == 18, "DIVSS + MULSS: the divider, 18 cycles");
    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
