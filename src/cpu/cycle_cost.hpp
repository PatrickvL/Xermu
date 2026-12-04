#pragma once
// Estimated Pentium III (P6 family) cycles per guest instruction, for cycle
// time (GuestContext::cycle_time, XERMU_CYCLE_TIME; off by default).
//
// The numbers are estimates from published P6 timing facts (Intel's P6
// optimisation documentation and independent instruction timing tables for
// the Pentium II/III), reduced to a few classes and written down here in our
// own terms.  They are not measured on an Xbox yet: calibrate them against
// hardware (RDTSC around known instruction mixes) before relying on them.
//
// Model: an in-order sum, one cycle for a simple instruction (the P6 retires
// up to three micro-ops a cycle, but game code averages about one
// instruction a cycle), extra for memory operands, microcoded and
// long-latency instructions.  Long divides and square roots are not
// pipelined, so their latency is their cost.  128-bit SSE arithmetic runs as
// two 64-bit halves on the P6.  REP string instructions charge their start
// here and each element in the string helpers (P6_REP_* below).

#include <Zydis/Zydis.h>
#include <cstdint>
#include <cstring>

namespace p6_cost {

inline constexpr uint32_t REP_MOVS_STOS = 1;  // per element (fast strings)
inline constexpr uint32_t REP_LODS      = 2;
inline constexpr uint32_t REP_CMPS_SCAS = 3;
inline constexpr uint32_t LOCKED        = 18; // a locked read-modify-write, extra

inline bool ends_with(const char* s, const char* suffix) {
    const size_t n = std::strlen(s), m = std::strlen(suffix);
    return n >= m && std::memcmp(s + n - m, suffix, m) == 0;
}

// Base cost of the instruction alone, without its memory operand.
inline uint32_t base_cycles(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    const bool rep = (insn.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE |
                                         ZYDIS_ATTRIB_HAS_REPNE)) != 0;
    uint32_t width = 32;
    for (int i = 0; i < (int)insn.operand_count_visible; ++i)
        if (ops[i].visibility == ZYDIS_OPERAND_VISIBILITY_EXPLICIT) { width = ops[i].size; break; }
    switch (insn.mnemonic) {
    // Integer divide: not pipelined.
    case ZYDIS_MNEMONIC_DIV:
    case ZYDIS_MNEMONIC_IDIV:   return width <= 8 ? 19 : width <= 16 ? 23 : 39;
    case ZYDIS_MNEMONIC_MUL:    return 2;   // EDX:EAX result
    case ZYDIS_MNEMONIC_IMUL:   return insn.operand_count_visible == 1 ? 2 : 1;
    // Microcoded or serialising.
    case ZYDIS_MNEMONIC_CPUID:  return 100;
    case ZYDIS_MNEMONIC_RDTSC:  return 30;
    case ZYDIS_MNEMONIC_RDMSR:
    case ZYDIS_MNEMONIC_WRMSR:  return 50;
    case ZYDIS_MNEMONIC_WBINVD:
    case ZYDIS_MNEMONIC_INVD:   return 100;
    case ZYDIS_MNEMONIC_INVLPG: return 25;
    case ZYDIS_MNEMONIC_LGDT:
    case ZYDIS_MNEMONIC_LIDT:
    case ZYDIS_MNEMONIC_LLDT:
    case ZYDIS_MNEMONIC_LTR:    return 20;
    case ZYDIS_MNEMONIC_IRETD:  return 30;
    case ZYDIS_MNEMONIC_INT:
    case ZYDIS_MNEMONIC_INT3:
    case ZYDIS_MNEMONIC_INTO:   return 30;
    case ZYDIS_MNEMONIC_CLI:
    case ZYDIS_MNEMONIC_STI:    return 3;
    case ZYDIS_MNEMONIC_HLT:    return 1;
    case ZYDIS_MNEMONIC_IN:
    case ZYDIS_MNEMONIC_OUT:    return 1;   // the bus time is charged as I/O cost
    case ZYDIS_MNEMONIC_PUSHFD:
    case ZYDIS_MNEMONIC_PUSHF:  return 3;
    case ZYDIS_MNEMONIC_POPFD:
    case ZYDIS_MNEMONIC_POPF:   return 8;
    case ZYDIS_MNEMONIC_PUSHAD:
    case ZYDIS_MNEMONIC_POPAD:  return 8;
    case ZYDIS_MNEMONIC_ENTER:  return 12;
    case ZYDIS_MNEMONIC_LEAVE:  return 2;
    case ZYDIS_MNEMONIC_CALL:
    case ZYDIS_MNEMONIC_RET:    return 2;
    case ZYDIS_MNEMONIC_XCHG:   return 3;   // with memory it is also locked
    case ZYDIS_MNEMONIC_CMPXCHG:
    case ZYDIS_MNEMONIC_XADD:   return 4;
    case ZYDIS_MNEMONIC_CMPXCHG8B: return 6;
    case ZYDIS_MNEMONIC_RCL:
    case ZYDIS_MNEMONIC_RCR:    return 8;
    case ZYDIS_MNEMONIC_SHLD:
    case ZYDIS_MNEMONIC_SHRD:   return 2;
    case ZYDIS_MNEMONIC_BSF:
    case ZYDIS_MNEMONIC_BSR:    return 2;
    case ZYDIS_MNEMONIC_CMOVB:  case ZYDIS_MNEMONIC_CMOVBE: case ZYDIS_MNEMONIC_CMOVL:
    case ZYDIS_MNEMONIC_CMOVLE: case ZYDIS_MNEMONIC_CMOVNB: case ZYDIS_MNEMONIC_CMOVNBE:
    case ZYDIS_MNEMONIC_CMOVNL: case ZYDIS_MNEMONIC_CMOVNLE: case ZYDIS_MNEMONIC_CMOVNO:
    case ZYDIS_MNEMONIC_CMOVNP: case ZYDIS_MNEMONIC_CMOVNS: case ZYDIS_MNEMONIC_CMOVNZ:
    case ZYDIS_MNEMONIC_CMOVO:  case ZYDIS_MNEMONIC_CMOVP:  case ZYDIS_MNEMONIC_CMOVS:
    case ZYDIS_MNEMONIC_CMOVZ:  return 2;
    case ZYDIS_MNEMONIC_CLD:
    case ZYDIS_MNEMONIC_STD:    return 2;
    // String instructions: the start; REP elements are charged by the helpers.
    case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_STOSB:
    case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD:
        return rep ? 12 : 3;
    case ZYDIS_MNEMONIC_MOVSD:  // also the SSE2 scalar move (not on a Pentium III)
        return rep ? 12 : 3;
    case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD:
        return rep ? 12 : 2;
    case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD:
    case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD:
        return rep ? 12 : 4;
    // x87: long-latency operations (double precision; the precision control
    // shortens divides and roots on hardware, not modelled).
    case ZYDIS_MNEMONIC_FDIV:  case ZYDIS_MNEMONIC_FDIVP:  case ZYDIS_MNEMONIC_FIDIV:
    case ZYDIS_MNEMONIC_FDIVR: case ZYDIS_MNEMONIC_FDIVRP: case ZYDIS_MNEMONIC_FIDIVR:
        return 32;
    case ZYDIS_MNEMONIC_FSQRT:   return 38;
    case ZYDIS_MNEMONIC_FSIN:
    case ZYDIS_MNEMONIC_FCOS:    return 100;
    case ZYDIS_MNEMONIC_FSINCOS: return 120;
    case ZYDIS_MNEMONIC_FPTAN:
    case ZYDIS_MNEMONIC_FPATAN:  return 140;
    case ZYDIS_MNEMONIC_F2XM1:   return 60;
    case ZYDIS_MNEMONIC_FYL2X:
    case ZYDIS_MNEMONIC_FYL2XP1: return 100;
    case ZYDIS_MNEMONIC_FPREM:
    case ZYDIS_MNEMONIC_FPREM1:  return 30;
    case ZYDIS_MNEMONIC_FRNDINT: return 20;
    case ZYDIS_MNEMONIC_FSCALE:  return 20;
    case ZYDIS_MNEMONIC_FXTRACT: return 15;
    case ZYDIS_MNEMONIC_FLDCW:   return 8;
    case ZYDIS_MNEMONIC_FNSTSW:  return 2;
    case ZYDIS_MNEMONIC_FNINIT:  return 20;
    case ZYDIS_MNEMONIC_FNCLEX:  return 10;
    case ZYDIS_MNEMONIC_FLDENV:
    case ZYDIS_MNEMONIC_FNSTENV: return 40;
    case ZYDIS_MNEMONIC_FNSAVE:
    case ZYDIS_MNEMONIC_FRSTOR:  return 100;
    case ZYDIS_MNEMONIC_FXSAVE:  return 60;
    case ZYDIS_MNEMONIC_FXRSTOR: return 90;
    case ZYDIS_MNEMONIC_FMUL:  case ZYDIS_MNEMONIC_FMULP: case ZYDIS_MNEMONIC_FIMUL:
        return 2;   // the P6 multiplier accepts one every other cycle
    case ZYDIS_MNEMONIC_FILD:  case ZYDIS_MNEMONIC_FIST: case ZYDIS_MNEMONIC_FISTP:
    case ZYDIS_MNEMONIC_FBLD:  case ZYDIS_MNEMONIC_FBSTP:
        return 3;
    case ZYDIS_MNEMONIC_EMMS:    return 6;
    // SSE long-latency (packed: two halves).
    case ZYDIS_MNEMONIC_DIVPS:   return 36;
    case ZYDIS_MNEMONIC_DIVSS:   return 18;
    case ZYDIS_MNEMONIC_SQRTPS:  return 56;
    case ZYDIS_MNEMONIC_SQRTSS:  return 30;
    case ZYDIS_MNEMONIC_LDMXCSR: return 8;
    default: break;
    }
    // Other 128-bit packed SSE operations run as two halves.
    if (const char* name = ZydisMnemonicGetString(insn.mnemonic))
        if (ends_with(name, "ps") && insn.mnemonic != ZYDIS_MNEMONIC_MOVMSKPS) return 2;
    return 1;
}

// The instruction with its memory operand: a load costs a cycle more, a
// read-modify-write two, a locked one LOCKED more (XCHG with memory always
// locks).  LEA, NOP and PREFETCH do not access their operand.
inline uint32_t p6_cycles(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    uint32_t c = base_cycles(insn, ops);
    switch (insn.mnemonic) {
    case ZYDIS_MNEMONIC_LEA: case ZYDIS_MNEMONIC_NOP:
    case ZYDIS_MNEMONIC_PREFETCHNTA: case ZYDIS_MNEMONIC_PREFETCHT0:
    case ZYDIS_MNEMONIC_PREFETCHT1:  case ZYDIS_MNEMONIC_PREFETCHT2:
        return c;
    default: break;
    }
    bool reads = false, writes = false;
    for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
        if (ops[i].type != ZYDIS_OPERAND_TYPE_MEMORY) continue;
        if (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_READ)  reads = true;
        if (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) writes = true;
    }
    if (reads && writes) c += 2;
    else if (reads)      c += 1;
    if (writes && reads &&
        ((insn.attributes & ZYDIS_ATTRIB_HAS_LOCK) || insn.mnemonic == ZYDIS_MNEMONIC_XCHG))
        c += LOCKED;
    return c;
}

} // namespace p6_cost

using p6_cost::p6_cycles;
