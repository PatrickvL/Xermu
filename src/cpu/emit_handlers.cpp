// Per-instruction emit handlers, called from TraceBuilder::build through the
// dispatch table (insn_dispatch.hpp).

#include "trace_builder.hpp"
#include "trace_emit.hpp"
#include "log.hpp"
#include "executor.hpp"
#include "insn_dispatch.hpp"
#include "jit_helpers.hpp"
#include <cstdio>
#include <cstring>

// ===========================================================================
// Emit handlers — free functions called via the dispatch table
// ===========================================================================

// Shared: emit inline fastmem dispatch for a reg/mem MOV-like instruction.
// `guest_enc` is the register encoding, `size_bits` the operand width,
// `is_load` true for load, false for store.
//
// Emits the fastmem instruction padded to ≥5 bytes with trailing NOPs.
// The VEH decodes the instruction bytes, selects a pre-generated helper,
// and patches the region with CALL rel32 + NOP fill on first MMIO fault.
static bool emit_fastmem_dispatch(Emitter& e, const ZydisDecodedOperand& mem_op,
                                   uint8_t guest_enc, unsigned size_bits,
                                   bool is_load, bool /*save_flags*/) {
    if (!emit_ea_to_r14(e, mem_op)) return false;
    emit_guest_access(e, GuestAccess{size_bits / 8, is_load, !is_load});

    uint32_t patch_start = (uint32_t)e.pos;
    emit_fastmem_op(e, guest_enc, size_bits, is_load);
    emit_pad_to(e, patch_start, 5);
    e.add_mem_site(patch_start, (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, GuestAccess{size_bits / 8, is_load, !is_load});
    return true;
}

// Shared: emit inline fastmem dispatch for MOV [mem], imm32
static bool emit_fastmem_dispatch_store_imm(Emitter& e,
                                             const ZydisDecodedOperand& mem_op,
                                             uint32_t imm, unsigned size_bits,
                                             bool /*save_flags*/) {
    if (!emit_ea_to_r14(e, mem_op)) return false;
    emit_guest_access(e, GuestAccess{size_bits / 8, false, true});

    uint32_t patch_start = (uint32_t)e.pos;
    if (size_bits == 32)      emit_fastmem_store_imm32(e, imm);
    else if (size_bits == 16) emit_fastmem_store_imm16(e, (uint16_t)imm);
    else                      emit_fastmem_store_imm8(e, (uint8_t)imm);
    emit_pad_to(e, patch_start, 5);
    e.add_mem_site(patch_start, (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, GuestAccess{size_bits / 8, false, true});
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_clean — verbatim copy with INC/DEC r32 re-encoding
// ---------------------------------------------------------------------------
bool emit_handler_clean(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* raw,
                        GuestContext* /*ctx*/, bool /*save_flags*/) {
    return emit_register_form(e, insn, ops, raw);
}

// ---------------------------------------------------------------------------
// emit_handler_lea — LEA has no memory access; re-encode to host form
// ---------------------------------------------------------------------------
bool emit_handler_lea(Emitter& e, const ZydisDecodedInstruction& insn,
                      const ZydisDecodedOperand* ops, const uint8_t* /*raw*/,
                      GuestContext* /*ctx*/, bool /*save_flags*/) {
    // LEA reg, [mem] — compute EA in R14, then MOV guest_reg, R14D
    if (insn.operand_count < 2) return false;
    if (ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER) return false;
    if (ops[1].type != ZYDIS_OPERAND_TYPE_MEMORY)   return false;

    // 32-bit destination, or 16-bit (LEA r16: the low word of the address).
    uint8_t dst_enc = 0;
    bool word = false;
    const ZydisRegister dst = ops[0].reg.value;
    if (dst >= ZYDIS_REGISTER_AX && dst <= ZYDIS_REGISTER_DI) {
        dst_enc = uint8_t(dst - ZYDIS_REGISTER_AX);
        word = true;
    } else if (!reg32_enc(dst, dst_enc)) {
        return false;
    }

    if (!emit_ea_to_r14(e, ops[1])) return false;

    if (word) {
        e.emit8(0x66);  // operand size: 16 bits
        if (dst_enc == GP_ESP)  // MOV word [R13 + gp(ESP)], R14W
            x64::mov(e, x64::mem(x64::R13, gp_offset(GP_ESP)), x64::R14d);
        else                    // MOV r16, R14W
            x64::mov(e, x64::Gpr{x64::Reg(dst_enc), false}, x64::R14d);
        return true;
    }

    // Special case: LEA ESP, [...] → store R14D to ctx->gp[GP_ESP]
    if (dst_enc == GP_ESP) {
        emit_store_r14_to_esp(e);
        return true;
    }

    x64::mov(e, x64::Gpr{x64::Reg(dst_enc), false}, x64::R14d);  // MOV dst, R14D
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_mov_mem — MOV r,[m] / MOV [m],r / MOV [m],imm / MOV CRn,r
// ---------------------------------------------------------------------------


static bool emit_alu_esp_reg(Emitter& e, const ZydisDecodedInstruction& insn,
                             const ZydisDecodedOperand* ops, const uint8_t* raw);

bool emit_handler_mov_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                          const ZydisDecodedOperand* ops, const uint8_t* raw,
                          GuestContext* /*ctx*/, bool save_flags) {
    // MOV to/from segment registers: treat as privileged (run loop handles them).
    for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
        if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            is_segment_register(ops[i].reg.value))
            return false;  // reject → caller emits StopReason::privileged or #UD
    }

    int mem_idx = -1;
    if (!TraceBuilder::has_mem_operand(ops, insn.operand_count, mem_idx)) {
        // reg-reg MOV: check for ESP involvement.
        // Guest ESP is NOT in a host register, so verbatim copy would read/write
        // host RSP.  Handle ESP cases via ctx->gp[GP_ESP] through R14.
        bool dst_esp = (insn.operand_count_visible >= 1 &&
                        ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                        ops[0].reg.value == ZYDIS_REGISTER_ESP);
        bool src_esp = (insn.operand_count_visible >= 2 &&
                        ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                        ops[1].reg.value == ZYDIS_REGISTER_ESP);
        // MOV SP, imm16 (B8+r, no ModRM): MOV R14W, imm16 on the loaded ESP.
        if (ops[0].reg.value == ZYDIS_REGISTER_SP && ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            const uint16_t imm = (uint16_t)ops[1].imm.value.u;
            emit_load_esp_to_r14(e);
            e.emit8(0x66); e.emit8(0x41); e.emit8(0xBE); e.emit8(uint8_t(imm)); e.emit8(uint8_t(imm >> 8));
            emit_store_r14_to_esp(e);
            return true;
        }
        // 16-bit SP: the general substitution (R14 stands in for ESP).
        for (int i = 0; i < 2 && i < (int)insn.operand_count_visible; ++i)
            if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER && ops[i].reg.value == ZYDIS_REGISTER_SP)
                return emit_alu_esp_reg(e, insn, ops, raw);
        // MOV ESP, imm32 → store immediate to ctx->gp[GP_ESP]
        if (dst_esp && insn.operand_count_visible >= 2 &&
            ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            uint32_t imm = (uint32_t)(int32_t)ops[1].imm.value.s;
            x64::mov_imm32(e, x64::mem(x64::R13, gp_offset(GP_ESP)), imm);
            return true;
        }
        if (dst_esp && !src_esp) {
            // MOV ESP, r32 → store source register to ctx->gp[GP_ESP]
            uint8_t src_enc = 0;
            if (!reg32_enc(ops[1].reg.value, src_enc)) return false;
            x64::mov(e, x64::mem(x64::R13, gp_offset(GP_ESP)), x64::Gpr{x64::Reg(src_enc), false});
            return true;
        }
        if (src_esp && !dst_esp) {
            // MOV r32, ESP → load ctx->gp[GP_ESP] into destination register
            uint8_t dst_enc = 0;
            if (!reg32_enc(ops[0].reg.value, dst_enc)) return false;
            x64::mov(e, x64::Gpr{x64::Reg(dst_enc), false}, x64::mem(x64::R13, gp_offset(GP_ESP)));
            return true;
        }
        if (dst_esp && src_esp) {
            return true; // MOV ESP, ESP → no-op
        }
        // No ESP involvement: verbatim copy
        e.copy(raw, insn.length);
        return true;
    }

    int other_idx = (mem_idx == 0) ? 1 : 0;
    bool is_load = (mem_idx != 0); // load = mem is source

    // MOV [m], imm
    if (ops[other_idx].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        uint32_t imm = (uint32_t)(int32_t)ops[other_idx].imm.value.s;
        return emit_fastmem_dispatch_store_imm(e, ops[mem_idx], imm,
                                                insn.operand_width, save_flags);
    }

    // MOV r, [m]  or  MOV [m], r
    if (ops[other_idx].type != ZYDIS_OPERAND_TYPE_REGISTER) return false;
    uint8_t guest_enc = 0;
    const bool high_byte = !guest_reg_enc(ops[other_idx].reg.value, guest_enc);
    const bool esp = !high_byte && guest_enc == GP_ESP;
    if (high_byte || esp) {
        // AH/CH/DH/BH, or ESP (not in a host register: R8D stands in for
        // it): the generic rewriter handles both, inline.
        if (high_byte && !names_high_byte_reg(insn, ops)) return false;
        const HighByteResolve resolve(e, insn, ops);
        if (!emit_ea_to_r14(e, ops[mem_idx])) return false;
        emit_guest_access(e, guest_access_of(ops[mem_idx]));
        if (esp && !is_load) emit_load_esp_to_r8(e);
        const int64_t site = emit_rewrite_mem_to_fastmem(e, insn, ops, raw, esp);
        if (site < 0) return false;
        if (esp && is_load) emit_store_r8_to_esp(e);
        e.add_mem_site((uint32_t)site);
        emit_guest_access_done(e, guest_access_of(ops[mem_idx]));
        return true;
    }

    return emit_fastmem_dispatch(e, ops[mem_idx], guest_enc,
                                  insn.operand_width, is_load, save_flags);
}

// ---------------------------------------------------------------------------
// emit_alu_esp_reg — Handle any reg-reg / reg-imm ALU instruction where one
// operand is ESP.  Since guest ESP is not in a host register, we load it from
// ctx into R14D, re-encode the instruction with R14D substituted for ESP,
// then store R14D back to ctx->gp[GP_ESP] if ESP was the destination.
//
// Covers: ADD/SUB/AND/OR/XOR/CMP/TEST ESP,imm; ADD/SUB ESP,r32; XCHG ESP,r32;
//         INC ESP; DEC ESP; NOT ESP; NEG ESP; etc.
//
// Strategy: scan the raw instruction bytes, find the ModRM byte, and replace
// the ESP encoding (4) with R14 encoding (6) + REX.B or REX.R.  R14 is our
// scratch register and no other JIT code uses it inside a trace body.
// ---------------------------------------------------------------------------
static bool emit_alu_esp_reg(Emitter& e,
                              const ZydisDecodedInstruction& insn,
                              const ZydisDecodedOperand* ops,
                              const uint8_t* raw) {
    // Determine if ESP is the destination (written) so we know to store back.
    bool esp_is_dst = false;
    for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
        if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            is_guest_sp(ops[i].reg.value) &&
            (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE))   // CMOVcc, SHLD: a conditional write
            esp_is_dst = true;
    }

    // Load guest ESP from ctx into R14D.
    emit_load_esp_to_r14(e);

    // MOVZX/MOVSX ESP/SP, AH..BH: a REX prefix (for R14) turns AH..BH into
    // SPL..DIL, so the byte is read from the register parked in ctx->scratch
    // (no flags change).
    if ((insn.mnemonic == ZYDIS_MNEMONIC_MOVZX || insn.mnemonic == ZYDIS_MNEMONIC_MOVSX) &&
        names_high_byte_reg(insn, ops)) {
        const uint8_t base = uint8_t(ops[1].reg.value - ZYDIS_REGISTER_AH);   // AH..BH: EAX..EBX
        x64::mov(e, x64::mem(x64::R13, offsetof(GuestContext, scratch)), x64::Gpr{x64::Reg(base), false});
        if (insn.operand_width == 16) e.emit8(0x66);
        // movzx/movsx r14(w), byte [r13 + scratch + 1]
        e.emit8(0x45); e.emit8(0x0F); e.emit8(insn.mnemonic == ZYDIS_MNEMONIC_MOVZX ? 0xB6 : 0xBE);
        e.emit8(0xB5); e.emit32(uint32_t(offsetof(GuestContext, scratch) + 1));
        emit_store_r14_to_esp(e);
        return true;
    }

    // Re-encode the instruction replacing ESP (encoding 4) with R14 (encoding 6).
    // For mod=11 instructions, the raw layout is:
    //   [prefixes...] [opcode bytes...] [ModRM] [SIB?] [disp?] [imm?]
    // We need to find the ModRM byte and patch it.
    // Also need to add REX bits for the R14 extended register.

    // Use Zydis raw info to locate the ModRM byte.
    // The ModRM byte offset is after prefixes + opcodes.
    // For short-form INC/DEC (0x40-0x47, 0x48-0x4F in 32-bit), there is no
    // ModRM — the register is in the opcode itself.

    if (insn.mnemonic == ZYDIS_MNEMONIC_INC &&
        ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
        is_guest_sp(ops[0].reg.value)) {
        if (ops[0].reg.value == ZYDIS_REGISTER_SP) e.emit8(0x66);  // INC R14W
        x64::inc(e, x64::R14d);
        emit_store_r14_to_esp(e);
        return true;
    }
    if (insn.mnemonic == ZYDIS_MNEMONIC_DEC &&
        ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
        is_guest_sp(ops[0].reg.value)) {
        if (ops[0].reg.value == ZYDIS_REGISTER_SP) e.emit8(0x66);  // DEC R14W
        x64::dec(e, x64::R14d);
        emit_store_r14_to_esp(e);
        return true;
    }

    // XCHG eAX, ESP/SP in its one-byte form (90+r, no ModRM): exchange
    // with R14 standing in for the stack pointer.
    if (insn.mnemonic == ZYDIS_MNEMONIC_XCHG && !insn.raw.modrm.offset) {
        const ZydisRegister other = is_guest_sp(ops[0].reg.value) ? ops[1].reg.value : ops[0].reg.value;
        uint8_t enc = 0;
        if (!guest_reg_enc(other, enc)) return false;
        if (insn.operand_width == 16) e.emit8(0x66);
        x64::xchg(e, x64::Gpr{x64::Reg(enc), false}, x64::R14d);
        emit_store_r14_to_esp(e);
        return true;
    }

    // For instructions with a ModRM byte (mod=11), we re-encode with R14.
    if (!insn.raw.modrm.offset) return false; // no ModRM → unsupported

    uint8_t modrm = raw[insn.raw.modrm.offset];
    uint8_t mod = (modrm >> 6) & 3;
    uint8_t reg = (modrm >> 3) & 7;
    uint8_t rm  = modrm & 7;

    if (mod != 3) return false; // not reg-reg form — shouldn't happen here

    // Substitute R14 (encoding 6 + REX bit) in whichever ModRM field holds
    // the guest SP, as Zydis reports it per operand: the reg field may also
    // be an opcode extension or another register class (MOVD xmm4, esp has
    // reg = 4 for XMM4).
    bool sp_in_reg = false, sp_in_rm = false;
    for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
        if (ops[i].type != ZYDIS_OPERAND_TYPE_REGISTER || !is_guest_sp(ops[i].reg.value)) continue;
        if (ops[i].encoding == ZYDIS_OPERAND_ENCODING_MODRM_REG) sp_in_reg = true;
        if (ops[i].encoding == ZYDIS_OPERAND_ENCODING_MODRM_RM)  sp_in_rm = true;
    }
    if (!sp_in_reg && !sp_in_rm) return false;

    uint8_t rex = 0x40; // base REX prefix (may not be needed if no extended regs)
    uint8_t new_reg = reg;
    uint8_t new_rm = rm;

    if (sp_in_rm) {
        new_rm = 6;     // R14 & 7
        rex |= 0x01;    // REX.B for extended rm
    }
    if (sp_in_reg) {
        new_reg = 6;    // R14 & 7
        rex |= 0x04;    // REX.R for extended reg
    }

    uint8_t new_modrm = uint8_t((3u << 6) | (new_reg << 3) | new_rm);

    // Re-emit the instruction: prefixes, REX, opcode(s), ModRM, immediates.
    // The raw bytes before modrm_off contain legacy prefixes + opcode byte(s).
    // REX must come after legacy prefixes but before the opcode.
    int modrm_off = (int)insn.raw.modrm.offset;

    // Determine where the opcode starts.  The opcode map tells us:
    //   DEFAULT: 1 opcode byte right before ModRM
    //   0F:      2 bytes (0x0F + opcode) right before ModRM
    //   0F38/3A: 3 bytes (0x0F + 0x38/0x3A + opcode) right before ModRM
    int opc_len = 1; // default
    if (insn.opcode_map == ZYDIS_OPCODE_MAP_0F)   opc_len = 2;
    if (insn.opcode_map == ZYDIS_OPCODE_MAP_0F38)  opc_len = 3;
    if (insn.opcode_map == ZYDIS_OPCODE_MAP_0F3A)  opc_len = 3;
    int opc_start = modrm_off - opc_len;

    // 1. Copy legacy prefix bytes (everything before the opcode).
    for (int i = 0; i < opc_start; ++i) {
        uint8_t b = raw[i];
        if (b >= 0x40 && b <= 0x4F) continue; // skip 32-bit REX-range bytes
        e.emit8(b);
    }
    // 2. Emit REX (only if we need extended registers)
    if (rex != 0x40) e.emit8(rex);
    // 3. Emit opcode byte(s)
    for (int i = opc_start; i < modrm_off; ++i)
        e.emit8(raw[i]);
    // 4. Emit the patched ModRM byte
    e.emit8(new_modrm);
    // 5. Copy everything after ModRM (SIB, displacement, immediates)
    for (int i = modrm_off + 1; i < (int)insn.length; ++i)
        e.emit8(raw[i]);

    if (esp_is_dst)
        emit_store_r14_to_esp(e);

    return true;
}

// ---------------------------------------------------------------------------
// Shared forms.  Guest ESP is not in a host register, so an instruction that
// names ESP/SP as a register operand is never copied as it is:
//   register-only form  ESP/SP replaced by R14 (emit_alu_esp_reg)
//   memory form         [R12+R14] addressing; ESP/SP in the ModRM reg field
//                       replaced by R8 (loaded before, stored back if written)
// ---------------------------------------------------------------------------
bool emit_register_form(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* raw) {
    for (int i = 0; i < (int)insn.operand_count_visible; ++i)
        if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER && is_guest_sp(ops[i].reg.value))
            return emit_alu_esp_reg(e, insn, ops, raw);
    return emit_clean_insn(e, insn, ops, raw);
}

bool emit_memory_form(Emitter& e, const ZydisDecodedInstruction& insn,
                      const ZydisDecodedOperand* ops, const uint8_t* raw, int mem_idx) {
    // The x87 state saves: no host pointers into the guest's image
    // (fpu_pointers_clear_helper; not faithful).
    if (insn.mnemonic == ZYDIS_MNEMONIC_FXSAVE || insn.mnemonic == ZYDIS_MNEMONIC_FNSAVE ||
        insn.mnemonic == ZYDIS_MNEMONIC_FNSTENV) {
        emit_save_all_gp(e);
        emit_ccall_arg0_ctx(e);
        emit_call_abs(e, reinterpret_cast<void*>(fpu_pointers_clear_helper));
        emit_load_all_gp(e);
    }
    // FXSAVE runs as the host's 64-bit form, which also stores XMM8-15
    // (bytes 288-415 of the image, reserved in the guest's 32-bit layout):
    // host values, left there by whatever host code ran last (device code
    // on the CPU thread, so XERMU_DEVICE_THREADS changed guest RAM).  They
    // are cleared first: the guest's image gets zeros there.  Whether a
    // Pentium III leaves those bytes alone instead is untested.
    //     xorps xmm8, xmm8 ... xorps xmm15, xmm15
    if (insn.mnemonic == ZYDIS_MNEMONIC_FXSAVE)
        for (uint8_t r = 0; r < 8; ++r) {
            e.emit8(0x45); e.emit8(0x0F); e.emit8(0x57); e.emit8(uint8_t(0xC0 | (r << 3) | r));
        }
    const HighByteResolve resolve(e, insn, ops);
    if (!emit_ea_to_r14(e, ops[mem_idx])) return false;
    emit_guest_access(e, guest_access_of(ops[mem_idx]));

    // ESP in the reg field (only where it names a register, not an opcode
    // extension: operands are scanned, not the raw field).
    bool esp_in_reg = false, esp_written = false;
    for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
        if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER && is_guest_sp(ops[i].reg.value)) {
            esp_in_reg = true;
            esp_written = (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0;
            break;
        }
    }
    if (esp_in_reg) emit_load_esp_to_r8(e);

    // No flag save around the instruction: it defines (or reads) the guest
    // flags itself, and every check and helper call around it preserves
    // them.
    const int64_t site = emit_rewrite_mem_to_fastmem(e, insn, ops, raw, esp_in_reg);
    if (site < 0) return false;
    // Fastmem: pad the [R12+R14] instruction to 5 bytes, so that its first
    // MMIO fault can patch it into a jump to a thunk that resolves the
    // access like handler mode (no fault per access afterwards).  Not with
    // R8 standing in for ESP (the thunk calls C) or the [RSI] form.
    const bool rmw = !e.mem_handlers && !esp_in_reg && !names_high_byte_reg(insn, ops);
    if (rmw) emit_pad_to(e, (uint32_t)site, 5);
    if (esp_written) emit_store_r8_to_esp(e);
    e.add_mem_site((uint32_t)site, rmw ? uint8_t(e.pos - site) : 0, rmw);
    // FXSAVE's MXCSR_MASK is the guest CPU's, not the host's: a Pentium III
    // has no DAZ (bit 6), 0000FFBFh (Emusyne hardware research, raddad772:
    // probe sy_mxcsr).  The store goes to the same [R12+R14] image, also in
    // the cold copy of a page-straddling save (emit_guest_access_done).
    //     mov dword [r12+r14+28], 0000FFBFh
    if (insn.mnemonic == ZYDIS_MNEMONIC_FXSAVE) {
        static constexpr uint32_t P3_MXCSR_MASK = 0xFFBF;
        static constexpr uint8_t FXSAVE_MXCSR_MASK_OFFSET = 28;
        for (uint8_t b : { uint8_t(0x43), uint8_t(0xC7), uint8_t(0x44), uint8_t(0x34), FXSAVE_MXCSR_MASK_OFFSET })
            e.emit8(b);
        e.emit32(P3_MXCSR_MASK);
    }
    emit_guest_access_done(e, guest_access_of(ops[mem_idx]));
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_alu_mem — ALU r,[m] / [m],r / [m],imm
// For instructions with no mem operand (reg-reg), falls back to clean copy.
// Memory forms use the generic rewriter to execute ALU on [R12+R14].
// ---------------------------------------------------------------------------
bool emit_handler_alu_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                          const ZydisDecodedOperand* ops, const uint8_t* raw,
                          GuestContext* /*ctx*/, bool /*save_flags*/) {
    int mem_idx = -1;
    if (!TraceBuilder::has_mem_operand(ops, insn.operand_count, mem_idx)) {
        // No mem operand → clean copy, unless ESP is involved.
        // Guest ESP is not in a host register; intercept ESP operands.
        bool has_esp = false;
        for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
            if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                is_guest_sp(ops[i].reg.value)) {
                has_esp = true;
                break;
            }
        }
        if (has_esp) {
            // Load guest ESP into R14, execute instruction with R14
            // substituted for ESP, then store R14 back if ESP was written.
            return emit_alu_esp_reg(e, insn, ops, raw);
        }
        // DIV/IDIV can raise #DE at runtime.  Record a mem_site so the VEH
        // can map the host fault address back to the guest EIP.
        bool is_div = (insn.mnemonic == ZYDIS_MNEMONIC_DIV ||
                       insn.mnemonic == ZYDIS_MNEMONIC_IDIV);
        uint32_t insn_start = (uint32_t)e.pos;
        emit_clean_insn(e, insn, ops, raw);
        if (is_div) e.add_mem_site(insn_start);
        return true;
    }

    return emit_memory_form(e, insn, ops, raw, mem_idx);
}

// ---------------------------------------------------------------------------
// emit_handler_flagmem — SETcc [mem] / CMOVcc r, [mem]
//
// These instructions READ EFLAGS *and* access memory.  The SUB/ADD RSP
// sequences in save_flags/restore_flags would clobber guest flags, so we
// must save/restore EFLAGS around the memory dispatch:
//
//   EA → R14
//   PUSHFQ                 ; save guest EFLAGS
//   <fastmem or slow path> ; memory access (may clobber flags)
//   POPFQ                  ; restore EFLAGS before SETcc/CMOVcc
//   <rewritten insn>
// ---------------------------------------------------------------------------
bool emit_handler_flagmem(Emitter& e, const ZydisDecodedInstruction& insn,
                          const ZydisDecodedOperand* ops, const uint8_t* raw,
                          GuestContext* /*ctx*/, bool /*save_flags*/) {
    int mem_idx = -1;
    if (!TraceBuilder::has_mem_operand(ops, insn.operand_count, mem_idx)) {
        return emit_register_form(e, insn, ops, raw);  // SETcc r8, CMOVcc r,r
    }

    return emit_memory_form(e, insn, ops, raw, mem_idx);
}

// ---------------------------------------------------------------------------
// emit_handler_enter — ENTER imm16, imm8 (create stack frame via C helper)
// ---------------------------------------------------------------------------
bool emit_handler_enter(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* /*raw*/,
                        GuestContext* /*ctx*/, bool /*save_flags*/) {
    // ops[0] = imm16 (allocation size), ops[1] = imm8 (nesting level)
    if (insn.operand_count_visible < 2) return false;
    uint32_t alloc_size = (uint32_t)(uint16_t)ops[0].imm.value.u;
    uint32_t nesting    = (uint32_t)(uint8_t)ops[1].imm.value.u;

    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_ccall_arg1_imm(e, alloc_size);
    emit_ccall_arg2_imm(e, nesting);
    emit_ccall_arg3_imm(e, insn.operand_width / 8);
    emit_call_abs_keep_flags(e, reinterpret_cast<void*>(enter_helper));
    emit_load_all_gp(e);
    emit_restore_kept_flags(e);
    emit_helper_fault_check(e);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_rdtsc — RDTSC: EDX:EAX from rdtsc_helper (flags unchanged).
// ---------------------------------------------------------------------------
bool emit_handler_rdtsc(Emitter& e, const ZydisDecodedInstruction& /*insn*/,
                        const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                        GuestContext* /*ctx*/, bool /*save_flags*/) {
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_ccall_arg1_imm(e, e.cyc_pre);                         // the time of this instruction
    emit_call_abs_keep_flags(e, reinterpret_cast<void*>(rdtsc_helper));  // sets ctx EAX, EDX
    emit_load_all_gp(e);
    emit_restore_kept_flags(e);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_xlatb — XLATB: AL = [EBX + zero_extend(AL)]
// The C helper reads the byte and merges it into the saved EAX.
// ---------------------------------------------------------------------------
bool emit_handler_xlatb(Emitter& e, const ZydisDecodedInstruction& /*insn*/,
                        const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                        GuestContext* /*ctx*/, bool /*save_flags*/) {
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_call_abs_keep_flags(e, reinterpret_cast<void*>(xlatb_helper));  // merges AL into ctx
    emit_load_all_gp(e);
    emit_restore_kept_flags(e);
    emit_helper_fault_check(e);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_test_mem — TEST r,[m] / [m],r  (read-only)
// Memory forms use the generic rewriter.
// ---------------------------------------------------------------------------
bool emit_handler_test_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                           const ZydisDecodedOperand* ops, const uint8_t* raw,
                           GuestContext* /*ctx*/, bool /*save_flags*/) {
    int mem_idx = -1;
    if (!TraceBuilder::has_mem_operand(ops, insn.operand_count, mem_idx))
        return emit_register_form(e, insn, ops, raw);
    return emit_memory_form(e, insn, ops, raw, mem_idx);
}

// PUSH imm32 (also the return address of a CALL).  ESP is updated after
// the store, so a #PF on the stack slot leaves it unchanged.
void emit_push_imm32(Emitter& e, uint32_t value) {
    emit_push_slot_to_r14(e);
    emit_guest_access(e, GuestAccess{4, false, true});
    uint32_t patch_start = (uint32_t)e.pos;
    emit_fastmem_store_imm32(e, value);
    emit_pad_to(e, patch_start, 5);
    e.add_mem_site(patch_start, (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, GuestAccess{4, false, true});
    emit_sub_ctx_esp(e, 4);
}

// ---------------------------------------------------------------------------
// emit_handler_push — PUSH r32 / PUSH imm (dispatch based on operand)
// ---------------------------------------------------------------------------
// A 16-bit stack form (operand-size prefix): fn(ctx, arg) moves ESP by 2.
// Rare in 32-bit code, so a helper call.
static void emit_stack16_call(Emitter& e, void* fn, uint32_t arg) {
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_ccall_arg1_imm(e, arg);
    emit_call_abs_keep_flags(e, fn);
    emit_load_all_gp(e);
    emit_restore_kept_flags(e);
    emit_helper_fault_check(e);
}

bool emit_handler_push(Emitter& e, const ZydisDecodedInstruction& insn,
                       const ZydisDecodedOperand* ops, const uint8_t* /*raw*/,
                       GuestContext* /*ctx*/, bool /*save_flags*/) {
    // PUSH imm16 / PUSH r16: a word, ESP - 2.
    if (insn.operand_width == 16 && ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        emit_stack16_call(e, reinterpret_cast<void*>(push16_helper),
                          (uint32_t)(uint16_t)ops[0].imm.value.u);
        return true;
    }
    if (insn.operand_width == 16 && ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        uint8_t reg = 0;
        if (!guest_reg_enc(ops[0].reg.value, reg)) return false;  // segment registers
        emit_stack16_call(e, reinterpret_cast<void*>(push16_reg_helper), reg);
        return true;
    }

    // PUSH imm8/imm32
    if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        emit_push_imm32(e, (uint32_t)(int32_t)ops[0].imm.value.s);
        return true;
    }

    // PUSH r32
    if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        uint8_t reg_enc = 0;
        if (!reg32_enc(ops[0].reg.value, reg_enc)) return false;

        // PUSH ESP special case: ESP is not in a host register, so the
        // generic fastmem_op path would incorrectly store host RSP.
        // Delegate to a C helper that reads/writes ctx->gp[GP_ESP].
        if (reg_enc == GP_ESP) {
            emit_save_all_gp(e);
            emit_ccall_arg0_ctx(e);
            emit_call_abs_keep_flags(e, reinterpret_cast<void*>(push_esp_helper));
            emit_load_all_gp(e);
            emit_restore_kept_flags(e);
            emit_helper_fault_check(e);
            return true;
        }

        emit_push_slot_to_r14(e);
        emit_guest_access(e, GuestAccess{4, false, true});

        uint32_t patch_start = (uint32_t)e.pos;
        emit_fastmem_op(e, reg_enc, 32, false);
        emit_pad_to(e, patch_start, 5);
        e.add_mem_site(patch_start, (uint8_t)(e.pos - patch_start));
        emit_guest_access_done(e, GuestAccess{4, false, true});
        emit_sub_ctx_esp(e, 4);
        return true;
    }

    // PUSH [mem]: load the operand, park it in ctx->scratch (the store's
    // translation may call C), then store it in the new stack slot.  A word
    // (operand-size prefix): ESP - 2.
    if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
        const uint8_t w = insn.operand_width == 16 ? 2 : 4;
        if (!emit_ea_to_r14(e, ops[0])) return false;
        emit_guest_access(e, GuestAccess{w, true, false});
        e.add_mem_site((uint32_t)e.pos);
        if (w == 2) e.emit8(0x66);
        x64::mov(e, x64::R8d, x64::mem(x64::R12, x64::R14, 1));
        x64::mov(e, x64::mem(x64::R13, offsetof(GuestContext, scratch)), x64::R8d);

        emit_push_slot_to_r14(e, w);
        emit_guest_access(e, GuestAccess{w, false, true});
        x64::mov(e, x64::R8d, x64::mem(x64::R13, offsetof(GuestContext, scratch)));
        e.add_mem_site((uint32_t)e.pos);
        if (w == 2) e.emit8(0x66);
        x64::mov(e, x64::mem(x64::R12, x64::R14, 1), x64::R8d);
        emit_guest_access_done(e, GuestAccess{w, false, true});
        emit_sub_ctx_esp(e, w);
        return true;
    }

    return false;
}

// ---------------------------------------------------------------------------
// emit_handler_pop — POP r32
// ---------------------------------------------------------------------------
bool emit_handler_pop(Emitter& e, const ZydisDecodedInstruction& insn,
                      const ZydisDecodedOperand* ops, const uint8_t* /*raw*/,
                      GuestContext* /*ctx*/, bool /*save_flags*/) {
    // POP r16: a word into the low half, ESP + 2.
    if (insn.operand_width == 16 && ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        uint8_t reg = 0;
        if (!guest_reg_enc(ops[0].reg.value, reg)) return false;  // segment registers
        emit_stack16_call(e, reinterpret_cast<void*>(pop16_reg_helper), reg);
        return true;
    }
    // POP r32
    if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        uint8_t reg_enc = 0;
        if (!reg32_enc(ops[0].reg.value, reg_enc)) return false;

        // POP ESP special case: ESP is not in a host register, so the
        // generic fastmem_op path would incorrectly load into host RSP.
        // On real x86, POP ESP sets ESP = [old ESP] (the +4 is overwritten).
        if (reg_enc == GP_ESP) {
            emit_save_all_gp(e);
            emit_ccall_arg0_ctx(e);
            emit_call_abs_keep_flags(e, reinterpret_cast<void*>(pop_esp_helper));
            emit_load_all_gp(e);
            emit_restore_kept_flags(e);
            emit_helper_fault_check(e);
            return true;
        }

        emit_load_esp_to_r14(e);
        emit_guest_access(e, GuestAccess{4, true, false});

        uint32_t patch_start = (uint32_t)e.pos;
        emit_fastmem_op(e, reg_enc, 32, true);
        emit_pad_to(e, patch_start, 5);
        e.add_mem_site(patch_start, (uint8_t)(e.pos - patch_start));
        emit_guest_access_done(e, GuestAccess{4, true, false});
        emit_add_ctx_esp(e, 4);
        return true;
    }

    // POP [mem]: load [ESP] and park it in ctx->scratch; the destination
    // address is computed with ESP already incremented (as on hardware), but
    // ESP is only committed after the store, so a #PF leaves it unchanged.
    // A word (operand-size prefix): ESP + 2.
    if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
        const uint8_t w = insn.operand_width == 16 ? 2 : 4;
        emit_load_esp_to_r14(e);
        emit_guest_access(e, GuestAccess{w, true, false});
        e.add_mem_site((uint32_t)e.pos);
        if (w == 2) e.emit8(0x66);
        x64::mov(e, x64::R8d, x64::mem(x64::R12, x64::R14, 1));
        x64::mov(e, x64::mem(x64::R13, offsetof(GuestContext, scratch)), x64::R8d);

        const bool esp_based = ops[0].mem.base == ZYDIS_REGISTER_ESP;
        if (esp_based) emit_add_ctx_esp(e, w);
        const bool ea_ok = emit_ea_to_r14(e, ops[0]);
        if (esp_based) emit_sub_ctx_esp(e, w);
        if (!ea_ok) return false;
        emit_guest_access(e, GuestAccess{w, false, true});
        x64::mov(e, x64::R8d, x64::mem(x64::R13, offsetof(GuestContext, scratch)));
        e.add_mem_site((uint32_t)e.pos);
        if (w == 2) e.emit8(0x66);
        x64::mov(e, x64::mem(x64::R12, x64::R14, 1), x64::R8d);
        emit_guest_access_done(e, GuestAccess{w, false, true});
        emit_add_ctx_esp(e, w);
        return true;
    }

    return false;
}

// ---------------------------------------------------------------------------
// emit_handler_push_imm — PUSH imm routes through the general PUSH handler.
// ---------------------------------------------------------------------------
bool emit_handler_push_imm(Emitter& e, const ZydisDecodedInstruction& insn,
                           const ZydisDecodedOperand* ops, const uint8_t* raw,
                           GuestContext* ctx, bool save_flags) {
    return emit_handler_push(e, insn, ops, raw, ctx, save_flags);
}

// ---------------------------------------------------------------------------
// emit_handler_pushad — PUSHAD / PUSHA: push all 8 GP regs (PUSHA: their words) onto guest stack.
// ---------------------------------------------------------------------------
bool emit_handler_pushad(Emitter& e, const ZydisDecodedInstruction& insn,
                         const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                         GuestContext* /*ctx*/, bool /*save_flags*/) {
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_ccall_arg1_imm(e, insn.operand_width / 8);
    emit_call_abs_keep_flags(e, reinterpret_cast<void*>(pushad_helper));
    emit_load_all_gp(e);
    emit_restore_kept_flags(e);
    emit_helper_fault_check(e);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_popad — POPAD / POPA: pop all 8 GP regs (POPA: their words) from guest stack (skip ESP).
// ---------------------------------------------------------------------------
bool emit_handler_popad(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                        GuestContext* /*ctx*/, bool /*save_flags*/) {
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_ccall_arg1_imm(e, insn.operand_width / 8);
    emit_call_abs_keep_flags(e, reinterpret_cast<void*>(popad_helper));
    emit_load_all_gp(e);
    emit_restore_kept_flags(e);
    emit_helper_fault_check(e);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_leave — LEAVE = MOV ESP, EBP; POP EBP
// ---------------------------------------------------------------------------
bool emit_handler_leave(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                        GuestContext* /*ctx*/, bool /*save_flags*/) {
    // Step 1: ctx->gp[ESP] = EBP (host EBP register, which is guest EBP)
    x64::mov(e, x64::mem(x64::R13, gp_offset(GP_ESP)), x64::EBP);
    // LEAVE with the operand-size prefix: POP BP (a word, ESP + 2).
    if (insn.operand_width == 16) {
        emit_stack16_call(e, reinterpret_cast<void*>(pop16_reg_helper), GP_EBP);
        return true;
    }

    // Step 2: POP EBP — read dword from [ESP], write to EBP, ESP += 4
    emit_load_esp_to_r14(e);
    emit_guest_access(e, GuestAccess{4, true, false});

    uint32_t patch_start = (uint32_t)e.pos;
    emit_fastmem_op(e, GP_EBP, 32, true);
    emit_pad_to(e, patch_start, 5);
    e.add_mem_site(patch_start, (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, GuestAccess{4, true, false});
    emit_add_ctx_esp(e, 4);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_pushfd — PUSHFD: push EFLAGS onto guest stack.
//
// 1. Capture host EFLAGS into R14 (PUSHFQ + POP R14).
// 2. Save all GP registers, call pushfd_helper(ctx, R14D), restore GP.
// 3. The helper decrements guest ESP and stores EFLAGS at [fastmem+ESP].
//
// PUSHFD is read-only w.r.t. EFLAGS, so the save_flags wrapper preserves
// them for subsequent instructions.
// ---------------------------------------------------------------------------
bool emit_handler_pushfd(Emitter& e, const ZydisDecodedInstruction& insn,
                         const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                         GuestContext* /*ctx*/, bool /*save_flags*/) {
    // PUSHFW (66 9C) pushes a word: ESP - 2.
    const bool word = insn.mnemonic == ZYDIS_MNEMONIC_PUSHF;
    // Capture EFLAGS → R14D
    x64::pushfq(e);
    x64::pop(e, x64::R14);


    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);             // arg0 = ctx
    emit_ccall_arg1_pa(e);              // arg1 = R14D (captured EFLAGS)
    emit_call_abs_flags_dead(e, word ? reinterpret_cast<void*>(pushfw_helper)
                          : reinterpret_cast<void*>(pushfd_helper));
    emit_load_all_gp(e);

    emit_restore_kept_flags(e);
    emit_helper_fault_check(e);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_popfd — POPFD: pop EFLAGS from guest stack.
//
// 1. Save all GP, call popfd_helper(ctx) → returns EFLAGS in EAX.
// 2. PUSH RAX + POPFQ to set host EFLAGS from returned value.
// 3. Restore all GP registers (MOV does not affect EFLAGS).
//
// POPFD DEFINES new EFLAGS, so save_flags from a prior instruction is moot —
// we still wrap to protect the call sequence, but the final POPFQ sets the
// new flag state.
// ---------------------------------------------------------------------------
//
// IF set (0 -> 1) with an IRQ waiting (popfd_helper sets ctx->irq_window):
// the trace ends after the POPFD, at the next instruction, and the run loop
// delivers the interrupt there.  Otherwise one compare and a taken branch.
bool emit_handler_popfd(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                        GuestContext* /*ctx*/, bool /*save_flags*/) {
    // POPFW (66 9D) pops a word (ESP + 2) and keeps the high word of EFLAGS.
    if (insn.mnemonic == ZYDIS_MNEMONIC_POPF) {
        x64::pushfq(e);
        x64::pop(e, x64::R14);          // the current flags
        emit_save_all_gp(e);
        emit_ccall_arg0_ctx(e);
        emit_ccall_arg1_pa(e);          // arg1 = R14D
        emit_call_abs(e, reinterpret_cast<void*>(popfw_helper));
    } else {
        emit_save_all_gp(e);
        emit_ccall_arg0_ctx(e);         // arg0 = ctx
        emit_call_abs(e, reinterpret_cast<void*>(popfd_helper));
    }
    x64::mov(e, x64::R14d, x64::EAX);  // the popped EFLAGS
    emit_load_all_gp(e);               // MOVs don't touch flags
    emit_helper_fault_check(e);
    // The host flags are scratch until the POPFQ below.
    const int32_t window = (int32_t)offsetof(GuestContext, irq_window);
    x64::cmp_byte(e, x64::mem(x64::R13, window), 0);
    x64::jcc8(e, x64::Cond::e);
    uint8_t* stay = e.cur() - 1;
    x64::mov_imm8(e, x64::mem(x64::R13, window), 0);
    x64::push(e, x64::R14);
    x64::popfq(e);                      // the guest's new flags
    emit_save_all_gp(e);                // the trace epilog (flag-neutral MOVs)
    emit_write_next_eip_imm(e, e.fault_eip + insn.length);
    emit_charge_cycles(e, e.cyc_exit);
    x64::ret(e);
    *stay = uint8_t(e.cur() - stay - 1);
    x64::push(e, x64::R14);
    x64::popfq(e);                      // sets host EFLAGS
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_string — MOVS/STOS/LODS/CMPS/SCAS (± REP/REPE/REPNE).
//
// 1. Capture host EFLAGS → R14 (for DF direction bit).
// 2. Save GP, call the appropriate C helper(ctx, eflags, elem_size, rep_mode).
// 3. CMPS/SCAS: helper returns new EFLAGS in EAX → save to R14.
//    MOVS/STOS/LODS: helper returns input EFLAGS unchanged → R14 is still good.
// 4. Load GP (ESI/EDI/ECX updated by helper), PUSH R14 + POPFQ to set flags.
// ---------------------------------------------------------------------------
bool emit_handler_string(Emitter& e, const ZydisDecodedInstruction& insn,
                         const ZydisDecodedOperand* ops, const uint8_t* raw,
                         GuestContext* ctx, bool save_flags) {
    // Zydis names the SSE2 scalar MOVSD/CMPSD (F2 0F 10/11/C2) like the
    // string instructions; string instructions are one-byte opcodes.
    if (insn.opcode_map != ZYDIS_OPCODE_MAP_DEFAULT)
        return emit_handler_fpu_mem(e, insn, ops, raw, ctx, save_flags);
    uint32_t elem_size;
    const void* helper;

    switch (insn.mnemonic) {
    case ZYDIS_MNEMONIC_MOVSB: elem_size = 1; helper = (const void*)string_movs_helper; break;
    case ZYDIS_MNEMONIC_MOVSW: elem_size = 2; helper = (const void*)string_movs_helper; break;
    case ZYDIS_MNEMONIC_MOVSD: elem_size = 4; helper = (const void*)string_movs_helper; break;
    case ZYDIS_MNEMONIC_STOSB: elem_size = 1; helper = (const void*)string_stos_helper; break;
    case ZYDIS_MNEMONIC_STOSW: elem_size = 2; helper = (const void*)string_stos_helper; break;
    case ZYDIS_MNEMONIC_STOSD: elem_size = 4; helper = (const void*)string_stos_helper; break;
    case ZYDIS_MNEMONIC_LODSB: elem_size = 1; helper = (const void*)string_lods_helper; break;
    case ZYDIS_MNEMONIC_LODSW: elem_size = 2; helper = (const void*)string_lods_helper; break;
    case ZYDIS_MNEMONIC_LODSD: elem_size = 4; helper = (const void*)string_lods_helper; break;
    case ZYDIS_MNEMONIC_CMPSB: elem_size = 1; helper = (const void*)string_cmps_helper; break;
    case ZYDIS_MNEMONIC_CMPSW: elem_size = 2; helper = (const void*)string_cmps_helper; break;
    case ZYDIS_MNEMONIC_CMPSD: elem_size = 4; helper = (const void*)string_cmps_helper; break;
    case ZYDIS_MNEMONIC_SCASB: elem_size = 1; helper = (const void*)string_scas_helper; break;
    case ZYDIS_MNEMONIC_SCASW: elem_size = 2; helper = (const void*)string_scas_helper; break;
    case ZYDIS_MNEMONIC_SCASD: elem_size = 4; helper = (const void*)string_scas_helper; break;
    default: return false;
    }

    // Determine REP mode from instruction attributes
    uint32_t rep_mode = 0;
    if (insn.attributes & ZYDIS_ATTRIB_HAS_REP)   rep_mode = 1;
    if (insn.attributes & ZYDIS_ATTRIB_HAS_REPE)  rep_mode = 1;
    if (insn.attributes & ZYDIS_ATTRIB_HAS_REPNE) rep_mode = 2;

    // A REP prefix with ECX = 0 runs no iteration and changes nothing
    // (registers, flags, memory): skip the helper call.  Compilers emit
    // such tails all the time (memcpy's REP MOVSB of the 0-3 bytes left).
    // JECXZ is flag-neutral; guest ECX lives in host ECX.
    uint8_t* skip = nullptr;
    if (rep_mode != 0) {
        e.emit8(0x67); x64::jrcxz(e, 2);   // JECXZ → the JMP rel32 to the end
        e.emit8(0xEB); e.emit8(5);         // JMP rel8, ECX != 0: over it
        skip = emit_jmp32(e);
    }

    // Capture EFLAGS (need DF for direction)
    x64::pushfq(e);
    x64::pop(e, x64::R14);

    // Save GP to ctx
    emit_save_all_gp(e);

    // Call helper(ctx, eflags, elem_size, rep_mode)
    emit_ccall_arg0_ctx(e);
    emit_ccall_arg1_pa(e);              // arg1 = R14D (captured EFLAGS)
    emit_ccall_arg2_imm(e, elem_size);
    emit_ccall_arg3_imm(e, rep_mode);
    emit_call_abs_flags_dead(e, helper);   // the flags are set from R14 below

    // All helpers return EFLAGS in EAX; save before load_all_gp clobbers EAX
    x64::mov(e, x64::R14d, x64::EAX);

    // Load updated GP (ESI/EDI/ECX/EAX modified by helper), then the guest
    // flags (original or new comparison result), before the fault check
    // may leave the trace.
    emit_load_all_gp(e);
    emit_set_flags_from_r14(e);
    emit_helper_fault_check(e);  // REP: the iterations done so far stay done

    if (skip) emit_patch_rel32(e, skip);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_movzx_mem — MOVZX r32, [m] (byte/word source)
// ---------------------------------------------------------------------------
bool emit_handler_movzx_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                            const ZydisDecodedOperand* ops, const uint8_t* raw,
                            GuestContext* /*ctx*/, bool /*save_flags*/) {
    if (insn.operand_count < 2) return false;
    if (ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER) return false;

    if (ops[1].type != ZYDIS_OPERAND_TYPE_MEMORY)
        return emit_register_form(e, insn, ops, raw);

    uint8_t dst_enc = 0;
    if (!reg32_enc(ops[0].reg.value, dst_enc)) {
        // 16-bit dest (MOVZX AX, BYTE/WORD [mem]): the 66-prefixed host
        // form writes only the low 16 bits, exactly as on x86-32.
        if (!guest_reg_enc(ops[0].reg.value, dst_enc)) return false;
        if (dst_enc == GP_ESP) return emit_memory_form(e, insn, ops, raw, 1);   // SP: R8 stands in
        if (!emit_ea_to_r14(e, ops[1])) return false;
        emit_guest_access(e, guest_access_of(ops[1]));
        uint32_t patch_start = (uint32_t)e.pos;
        emit_fastmem_movzx(e, dst_enc, ops[1].size, /*esp_in_r8=*/false, /*dst16=*/true);
        emit_pad_to(e, patch_start, 5);
        e.add_mem_site(patch_start, (uint8_t)(e.pos - patch_start));
        emit_guest_access_done(e, guest_access_of(ops[1]));
        return true;
    }

    unsigned src_bits = ops[1].size; // 8 or 16
    bool esp_dst = (dst_enc == GP_ESP);

    if (!emit_ea_to_r14(e, ops[1])) return false;
    emit_guest_access(e, guest_access_of(ops[1]));

    // Patchable region covers both MOVZX and the optional store_r8_to_esp.
    // When esp_dst=true the helper writes to ctx->gp[ESP] directly, so
    // the trailing store_r8_to_esp must be NOP'd by the VEH patch.
    uint32_t patch_start = (uint32_t)e.pos;
    emit_fastmem_movzx(e, dst_enc, src_bits, esp_dst);
    if (esp_dst) emit_store_r8_to_esp(e);
    emit_pad_to(e, patch_start, 5);
    e.add_mem_site(patch_start, (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, guest_access_of(ops[1]));
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_movsx_mem — MOVSX r32, [m] (byte/word source)
// ---------------------------------------------------------------------------
bool emit_handler_movsx_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                            const ZydisDecodedOperand* ops, const uint8_t* raw,
                            GuestContext* /*ctx*/, bool /*save_flags*/) {
    if (insn.operand_count < 2) return false;
    if (ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER) return false;

    if (ops[1].type != ZYDIS_OPERAND_TYPE_MEMORY)
        return emit_register_form(e, insn, ops, raw);

    uint8_t dst_enc = 0;
    if (!reg32_enc(ops[0].reg.value, dst_enc)) {
        // 16-bit dest (MOVSX AX, BYTE/WORD [mem]): 66-prefixed host form.
        if (!guest_reg_enc(ops[0].reg.value, dst_enc)) return false;
        if (dst_enc == GP_ESP) return emit_memory_form(e, insn, ops, raw, 1);   // SP: R8 stands in
        if (!emit_ea_to_r14(e, ops[1])) return false;
        emit_guest_access(e, guest_access_of(ops[1]));
        uint32_t patch_start = (uint32_t)e.pos;
        emit_fastmem_movsx(e, dst_enc, ops[1].size, /*esp_in_r8=*/false, /*dst16=*/true);
        emit_pad_to(e, patch_start, 5);
        e.add_mem_site(patch_start, (uint8_t)(e.pos - patch_start));
        emit_guest_access_done(e, guest_access_of(ops[1]));
        return true;
    }

    unsigned src_bits = ops[1].size; // 8 or 16
    bool esp_dst = (dst_enc == GP_ESP);

    if (!emit_ea_to_r14(e, ops[1])) return false;
    emit_guest_access(e, guest_access_of(ops[1]));

    // Patchable region covers MOVSX + optional store_r8_to_esp.
    uint32_t patch_start = (uint32_t)e.pos;
    emit_fastmem_movsx(e, dst_enc, src_bits, esp_dst);
    if (esp_dst) emit_store_r8_to_esp(e);
    emit_pad_to(e, patch_start, 5);
    e.add_mem_site(patch_start, (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, guest_access_of(ops[1]));
    return true;
}

// ---------------------------------------------------------------------------
// MASKMOVQ mm, mm: a byte-masked store to the implicit DS:[EDI] (a hidden
// operand, so the ModRM rewrite has nothing to rewrite).  The host form
// addresses [RDI]: the guest EDI is parked in R11 around it, as the AH..BH
// forms park ESI (emit_rewrite_mem_to_fastmem), and the address resolves as
// theirs do (HighByteResolve: MMIO to the bounce buffer, no fault per
// access).  The access reads too, so that a bounced qword keeps the bytes
// the mask leaves alone.
// ---------------------------------------------------------------------------
static bool emit_maskmovq(Emitter& e, const ZydisDecodedInstruction& insn,
                          const ZydisDecodedOperand& mem_op, const uint8_t* raw) {
    if (insn.address_width != 32) return false;
    GuestAccess a = guest_access_of(mem_op);
    a.read = true;
    const bool was = e.mem_handlers;
    if (!was) { e.mem_handlers = true; e.resolve_mmio_only = true; }
    const bool ok = emit_ea_to_r14(e, mem_op);
    if (ok) {
        emit_guest_access(e, a);
        x64::mov(e, x64::R11, x64::RDI);
        x64::lea(e, x64::RDI, x64::mem(x64::R12, x64::R14, 1));
        const uint32_t site = (uint32_t)e.pos;
        e.emit8(0x0F); e.emit8(0xF7); e.emit8(raw[insn.length - 1]);   // ModRM: mod=11
        x64::mov(e, x64::RDI, x64::R11);
        e.add_mem_site(site);
        emit_guest_access_done(e, a);
    }
    e.mem_handlers = was;
    e.resolve_mmio_only = false;
    return ok;
}

// ---------------------------------------------------------------------------
// emit_handler_fpu_mem — x87 instructions with memory operand forms.
// Register-only forms (FADD ST(i),ST(0) etc.) are verbatim-copied.
// Memory forms use the generic rewriter to access [R12+R14].
// ---------------------------------------------------------------------------
bool emit_handler_fpu_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                          const ZydisDecodedOperand* ops, const uint8_t* raw,
                          GuestContext* /*ctx*/, bool /*save_flags*/) {
    // Check if this instance actually has a memory operand.
    int mem_idx = -1;
    if (!TraceBuilder::has_mem_operand(ops, insn.operand_count, mem_idx))
        return emit_register_form(e, insn, ops, raw);
    if (insn.mnemonic == ZYDIS_MNEMONIC_MASKMOVQ)
        return emit_maskmovq(e, insn, ops[mem_idx], raw);
    // Also used for unclassified memory instructions (CMPXCHG8B, BT [m],
    // SHLD [m], ...).  MMIO through these is emulated by the fault handler.
    return emit_memory_form(e, insn, ops, raw, mem_idx);
}

