#pragma once
// Pentium III (P6 family) cycles per guest instruction, for cycle time
// (GuestContext::cycle_time: on under guest kernels and the HLE kernel;
// XERMU_CYCLE_TIME=1/0 overrides).
//
// Source of every figure marked [245127]: Intel, "Intel Architecture
// Optimization Reference Manual", order number 245127-001 (1999), which
// covers the Pentium II and Pentium III processors:
//   p.1-3      "The Out-of-order Core".
//   p.1-4      In-Order Retirement Unit: up to three µops retire per cycle.
//   p.1-6      a branch correctly predicted taken loses one cycle of
//              instruction fetch; a backward conditional branch is
//              predicted taken (static prediction) and costs about one
//              cycle on later iterations; not-taken branches cost nothing.
//   Table 1-1  "Pentium II and Pentium III Processors Execution Units":
//              latency and throughput per execution unit.
//   Table C-1  "Pentium II and Pentium III Processors Instruction to Decoder
//              Specification": µops per instruction form ("complex" = from
//              the microcode sequencer, count not given).
//   Table C-2  "MMX Technology Instruction to Decoder Specification".
//   Table D-1  "Streaming SIMD Extensions Throughput and Latency".
// Figures marked [Agner] come from Agner Fog, "Instruction tables", section
// "Intel Pentium II and Pentium III" (µops per port, latency, reciprocal
// throughput, measured on those processors), and from his
// "microarchitecture" manual, chapter 6; they fill the rows 245127-001 calls
// "complex" and correct a few where the two disagree (noted per row).
// Figures marked [n2m] come from nand2mario, "P6 basics"
// (https://nand2mario.github.io/posts/2026/p6_basics/), which counts the µops
// of a few microcode-sequencer flows of a real Pentium Pro.
// Intel publishes no cycles per instruction, so how these figures combine
// is our model, and every figure in neither source is marked [estimate]
// (our own estimate, not measured on an Xbox; no hardware validation yet).
//
// Model: a throughput sum.  An instruction costs its µops (Table C-1/C-2)
// in retire slots of 1/3 cycle (p.1-4), plus one cycle when it is a taken
// branch (p.1-6).  A trace (TraceCycles) costs its slots in whole cycles,
// rounded up, or, if more, the busy cycles of its busiest x87 or integer
// unit that is not fully pipelined (Table 1-1: FMUL one every two cycles,
// FDIV not pipelined; integer divide [Agner]) or of its taken branches (at
// most one every two cycles, [Agner]): the out-of-order core (p.1-3, "The
// Out-of-order Core") runs other µops meanwhile.  SSE instructions, which
// Table D-1 gives no µop count for, cost their [Agner] µops, and the trace
// at least the µops its busier SSE port (0 or 1) takes.  Memory µops: one
// load per cycle (port 2) and one store per cycle (ports 3 and 4), [Agner]
// ch. 6.6, so a trace costs at least its loads and at least its stores
// (mem_uops), at least the cycles the 4-1-1 decoder takes (Decoder), and
// at least its dependency chains take (DepChains: [245127] Table 1-1 and
// [Agner] latencies, up to the last result's start; a trace that jumps
// back to its own start charges one pass of a run of passes, the latency
// a register carries from pass to pass if more than the throughput).  The
// trace builder charges the cycles of the instructions an exit ran.  Not
// modelled: dependencies through memory (store forwarding), the reorder
// buffer's 40-µop window, 16-byte fetch-block boundaries, cache and TLB
// misses, mispredicted branches (10-15 cycles on average, p.1-6; which
// branches mispredict is not known when a trace is built), partial
// register and flags stalls.  So the sum is still a lower bound of the
// time a Pentium III takes, not a prediction of it.

#include <Zydis/Zydis.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace p6_cost {

inline constexpr uint32_t SLOTS_PER_CYCLE = 3;   // [245127] p.1-4

// REP string instructions charge their start in p6_slots and each element
// in the string helpers (jit_helpers.cpp), in whole cycles.  Table C-1 lists
// every REP form as "complex".
inline constexpr uint32_t REP_START     = 12; // [Agner] SCAS/CMPS 12 (LODS 10; MOVS/STOS not given)
inline constexpr uint32_t REP_MOVS_STOS = 1;  // per element, [estimate] (fast strings; [Agner]
                                              // "ca. 6n" / "ca. 5n", faster under conditions he
                                              // does not quantify: needs a hardware measurement)
inline constexpr uint32_t REP_LODS      = 6;  // [Agner] REP LODS 10+6n
inline constexpr uint32_t REP_SCAS      = 7;  // [Agner] REP(N)E SCAS 12+7n
inline constexpr uint32_t REP_CMPS      = 9;  // [Agner] REP(N)E CMPS 12+9n

// One row of Table C-1 or C-2.  key: the explicit operands in order, 1 the
// constant 1 of a shift or rotate, r register (general, MMX, x87 stack), s segment register, c control or
// debug register, i immediate, j relative branch target, p far pointer, m
// memory of 16/32 bits or of unstated size, B W D Q T memory of 8, 16, 32,
// 64, 80 bits.  uops 0 = "complex".  Where Intel gives several forms for one
// key (r8 and r16/32, AL and r8, ...), the row holds the largest count, or
// "complex" if one of them is.  The rows are the tables' figures in our own
// encoding (generated from the table text); the PDF copy used lacks a few
// counts, marked per row.
struct Form { ZydisMnemonic mn; const char* key; uint8_t uops; };
inline constexpr Form FORMS[] = {
    {ZYDIS_MNEMONIC_AAA, "", 1},                                     // C-1
    {ZYDIS_MNEMONIC_AAD, "", 3},                                     // C-1
    {ZYDIS_MNEMONIC_AAM, "", 4},                                     // C-1
    {ZYDIS_MNEMONIC_AAS, "", 1},                                     // C-1
    {ZYDIS_MNEMONIC_ADC, "Bi", 6},                                   // C-1 4; [Agner] ADC m,r/i 6 (3 ALU + load + store address + store data)
    {ZYDIS_MNEMONIC_ADC, "Br", 6},                                   // C-1 4; [Agner] ADC m,r/i 6
    {ZYDIS_MNEMONIC_ADC, "mi", 6},                                   // C-1 4; [Agner] ADC m,r/i 6
    {ZYDIS_MNEMONIC_ADC, "mr", 6},                                   // C-1 4; [Agner] ADC m,r/i 6
    {ZYDIS_MNEMONIC_ADC, "rB", 3},                                   // C-1
    {ZYDIS_MNEMONIC_ADC, "ri", 2},                                   // C-1
    {ZYDIS_MNEMONIC_ADC, "rm", 3},                                   // C-1
    {ZYDIS_MNEMONIC_ADC, "rr", 2},                                   // C-1
    {ZYDIS_MNEMONIC_ADD, "Bi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ADD, "Br", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ADD, "mi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ADD, "mr", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ADD, "rB", 2},                                   // C-1
    {ZYDIS_MNEMONIC_ADD, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_ADD, "rm", 2},                                   // C-1
    {ZYDIS_MNEMONIC_ADD, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_AND, "Bi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_AND, "Br", 4},                                   // C-1
    {ZYDIS_MNEMONIC_AND, "mi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_AND, "mr", 4},                                   // C-1
    {ZYDIS_MNEMONIC_AND, "rB", 2},                                   // C-1
    {ZYDIS_MNEMONIC_AND, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_AND, "rm", 2},                                   // C-1
    {ZYDIS_MNEMONIC_AND, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_ARPL, "W", 0},                                   // C-1
    {ZYDIS_MNEMONIC_ARPL, "rr", 0},                                  // C-1
    {ZYDIS_MNEMONIC_BOUND, "rm", 15},                                // C-1 complex; [Agner] BOUND r,m 15 (in range)
    {ZYDIS_MNEMONIC_BSF, "rm", 3},                                   // C-1
    {ZYDIS_MNEMONIC_BSF, "rr", 2},                                   // C-1
    {ZYDIS_MNEMONIC_BSR, "rm", 3},                                   // C-1
    {ZYDIS_MNEMONIC_BSR, "rr", 2},                                   // C-1
    {ZYDIS_MNEMONIC_BSWAP, "r", 2},                                  // C-1
    {ZYDIS_MNEMONIC_BT, "mi", 2},                                    // C-1
    {ZYDIS_MNEMONIC_BT, "mr", 8},                                    // C-1 complex; [Agner] BT m,r 8
    {ZYDIS_MNEMONIC_BT, "ri", 1},                                    // C-1
    {ZYDIS_MNEMONIC_BT, "rr", 1},                                    // C-1
    {ZYDIS_MNEMONIC_BTC, "mi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_BTC, "mr", 10},                                  // C-1 complex; [Agner] BTC m,r 10
    {ZYDIS_MNEMONIC_BTC, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_BTC, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_BTR, "mi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_BTR, "mr", 10},                                  // C-1 complex; [Agner] BTR m,r 10
    {ZYDIS_MNEMONIC_BTR, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_BTR, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_BTS, "mi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_BTS, "mr", 10},                                  // C-1 complex; [Agner] BTS m,r 10
    {ZYDIS_MNEMONIC_BTS, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_BTS, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_CALL, "D", 8},                                   // C-1 complex; [Agner] CALL m(near) 8
    {ZYDIS_MNEMONIC_CALL, "W", 8},                                   // C-1 complex; [Agner] CALL m(near) 8
    {ZYDIS_MNEMONIC_CALL, "j", 4},                                   // C-1
    {ZYDIS_MNEMONIC_CALL, "m", 34},                                  // C-1 complex; [Agner] CALL m(far) 34 (near m32 is the D row)
    {ZYDIS_MNEMONIC_CALL, "p", 33},                                  // C-1 complex; [Agner] CALL far 33
    {ZYDIS_MNEMONIC_CALL, "r", 5},                                   // C-1 complex; [Agner] CALL r 5
    {ZYDIS_MNEMONIC_CBW, "", 1},                                     // C-1
    {ZYDIS_MNEMONIC_CDQ, "", 1},                                     // C-1
    {ZYDIS_MNEMONIC_CLC, "", 1},                                     // C-1
    {ZYDIS_MNEMONIC_CLD, "", 4},                                     // C-1
    {ZYDIS_MNEMONIC_CLI, "", 9},                                     // C-1 complex; [Agner] 9
    {ZYDIS_MNEMONIC_CLTS, "", 0},                                    // C-1
    {ZYDIS_MNEMONIC_CMC, "", 1},                                     // C-1
    {ZYDIS_MNEMONIC_CMOVB, "rm", 3},                                 // C-1
    {ZYDIS_MNEMONIC_CMOVB, "rr", 2},                                 // C-1
    {ZYDIS_MNEMONIC_CMOVBE, "rm", 3},                                // C-1
    {ZYDIS_MNEMONIC_CMOVBE, "rr", 2},                                // C-1
    {ZYDIS_MNEMONIC_CMOVL, "rm", 3},                                 // C-1
    {ZYDIS_MNEMONIC_CMOVL, "rr", 2},                                 // C-1
    {ZYDIS_MNEMONIC_CMOVLE, "rm", 3},                                // C-1
    {ZYDIS_MNEMONIC_CMOVLE, "rr", 2},                                // C-1
    {ZYDIS_MNEMONIC_CMOVNB, "rm", 3},                                // C-1
    {ZYDIS_MNEMONIC_CMOVNB, "rr", 2},                                // C-1
    {ZYDIS_MNEMONIC_CMOVNBE, "rm", 3},                               // C-1
    {ZYDIS_MNEMONIC_CMOVNBE, "rr", 2},                               // C-1
    {ZYDIS_MNEMONIC_CMOVNL, "rm", 3},                                // C-1
    {ZYDIS_MNEMONIC_CMOVNL, "rr", 2},                                // C-1
    {ZYDIS_MNEMONIC_CMOVNLE, "rm", 3},                               // C-1
    {ZYDIS_MNEMONIC_CMOVNLE, "rr", 2},                               // C-1
    {ZYDIS_MNEMONIC_CMOVNO, "rm", 3},                                // C-1
    {ZYDIS_MNEMONIC_CMOVNO, "rr", 2},                                // C-1
    {ZYDIS_MNEMONIC_CMOVNP, "rm", 3},                                // C-1
    {ZYDIS_MNEMONIC_CMOVNP, "rr", 2},                                // C-1
    {ZYDIS_MNEMONIC_CMOVNS, "rm", 3},                                // C-1
    {ZYDIS_MNEMONIC_CMOVNS, "rr", 2},                                // C-1 prints 3, every other CMOVcc r,r 2; [Agner] CMOVcc r,r 2
    {ZYDIS_MNEMONIC_CMOVNZ, "rm", 3},                                // C-1
    {ZYDIS_MNEMONIC_CMOVNZ, "rr", 2},                                // C-1
    {ZYDIS_MNEMONIC_CMOVO, "rm", 3},                                 // C-1, count missing in the PDF copy: as the AND/OR (CMOVcc) rows
    {ZYDIS_MNEMONIC_CMOVO, "rr", 2},                                 // C-1
    {ZYDIS_MNEMONIC_CMOVP, "rm", 3},                                 // C-1
    {ZYDIS_MNEMONIC_CMOVP, "rr", 2},                                 // C-1
    {ZYDIS_MNEMONIC_CMOVS, "rm", 3},                                 // C-1
    {ZYDIS_MNEMONIC_CMOVS, "rr", 2},                                 // C-1
    {ZYDIS_MNEMONIC_CMOVZ, "rm", 3},                                 // C-1
    {ZYDIS_MNEMONIC_CMOVZ, "rr", 2},                                 // C-1
    {ZYDIS_MNEMONIC_CMP, "Bi", 2},                                   // C-1
    {ZYDIS_MNEMONIC_CMP, "Br", 2},                                   // C-1
    {ZYDIS_MNEMONIC_CMP, "mi", 2},                                   // C-1
    {ZYDIS_MNEMONIC_CMP, "mr", 2},                                   // C-1
    {ZYDIS_MNEMONIC_CMP, "rB", 2},                                   // C-1
    {ZYDIS_MNEMONIC_CMP, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_CMP, "rm", 2},                                   // C-1
    {ZYDIS_MNEMONIC_CMP, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_CMPSB, "", 6},                                   // C-1 complex; [Agner] CMPS 6
    {ZYDIS_MNEMONIC_CMPSD, "", 6},                                   // C-1 complex; [Agner] CMPS 6
    {ZYDIS_MNEMONIC_CMPSW, "", 6},                                   // C-1 complex; [Agner] CMPS 6
    {ZYDIS_MNEMONIC_CMPXCHG, "Br", 0},                               // C-1
    {ZYDIS_MNEMONIC_CMPXCHG, "mr", 0},                               // C-1
    {ZYDIS_MNEMONIC_CMPXCHG, "rr", 5},                               // C-1 complex; [n2m] CMPXCHG r,r 5 µops, no branches
    {ZYDIS_MNEMONIC_CMPXCHG8B, "Q", 0},                              // C-1
    {ZYDIS_MNEMONIC_CPUID, "", 0},                                   // C-1
    {ZYDIS_MNEMONIC_CWD, "", 1},                                     // C-1
    {ZYDIS_MNEMONIC_CWDE, "", 1},                                    // C-1
    {ZYDIS_MNEMONIC_DAA, "", 1},                                     // C-1
    {ZYDIS_MNEMONIC_DAS, "", 1},                                     // C-1
    {ZYDIS_MNEMONIC_DEC, "B", 4},                                    // C-1
    {ZYDIS_MNEMONIC_DEC, "m", 4},                                    // C-1
    {ZYDIS_MNEMONIC_DEC, "r", 1},                                    // C-1
    {ZYDIS_MNEMONIC_DIV, "B", 4},                                    // C-1
    {ZYDIS_MNEMONIC_DIV, "m", 4},                                    // C-1
    {ZYDIS_MNEMONIC_DIV, "r", 4},                                    // C-1
    {ZYDIS_MNEMONIC_EMMS, "", 11},                                   // C-2 complex; [Agner] 11
    {ZYDIS_MNEMONIC_ENTER, "", 14},                                  // C-1 complex; [Agner] ENTER i,0 14
    {ZYDIS_MNEMONIC_F2XM1, "", 0},                                   // C-1
    {ZYDIS_MNEMONIC_FABS, "", 1},                                    // C-1
    {ZYDIS_MNEMONIC_FADD, "D", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FADD, "Q", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FADD, "rr", 1},                                  // C-1
    {ZYDIS_MNEMONIC_FADDP, "rr", 1},                                 // C-1
    {ZYDIS_MNEMONIC_FBLD, "T", 40},                                  // C-1 complex; [Agner] 40
    {ZYDIS_MNEMONIC_FBSTP, "T", 169},                                // C-1 complex; [Agner] 169
    {ZYDIS_MNEMONIC_FCHS, "", 3},                                    // C-1
    {ZYDIS_MNEMONIC_FCMOVB, "r", 2},                                 // C-1
    {ZYDIS_MNEMONIC_FCMOVBE, "r", 2},                                // C-1
    {ZYDIS_MNEMONIC_FCMOVE, "r", 2},                                 // C-1
    {ZYDIS_MNEMONIC_FCMOVNB, "r", 2},                                // C-1
    {ZYDIS_MNEMONIC_FCMOVNBE, "r", 2},                               // C-1
    {ZYDIS_MNEMONIC_FCMOVNE, "r", 2},                                // C-1
    {ZYDIS_MNEMONIC_FCMOVNU, "r", 2},                                // C-1
    {ZYDIS_MNEMONIC_FCMOVU, "r", 2},                                 // C-1
    {ZYDIS_MNEMONIC_FCOM, "D", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FCOM, "Q", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FCOM, "r", 1},                                   // C-1
    {ZYDIS_MNEMONIC_FCOMI, "r", 1},                                  // C-1
    {ZYDIS_MNEMONIC_FCOMIP, "r", 1},                                 // C-1
    {ZYDIS_MNEMONIC_FCOMP, "D", 2},                                  // C-1
    {ZYDIS_MNEMONIC_FCOMP, "Q", 2},                                  // C-1
    {ZYDIS_MNEMONIC_FCOMP, "r", 1},                                  // C-1
    {ZYDIS_MNEMONIC_FCOMPP, "", 2},                                  // C-1
    {ZYDIS_MNEMONIC_FDECSTP, "", 1},                                 // C-1
    {ZYDIS_MNEMONIC_FDIV, "D", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FDIV, "Q", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FDIV, "rr", 1},                                  // C-1
    {ZYDIS_MNEMONIC_FDIVP, "rr", 1},                                 // C-1
    {ZYDIS_MNEMONIC_FDIVR, "D", 2},                                  // C-1
    {ZYDIS_MNEMONIC_FDIVR, "Q", 2},                                  // C-1
    {ZYDIS_MNEMONIC_FDIVR, "rr", 1},                                 // C-1
    {ZYDIS_MNEMONIC_FDIVRP, "rr", 1},                                // C-1
    {ZYDIS_MNEMONIC_FFREE, "r", 1},                                  // C-1
    {ZYDIS_MNEMONIC_FFREEP, "r", 2},                                 // C-1
    {ZYDIS_MNEMONIC_FIADD, "D", 7},                                  // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FIADD, "W", 7},                                  // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FICOM, "D", 7},                                  // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FICOM, "W", 7},                                  // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FICOMP, "D", 7},                                 // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FICOMP, "W", 7},                                 // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FIDIV, "D", 7},                                  // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FIDIV, "W", 7},                                  // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FIDIVR, "D", 7},                                 // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FIDIVR, "W", 7},                                 // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FILD, "D", 4},                                   // C-1
    {ZYDIS_MNEMONIC_FILD, "Q", 4},                                   // C-1
    {ZYDIS_MNEMONIC_FILD, "W", 4},                                   // C-1
    {ZYDIS_MNEMONIC_FIMUL, "D", 7},                                  // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FIMUL, "W", 7},                                  // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FINCSTP, "", 1},                                 // C-1
    {ZYDIS_MNEMONIC_FIST, "D", 4},                                   // C-1
    {ZYDIS_MNEMONIC_FIST, "W", 4},                                   // C-1
    {ZYDIS_MNEMONIC_FISTP, "D", 4},                                  // C-1
    {ZYDIS_MNEMONIC_FISTP, "Q", 4},                                  // C-1
    {ZYDIS_MNEMONIC_FISTP, "W", 4},                                  // C-1
    {ZYDIS_MNEMONIC_FISUB, "D", 7},                                  // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FISUB, "W", 7},                                  // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FISUBR, "D", 7},                                 // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FISUBR, "W", 7},                                 // C-1 complex; [Agner] FIADD..FICOM(P) m 7 (the unit time is added)
    {ZYDIS_MNEMONIC_FLD, "D", 1},                                    // C-1
    {ZYDIS_MNEMONIC_FLD, "Q", 1},                                    // C-1
    {ZYDIS_MNEMONIC_FLD, "T", 4},                                    // C-1
    {ZYDIS_MNEMONIC_FLD, "r", 1},                                    // C-1
    {ZYDIS_MNEMONIC_FLD1, "", 2},                                    // C-1
    {ZYDIS_MNEMONIC_FLDCW, "m", 3},                                  // C-1
    {ZYDIS_MNEMONIC_FLDENV, "m", 0},                                 // C-1
    {ZYDIS_MNEMONIC_FLDL2E, "", 2},                                  // C-1
    {ZYDIS_MNEMONIC_FLDL2T, "", 2},                                  // C-1
    {ZYDIS_MNEMONIC_FLDLG2, "", 2},                                  // C-1
    {ZYDIS_MNEMONIC_FLDLN2, "", 2},                                  // C-1
    {ZYDIS_MNEMONIC_FLDPI, "", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FLDZ, "", 1},                                    // C-1
    {ZYDIS_MNEMONIC_FMUL, "D", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FMUL, "Q", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FMUL, "rr", 1},                                  // C-1
    {ZYDIS_MNEMONIC_FMULP, "rr", 1},                                 // C-1
    {ZYDIS_MNEMONIC_FNCLEX, "", 3},                                  // C-1
    {ZYDIS_MNEMONIC_FNINIT, "", 13},                                 // C-1 complex; [Agner] 13
    {ZYDIS_MNEMONIC_FNSAVE, "m", 141},                               // C-1 complex; [Agner] 141
    {ZYDIS_MNEMONIC_FNSTCW, "m", 3},                                 // C-1
    {ZYDIS_MNEMONIC_FNSTENV, "m", 0},                                // C-1
    {ZYDIS_MNEMONIC_FNSTSW, "m", 3},                                 // C-1
    {ZYDIS_MNEMONIC_FNSTSW, "r", 3},                                 // C-1
    {ZYDIS_MNEMONIC_FPATAN, "", 0},                                  // C-1
    {ZYDIS_MNEMONIC_FPREM, "", 23},                                  // C-1 complex; [Agner] 23
    {ZYDIS_MNEMONIC_FPREM1, "", 33},                                 // C-1 complex; [Agner] 33
    {ZYDIS_MNEMONIC_FPTAN, "", 0},                                   // C-1
    {ZYDIS_MNEMONIC_FRNDINT, "", 30},                                // C-1 complex; [Agner] 30
    {ZYDIS_MNEMONIC_FRSTOR, "m", 72},                                // C-1 complex; [Agner] 72
    {ZYDIS_MNEMONIC_FSCALE, "", 56},                                 // C-1 complex; [Agner] 56
    {ZYDIS_MNEMONIC_FSIN, "", 0},                                    // C-1
    {ZYDIS_MNEMONIC_FSINCOS, "", 0},                                 // C-1
    {ZYDIS_MNEMONIC_FSQRT, "", 1},                                   // C-1
    {ZYDIS_MNEMONIC_FST, "D", 2},                                    // C-1
    {ZYDIS_MNEMONIC_FST, "Q", 2},                                    // C-1
    {ZYDIS_MNEMONIC_FST, "r", 1},                                    // C-1
    {ZYDIS_MNEMONIC_FSTP, "D", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FSTP, "Q", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FSTP, "T", 6},                                   // C-1 complex; [Agner] FSTP m80 6
    {ZYDIS_MNEMONIC_FSTP, "r", 1},                                   // C-1
    {ZYDIS_MNEMONIC_FSUB, "D", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FSUB, "Q", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FSUB, "rr", 1},                                  // C-1
    {ZYDIS_MNEMONIC_FSUBP, "rr", 1},                                 // C-1
    {ZYDIS_MNEMONIC_FSUBR, "D", 2},                                  // C-1
    {ZYDIS_MNEMONIC_FSUBR, "Q", 2},                                  // C-1
    {ZYDIS_MNEMONIC_FSUBR, "rr", 1},                                 // C-1
    {ZYDIS_MNEMONIC_FSUBRP, "rr", 1},                                // C-1
    {ZYDIS_MNEMONIC_FTST, "", 1},                                    // C-1
    {ZYDIS_MNEMONIC_FUCOM, "r", 1},                                  // C-1
    {ZYDIS_MNEMONIC_FUCOMI, "r", 1},                                 // C-1
    {ZYDIS_MNEMONIC_FUCOMIP, "r", 1},                                // C-1
    {ZYDIS_MNEMONIC_FUCOMP, "r", 1},                                 // C-1
    {ZYDIS_MNEMONIC_FUCOMPP, "", 2},                                 // C-1
    {ZYDIS_MNEMONIC_FWAIT, "", 2},                                   // C-1
    {ZYDIS_MNEMONIC_FXAM, "", 1},                                    // C-1
    {ZYDIS_MNEMONIC_FXCH, "r", 1},                                   // C-1
    {ZYDIS_MNEMONIC_FXTRACT, "", 15},                                // C-1 complex; [Agner] 15
    {ZYDIS_MNEMONIC_FXRSTOR, "m", 89},                               // D-1 microcode; [Agner] 89
    {ZYDIS_MNEMONIC_FXSAVE, "m", 116},                               // D-1 microcode; [Agner] 116
    {ZYDIS_MNEMONIC_FYL2X, "", 0},                                   // C-1
    {ZYDIS_MNEMONIC_FYL2XP1, "", 0},                                 // C-1
    {ZYDIS_MNEMONIC_HLT, "", 0},                                     // C-1
    {ZYDIS_MNEMONIC_IDIV, "B", 4},                                   // C-1
    {ZYDIS_MNEMONIC_IDIV, "m", 4},                                   // C-1
    {ZYDIS_MNEMONIC_IDIV, "r", 4},                                   // C-1
    {ZYDIS_MNEMONIC_IMUL, "B", 2},                                   // C-1
    {ZYDIS_MNEMONIC_IMUL, "D", 4},                                   // C-1
    {ZYDIS_MNEMONIC_IMUL, "W", 4},                                   // C-1
    {ZYDIS_MNEMONIC_IMUL, "r", 3},                                   // C-1
    {ZYDIS_MNEMONIC_IMUL, "rm", 2},                                  // C-1
    {ZYDIS_MNEMONIC_IMUL, "rmi", 2},                                 // C-1
    {ZYDIS_MNEMONIC_IMUL, "rr", 1},                                  // C-1
    {ZYDIS_MNEMONIC_IMUL, "rri", 1},                                 // C-1
    {ZYDIS_MNEMONIC_IN, "ri", 18},                                   // C-1 complex; [Agner] IN 18 (the bus time is charged as I/O cost)
    {ZYDIS_MNEMONIC_IN, "rr", 18},                                   // C-1 complex; [Agner] IN 18 (the bus time is charged as I/O cost)
    {ZYDIS_MNEMONIC_INC, "B", 4},                                    // C-1
    {ZYDIS_MNEMONIC_INC, "m", 4},                                    // C-1
    {ZYDIS_MNEMONIC_INC, "r", 1},                                    // C-1
    {ZYDIS_MNEMONIC_INSB, "", 0},                                    // C-1
    {ZYDIS_MNEMONIC_INSD, "", 0},                                    // C-1
    {ZYDIS_MNEMONIC_INSW, "", 0},                                    // C-1
    {ZYDIS_MNEMONIC_INT, "", 0},                                     // C-1 "INTN" 3, the decoder's part only: estimate_cycles
    {ZYDIS_MNEMONIC_INT1, "", 0},                                    // C-1
    {ZYDIS_MNEMONIC_INT3, "", 0},                                    // C-1
    {ZYDIS_MNEMONIC_INTO, "", 5},                                    // C-1 complex; [Agner] INTO 5 (not taken)
    {ZYDIS_MNEMONIC_INVD, "", 0},                                    // C-1
    {ZYDIS_MNEMONIC_INVLPG, "m", 0},                                 // C-1
    {ZYDIS_MNEMONIC_IRETD, "", 0},                                   // C-1
    {ZYDIS_MNEMONIC_JB, "j", 1},                                     // C-1
    {ZYDIS_MNEMONIC_JBE, "j", 1},                                    // C-1
    {ZYDIS_MNEMONIC_JCXZ, "j", 2},                                   // C-1
    {ZYDIS_MNEMONIC_JECXZ, "j", 2},                                  // C-1
    {ZYDIS_MNEMONIC_JL, "j", 1},                                     // C-1
    {ZYDIS_MNEMONIC_JLE, "j", 1},                                    // C-1
    {ZYDIS_MNEMONIC_JMP, "D", 2},                                    // C-1 2; [Agner] JMP m(near) 2
    {ZYDIS_MNEMONIC_JMP, "W", 2},                                    // C-1 complex; [Agner] JMP m(near) 2
    {ZYDIS_MNEMONIC_JMP, "j", 1},                                    // C-1
    {ZYDIS_MNEMONIC_JMP, "m", 23},                                   // C-1 2 (near); [Agner] JMP m(far) 23 (near m32 is the D row)
    {ZYDIS_MNEMONIC_JMP, "p", 22},                                   // C-1 complex; [Agner] JMP far 22
    {ZYDIS_MNEMONIC_JMP, "r", 1},                                    // C-1
    {ZYDIS_MNEMONIC_JNB, "j", 1},                                    // C-1
    {ZYDIS_MNEMONIC_JNBE, "j", 1},                                   // C-1
    {ZYDIS_MNEMONIC_JNL, "j", 1},                                    // C-1
    {ZYDIS_MNEMONIC_JNLE, "j", 1},                                   // C-1
    {ZYDIS_MNEMONIC_JNO, "j", 1},                                    // C-1
    {ZYDIS_MNEMONIC_JNP, "j", 1},                                    // C-1
    {ZYDIS_MNEMONIC_JNS, "j", 1},                                    // C-1
    {ZYDIS_MNEMONIC_JNZ, "j", 1},                                    // C-1
    {ZYDIS_MNEMONIC_JO, "j", 1},                                     // C-1
    {ZYDIS_MNEMONIC_JP, "j", 1},                                     // C-1
    {ZYDIS_MNEMONIC_JS, "j", 1},                                     // C-1
    {ZYDIS_MNEMONIC_JZ, "j", 1},                                     // C-1
    {ZYDIS_MNEMONIC_LAHF, "", 1},                                    // C-1
    {ZYDIS_MNEMONIC_LAR, "W", 0},                                    // C-1
    {ZYDIS_MNEMONIC_LAR, "r", 0},                                    // C-1
    {ZYDIS_MNEMONIC_LDS, "rW", 11},                                  // C-1 complex; [Agner] LDS..LSS m 11
    {ZYDIS_MNEMONIC_LEA, "rm", 1},                                   // C-1
    {ZYDIS_MNEMONIC_LEAVE, "", 3},                                   // C-1
    {ZYDIS_MNEMONIC_LES, "rW", 11},                                  // C-1 complex; [Agner] LDS..LSS m 11
    {ZYDIS_MNEMONIC_LFS, "rW", 11},                                  // C-1 complex; [Agner] LDS..LSS m 11
    {ZYDIS_MNEMONIC_LGDT, "m", 0},                                   // C-1
    {ZYDIS_MNEMONIC_LGS, "rW", 11},                                  // C-1 complex; [Agner] LDS..LSS m 11
    {ZYDIS_MNEMONIC_LIDT, "m", 0},                                   // C-1
    {ZYDIS_MNEMONIC_LLDT, "W", 0},                                   // C-1
    {ZYDIS_MNEMONIC_LLDT, "r", 0},                                   // C-1
    {ZYDIS_MNEMONIC_LMSW, "W", 0},                                   // C-1
    {ZYDIS_MNEMONIC_LMSW, "r", 0},                                   // C-1
    {ZYDIS_MNEMONIC_LODSB, "", 2},                                   // C-1 complex; [Agner] LODS 2
    {ZYDIS_MNEMONIC_LODSD, "", 2},                                   // C-1 complex; [Agner] LODS 2
    {ZYDIS_MNEMONIC_LODSW, "", 2},                                   // C-1 complex; [Agner] LODS 2
    {ZYDIS_MNEMONIC_LOOP, "j", 11},                                  // C-1 4; [Agner] 11
    {ZYDIS_MNEMONIC_LOOPE, "j", 11},                                 // C-1 4; [Agner] LOOP(N)E 11
    {ZYDIS_MNEMONIC_LOOPNE, "j", 11},                                // C-1 4; [Agner] LOOP(N)E 11
    {ZYDIS_MNEMONIC_LSL, "W", 0},                                    // C-1
    {ZYDIS_MNEMONIC_LSL, "r", 0},                                    // C-1
    {ZYDIS_MNEMONIC_LSS, "rW", 11},                                  // C-1 complex; [Agner] LDS..LSS m 11
    {ZYDIS_MNEMONIC_LTR, "W", 0},                                    // C-1
    {ZYDIS_MNEMONIC_LTR, "r", 0},                                    // C-1
    {ZYDIS_MNEMONIC_MOV, "Bi", 2},                                   // C-1
    {ZYDIS_MNEMONIC_MOV, "Br", 2},                                   // C-1
    {ZYDIS_MNEMONIC_MOV, "Ws", 3},                                   // C-1
    {ZYDIS_MNEMONIC_MOV, "cr", 0},                                   // C-1
    {ZYDIS_MNEMONIC_MOV, "mi", 2},                                   // C-1
    {ZYDIS_MNEMONIC_MOV, "mr", 2},                                   // C-1
    {ZYDIS_MNEMONIC_MOV, "rB", 1},                                   // C-1
    {ZYDIS_MNEMONIC_MOV, "rc", 0},                                   // C-1
    {ZYDIS_MNEMONIC_MOV, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_MOV, "rm", 1},                                   // C-1
    {ZYDIS_MNEMONIC_MOV, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_MOV, "rs", 1},                                   // C-1
    {ZYDIS_MNEMONIC_MOV, "sW", 8},                                   // C-1 4; [Agner] MOV sr,m 8
    {ZYDIS_MNEMONIC_MOV, "sr", 8},                                   // C-1 4; [Agner] MOV sr,r 8
    {ZYDIS_MNEMONIC_MOVD, "Dr", 2},                                  // C-2
    {ZYDIS_MNEMONIC_MOVD, "rD", 1},                                  // C-2
    {ZYDIS_MNEMONIC_MOVD, "rr", 1},                                  // C-2
    {ZYDIS_MNEMONIC_MOVQ, "Qr", 2},                                  // C-2
    {ZYDIS_MNEMONIC_MOVQ, "rQ", 1},                                  // C-2
    {ZYDIS_MNEMONIC_MOVQ, "rr", 1},                                  // C-2
    {ZYDIS_MNEMONIC_MOVSB, "", 6},                                   // C-1 complex; [Agner] MOVS 6
    {ZYDIS_MNEMONIC_MOVSD, "", 6},                                   // C-1 complex; [Agner] MOVS 6
    {ZYDIS_MNEMONIC_MOVSW, "", 6},                                   // C-1 complex; [Agner] MOVS 6
    {ZYDIS_MNEMONIC_MOVSX, "rB", 1},                                 // C-1
    {ZYDIS_MNEMONIC_MOVSX, "rW", 1},                                 // C-1
    {ZYDIS_MNEMONIC_MOVSX, "rr", 1},                                 // C-1
    {ZYDIS_MNEMONIC_MOVZX, "rB", 1},                                 // C-1
    {ZYDIS_MNEMONIC_MOVZX, "rW", 1},                                 // C-1
    {ZYDIS_MNEMONIC_MOVZX, "rr", 1},                                 // C-1
    {ZYDIS_MNEMONIC_MUL, "B", 2},                                    // C-1
    {ZYDIS_MNEMONIC_MUL, "D", 4},                                    // C-1
    {ZYDIS_MNEMONIC_MUL, "W", 4},                                    // C-1
    {ZYDIS_MNEMONIC_MUL, "r", 3},                                    // C-1
    {ZYDIS_MNEMONIC_NEG, "B", 4},                                    // C-1
    {ZYDIS_MNEMONIC_NEG, "m", 4},                                    // C-1
    {ZYDIS_MNEMONIC_NEG, "r", 1},                                    // C-1
    {ZYDIS_MNEMONIC_NOP, "", 1},                                     // C-1
    {ZYDIS_MNEMONIC_NOT, "B", 4},                                    // C-1
    {ZYDIS_MNEMONIC_NOT, "m", 4},                                    // C-1
    {ZYDIS_MNEMONIC_NOT, "r", 1},                                    // C-1
    {ZYDIS_MNEMONIC_OR, "Bi", 4},                                    // C-1
    {ZYDIS_MNEMONIC_OR, "Br", 4},                                    // C-1
    {ZYDIS_MNEMONIC_OR, "mi", 4},                                    // C-1
    {ZYDIS_MNEMONIC_OR, "mr", 4},                                    // C-1
    {ZYDIS_MNEMONIC_OR, "rB", 2},                                    // C-1
    {ZYDIS_MNEMONIC_OR, "ri", 1},                                    // C-1
    {ZYDIS_MNEMONIC_OR, "rm", 2},                                    // C-1
    {ZYDIS_MNEMONIC_OR, "rr", 1},                                    // C-1
    {ZYDIS_MNEMONIC_OUT, "ir", 18},                                  // C-1 complex; [Agner] OUT 18 (the bus time is charged as I/O cost)
    {ZYDIS_MNEMONIC_OUT, "rr", 18},                                  // C-1 complex; [Agner] OUT 18 (the bus time is charged as I/O cost)
    {ZYDIS_MNEMONIC_OUTSB, "", 0},                                   // C-1
    {ZYDIS_MNEMONIC_OUTSD, "", 0},                                   // C-1
    {ZYDIS_MNEMONIC_OUTSW, "", 0},                                   // C-1
    {ZYDIS_MNEMONIC_PACKSSDW, "rQ", 2},                              // C-2
    {ZYDIS_MNEMONIC_PACKSSDW, "rr", 1},                              // C-2
    {ZYDIS_MNEMONIC_PACKSSWB, "rQ", 2},                              // C-2
    {ZYDIS_MNEMONIC_PACKSSWB, "rr", 1},                              // C-2
    {ZYDIS_MNEMONIC_PACKUSWB, "rQ", 2},                              // C-2
    {ZYDIS_MNEMONIC_PACKUSWB, "rr", 1},                              // C-2
    {ZYDIS_MNEMONIC_PADDB, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PADDB, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PADDD, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PADDD, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PADDSB, "rQ", 2},                                // C-2
    {ZYDIS_MNEMONIC_PADDSB, "rr", 1},                                // C-2
    {ZYDIS_MNEMONIC_PADDSW, "rQ", 2},                                // C-2
    {ZYDIS_MNEMONIC_PADDSW, "rr", 1},                                // C-2
    {ZYDIS_MNEMONIC_PADDUSB, "rQ", 2},                               // C-2
    {ZYDIS_MNEMONIC_PADDUSB, "rr", 1},                               // C-2
    {ZYDIS_MNEMONIC_PADDUSW, "rQ", 2},                               // C-2
    {ZYDIS_MNEMONIC_PADDUSW, "rr", 1},                               // C-2
    {ZYDIS_MNEMONIC_PADDW, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PADDW, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PAND, "rQ", 2},                                  // C-2
    {ZYDIS_MNEMONIC_PAND, "rr", 1},                                  // C-2
    {ZYDIS_MNEMONIC_PANDN, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PANDN, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PCMPEQB, "rQ", 2},                               // C-2
    {ZYDIS_MNEMONIC_PCMPEQB, "rr", 1},                               // C-2
    {ZYDIS_MNEMONIC_PCMPEQD, "rQ", 2},                               // C-2
    {ZYDIS_MNEMONIC_PCMPEQD, "rr", 1},                               // C-2
    {ZYDIS_MNEMONIC_PCMPEQW, "rQ", 2},                               // C-2
    {ZYDIS_MNEMONIC_PCMPEQW, "rr", 1},                               // C-2
    {ZYDIS_MNEMONIC_PCMPGTB, "rQ", 2},                               // C-2
    {ZYDIS_MNEMONIC_PCMPGTB, "rr", 1},                               // C-2
    {ZYDIS_MNEMONIC_PCMPGTD, "rQ", 2},                               // C-2
    {ZYDIS_MNEMONIC_PCMPGTD, "rr", 1},                               // C-2
    {ZYDIS_MNEMONIC_PCMPGTW, "rQ", 2},                               // C-2
    {ZYDIS_MNEMONIC_PCMPGTW, "rr", 1},                               // C-2
    {ZYDIS_MNEMONIC_PMADDWD, "rQ", 2},                               // C-2
    {ZYDIS_MNEMONIC_PMADDWD, "rr", 1},                               // C-2
    {ZYDIS_MNEMONIC_PMULHW, "rQ", 2},                                // C-2
    {ZYDIS_MNEMONIC_PMULHW, "rr", 1},                                // C-2
    {ZYDIS_MNEMONIC_PMULLW, "rQ", 2},                                // C-2
    {ZYDIS_MNEMONIC_PMULLW, "rr", 1},                                // C-2
    {ZYDIS_MNEMONIC_POP, "m", 8},                                    // C-1 complex; [Agner] POP m 8
    {ZYDIS_MNEMONIC_POP, "r", 2},                                    // C-1 POP r16/32 2 (POP eSP 3, rare: not told apart); [Agner] 2
    {ZYDIS_MNEMONIC_POP, "s", 9},                                    // C-1 complex; [Agner] POP sr 9
    {ZYDIS_MNEMONIC_POPA, "", 10},                                   // [Agner] POPA(D) 10
    {ZYDIS_MNEMONIC_POPAD, "", 10},                                  // C-1 complex; [Agner] POPA(D) 10
    {ZYDIS_MNEMONIC_POPF, "", 17},                                   // C-1 complex; [Agner] POPF(D) 17
    {ZYDIS_MNEMONIC_POPFD, "", 17},                                  // C-1 complex; [Agner] POPF(D) 17
    {ZYDIS_MNEMONIC_POR, "rQ", 2},                                   // C-2
    {ZYDIS_MNEMONIC_POR, "rr", 1},                                   // C-2
    {ZYDIS_MNEMONIC_PSLLD, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PSLLD, "ri", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSLLD, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSLLQ, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PSLLQ, "ri", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSLLQ, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSLLW, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PSLLW, "ri", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSLLW, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSRAD, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PSRAD, "ri", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSRAD, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSRAW, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PSRAW, "ri", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSRAW, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSRLD, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PSRLD, "ri", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSRLD, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSRLQ, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PSRLQ, "ri", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSRLQ, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSRLW, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PSRLW, "ri", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSRLW, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSUBB, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PSUBB, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSUBD, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PSUBD, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PSUBSB, "rQ", 2},                                // C-2
    {ZYDIS_MNEMONIC_PSUBSB, "rr", 1},                                // C-2
    {ZYDIS_MNEMONIC_PSUBSW, "rQ", 2},                                // C-2
    {ZYDIS_MNEMONIC_PSUBSW, "rr", 1},                                // C-2
    {ZYDIS_MNEMONIC_PSUBUSB, "rQ", 2},                               // C-2
    {ZYDIS_MNEMONIC_PSUBUSB, "rr", 1},                               // C-2
    {ZYDIS_MNEMONIC_PSUBUSW, "rQ", 2},                               // C-2
    {ZYDIS_MNEMONIC_PSUBUSW, "rr", 1},                               // C-2
    {ZYDIS_MNEMONIC_PSUBW, "rQ", 2},                                 // C-2
    {ZYDIS_MNEMONIC_PSUBW, "rr", 1},                                 // C-2
    {ZYDIS_MNEMONIC_PUNPCKHBW, "rQ", 2},                             // C-2
    {ZYDIS_MNEMONIC_PUNPCKHBW, "rr", 1},                             // C-2
    {ZYDIS_MNEMONIC_PUNPCKHDQ, "rQ", 2},                             // C-2
    {ZYDIS_MNEMONIC_PUNPCKHDQ, "rr", 1},                             // C-2
    {ZYDIS_MNEMONIC_PUNPCKHWD, "rQ", 2},                             // C-2
    {ZYDIS_MNEMONIC_PUNPCKHWD, "rr", 1},                             // C-2
    {ZYDIS_MNEMONIC_PUNPCKLBW, "rD", 2},                             // C-2
    {ZYDIS_MNEMONIC_PUNPCKLBW, "rr", 1},                             // C-2
    {ZYDIS_MNEMONIC_PUNPCKLDQ, "rD", 2},                             // C-2
    {ZYDIS_MNEMONIC_PUNPCKLDQ, "rr", 1},                             // C-2
    {ZYDIS_MNEMONIC_PUNPCKLWD, "rD", 2},                             // C-2
    {ZYDIS_MNEMONIC_PUNPCKLWD, "rr", 1},                             // C-2
    {ZYDIS_MNEMONIC_PUSH, "i", 3},                                   // C-1
    {ZYDIS_MNEMONIC_PUSH, "m", 4},                                   // C-1
    {ZYDIS_MNEMONIC_PUSH, "r", 3},                                   // C-1
    {ZYDIS_MNEMONIC_PUSH, "s", 4},                                   // C-1
    {ZYDIS_MNEMONIC_PUSHA, "", 18},                                  // [Agner] PUSHA(D) 18
    {ZYDIS_MNEMONIC_PUSHAD, "", 18},                                 // C-1 complex; [Agner] PUSHA(D) 18
    {ZYDIS_MNEMONIC_PUSHF, "", 16},                                  // C-1 complex; [Agner] PUSHF(D) 16
    {ZYDIS_MNEMONIC_PUSHFD, "", 16},                                 // C-1 complex; [Agner] PUSHF(D) 16
    {ZYDIS_MNEMONIC_PXOR, "rQ", 2},                                  // C-2
    {ZYDIS_MNEMONIC_PXOR, "rr", 1},                                  // C-2
    {ZYDIS_MNEMONIC_RCL, "B1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_RCL, "Bi", 10},                                  // C-1 complex; [Agner] RCL m8,i/CL 10
    {ZYDIS_MNEMONIC_RCL, "Br", 10},                                  // C-1 complex; [Agner] RCL m8,i/CL 10
    {ZYDIS_MNEMONIC_RCL, "m1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_RCL, "mi", 9},                                   // C-1 complex; [Agner] RCL m16/32,i/CL 9
    {ZYDIS_MNEMONIC_RCL, "mr", 9},                                   // C-1 complex; [Agner] RCL m16/32,i/CL 9
    {ZYDIS_MNEMONIC_RCL, "r1", 2},                                   // C-1
    {ZYDIS_MNEMONIC_RCL, "ri", 8},                                   // C-1 complex; [Agner] RCL r8,i/CL 8, r16/32 6: the larger
    {ZYDIS_MNEMONIC_RCL, "rr", 8},                                   // C-1 complex; [Agner] RCL r8,i/CL 8, r16/32 6: the larger
    {ZYDIS_MNEMONIC_RCR, "B1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_RCR, "Bi", 10},                                  // C-1 complex; [Agner] RCR m8,i/CL 10
    {ZYDIS_MNEMONIC_RCR, "Br", 10},                                  // C-1 complex; [Agner] RCR m8,i/CL 10
    {ZYDIS_MNEMONIC_RCR, "m1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_RCR, "mi", 9},                                   // C-1 complex; [Agner] RCR m16/32,i/CL 9
    {ZYDIS_MNEMONIC_RCR, "mr", 9},                                   // C-1 complex; [Agner] RCR m16/32,i/CL 9
    {ZYDIS_MNEMONIC_RCR, "r1", 2},                                   // C-1
    {ZYDIS_MNEMONIC_RCR, "ri", 8},                                   // C-1 complex; [Agner] RCR r8,i/CL 8, r16/32 6: the larger
    {ZYDIS_MNEMONIC_RCR, "rr", 8},                                   // C-1 complex; [Agner] RCR r8,i/CL 8, r16/32 6: the larger
    {ZYDIS_MNEMONIC_RDMSR, "", 0},                                   // C-1
    {ZYDIS_MNEMONIC_RDPMC, "", 0},                                   // C-1
    {ZYDIS_MNEMONIC_RDTSC, "", 31},                                  // C-1 complex; [Agner] RDTSC 31
    {ZYDIS_MNEMONIC_RET, "", 4},                                     // C-1
    {ZYDIS_MNEMONIC_RET, "i", 5},                                    // C-1 complex; [Agner] RETN i 5
    {ZYDIS_MNEMONIC_ROL, "B1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ROL, "Bi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ROL, "Br", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ROL, "m1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ROL, "mi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ROL, "mr", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ROL, "r1", 1},                                   // C-1
    {ZYDIS_MNEMONIC_ROL, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_ROL, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_ROR, "B1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ROR, "Bi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ROR, "Br", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ROR, "m1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ROR, "mi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ROR, "mr", 4},                                   // C-1
    {ZYDIS_MNEMONIC_ROR, "r1", 1},                                   // C-1
    {ZYDIS_MNEMONIC_ROR, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_ROR, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_RSM, "", 0},                                     // C-1
    {ZYDIS_MNEMONIC_SAHF, "", 1},                                    // C-1
    {ZYDIS_MNEMONIC_SAR, "B1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SAR, "Bi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SAR, "Br", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SAR, "m1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SAR, "mi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SAR, "mr", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SAR, "r1", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SAR, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SAR, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SBB, "Bi", 6},                                   // C-1 4; [Agner] SBB m,r/i 6
    {ZYDIS_MNEMONIC_SBB, "Br", 6},                                   // C-1 4; [Agner] SBB m,r/i 6
    {ZYDIS_MNEMONIC_SBB, "mi", 6},                                   // C-1 4; [Agner] SBB m,r/i 6
    {ZYDIS_MNEMONIC_SBB, "mr", 6},                                   // C-1 4; [Agner] SBB m,r/i 6
    {ZYDIS_MNEMONIC_SBB, "rB", 3},                                   // C-1
    {ZYDIS_MNEMONIC_SBB, "ri", 2},                                   // C-1
    {ZYDIS_MNEMONIC_SBB, "rm", 3},                                   // C-1
    {ZYDIS_MNEMONIC_SBB, "rr", 2},                                   // C-1
    {ZYDIS_MNEMONIC_SCASB, "", 3},                                   // C-1
    {ZYDIS_MNEMONIC_SCASD, "", 3},                                   // C-1
    {ZYDIS_MNEMONIC_SCASW, "", 3},                                   // C-1
    {ZYDIS_MNEMONIC_SETB, "B", 3},                                   // C-1
    {ZYDIS_MNEMONIC_SETB, "r", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SETBE, "B", 3},                                  // C-1
    {ZYDIS_MNEMONIC_SETBE, "r", 1},                                  // C-1
    {ZYDIS_MNEMONIC_SETL, "B", 3},                                   // C-1
    {ZYDIS_MNEMONIC_SETL, "r", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SETLE, "B", 3},                                  // C-1
    {ZYDIS_MNEMONIC_SETLE, "r", 1},                                  // C-1
    {ZYDIS_MNEMONIC_SETNB, "B", 3},                                  // C-1
    {ZYDIS_MNEMONIC_SETNB, "r", 1},                                  // C-1
    {ZYDIS_MNEMONIC_SETNBE, "B", 3},                                 // C-1
    {ZYDIS_MNEMONIC_SETNBE, "r", 1},                                 // C-1
    {ZYDIS_MNEMONIC_SETNL, "B", 3},                                  // C-1
    {ZYDIS_MNEMONIC_SETNL, "r", 1},                                  // C-1
    {ZYDIS_MNEMONIC_SETNLE, "B", 3},                                 // C-1
    {ZYDIS_MNEMONIC_SETNLE, "r", 1},                                 // C-1
    {ZYDIS_MNEMONIC_SETNO, "B", 3},                                  // C-1
    {ZYDIS_MNEMONIC_SETNO, "r", 1},                                  // C-1
    {ZYDIS_MNEMONIC_SETNP, "B", 3},                                  // C-1
    {ZYDIS_MNEMONIC_SETNP, "r", 1},                                  // C-1
    {ZYDIS_MNEMONIC_SETNS, "B", 3},                                  // C-1
    {ZYDIS_MNEMONIC_SETNS, "r", 1},                                  // C-1
    {ZYDIS_MNEMONIC_SETNZ, "B", 3},                                  // C-1
    {ZYDIS_MNEMONIC_SETNZ, "r", 1},                                  // C-1
    {ZYDIS_MNEMONIC_SETO, "B", 3},                                   // C-1
    {ZYDIS_MNEMONIC_SETO, "r", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SETP, "B", 3},                                   // C-1
    {ZYDIS_MNEMONIC_SETP, "r", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SETS, "B", 3},                                   // C-1
    {ZYDIS_MNEMONIC_SETS, "r", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SETZ, "B", 3},                                   // C-1
    {ZYDIS_MNEMONIC_SETZ, "r", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SGDT, "m", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHL, "B1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHL, "Bi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHL, "Br", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHL, "m1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHL, "mi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHL, "mr", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHL, "r1", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SHL, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SHL, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SHLD, "mri", 4},                                 // C-1
    {ZYDIS_MNEMONIC_SHLD, "mrr", 4},                                 // C-1
    {ZYDIS_MNEMONIC_SHLD, "rri", 2},                                 // C-1
    {ZYDIS_MNEMONIC_SHLD, "rrr", 2},                                 // C-1
    {ZYDIS_MNEMONIC_SHR, "B1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHR, "Bi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHR, "Br", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHR, "m1", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHR, "mi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHR, "mr", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SHR, "r1", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SHR, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SHR, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SHRD, "mri", 4},                                 // C-1
    {ZYDIS_MNEMONIC_SHRD, "mrr", 4},                                 // C-1
    {ZYDIS_MNEMONIC_SHRD, "rri", 2},                                 // C-1
    {ZYDIS_MNEMONIC_SHRD, "rrr", 2},                                 // C-1
    {ZYDIS_MNEMONIC_SIDT, "m", 0},                                   // C-1
    {ZYDIS_MNEMONIC_SLDT, "W", 0},                                   // C-1
    {ZYDIS_MNEMONIC_SLDT, "r", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SMSW, "W", 0},                                   // C-1
    {ZYDIS_MNEMONIC_SMSW, "r", 4},                                   // C-1
    {ZYDIS_MNEMONIC_STC, "", 1},                                     // C-1
    {ZYDIS_MNEMONIC_STD, "", 4},                                     // C-1
    {ZYDIS_MNEMONIC_STI, "", 17},                                    // C-1 complex; [Agner] 17
    {ZYDIS_MNEMONIC_STOSB, "", 3},                                   // C-1
    {ZYDIS_MNEMONIC_STOSD, "", 3},                                   // C-1
    {ZYDIS_MNEMONIC_STOSW, "", 3},                                   // C-1
    {ZYDIS_MNEMONIC_STR, "W", 0},                                    // C-1
    {ZYDIS_MNEMONIC_STR, "r", 4},                                    // C-1
    {ZYDIS_MNEMONIC_SUB, "Bi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SUB, "Br", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SUB, "mi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SUB, "mr", 4},                                   // C-1
    {ZYDIS_MNEMONIC_SUB, "rB", 2},                                   // C-1
    {ZYDIS_MNEMONIC_SUB, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_SUB, "rm", 2},                                   // C-1
    {ZYDIS_MNEMONIC_SUB, "rr", 1},                                   // C-1
    {ZYDIS_MNEMONIC_TEST, "Bi", 2},                                  // C-1
    {ZYDIS_MNEMONIC_TEST, "Br", 2},                                  // C-1
    {ZYDIS_MNEMONIC_TEST, "mi", 2},                                  // C-1
    {ZYDIS_MNEMONIC_TEST, "mr", 2},                                  // C-1
    {ZYDIS_MNEMONIC_TEST, "ri", 1},                                  // C-1
    {ZYDIS_MNEMONIC_TEST, "rr", 1},                                  // C-1
    {ZYDIS_MNEMONIC_VERR, "W", 0},                                   // C-1
    {ZYDIS_MNEMONIC_VERR, "r", 0},                                   // C-1
    {ZYDIS_MNEMONIC_VERW, "W", 0},                                   // C-1
    {ZYDIS_MNEMONIC_VERW, "r", 0},                                   // C-1
    {ZYDIS_MNEMONIC_WBINVD, "", 0},                                  // C-1
    {ZYDIS_MNEMONIC_WRMSR, "", 0},                                   // C-1
    {ZYDIS_MNEMONIC_XADD, "Br", 0},                                  // C-1
    {ZYDIS_MNEMONIC_XADD, "mr", 0},                                  // C-1
    {ZYDIS_MNEMONIC_XADD, "rr", 4},                                  // C-1
    {ZYDIS_MNEMONIC_XCHG, "Br", 7},                                  // C-1 complex; [Agner] XCHG r,m 7 (implicit LOCK: LOCKED too)
    {ZYDIS_MNEMONIC_XCHG, "mr", 7},                                  // C-1 complex; [Agner] XCHG r,m 7 (implicit LOCK: LOCKED too)
    {ZYDIS_MNEMONIC_XCHG, "rr", 3},                                  // C-1
    {ZYDIS_MNEMONIC_XLAT, "", 2},                                    // C-1
    {ZYDIS_MNEMONIC_XOR, "Bi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_XOR, "Br", 4},                                   // C-1
    {ZYDIS_MNEMONIC_XOR, "mi", 4},                                   // C-1
    {ZYDIS_MNEMONIC_XOR, "mr", 4},                                   // C-1
    {ZYDIS_MNEMONIC_XOR, "rB", 2},                                   // C-1, count missing in the PDF copy: as the AND/OR (CMOVcc) rows
    {ZYDIS_MNEMONIC_XOR, "ri", 1},                                   // C-1
    {ZYDIS_MNEMONIC_XOR, "rm", 2},                                   // C-1, count missing in the PDF copy: as the AND/OR (CMOVcc) rows
    {ZYDIS_MNEMONIC_XOR, "rr", 1},                                   // C-1, count missing in the PDF copy: as the AND/OR (CMOVcc) rows
};

// [245127] Table 1-1 and Table D-1: cycles a non-pipelined or partly
// pipelined unit is busy with one instruction (the reciprocal of the
// throughput), when that exceeds its µop slots; 0 = none.
// Units whose busy time a trace sums (TraceCycles): the x87 multiplier and
// divider, the integer divider, the SSE divider, taken branches, and the
// SSE µops bound to port 0 or 1 (SSE_FORMS).  Their instructions cost
// their µops in slots, and the trace at least the busy cycles of its busiest
// unit, so the out-of-order core overlaps other µops with them.
enum Unit : uint8_t { UNIT_NONE, UNIT_FP_MUL, UNIT_FP_DIV, UNIT_INT_DIV, UNIT_SSE_DIV, UNIT_BRANCH,
                     UNIT_PORT0, UNIT_PORT1, UNIT_LOAD, UNIT_STORE, UNIT_COUNT };
struct UnitBusy { Unit unit; uint32_t cycles; };

// The x87 divider's time depends on the precision control (FCW.PC), which
// the trace builder does not see (a trace may run under several control
// words).  Charged: 53-bit (double) precision, the control word the HLE
// kernel starts threads with (0x027F).
// FDIV: Table 1-1, double precision 32 cycles, not pipelined (single 18,
// extended 38; [Agner] the same latencies, reciprocal throughput one less).
inline constexpr uint32_t FDIV_CYCLES = 32;
// FSQRT: not in 245127-001.  [Agner] 69 at 64-bit precision, "faster for
// lower precision"; SQRTSS (24-bit) takes 29 (Table D-1).  [estimate] 53-bit
// by linear interpolation in the precision bits: 29 + 40 * 29 / 40 = 58.
inline constexpr uint32_t FSQRT_CYCLES = 58;
// Integer divide: [Agner] reciprocal throughput 12 / 21 / 37 for 8 / 16 /
// 32-bit operands (register or memory); not pipelined.
inline constexpr uint32_t DIV8_CYCLES = 12, DIV16_CYCLES = 21, DIV32_CYCLES = 37;
// Taken branch: [Agner] JMP, Jcc taken, CALL, RET reciprocal throughput 2
// (one taken branch per two cycles at most; "tight loops ... minimum two
// clock cycles per iteration").
inline constexpr uint32_t TAKEN_BRANCH_CYCLES = 2;

// Branches counted taken: unconditional transfers, and conditional ones
// when backward (loop branches, statically predicted taken, [245127]
// p.1-6); forward conditional branches count as not taken.
inline bool counted_taken(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    switch (insn.mnemonic) {
    case ZYDIS_MNEMONIC_JMP: case ZYDIS_MNEMONIC_CALL: case ZYDIS_MNEMONIC_RET: return true;
    default:
        return insn.meta.category == ZYDIS_CATEGORY_COND_BR && insn.operand_count_visible > 0 &&
               ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && ops[0].imm.is_relative && ops[0].imm.value.s < 0;
    }
}

inline UnitBusy trace_unit_busy(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    if (counted_taken(insn, ops)) return {UNIT_BRANCH, TAKEN_BRANCH_CYCLES};
    switch (insn.mnemonic) {
    case ZYDIS_MNEMONIC_FDIV:  case ZYDIS_MNEMONIC_FDIVP:  case ZYDIS_MNEMONIC_FIDIV:
    case ZYDIS_MNEMONIC_FDIVR: case ZYDIS_MNEMONIC_FDIVRP: case ZYDIS_MNEMONIC_FIDIVR:
        return {UNIT_FP_DIV, FDIV_CYCLES};
    // Table 1-1, FMUL: one every two cycles (footnote 1: pipelined once
    // every two clock cycles).
    case ZYDIS_MNEMONIC_FMUL: case ZYDIS_MNEMONIC_FMULP: case ZYDIS_MNEMONIC_FIMUL:
        return {UNIT_FP_MUL, 2};
    case ZYDIS_MNEMONIC_FSQRT: return {UNIT_FP_DIV, FSQRT_CYCLES};
    // Table D-1: the SSE divider (PFMULT unit, port 0), "1 every N cycles"
    // ([Agner] one to two cycles less: 34 / 56 / 17 / 28).
    case ZYDIS_MNEMONIC_DIVPS:  return {UNIT_SSE_DIV, 36};
    case ZYDIS_MNEMONIC_SQRTPS: return {UNIT_SSE_DIV, 58};
    case ZYDIS_MNEMONIC_DIVSS:  return {UNIT_SSE_DIV, 18};
    case ZYDIS_MNEMONIC_SQRTSS: return {UNIT_SSE_DIV, 29};
    case ZYDIS_MNEMONIC_DIV: case ZYDIS_MNEMONIC_IDIV:
        return {UNIT_INT_DIV, insn.operand_width == 8 ? DIV8_CYCLES
                            : insn.operand_width == 16 ? DIV16_CYCLES : DIV32_CYCLES};
    default: return {UNIT_NONE, 0};
    }
}

// SSE and the Pentium III's MMX additions, by µops and port pressure.
// [Agner] µops per form (register, load, store) and how many of them go to
// port 0 or port 1 alone; the rest go to either ALU port or to the memory
// ports.  The ports follow Table D-1 (MULPS/MULSS/DIV/SQRT port 0;
// ADDPS/MAXPS/CMPPS/logic/shuffles/reciprocals port 1).  Each port takes one
// µop per cycle ([Agner] ch. 6: "XMM add and multiply instructions can
// execute in parallel because they don't use the same execution port"), so
// a trace costs at least the µops its busier port takes (TraceCycles), and
// SSE code overlaps with integer code instead of costing whole cycles.
// Approximations: CVTPS2PI mm,m128 sends one µop to port 1, not two.
struct SseForm { ZydisMnemonic mn; uint8_t p0, p1, reg, load, store; };
inline constexpr SseForm SSE_FORMS[] = {
    // mn                          p0 p1 reg load store
    {ZYDIS_MNEMONIC_ADDPS,          0, 2, 2, 4, 0},
    {ZYDIS_MNEMONIC_SUBPS,          0, 2, 2, 4, 0},
    {ZYDIS_MNEMONIC_MAXPS,          0, 2, 2, 4, 0},
    {ZYDIS_MNEMONIC_MINPS,          0, 2, 2, 4, 0},
    {ZYDIS_MNEMONIC_CMPPS,          0, 2, 2, 4, 0},
    {ZYDIS_MNEMONIC_ANDPS,          0, 2, 2, 4, 0},
    {ZYDIS_MNEMONIC_ANDNPS,         0, 2, 2, 4, 0},
    {ZYDIS_MNEMONIC_ORPS,           0, 2, 2, 4, 0},
    {ZYDIS_MNEMONIC_XORPS,          0, 2, 2, 4, 0},
    {ZYDIS_MNEMONIC_RCPPS,          0, 2, 2, 4, 0},
    {ZYDIS_MNEMONIC_RSQRTPS,        0, 2, 2, 4, 0},
    {ZYDIS_MNEMONIC_SHUFPS,         0, 2, 3, 4, 0},
    {ZYDIS_MNEMONIC_UNPCKHPS,       0, 2, 4, 4, 0},
    {ZYDIS_MNEMONIC_UNPCKLPS,       0, 2, 4, 4, 0},
    {ZYDIS_MNEMONIC_ADDSS,          0, 1, 1, 2, 0},
    {ZYDIS_MNEMONIC_SUBSS,          0, 1, 1, 2, 0},
    {ZYDIS_MNEMONIC_MAXSS,          0, 1, 1, 2, 0},
    {ZYDIS_MNEMONIC_MINSS,          0, 1, 1, 2, 0},
    {ZYDIS_MNEMONIC_CMPSS,          0, 1, 1, 2, 0},
    {ZYDIS_MNEMONIC_COMISS,         0, 1, 1, 2, 0},
    {ZYDIS_MNEMONIC_UCOMISS,        0, 1, 1, 2, 0},
    {ZYDIS_MNEMONIC_RCPSS,          0, 1, 1, 2, 0},
    {ZYDIS_MNEMONIC_RSQRTSS,        0, 1, 1, 2, 0},
    {ZYDIS_MNEMONIC_CVTPI2PS,       0, 2, 2, 3, 0},
    {ZYDIS_MNEMONIC_CVTPS2PI,       0, 2, 2, 3, 0},
    {ZYDIS_MNEMONIC_CVTTPS2PI,      0, 2, 2, 3, 0},
    {ZYDIS_MNEMONIC_CVTSI2SS,       0, 2, 3, 4, 0},
    {ZYDIS_MNEMONIC_CVTSS2SI,       0, 1, 2, 3, 0},
    {ZYDIS_MNEMONIC_CVTTSS2SI,      0, 1, 2, 3, 0},
    {ZYDIS_MNEMONIC_MULPS,          2, 0, 2, 4, 0},
    {ZYDIS_MNEMONIC_MULSS,          1, 0, 1, 2, 0},
    {ZYDIS_MNEMONIC_DIVPS,          2, 0, 2, 4, 0},   // + the divider (trace_unit_busy)
    {ZYDIS_MNEMONIC_DIVSS,          1, 0, 1, 2, 0},
    {ZYDIS_MNEMONIC_SQRTPS,         2, 0, 2, 4, 0},
    {ZYDIS_MNEMONIC_SQRTSS,         2, 0, 2, 3, 0},
    {ZYDIS_MNEMONIC_MOVMSKPS,       1, 0, 1, 0, 0},
    {ZYDIS_MNEMONIC_MOVAPS,         0, 0, 2, 2, 4},
    {ZYDIS_MNEMONIC_MOVUPS,         0, 0, 2, 4, 9},   // four loads / stores (mem_uops)
    {ZYDIS_MNEMONIC_MOVSS,          0, 0, 1, 2, 2},
    {ZYDIS_MNEMONIC_MOVHPS,         0, 0, 1, 1, 2},
    {ZYDIS_MNEMONIC_MOVLPS,         0, 0, 1, 1, 2},
    {ZYDIS_MNEMONIC_MOVHLPS,        0, 0, 1, 0, 0},
    {ZYDIS_MNEMONIC_MOVLHPS,        0, 0, 1, 0, 0},
    {ZYDIS_MNEMONIC_MOVNTPS,        0, 0, 4, 4, 4},
    {ZYDIS_MNEMONIC_MOVNTQ,         0, 0, 2, 2, 2},
    {ZYDIS_MNEMONIC_MASKMOVQ,       0, 0, 3, 3, 3},
    {ZYDIS_MNEMONIC_SFENCE,         0, 0, 2, 0, 0},
    {ZYDIS_MNEMONIC_PREFETCHNTA,    0, 0, 1, 1, 0},
    {ZYDIS_MNEMONIC_PREFETCHT0,     0, 0, 1, 1, 0},
    {ZYDIS_MNEMONIC_PREFETCHT1,     0, 0, 1, 1, 0},
    {ZYDIS_MNEMONIC_PREFETCHT2,     0, 0, 1, 1, 0},
    {ZYDIS_MNEMONIC_PMOVMSKB,       0, 1, 1, 0, 0},
    {ZYDIS_MNEMONIC_PSHUFW,         0, 1, 1, 2, 0},
    {ZYDIS_MNEMONIC_PEXTRW,         0, 1, 2, 0, 0},
    {ZYDIS_MNEMONIC_PINSRW,         0, 1, 1, 2, 0},
    {ZYDIS_MNEMONIC_PMULHUW,        1, 0, 1, 2, 0},
    {ZYDIS_MNEMONIC_PSADBW,         2, 0, 3, 4, 0},
    {ZYDIS_MNEMONIC_PAVGB,          0, 0, 1, 2, 0},
    {ZYDIS_MNEMONIC_PAVGW,          0, 0, 1, 2, 0},
    {ZYDIS_MNEMONIC_PMINUB,         0, 0, 1, 2, 0},
    {ZYDIS_MNEMONIC_PMINSW,         0, 0, 1, 2, 0},
    {ZYDIS_MNEMONIC_PMAXUB,         0, 0, 1, 2, 0},
    {ZYDIS_MNEMONIC_PMAXSW,         0, 0, 1, 2, 0},
};
inline const SseForm* sse_form(ZydisMnemonic mn) {
    for (const SseForm& f : SSE_FORMS) if (f.mn == mn) return &f;
    return nullptr;
}
inline uint32_t sse_uops(const SseForm& f, bool load, bool store) {
    return store ? f.store : load ? f.load : f.reg;
}

// Whole cycles for what no µop row above covers: the "complex" rows of
// Table C-1 that [Agner] gives no µop count for, and instructions absent
// from Table C-1 / C-2 / D-1.  [estimate] unless marked.
inline uint32_t estimate_cycles(ZydisMnemonic mn) {
    switch (mn) {
    case ZYDIS_MNEMONIC_CPUID:  return 100;  // [Agner] 23-48 µops; serialising (waits for the core to drain)
    case ZYDIS_MNEMONIC_RDMSR:
    case ZYDIS_MNEMONIC_WRMSR:  return 50;
    case ZYDIS_MNEMONIC_WBINVD:
    case ZYDIS_MNEMONIC_INVD:   return 100;
    case ZYDIS_MNEMONIC_INVLPG: return 25;
    case ZYDIS_MNEMONIC_LGDT:   case ZYDIS_MNEMONIC_LIDT:
    case ZYDIS_MNEMONIC_LLDT:   case ZYDIS_MNEMONIC_LTR:
    case ZYDIS_MNEMONIC_MOV:    return 20;   // MOV to/from CR and DR
    case ZYDIS_MNEMONIC_IRETD:  return 30;
    case ZYDIS_MNEMONIC_INT:    case ZYDIS_MNEMONIC_INT1:   // a gate transfer through the IDT, as IRETD
    case ZYDIS_MNEMONIC_INT3:   return 30;
    case ZYDIS_MNEMONIC_HLT:    return 1;
    case ZYDIS_MNEMONIC_CMPXCHG:  case ZYDIS_MNEMONIC_XADD: return 4;   // memory forms (they lock: LOCKED)
    case ZYDIS_MNEMONIC_CMPXCHG8B: return 6;
    // x87 transcendentals: [Agner] not pipelined, latency 27-103 (FSIN,
    // FCOS), 29-130 (FSINCOS), 13-143 (FPTAN), 44-143 (FPATAN), 66 (F2XM1),
    // 103 (FYL2X), 98-107 (FYL2XP1), depending on the operand; charged
    // [estimate] values in those ranges (F2XM1 and FYL2X: his figure).
    case ZYDIS_MNEMONIC_FSIN:   case ZYDIS_MNEMONIC_FCOS:    return 100;
    case ZYDIS_MNEMONIC_FSINCOS: return 120;
    case ZYDIS_MNEMONIC_FPTAN:  case ZYDIS_MNEMONIC_FPATAN:  return 140;
    case ZYDIS_MNEMONIC_F2XM1:   return 66;
    case ZYDIS_MNEMONIC_FYL2X:   return 103;
    case ZYDIS_MNEMONIC_FYL2XP1: return 103;
    case ZYDIS_MNEMONIC_FLDENV: case ZYDIS_MNEMONIC_FNSTENV: return 40;
    case ZYDIS_MNEMONIC_LDMXCSR: return 15;   // [Agner] reciprocal throughput 15 (11 µops)
    case ZYDIS_MNEMONIC_STMXCSR: return 9;    // [Agner] reciprocal throughput 9 (6 µops)
    default: return 1;                        // not in Table C-1 / C-2 / D-1
    }
}
inline constexpr uint32_t LOCKED = 18; // [estimate] a locked read-modify-write, extra cycles

inline char mem_size_kind(uint16_t bits) {
    switch (bits) { case 8: return 'B'; case 16: return 'W'; case 32: return 'D';
                    case 64: return 'Q'; case 80: return 'T'; default: return 'm'; }
}

// The Table C-1/C-2 row for this instruction, or null.  Tries the operand
// key with memory sizes, then with 16/32-bit memory as 'm' (and 1 as i), then any row of
// the mnemonic with the same memory use (largest count).
inline const Form* find_form(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    static const std::vector<std::vector<const Form*>> by_mn = [] {
        std::vector<std::vector<const Form*>> v(ZYDIS_MNEMONIC_MAX_VALUE + 1);
        for (const Form& f : FORMS) v[f.mn].push_back(&f);
        return v;
    }();
    if ((unsigned)insn.mnemonic >= by_mn.size()) return nullptr;
    const auto& rows = by_mn[insn.mnemonic];
    if (rows.empty()) return nullptr;
    char key[8], generic[8];
    int n = 0;
    bool mem = false;
    for (int i = 0; i < (int)insn.operand_count && n < 7; ++i) {
        const ZydisDecodedOperand& op = ops[i];
        // Shifts and rotates by 1 or CL name these operands implicitly in
        // Zydis, explicitly in Table C-1 ("rm16/32,1", "rm16/32,CL").
        const bool shift_count = op.visibility == ZYDIS_OPERAND_VISIBILITY_IMPLICIT &&
            ((op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) ||
             (op.type == ZYDIS_OPERAND_TYPE_REGISTER && op.reg.value == ZYDIS_REGISTER_CL));
        if (op.visibility != ZYDIS_OPERAND_VISIBILITY_EXPLICIT && !shift_count) continue;
        char k = 'r', g;
        switch (op.type) {
        case ZYDIS_OPERAND_TYPE_REGISTER: {
            const ZydisRegisterClass rc = ZydisRegisterGetClass(op.reg.value);
            k = rc == ZYDIS_REGCLASS_SEGMENT ? 's'
              : (rc == ZYDIS_REGCLASS_CONTROL || rc == ZYDIS_REGCLASS_DEBUG) ? 'c' : 'r';
            break;
        }
        case ZYDIS_OPERAND_TYPE_MEMORY:
            k = insn.mnemonic == ZYDIS_MNEMONIC_LEA ? 'm' : mem_size_kind(op.size);
            mem = true;
            break;
        case ZYDIS_OPERAND_TYPE_POINTER:   k = 'p'; break;
        case ZYDIS_OPERAND_TYPE_IMMEDIATE:
            k = op.imm.is_relative ? 'j' : (shift_count && op.imm.value.u == 1) ? '1' : 'i';
            break;
        default: break;
        }
        g = (k == 'W' || k == 'D') ? 'm' : k == '1' ? 'i' : k;
        key[n] = k; generic[n] = g; ++n;
    }
    key[n] = generic[n] = 0;
    for (const Form* f : rows) if (!std::strcmp(f->key, key)) return f;
    for (const Form* f : rows) if (!std::strcmp(f->key, generic)) return f;
    const Form* best = nullptr;
    for (const Form* f : rows) {
        const bool fmem = std::strpbrk(f->key, "mBWDQT") != nullptr;
        if (fmem == mem && (!best || f->uops == 0 || (best->uops != 0 && f->uops > best->uops))) best = f;
    }
    return best;
}

// What an instruction costs: retire slots (1/3 cycle; see the model
// above), its µops, and whether the microcode sequencer (MSROM) issues
// them: Table C-1's "complex" forms, REP and LOCK forms, and any form of
// more than four µops ([Agner] ch. 6.2, [n2m]: D0 issues up to four).
struct InsnCost { uint32_t slots, uops; bool msrom; };
inline InsnCost p6_insn_cost(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    const ZydisMnemonic mn = insn.mnemonic;
    const bool rep = (insn.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE |
                                         ZYDIS_ATTRIB_HAS_REPNE)) != 0;
    bool load = false, store = false;
    for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
        if (ops[i].type != ZYDIS_OPERAND_TYPE_MEMORY || mn == ZYDIS_MNEMONIC_LEA) continue;
        if (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_READ)  load = true;
        if (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) store = true;
    }
    InsnCost c{0, 0, rep};
    if (rep) {
        c.uops = REP_START * SLOTS_PER_CYCLE;   // elements in the helpers
    } else if (const SseForm* sf = sse_form(mn)) {
        c.uops = sse_uops(*sf, load, store);
    } else {
        const Form* f = find_form(insn, ops);
        c.msrom = !f || !f->uops;
        c.uops = f && f->uops ? f->uops : estimate_cycles(mn) * SLOTS_PER_CYCLE;
    }
    c.msrom |= c.uops > 4;
    c.slots = c.uops;
    // LOCK (and XCHG with memory, which always locks): Table C-1 lists the
    // locked forms as "complex"; [estimate] LOCKED extra cycles.
    if (load && store && ((insn.attributes & ZYDIS_ATTRIB_HAS_LOCK) || mn == ZYDIS_MNEMONIC_XCHG)) {
        c.slots += LOCKED * SLOTS_PER_CYCLE;
        c.msrom = true;
    }
    // [245127] p.1-6: a taken branch, predicted, loses one fetch cycle.
    if (counted_taken(insn, ops)) c.slots += SLOTS_PER_CYCLE;
    return c;
}
inline uint32_t p6_slots(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    return p6_insn_cost(insn, ops).slots;
}

// Decoder cycles an instruction's prefixes add ([Agner] ch. 6.3): one per
// prefix beyond the first, and, for an operand-size prefix that changes
// the length of an immediate or an address-size prefix on an explicit
// memory operand, "a few clocks": [estimate] LCP_CYCLES.  Segment, REP and
// LOCK prefixes alone cost nothing; SSE's mandatory prefixes are opcode.
inline constexpr uint32_t LCP_CYCLES = 3;
inline uint32_t prefix_cycles(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    uint32_t n = 0;
    for (int i = 0; i < (int)insn.raw.prefix_count; ++i)
        if (insn.raw.prefixes[i].type != ZYDIS_PREFIX_TYPE_MANDATORY) ++n;
    uint32_t c = n > 1 ? n - 1 : 0;
    if ((insn.attributes & ZYDIS_ATTRIB_HAS_OPERANDSIZE) && insn.raw.imm[0].size == 16) c += LCP_CYCLES;
    if (insn.attributes & ZYDIS_ATTRIB_HAS_ADDRESSSIZE)
        for (int i = 0; i < (int)insn.operand_count_visible; ++i)
            if (ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY) { c += LCP_CYCLES; break; }
    return c;
}

// The 4-1-1 decoder ([Agner] ch. 6.2, [n2m]): per cycle D0 decodes any
// instruction of up to four µops, D1 and D2 one single-µop instruction each
// of at most seven bytes ([245127] p.2-16: "Pentium II and Pentium III
// processors can only decode one instruction at a time when an instruction
// is longer than seven bytes").  A microcode-sequencer flow takes D0's four
// µops and then three per cycle ([n2m]: triads of three µops per MSROM row)
// with no other instruction decoding meanwhile.  The instruction after a
// taken branch starts a new decode cycle (a new fetch block, [Agner]).
struct Decoder {
    uint32_t cycles = 0;
    uint32_t free = 0;   // D1 / D2 still free in the current cycle
    // Adds the instruction; returns the cycle its decoding starts in.
    uint32_t add(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops, const InsnCost& c, bool taken) {
        const uint32_t pre = prefix_cycles(insn, ops);
        const bool simple = !c.msrom && c.uops <= 1 && insn.length <= 7;
        uint32_t at = cycles - 1;
        if (simple && free && !pre) {
            --free;
        } else {
            at = cycles + pre;
            cycles = at + (c.msrom && c.uops > 4 ? 1 + (c.uops - 4 + 2) / 3 : 1);
            free = c.msrom || insn.length > 7 ? 0 : 2;
        }
        if (taken) free = 0;
        return at;
    }
};

// Load and store µops of an instruction: [Agner] ch. 6.6, a memory read is
// one µop on port 2, a memory write one on port 3 (address) and one on port
// 4 (data), and each port takes one µop per cycle.  Every memory operand
// counts, the implicit stack ones of PUSH, POP, CALL and RET included (not
// LEA's address); an operand wider than 64 bits (m80, m128) moves in two
// µops ([Agner]: FLD m80 and MOVAPS xmm,m128 two loads, FSTP m80 and MOVAPS
// m128,xmm two stores; MOVUPS four of either).  [estimate] PUSHA / POPA and the microcoded
// FNSAVE-class forms count as one operand.
struct MemUops { uint32_t loads = 0, stores = 0; };
inline MemUops mem_uops(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    MemUops m;
    for (int i = 0; i < (int)insn.operand_count; ++i) {
        const ZydisDecodedOperand& op = ops[i];
        if (op.type != ZYDIS_OPERAND_TYPE_MEMORY || op.mem.type == ZYDIS_MEMOP_TYPE_AGEN) continue;
        const uint32_t n = insn.mnemonic == ZYDIS_MNEMONIC_MOVUPS ? 4 : op.size > 64 ? 2 : 1;
        if (op.actions & ZYDIS_OPERAND_ACTION_MASK_READ)  m.loads  += n;
        if (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) m.stores += n;
    }
    return m;
}

// Dependency latency ([245127] Table 1-1, [Agner]): the cycles from an
// instruction's start until its result can be used.  Loads add LOAD_LATENCY
// from the address registers (TraceCycles); a move from memory adds nothing
// after the load.  Integer operations not listed take one cycle.
inline constexpr uint32_t LOAD_LATENCY = 3;   // [245127] Table 1-1: load 3
inline uint32_t latency(const ZydisDecodedInstruction& insn) {
    switch (insn.mnemonic) {
    case ZYDIS_MNEMONIC_IMUL: case ZYDIS_MNEMONIC_MUL: return 4;                    // Table 1-1
    case ZYDIS_MNEMONIC_DIV:  case ZYDIS_MNEMONIC_IDIV:                              // [Agner]
        return insn.operand_width == 8 ? 19 : insn.operand_width == 16 ? 23 : 39;
    case ZYDIS_MNEMONIC_ADC:  case ZYDIS_MNEMONIC_SBB:                               // [estimate] two
    case ZYDIS_MNEMONIC_CMOVB: case ZYDIS_MNEMONIC_CMOVBE: case ZYDIS_MNEMONIC_CMOVL:  // dependent µops
    case ZYDIS_MNEMONIC_CMOVLE: case ZYDIS_MNEMONIC_CMOVNB: case ZYDIS_MNEMONIC_CMOVNBE:
    case ZYDIS_MNEMONIC_CMOVNL: case ZYDIS_MNEMONIC_CMOVNLE: case ZYDIS_MNEMONIC_CMOVNO:
    case ZYDIS_MNEMONIC_CMOVNP: case ZYDIS_MNEMONIC_CMOVNS: case ZYDIS_MNEMONIC_CMOVNZ:
    case ZYDIS_MNEMONIC_CMOVO: case ZYDIS_MNEMONIC_CMOVP: case ZYDIS_MNEMONIC_CMOVS:
    case ZYDIS_MNEMONIC_CMOVZ: return 2;
    case ZYDIS_MNEMONIC_AAD:  return 4;                                              // [Agner]
    case ZYDIS_MNEMONIC_AAM:  return 15;                                             // [Agner]
    case ZYDIS_MNEMONIC_FADD: case ZYDIS_MNEMONIC_FADDP: case ZYDIS_MNEMONIC_FSUB:   // Table 1-1
    case ZYDIS_MNEMONIC_FSUBP: case ZYDIS_MNEMONIC_FSUBR: case ZYDIS_MNEMONIC_FSUBRP: return 3;
    case ZYDIS_MNEMONIC_FMUL: case ZYDIS_MNEMONIC_FMULP: return 5;                   // Table 1-1
    case ZYDIS_MNEMONIC_FDIV: case ZYDIS_MNEMONIC_FDIVP: case ZYDIS_MNEMONIC_FDIVR:
    case ZYDIS_MNEMONIC_FDIVRP: return FDIV_CYCLES;                                  // Table 1-1
    case ZYDIS_MNEMONIC_FSQRT: return FSQRT_CYCLES;
    case ZYDIS_MNEMONIC_FILD: case ZYDIS_MNEMONIC_FIST: case ZYDIS_MNEMONIC_FISTP: return 5;   // [Agner]
    case ZYDIS_MNEMONIC_FCHS: case ZYDIS_MNEMONIC_FXAM: return 2;                    // [Agner]
    case ZYDIS_MNEMONIC_FCMOVB: case ZYDIS_MNEMONIC_FCMOVBE: case ZYDIS_MNEMONIC_FCMOVE:
    case ZYDIS_MNEMONIC_FCMOVNB: case ZYDIS_MNEMONIC_FCMOVNBE: case ZYDIS_MNEMONIC_FCMOVNE:
    case ZYDIS_MNEMONIC_FCMOVNU: case ZYDIS_MNEMONIC_FCMOVU: return 2;               // [Agner]
    case ZYDIS_MNEMONIC_FNSTSW: return 7;                                            // [Agner]
    case ZYDIS_MNEMONIC_FLDCW:  return 10;                                           // [Agner]
    case ZYDIS_MNEMONIC_PMULLW: case ZYDIS_MNEMONIC_PMULHW: case ZYDIS_MNEMONIC_PMADDWD:
    case ZYDIS_MNEMONIC_PMULHUW: return 3;                                           // [Agner]
    case ZYDIS_MNEMONIC_PSADBW: return 5;                                            // [Agner]
    case ZYDIS_MNEMONIC_ADDPS: case ZYDIS_MNEMONIC_SUBPS: case ZYDIS_MNEMONIC_ADDSS:  // [Agner]
    case ZYDIS_MNEMONIC_SUBSS: case ZYDIS_MNEMONIC_MAXPS: case ZYDIS_MNEMONIC_MINPS:
    case ZYDIS_MNEMONIC_MAXSS: case ZYDIS_MNEMONIC_MINSS: case ZYDIS_MNEMONIC_CMPPS:
    case ZYDIS_MNEMONIC_CMPSS: case ZYDIS_MNEMONIC_UNPCKHPS: case ZYDIS_MNEMONIC_UNPCKLPS:
    case ZYDIS_MNEMONIC_CVTPI2PS: case ZYDIS_MNEMONIC_CVTPS2PI: case ZYDIS_MNEMONIC_CVTTPS2PI:
    case ZYDIS_MNEMONIC_CVTSS2SI: case ZYDIS_MNEMONIC_CVTTSS2SI: return 3;
    case ZYDIS_MNEMONIC_MULPS: case ZYDIS_MNEMONIC_MULSS: case ZYDIS_MNEMONIC_CVTSI2SS: return 4;
    case ZYDIS_MNEMONIC_ANDPS: case ZYDIS_MNEMONIC_ANDNPS: case ZYDIS_MNEMONIC_ORPS:
    case ZYDIS_MNEMONIC_XORPS: case ZYDIS_MNEMONIC_RCPPS: case ZYDIS_MNEMONIC_RSQRTPS:
    case ZYDIS_MNEMONIC_SHUFPS: return 2;
    case ZYDIS_MNEMONIC_DIVSS: return 18;  case ZYDIS_MNEMONIC_DIVPS: return 48;      // [Agner]
    case ZYDIS_MNEMONIC_SQRTSS: return 30; case ZYDIS_MNEMONIC_SQRTPS: return 56;
    default: return 1;
    }
}
inline bool is_move(ZydisMnemonic mn) {
    switch (mn) {
    case ZYDIS_MNEMONIC_MOV: case ZYDIS_MNEMONIC_MOVZX: case ZYDIS_MNEMONIC_MOVSX:
    case ZYDIS_MNEMONIC_POP: case ZYDIS_MNEMONIC_FLD: case ZYDIS_MNEMONIC_MOVD:
    case ZYDIS_MNEMONIC_MOVQ: case ZYDIS_MNEMONIC_MOVSS: case ZYDIS_MNEMONIC_MOVAPS:
    case ZYDIS_MNEMONIC_MOVUPS: case ZYDIS_MNEMONIC_MOVHPS: case ZYDIS_MNEMONIC_MOVLPS:
    case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD: return true;
    default: return false;
    }
}
// x87 stack moves: +1 the instruction pushes (its ST0 result is the new
// top), -1 / -2 it pops (after its operands are read and written).
inline int x87_stack_move(ZydisMnemonic mn) {
    switch (mn) {
    case ZYDIS_MNEMONIC_FLD: case ZYDIS_MNEMONIC_FILD: case ZYDIS_MNEMONIC_FBLD:
    case ZYDIS_MNEMONIC_FLDZ: case ZYDIS_MNEMONIC_FLD1: case ZYDIS_MNEMONIC_FLDPI:
    case ZYDIS_MNEMONIC_FLDL2E: case ZYDIS_MNEMONIC_FLDL2T: case ZYDIS_MNEMONIC_FLDLG2:
    case ZYDIS_MNEMONIC_FLDLN2: case ZYDIS_MNEMONIC_FPTAN: case ZYDIS_MNEMONIC_FXTRACT:
    case ZYDIS_MNEMONIC_FSINCOS: return 1;
    case ZYDIS_MNEMONIC_FSTP: case ZYDIS_MNEMONIC_FISTP: case ZYDIS_MNEMONIC_FBSTP:
    case ZYDIS_MNEMONIC_FADDP: case ZYDIS_MNEMONIC_FSUBP: case ZYDIS_MNEMONIC_FSUBRP:
    case ZYDIS_MNEMONIC_FMULP: case ZYDIS_MNEMONIC_FDIVP: case ZYDIS_MNEMONIC_FDIVRP:
    case ZYDIS_MNEMONIC_FCOMP: case ZYDIS_MNEMONIC_FUCOMP: case ZYDIS_MNEMONIC_FICOMP:
    case ZYDIS_MNEMONIC_FCOMIP: case ZYDIS_MNEMONIC_FUCOMIP: case ZYDIS_MNEMONIC_FFREEP:
    case ZYDIS_MNEMONIC_FPATAN: case ZYDIS_MNEMONIC_FYL2X: case ZYDIS_MNEMONIC_FYL2XP1: return -1;
    case ZYDIS_MNEMONIC_FCOMPP: case ZYDIS_MNEMONIC_FUCOMPP: return -2;
    default: return 0;
    }
}

// Registers a trace's dependency chains go through: 8 GPRs, the flags, the
// 8 physical x87 registers (ST(i) renamed through the stack top), 8 MMX, 8
// XMM, the x87 status and control words and MXCSR.
enum : uint8_t { DEP_GPR = 0, DEP_FLAGS = 8, DEP_X87 = 9, DEP_MMX = 17, DEP_XMM = 25, DEP_X87SW = 33,
                 DEP_X87CW = 34, DEP_MXCSR = 35, DEP_REGS = 36, DEP_NONE = 0xFF };
inline uint8_t dep_reg(ZydisRegister r, uint32_t top) {
    switch (ZydisRegisterGetClass(r)) {
    case ZYDIS_REGCLASS_GPR8: case ZYDIS_REGCLASS_GPR16: case ZYDIS_REGCLASS_GPR32: {
        const ZydisRegister e = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LEGACY_32, r);
        return e >= ZYDIS_REGISTER_EAX && e <= ZYDIS_REGISTER_EDI ? uint8_t(DEP_GPR + (e - ZYDIS_REGISTER_EAX)) : uint8_t(DEP_NONE);
    }
    case ZYDIS_REGCLASS_FLAGS: return DEP_FLAGS;
    case ZYDIS_REGCLASS_X87:   return uint8_t(DEP_X87 + ((top + (r - ZYDIS_REGISTER_ST0)) & 7));
    case ZYDIS_REGCLASS_MMX:   return uint8_t(DEP_MMX + (r - ZYDIS_REGISTER_MM0));
    case ZYDIS_REGCLASS_XMM:   return uint8_t(DEP_XMM + ((r - ZYDIS_REGISTER_XMM0) & 7));
    default:
        return uint8_t(r == ZYDIS_REGISTER_X87STATUS ? DEP_X87SW : r == ZYDIS_REGISTER_X87CONTROL ? DEP_X87CW
                     : r == ZYDIS_REGISTER_MXCSR ? DEP_MXCSR : DEP_NONE);
    }
}

// Dependency chains within a trace.  Each instruction starts when the
// in-order front end has issued it (its slots before it, in cycles, or the
// decoder's cycles) and its inputs are ready, and its results are ready
// `latency` later; a trace costs at least until the last instruction with a
// register result has started (the results of the last ones overlap with
// what follows, as the out-of-order core lets them; nothing waits for a
// store or for a predicted branch to execute).  ready[]: the cycle each register is ready,
// with the trace's inputs ready at its start.  For loops, path[r][j]: the
// longest latency from register j at the trace's start to r (+1; 0: r does
// not depend on j), so path[r][r] - 1 is the latency r carries from one
// iteration to the next (the recurrence, recurrence()).  The stack pointer
// updates of PUSH, POP, CALL and RET are a chain of their own (one cycle
// each), not waiting for the data they move.  Not modelled: dependencies
// through memory (store forwarding), partial register and flags stalls, the
// 40-entry reorder buffer's limit on how far the front end runs ahead.
struct DepChains {
    uint32_t ready[DEP_REGS] = {};
    uint16_t path[DEP_REGS][DEP_REGS] = {};
    uint32_t started = 0;    // the cycle after the last instruction started (0: none)
    uint32_t top = 0;        // x87 stack top, relative to the trace's start
    bool     live = false;   // path[] holds the trace's inputs
    void add(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops, uint32_t issue) {
        if (!live) {
            for (uint8_t j = 0; j < DEP_REGS; ++j) path[j][j] = 1;
            live = true;
        }
        const ZydisMnemonic mn = insn.mnemonic;
        if (mn == ZYDIS_MNEMONIC_FXCH) {   // renaming: no µop waits ([Agner] latency 0)
            const uint8_t a = dep_reg(ZYDIS_REGISTER_ST0, top);
            const uint8_t b = insn.operand_count_visible > 1 && ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER
                            ? dep_reg(ops[1].reg.value, top) : dep_reg(ZYDIS_REGISTER_ST1, top);
            std::swap(ready[a], ready[b]);
            for (uint8_t j = 0; j < DEP_REGS; ++j) std::swap(path[a][j], path[b][j]);
            return;
        }
        const bool stack_op = mn == ZYDIS_MNEMONIC_PUSH || mn == ZYDIS_MNEMONIC_POP ||
                              mn == ZYDIS_MNEMONIC_CALL || mn == ZYDIS_MNEMONIC_RET;
        uint32_t in = 0, addr = 0;   // register inputs ready; a load's address ready
        uint16_t pin[DEP_REGS] = {};
        bool load = false;
        auto use = [&](uint8_t r, uint32_t extra) {
            if (r == DEP_NONE) return;
            if (extra) addr = std::max(addr, ready[r]); else in = std::max(in, ready[r]);
            for (uint8_t j = 0; j < DEP_REGS; ++j)   // branch-free: the compiler vectorises it
                pin[j] = std::max<uint16_t>(pin[j], path[r][j] ? uint16_t(path[r][j] + extra) : 0);
        };
        for (int i = 0; i < (int)insn.operand_count; ++i) {
            const ZydisDecodedOperand& op = ops[i];
            if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
                if (!(op.actions & ZYDIS_OPERAND_ACTION_MASK_READ)) continue;
                if (stack_op && op.reg.value == ZYDIS_REGISTER_ESP) continue;
                use(dep_reg(op.reg.value, top), 0);
            } else if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                const bool agen = op.mem.type == ZYDIS_MEMOP_TYPE_AGEN;
                const bool rd = op.actions & ZYDIS_OPERAND_ACTION_MASK_READ;
                if (!agen && !rd) continue;   // a store: its address feeds no result
                load |= !agen;
                const uint32_t extra = agen ? 0 : LOAD_LATENCY;
                if (op.mem.base != ZYDIS_REGISTER_NONE)  use(dep_reg(op.mem.base, top), extra);
                if (op.mem.index != ZYDIS_REGISTER_NONE) use(dep_reg(op.mem.index, top), extra);
            }
        }
        // The first µop starts: the load (when its address is ready), or the
        // operation (when its inputs are); the operation after a load waits
        // for its data too.
        const uint32_t lat = load && is_move(mn) ? 0 : latency(insn);
        const uint32_t start = std::max(issue, load ? addr : in);
        const uint32_t done = load ? std::max(start + LOAD_LATENCY, in) + lat : start + lat;
        bool result = false;   // writes a register later instructions may wait for
        const int move = x87_stack_move(mn);
        const uint32_t wtop = move > 0 ? top - 1 : top;
        for (int i = 0; i < (int)insn.operand_count; ++i) {
            const ZydisDecodedOperand& op = ops[i];
            if (op.type != ZYDIS_OPERAND_TYPE_REGISTER || !(op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
            const uint8_t r = dep_reg(op.reg.value, wtop);
            if (r == DEP_NONE) continue;
            if (stack_op && r == DEP_GPR + 4) {   // ESP: its own one-cycle chain
                ready[r] += 1;
                for (uint8_t j = 0; j < DEP_REGS; ++j) path[r][j] = path[r][j] ? uint16_t(path[r][j] + 1) : 0;
                continue;
            }
            ready[r] = done;
            result = true;
            for (uint8_t j = 0; j < DEP_REGS; ++j) path[r][j] = pin[j] ? uint16_t(pin[j] + lat) : 0;
        }
        top = uint32_t(int(wtop) + (move < 0 ? -move : 0)) & 7;
        if (result) started = std::max(started, start + 1);
    }
    // The latency a register carries from one pass of a loop trace to the
    // next (x87 registers only when the loop leaves the stack top in place).
    uint32_t recurrence() const {
        uint32_t r = 0;
        for (uint8_t j = 0; j < DEP_REGS; ++j)
            if (path[j][j] && (top == 0 || j < DEP_X87 || j >= DEP_X87 + 8)) r = std::max<uint32_t>(r, path[j][j] - 1u);
        return r;
    }
};

// The cycles of a trace's instructions so far: their slots in whole cycles,
// rounded up, or the busy cycles of the busiest unit (trace_unit_busy,
// mem_uops), the decoder's cycles (Decoder) or the dependency chains'
// (DepChains) if more.  Monotonic, so an exit after any instruction
// charges the prefix it ran (the trace builder keeps one per trace).
struct TraceCycles {
    uint32_t slots = 0;
    uint32_t busy[UNIT_COUNT] = {};
    uint32_t busy_max = 0;
    Decoder  dec;
    DepChains deps;
    uint32_t add(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
        const InsnCost c = p6_insn_cost(insn, ops);
        const uint32_t decoded = dec.add(insn, ops, c, counted_taken(insn, ops));
        deps.add(insn, ops, std::max(slots / SLOTS_PER_CYCLE, decoded));
        slots += c.slots;
        charge(trace_unit_busy(insn, ops));
        if (const SseForm* f = sse_form(insn.mnemonic)) {
            charge({UNIT_PORT0, f->p0});
            charge({UNIT_PORT1, f->p1});
        }
        const MemUops m = mem_uops(insn, ops);
        if (m.loads)  charge({UNIT_LOAD, m.loads});
        if (m.stores) charge({UNIT_STORE, m.stores});
        return cycles();
    }
    void charge(UnitBusy u) {
        if (u.unit != UNIT_NONE) busy_max = std::max(busy_max, busy[u.unit] += u.cycles);
    }
    uint32_t throughput() const {
        return std::max({(slots + SLOTS_PER_CYCLE - 1) / SLOTS_PER_CYCLE, busy_max, dec.cycles});
    }
    uint32_t cycles() const { return std::max(throughput(), deps.started); }
    // One pass of a trace that jumps back to its own start, in a run of
    // them: its throughput, or the latency a register carries from pass to
    // pass if more; the chains within a pass overlap with the next pass.
    uint32_t loop_cycles() const { return std::max(throughput(), deps.recurrence()); }
};

} // namespace p6_cost

using p6_cost::p6_slots;
