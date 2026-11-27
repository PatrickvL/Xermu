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

// PUSH imm32 (also the return address of a CALL).  ESP is updated after
// the store, so a #PF on the stack slot leaves it unchanged.
void emit_push_imm32(Emitter& e, uint32_t value);

// JCXZ/JECXZ/LOOP/LOOPE/LOOPNE exit to `taken_eip` or `fallthrough_eip`,
// leaving the guest flags unchanged.
void emit_counter_branch_exit(Emitter& e, ZydisMnemonic m,
                              uint32_t taken_eip, uint32_t fallthrough_eip);
