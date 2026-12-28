#pragma once
// Emit helpers shared by the trace builder's source files.

#include "emitter.hpp"
#include <Zydis/Zydis.h>
#include <cstdint>

// Register classes routed to the run loop (MOV to/from CRn/DRn/Sreg).
inline bool is_control_register(ZydisRegister r) {
    return r >= ZYDIS_REGISTER_CR0 && r <= ZYDIS_REGISTER_CR15;
}

inline bool is_debug_register(ZydisRegister r) {
    return r >= ZYDIS_REGISTER_DR0 && r <= ZYDIS_REGISTER_DR15;
}

inline bool is_segment_register(ZydisRegister r) {
    return r == ZYDIS_REGISTER_ES || r == ZYDIS_REGISTER_CS ||
           r == ZYDIS_REGISTER_SS || r == ZYDIS_REGISTER_DS ||
           r == ZYDIS_REGISTER_FS || r == ZYDIS_REGISTER_GS;
}

// The guest stack pointer as a register operand (32- or 16-bit): it is not
// in a host register, so instructions naming it must not be copied as is.
inline bool is_guest_sp(ZydisRegister r) {
    return r == ZYDIS_REGISTER_ESP || r == ZYDIS_REGISTER_SP;
}

// An instruction without (resp. with) a memory operand, with ESP/SP
// operands handled (emit_handlers.cpp).
bool emit_register_form(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* raw);
bool emit_memory_form(Emitter& e, const ZydisDecodedInstruction& insn,
                      const ZydisDecodedOperand* ops, const uint8_t* raw, int mem_idx);

// PUSH imm32 (also the return address of a CALL).  ESP is updated after
// the store, so a #PF on the stack slot leaves it unchanged.
void emit_push_imm32(Emitter& e, uint32_t value);

// JCXZ/JECXZ/LOOP/LOOPE/LOOPNE exit to `taken_eip` or `fallthrough_eip`,
// leaving the guest flags unchanged; `cx16`: LOOPcc counts in CX (67h).
void emit_counter_branch_exit(Emitter& e, ZydisMnemonic m, bool cx16,
                              uint32_t taken_eip, uint32_t fallthrough_eip);
