// Trace exits: conditional and unconditional branches, CALL, RET and the
// counter branches (JECXZ, LOOPcc).

#include "trace_builder.hpp"
#include "trace_emit.hpp"
#include "log.hpp"
#include "executor.hpp"
#include "insn_dispatch.hpp"
#include "jit_helpers.hpp"
#include <cstdio>
#include <cstring>

// ---------------------------------------------------------------------------
// Conditional branch exit
// ---------------------------------------------------------------------------

void TraceBuilder::emit_cond_exit(Emitter& e,
                                   const ZydisDecodedInstruction& insn,
                                   const ZydisDecodedOperand* ops,
                                   uint32_t pc_after) {
    uint32_t taken_eip = pc_after;
    for (int i = 0; i < (int)insn.operand_count; ++i) {
        if (ops[i].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
            ops[i].imm.is_relative) {
            taken_eip = pc_after + (uint32_t)(int32_t)ops[i].imm.value.s;
            break;
        }
    }
    uint8_t jcc = jcc_short_opcode(insn.mnemonic);
    if (!jcc) { emit_epilog_static(e, taken_eip); return; }
    emit_epilog_conditional(e, jcc, taken_eip, pc_after);
}

// ---------------------------------------------------------------------------
// Unconditional JMP exit
// ---------------------------------------------------------------------------

void TraceBuilder::emit_jmp_exit(Emitter& e,
                                  const ZydisDecodedInstruction& insn,
                                  const ZydisDecodedOperand* ops,
                                  uint32_t pc_after,
                                  GuestContext* /*ctx*/) {
    for (int i = 0; i < (int)insn.operand_count; ++i) {
        const auto& op = ops[i];
        if (op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && op.imm.is_relative) {
            emit_epilog_static(e,
                pc_after + (uint32_t)(int32_t)op.imm.value.s);
            return;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            uint8_t enc = 0;
            if (reg32_enc(op.reg.value, enc)) {
                emit_epilog_dynamic(e, enc);
                return;
            }
        }
        // Far JMP (JMP ptr16:32): use offset portion as target EIP.
        // Segment changes are ignored (flat 32-bit model on Xbox).
        if (op.type == ZYDIS_OPERAND_TYPE_POINTER) {
            emit_epilog_static(e, (uint32_t)op.ptr.offset);
            return;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (emit_ea_to_r14(e, op)) {
                // Save guest regs (preserves all original values in ctx)
                emit_save_all_gp(e);
                // Call read_guest_mem32(ctx, R14D) → EAX = target
                emit_ccall_arg0_ctx(e);
                emit_ccall_arg1_pa(e);
                emit_call_abs(e, reinterpret_cast<void*>(read_guest_mem32));
                // EAX = target. Write directly to ctx->next_eip.
                x64::mov(e, x64::mem(x64::R13, CTX_NEXT_EIP), x64::EAX);
                // Reload guest regs from ctx (C call clobbered host regs)
                emit_load_all_gp(e);
                emit_helper_fault_check(e);
                emit_exit_dynamic(e);
                return;
            }
        }
    }
    xlog::print(xlog::Level::error, "[trace] unhandled JMP operand at %08X\n", pc_after);
    emit_epilog_static(e, pc_after);
}

// ---------------------------------------------------------------------------
// CALL near exit
// ---------------------------------------------------------------------------

void TraceBuilder::emit_call_exit(Emitter& e,
                                   const ZydisDecodedInstruction& insn,
                                   const ZydisDecodedOperand* ops,
                                   uint32_t pc_after,
                                   GuestContext* /*ctx*/) {
    for (int i = 0; i < (int)insn.operand_count; ++i) {
        const auto& op = ops[i];
        if (op.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && op.imm.is_relative) {
            uint32_t target = pc_after + (uint32_t)(int32_t)op.imm.value.s;
            emit_push_imm32(e, pc_after);
            emit_epilog_static(e, target);  // ends with RET
            return;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            uint8_t enc = 0;
            if (reg32_enc(op.reg.value, enc)) {
                emit_push_imm32(e, pc_after);
                emit_epilog_dynamic(e, enc);  // ends with RET
                return;
            }
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (emit_ea_to_r14(e, op)) {
                // Save guest regs (preserves all original values in ctx)
                emit_save_all_gp(e);
                // Call call_mem_helper(ctx, R14D, pc_after) → EAX = target
                emit_ccall_arg0_ctx(e);
                emit_ccall_arg1_pa(e);
                emit_ccall_arg2_imm(e, pc_after);
                emit_call_abs(e, reinterpret_cast<void*>(call_mem_helper));
                // EAX = target. Write to ctx->next_eip.
                x64::mov(e, x64::mem(x64::R13, CTX_NEXT_EIP), x64::EAX);
                // Reload guest regs from ctx (C call clobbered host regs)
                emit_load_all_gp(e);
                emit_helper_fault_check(e);
                emit_exit_dynamic(e);
                return;
            }
        }
    }
    xlog::print(xlog::Level::error, "[trace] unhandled CALL operand at %08X\n", pc_after);
    emit_epilog_static(e, pc_after);
}

// ---------------------------------------------------------------------------
// JCXZ/JECXZ/LOOP/LOOPE/LOOPNE exit.  None of them changes the flags (which
// stay live into the next trace), so ECX is decremented with LEA and tested
// with JECXZ (67 E3); JCXZ tests CX through R9 and JRCXZ.  Each outcome
// ends in a linkable exit:  [LEA] save regs  tests...  path  path
// ---------------------------------------------------------------------------
void emit_counter_branch_exit(Emitter& e, ZydisMnemonic m,
                                     uint32_t taken_eip, uint32_t fallthrough_eip) {
    using namespace x64;
    auto exit_to = [&](uint32_t eip) {
        emit_link_slot(e, eip);
        emit_write_next_eip_imm(e, eip);
        ret(e);
    };
    auto bind = [&](uint8_t* rel8) { *rel8 = uint8_t(e.cur() - rel8 - 1); };
    const bool loop = m == ZYDIS_MNEMONIC_LOOP || m == ZYDIS_MNEMONIC_LOOPE ||
                      m == ZYDIS_MNEMONIC_LOOPNE;
    if (loop) lea(e, ECX, mem(RCX, -1));
    emit_save_all_gp(e);

    if (m == ZYDIS_MNEMONIC_JCXZ) {              // CX == 0
        e.emit8(0x44); e.emit8(0x0F); e.emit8(0xB7); e.emit8(0xC9);  // MOVZX R9D, CX
        xchg(e, R9, RCX);
        jrcxz(e);
        uint8_t* zero = e.cur() - 1;
        xchg(e, R9, RCX);
        exit_to(fallthrough_eip);
        bind(zero);
        xchg(e, R9, RCX);
        exit_to(taken_eip);
        return;
    }
    if (m == ZYDIS_MNEMONIC_JECXZ) {             // ECX == 0
        e.emit8(0x67); jrcxz(e);                 // JECXZ
        uint8_t* zero = e.cur() - 1;
        exit_to(fallthrough_eip);
        bind(zero);
        exit_to(taken_eip);
        return;
    }
    // LOOPcc: taken while ECX != 0 (and ZF = 1 / 0 for LOOPE / LOOPNE).
    e.emit8(0x67); jrcxz(e);
    uint8_t* done = e.cur() - 1;
    uint8_t* cond = nullptr;
    if (m == ZYDIS_MNEMONIC_LOOPE)  { jcc8(e, Cond::ne); cond = e.cur() - 1; }
    if (m == ZYDIS_MNEMONIC_LOOPNE) { jcc8(e, Cond::e);  cond = e.cur() - 1; }
    exit_to(taken_eip);
    bind(done);
    if (cond) bind(cond);
    exit_to(fallthrough_eip);
}

// ---------------------------------------------------------------------------
// RET exit: save GP regs FIRST (preserving live EAX), then read return address
// from guest stack, write it directly to ctx->next_eip, restore EAX from ctx.
// ---------------------------------------------------------------------------

void TraceBuilder::emit_ret_exit(Emitter& e, GuestContext* /*ctx*/,
                                  uint16_t extra_pop) {
    // Step 1: save all live guest GP regs (EAX = in-trace value, e.g. sum=55).
    emit_save_all_gp(e);

    // Step 2: R14D = ctx->esp (ESP was never in a host register; read from ctx).
    emit_load_esp_to_r14(e);

    // Step 3: fastmem load (padded to ≥5 bytes for CALL rel32 patching).
    emit_guest_access(e, GuestAccess{4, true, false});
    // EAX = [R12 + R14]  — return address from guest stack.
    uint32_t patch_start = (uint32_t)e.pos;
    emit_fastmem_op(e, GP_EAX, 32, true);
    emit_pad_to(e, patch_start, 5);
    e.add_mem_site(patch_start, e.fault_eip,
                   (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, GuestAccess{4, true, false});

    // Step 4: ctx->esp += 4 + extra_pop.
    // For RET imm16, extra_pop is the immediate value (bytes to pop after
    // removing the return address, matching stdcall/thiscall conventions).
    emit_add_ctx_esp(e, 4 + extra_pop);

    // Step 6: ctx->next_eip = EAX  (direct write; bypass gpreg slot).
    //   MOV [R13+next_eip], EAX  →  REX.B=0x41  MOV-store=0x89  ModRM mod=01 reg=0 rm=5=0x45
    x64::mov(e, x64::mem(x64::R13, CTX_NEXT_EIP), x64::EAX);

    // Step 7: restore EAX from ctx->gp[0] (the value saved in Step 1).
    // The trampoline will re-save it, but now it will see the correct value.
    emit_load_gp(e, GP_EAX, gp_offset(GP_EAX));

    emit_exit_dynamic(e);  // to the cache or the trampoline
}

