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
        // Far JMP (JMP ptr16:32): the trace builder sends it to the run
        // loop, which loads CS; here only the offset counts (flat model).
        if (op.type == ZYDIS_OPERAND_TYPE_POINTER) {
            emit_epilog_static(e, (uint32_t)op.ptr.offset);
            return;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            if (emit_ea_to_r14(e, op)) {
                // The target through the inline access path (TLB, pages,
                // #PF exit; MMIO via the fault handler) into R8D.
                emit_guest_access(e, GuestAccess{4, true, false});
                e.add_mem_site((uint32_t)e.pos);
                x64::mov(e, x64::R8d, x64::mem(x64::R12, x64::R14, 1));
                emit_save_all_gp(e);
                x64::mov(e, x64::mem(x64::R13, CTX_NEXT_EIP), x64::R8d);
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
                // Read the target (address computed before the push), park
                // it in ctx->scratch (the push's translation may call C),
                // push the return address, then leave for the target.
                emit_guest_access(e, GuestAccess{4, true, false});
                e.add_mem_site((uint32_t)e.pos);
                x64::mov(e, x64::R8d, x64::mem(x64::R12, x64::R14, 1));
                x64::mov(e, x64::mem(x64::R13, offsetof(GuestContext, scratch)), x64::R8d);
                emit_push_imm32(e, pc_after);
                emit_save_all_gp(e);
                x64::mov(e, x64::R8d, x64::mem(x64::R13, offsetof(GuestContext, scratch)));
                x64::mov(e, x64::mem(x64::R13, CTX_NEXT_EIP), x64::R8d);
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
// with JECXZ (67 E3); JCXZ tests CX through R9 and JRCXZ.  A LOOPcc with a
// 16-bit address size (67h) counts in CX alone.  Each outcome ends in a
// linkable exit:  [LEA] save regs  tests...  path  path
// ---------------------------------------------------------------------------
void emit_counter_branch_exit(Emitter& e, ZydisMnemonic m, bool cx16,
                                     uint32_t taken_eip, uint32_t fallthrough_eip) {
    using namespace x64;
    auto exit_to = [&](uint32_t eip) {     // registers saved on the fallback only
        emit_link_slot(e, eip);
        emit_save_all_gp(e);
        emit_write_next_eip_imm(e, eip);
        ret(e);
    };
    auto bind = [&](uint8_t* rel8) { assert(e.cur() - rel8 - 1 <= 127); *rel8 = uint8_t(e.cur() - rel8 - 1); };
    const bool loop = m == ZYDIS_MNEMONIC_LOOP || m == ZYDIS_MNEMONIC_LOOPE ||
                      m == ZYDIS_MNEMONIC_LOOPNE;
    auto movzx_r9d_cx = [&] { e.emit8(0x44); e.emit8(0x0F); e.emit8(0xB7); e.emit8(0xC9); };
    if (loop && cx16) {                          // CX - 1, upper ECX kept
        lea(e, R9d, mem(RCX, -1));
        e.emit8(0x66); e.emit8(0x44); e.emit8(0x89); e.emit8(0xC9);  // MOV CX, R9W
    } else if (loop) {
        lea(e, ECX, mem(RCX, -1));
    }

    if (m == ZYDIS_MNEMONIC_JCXZ) {              // CX == 0
        movzx_r9d_cx();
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
    // LOOPcc: taken while (E)CX != 0 (and ZF = 1 / 0 for LOOPE / LOOPNE).
    if (cx16) { movzx_r9d_cx(); xchg(e, R9, RCX); jrcxz(e); }
    else      { e.emit8(0x67); jrcxz(e); }
    uint8_t* done = e.cur() - 1;
    if (cx16) xchg(e, R9, RCX);
    uint8_t* cond = nullptr;
    if (m == ZYDIS_MNEMONIC_LOOPE)  { jcc8(e, Cond::ne); cond = e.cur() - 1; }
    if (m == ZYDIS_MNEMONIC_LOOPNE) { jcc8(e, Cond::e);  cond = e.cur() - 1; }
    exit_to(taken_eip);
    bind(done);
    if (cx16) xchg(e, R9, RCX);
    if (cond) bind(cond);
    exit_to(fallthrough_eip);
}

// ---------------------------------------------------------------------------
// RET exit: save GP regs FIRST (preserving live EAX), then read return address
// from guest stack, write it directly to ctx->next_eip, restore EAX.  EAX is
// parked in ctx->next_eip across the load: a load the fault handler sends to
// an MMIO helper (a stack in the system region) writes its result to
// ctx->gp[EAX] too, so that slot no longer holds the guest's EAX after it.
// ---------------------------------------------------------------------------

void TraceBuilder::emit_ret_exit(Emitter& e, GuestContext* /*ctx*/,
                                  uint16_t extra_pop) {
    // Step 1: save all live guest GP regs (EAX = in-trace value, e.g. sum=55).
    emit_save_all_gp(e);

    x64::mov(e, x64::mem(x64::R13, CTX_NEXT_EIP), x64::EAX);   // park the guest's EAX

    // Step 2: R14D = ctx->esp (ESP was never in a host register; read from ctx).
    emit_load_esp_to_r14(e);

    // Step 3: fastmem load (padded to ≥5 bytes for CALL rel32 patching).
    emit_guest_access(e, GuestAccess{4, true, false});
    // EAX = [R12 + R14]  — return address from guest stack.
    uint32_t patch_start = (uint32_t)e.pos;
    emit_fastmem_op(e, GP_EAX, 32, true);
    emit_pad_to(e, patch_start, 5);
    e.add_mem_site(patch_start, (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, GuestAccess{4, true, false});

    // Step 4: ctx->esp += 4 + extra_pop.
    // For RET imm16, extra_pop is the immediate value (bytes to pop after
    // removing the return address, matching stdcall/thiscall conventions).
    emit_add_ctx_esp(e, 4 + extra_pop);

    // Step 6: ctx->next_eip = the return address; EAX and ctx->gp[EAX] get
    // the guest's EAX back from where it was parked.
    x64::mov(e, x64::R14d, x64::EAX);
    x64::mov(e, x64::EAX, x64::mem(x64::R13, CTX_NEXT_EIP));
    x64::mov(e, x64::mem(x64::R13, CTX_NEXT_EIP), x64::R14d);
    x64::mov(e, x64::mem(x64::R13, gp_offset(GP_EAX)), x64::EAX);

    emit_exit_dynamic(e);  // to the cache or the trampoline
}

