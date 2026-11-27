#include "trace_builder.hpp"
#include "log.hpp"
#include "executor.hpp"
#include "insn_dispatch.hpp"
#include "jit_helpers.hpp"
#include <cstdio>
#include <cstring>


// ---------------------------------------------------------------------------
// TraceBuilder
// ---------------------------------------------------------------------------

TraceBuilder::TraceBuilder() {
    ZydisDecoderInit(&decoder_,
                     ZYDIS_MACHINE_MODE_LEGACY_32,
                     ZYDIS_STACK_WIDTH_32);
    init_mnemonic_table();
}

// ---------------------------------------------------------------------------
// Static helpers â€” defined as class members to match the .hpp declarations
// ---------------------------------------------------------------------------

bool TraceBuilder::has_mem_operand(const ZydisDecodedOperand* ops,
                                    uint8_t count, int& mem_idx) {
    for (int i = 0; i < (int)count; ++i) {
        if (ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            mem_idx = i;
            return true;
        }
    }
    return false;
}

uint8_t TraceBuilder::jcc_short_opcode(ZydisMnemonic m) {
    switch (m) {
        case ZYDIS_MNEMONIC_JO:    return 0x70;
        case ZYDIS_MNEMONIC_JNO:   return 0x71;
        case ZYDIS_MNEMONIC_JB:    return 0x72;
        case ZYDIS_MNEMONIC_JNB:   return 0x73;
        case ZYDIS_MNEMONIC_JZ:    return 0x74;
        case ZYDIS_MNEMONIC_JNZ:   return 0x75;
        case ZYDIS_MNEMONIC_JBE:   return 0x76;
        case ZYDIS_MNEMONIC_JNBE:  return 0x77;
        case ZYDIS_MNEMONIC_JS:    return 0x78;
        case ZYDIS_MNEMONIC_JNS:   return 0x79;
        case ZYDIS_MNEMONIC_JP:    return 0x7A;
        case ZYDIS_MNEMONIC_JNP:   return 0x7B;
        case ZYDIS_MNEMONIC_JL:    return 0x7C;
        case ZYDIS_MNEMONIC_JNL:   return 0x7D;
        case ZYDIS_MNEMONIC_JLE:   return 0x7E;
        case ZYDIS_MNEMONIC_JNLE:  return 0x7F;
        default:                    return 0;
    }
}

// ===========================================================================
// Emit handlers â€” free functions called via the dispatch table
// ===========================================================================

// Shared: emit inline fastmem dispatch for a reg/mem MOV-like instruction.
// `guest_enc` is the register encoding, `size_bits` the operand width,
// `is_load` true for load, false for store.
//
// Emits the fastmem instruction padded to â‰¥5 bytes with trailing NOPs.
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
    e.add_mem_site(patch_start, e.fault_eip,
                   (uint8_t)(e.pos - patch_start));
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
    e.add_mem_site(patch_start, e.fault_eip,
                   (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, GuestAccess{size_bits / 8, false, true});
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_clean â€” verbatim copy with INC/DEC r32 re-encoding
// ---------------------------------------------------------------------------
bool emit_handler_clean(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* raw,
                        GuestContext* /*ctx*/, bool /*save_flags*/) {
    return emit_clean_insn(e, insn, ops, raw);
}

// ---------------------------------------------------------------------------
// emit_handler_lea â€” LEA has no memory access; re-encode to host form
// ---------------------------------------------------------------------------
bool emit_handler_lea(Emitter& e, const ZydisDecodedInstruction& insn,
                      const ZydisDecodedOperand* ops, const uint8_t* /*raw*/,
                      GuestContext* /*ctx*/, bool /*save_flags*/) {
    // LEA reg, [mem] â€” compute EA in R14, then MOV guest_reg, R14D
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
// emit_handler_mov_mem â€” MOV r,[m] / MOV [m],r / MOV [m],imm / MOV CRn,r
// ---------------------------------------------------------------------------

static bool is_control_register(ZydisRegister r) {
    return r >= ZYDIS_REGISTER_CR0 && r <= ZYDIS_REGISTER_CR15;
}

static bool is_debug_register(ZydisRegister r) {
    return r >= ZYDIS_REGISTER_DR0 && r <= ZYDIS_REGISTER_DR15;
}

static bool is_segment_register(ZydisRegister r) {
    return r == ZYDIS_REGISTER_ES || r == ZYDIS_REGISTER_CS ||
           r == ZYDIS_REGISTER_SS || r == ZYDIS_REGISTER_DS ||
           r == ZYDIS_REGISTER_FS || r == ZYDIS_REGISTER_GS;
}

bool emit_handler_mov_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                          const ZydisDecodedOperand* ops, const uint8_t* raw,
                          GuestContext* /*ctx*/, bool save_flags) {
    // MOV to/from segment registers: treat as privileged (run loop handles them).
    for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
        if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            is_segment_register(ops[i].reg.value))
            return false;  // reject â†’ caller emits StopReason::privileged or #UD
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
        // MOV ESP, imm32 â†’ store immediate to ctx->gp[GP_ESP]
        if (dst_esp && insn.operand_count_visible >= 2 &&
            ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
            uint32_t imm = (uint32_t)(int32_t)ops[1].imm.value.s;
            // MOV DWORD [R13+16], imm32: REX.B=0x41, C7, mod=01 /0 rm=5(R13), disp8, imm32
            e.emit8(0x41); e.emit8(0xC7);
            e.emit8(uint8_t(0x40u | (0u << 3) | 5u));
            e.emit8(gp_offset(GP_ESP));
            e.emit32(imm);
            return true;
        }
        if (dst_esp && !src_esp) {
            // MOV ESP, r32 â†’ store source register to ctx->gp[GP_ESP]
            uint8_t src_enc = 0;
            if (!reg32_enc(ops[1].reg.value, src_enc)) return false;
            // MOV [R13+16], src_reg:  REX.B=0x41, 0x89, mod=01 reg=src rm=5(R13), disp8=16
            e.emit8(0x41); e.emit8(0x89);
            e.emit8(uint8_t(0x40u | (src_enc << 3) | 5u));
            e.emit8(gp_offset(GP_ESP));
            return true;
        }
        if (src_esp && !dst_esp) {
            // MOV r32, ESP â†’ load ctx->gp[GP_ESP] into destination register
            uint8_t dst_enc = 0;
            if (!reg32_enc(ops[0].reg.value, dst_enc)) return false;
            // MOV dst_reg, [R13+16]:  REX.B=0x41, 0x8B, mod=01 reg=dst rm=5(R13), disp8=16
            e.emit8(0x41); e.emit8(0x8B);
            e.emit8(uint8_t(0x40u | (dst_enc << 3) | 5u));
            e.emit8(gp_offset(GP_ESP));
            return true;
        }
        if (dst_esp && src_esp) {
            return true; // MOV ESP, ESP â†’ no-op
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
        if (!emit_ea_to_r14(e, ops[mem_idx])) return false;
        emit_guest_access(e, guest_access_of(ops[mem_idx]));
        if (esp && !is_load) emit_load_esp_to_r8(e);
        const int64_t site = emit_rewrite_mem_to_fastmem(e, insn, ops, raw, esp);
        if (site < 0) return false;
        if (esp && is_load) emit_store_r8_to_esp(e);
        e.add_mem_site((uint32_t)site, e.fault_eip);
        emit_guest_access_done(e, guest_access_of(ops[mem_idx]));
        return true;
    }

    return emit_fastmem_dispatch(e, ops[mem_idx], guest_enc,
                                  insn.operand_width, is_load, save_flags);
}

// ---------------------------------------------------------------------------
// emit_alu_esp_reg â€” Handle any reg-reg / reg-imm ALU instruction where one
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
            ops[i].reg.value == ZYDIS_REGISTER_ESP &&
            (ops[i].actions & ZYDIS_OPERAND_ACTION_WRITE))
            esp_is_dst = true;
    }

    // Load guest ESP from ctx into R14D.
    emit_load_esp_to_r14(e);

    // Re-encode the instruction replacing ESP (encoding 4) with R14 (encoding 6).
    // For mod=11 instructions, the raw layout is:
    //   [prefixes...] [opcode bytes...] [ModRM] [SIB?] [disp?] [imm?]
    // We need to find the ModRM byte and patch it.
    // Also need to add REX bits for the R14 extended register.

    // Use Zydis raw info to locate the ModRM byte.
    // The ModRM byte offset is after prefixes + opcodes.
    // For short-form INC/DEC (0x40-0x47, 0x48-0x4F in 32-bit), there is no
    // ModRM â€” the register is in the opcode itself.

    if (insn.mnemonic == ZYDIS_MNEMONIC_INC &&
        ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
        ops[0].reg.value == ZYDIS_REGISTER_ESP) {
        // INC R14D: REX.B=0x41, 0xFF, ModRM=C0|0<<3|6 = 0xC6
        e.emit8(0x41); e.emit8(0xFF); e.emit8(0xC6);
        emit_store_r14_to_esp(e);
        return true;
    }
    if (insn.mnemonic == ZYDIS_MNEMONIC_DEC &&
        ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
        ops[0].reg.value == ZYDIS_REGISTER_ESP) {
        // DEC R14D: REX.B=0x41, 0xFF, ModRM=C0|1<<3|6 = 0xCE
        e.emit8(0x41); e.emit8(0xFF); e.emit8(0xCE);
        emit_store_r14_to_esp(e);
        return true;
    }

    // For instructions with a ModRM byte (mod=11), we re-encode with R14.
    if (!insn.raw.modrm.offset) return false; // no ModRM â†’ unsupported

    uint8_t modrm = raw[insn.raw.modrm.offset];
    uint8_t mod = (modrm >> 6) & 3;
    uint8_t reg = (modrm >> 3) & 7;
    uint8_t rm  = modrm & 7;

    if (mod != 3) return false; // not reg-reg form â€” shouldn't happen here

    // Determine which field(s) have ESP (encoding 4) and need R14 (encoding 6).
    // IMPORTANT: For group instructions (opcode 80-83, C0-C1, D0-D3, F6-F7, FE-FF),
    // the reg field is an opcode extension (/r), NOT a register.  Only substitute
    // the reg field when the instruction actually has two register operands.
    bool reg_field_is_register = (insn.operand_count_visible >= 2 &&
        ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
        ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER);

    uint8_t rex = 0x40; // base REX prefix (may not be needed if no extended regs)
    uint8_t new_reg = reg;
    uint8_t new_rm = rm;

    if (rm == 4) {
        new_rm = 6;     // R14 & 7
        rex |= 0x01;    // REX.B for extended rm
    }
    if (reg == 4 && reg_field_is_register) {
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
// emit_handler_alu_mem â€” ALU r,[m] / [m],r / [m],imm
// For instructions with no mem operand (reg-reg), falls back to clean copy.
// Memory forms use the generic rewriter to execute ALU on [R12+R14].
// ---------------------------------------------------------------------------
bool emit_handler_alu_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                          const ZydisDecodedOperand* ops, const uint8_t* raw,
                          GuestContext* /*ctx*/, bool /*save_flags*/) {
    int mem_idx = -1;
    if (!TraceBuilder::has_mem_operand(ops, insn.operand_count, mem_idx)) {
        // No mem operand â†’ clean copy, unless ESP is involved.
        // Guest ESP is not in a host register; intercept ESP operands.
        bool has_esp = false;
        for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
            if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                ops[i].reg.value == ZYDIS_REGISTER_ESP) {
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
        if (is_div) e.add_mem_site(insn_start, e.fault_eip);
        return true;
    }

    // Memory form: compute EA, bounds check, rewrite for fastmem
    if (!emit_ea_to_r14(e, ops[mem_idx])) return false;
    emit_guest_access(e, guest_access_of(ops[mem_idx]));

    // ESP in reg field: guest ESP is not in a host register.  ModRM reg=4
    // would encode host RSP.  Load guest ESP into R8D, rewrite with R8.
    // IMPORTANT: only when reg field actually encodes a register, not an
    // opcode extension (e.g. AND [mem],imm has reg=4 as opcode ext, not ESP).
    bool esp_in_reg = false;
    bool esp_is_dst_mem = false;
    for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
        if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ops[i].reg.value == ZYDIS_REGISTER_ESP) {
            esp_in_reg = true;
            if (ops[i].actions & ZYDIS_OPERAND_ACTION_WRITE)
                esp_is_dst_mem = true;
            break;
        }
    }
    if (esp_in_reg) emit_load_esp_to_r8(e);

    // No flag save around the instruction: it defines (or, like ADC/SBB,
    // reads and defines) the guest flags itself, and every check and helper
    // call around it preserves them.
    const int64_t site = emit_rewrite_mem_to_fastmem(e, insn, ops, raw, esp_in_reg);
    if (site < 0) return false;
    if (esp_is_dst_mem) emit_store_r8_to_esp(e);
    e.add_mem_site((uint32_t)site, e.fault_eip);
    emit_guest_access_done(e, guest_access_of(ops[mem_idx]));
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_flagmem â€” SETcc [mem] / CMOVcc r, [mem]
//
// These instructions READ EFLAGS *and* access memory.  The SUB/ADD RSP
// sequences in save_flags/restore_flags would clobber guest flags, so we
// must save/restore EFLAGS around the memory dispatch:
//
//   EA â†’ R14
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
        // reg-reg form: SETcc r8, CMOVcc r,r
        // For CMOVcc with ESP operand, route through emit_alu_esp_reg
        // which correctly substitutes R14 for ESP.
        if (insn.mnemonic >= ZYDIS_MNEMONIC_CMOVB &&
            insn.mnemonic <= ZYDIS_MNEMONIC_CMOVZ) {
            for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
                if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                    ops[i].reg.value == ZYDIS_REGISTER_ESP)
                    return emit_alu_esp_reg(e, insn, ops, raw);
            }
        }
        e.copy(raw, insn.length);
        return true;
    }

    // Memory form â€” flag-preserving bounds check
    if (!emit_ea_to_r14(e, ops[mem_idx])) return false;
    emit_guest_access(e, guest_access_of(ops[mem_idx]));

    // ESP in reg field: CMOVcc ESP, [mem]. Load guest ESP into R8D.
    // Use operand scan, not raw reg field (which may be an opcode extension).
    bool esp_in_reg = false;
    for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
        if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ops[i].reg.value == ZYDIS_REGISTER_ESP) {
            esp_in_reg = true;
            break;
        }
    }
    if (esp_in_reg) emit_load_esp_to_r8(e);

    // SETcc/CMOVcc mem MMIO is not patchable; VEH will log and crash.
    const int64_t site = emit_rewrite_mem_to_fastmem(e, insn, ops, raw, esp_in_reg);
    if (site < 0) return false;
    if (esp_in_reg) emit_store_r8_to_esp(e);
    e.add_mem_site((uint32_t)site, e.fault_eip);
    emit_guest_access_done(e, guest_access_of(ops[mem_idx]));
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_enter â€” ENTER imm16, imm8 (create stack frame via C helper)
// ---------------------------------------------------------------------------
bool emit_handler_enter(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* /*raw*/,
                        GuestContext* /*ctx*/, bool save_flags) {
    // ops[0] = imm16 (allocation size), ops[1] = imm8 (nesting level)
    if (insn.operand_count_visible < 2) return false;
    uint32_t alloc_size = (uint32_t)(uint16_t)ops[0].imm.value.u;
    uint32_t nesting    = (uint32_t)(uint8_t)ops[1].imm.value.u;

    if (save_flags) emit_save_flags(e);
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_ccall_arg1_imm(e, alloc_size);
    emit_ccall_arg2_imm(e, nesting);
    emit_call_abs(e, reinterpret_cast<void*>(enter_helper));
    emit_load_all_gp(e);
    if (save_flags) emit_restore_flags(e);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_xlatb â€” XLATB: AL = [EBX + zero_extend(AL)]
// Calls C helper which reads the byte and returns it; we then store to AL.
// ---------------------------------------------------------------------------
bool emit_handler_xlatb(Emitter& e, const ZydisDecodedInstruction& /*insn*/,
                        const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                        GuestContext* /*ctx*/, bool save_flags) {
    if (save_flags) emit_save_flags(e);
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_call_abs(e, reinterpret_cast<void*>(xlatb_helper));
    // EAX = byte value returned by helper.
    // We need to merge into just AL of the saved EAX in ctx.
    // MOV byte [R13 + gp_offset(EAX)], AL
    //   REX.B=0x41, opcode=0x88, ModRM: mod=01, reg=0(AL), rm=5(R13), disp8=0
    e.emit8(0x41); e.emit8(0x88); e.emit8(0x45); e.emit8(gp_offset(GP_EAX));
    emit_load_all_gp(e);
    if (save_flags) emit_restore_flags(e);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_test_mem â€” TEST r,[m] / [m],r  (read-only)
// Memory forms use the generic rewriter.
// ---------------------------------------------------------------------------
bool emit_handler_test_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                           const ZydisDecodedOperand* ops, const uint8_t* raw,
                           GuestContext* /*ctx*/, bool /*save_flags*/) {
    int mem_idx = -1;
    if (!TraceBuilder::has_mem_operand(ops, insn.operand_count, mem_idx)) {
        e.copy(raw, insn.length);
        return true;
    }

    // Memory form: compute EA, rewrite for fastmem
    if (!emit_ea_to_r14(e, ops[mem_idx])) return false;
    emit_guest_access(e, guest_access_of(ops[mem_idx]));

    // TEST defines the guest flags; nothing around it clobbers them.
    const int64_t site = emit_rewrite_mem_to_fastmem(e, insn, ops, raw);
    if (site < 0) return false;
    e.add_mem_site((uint32_t)site, e.fault_eip);
    emit_guest_access_done(e, guest_access_of(ops[mem_idx]));
    return true;
}

// PUSH imm32 (also the return address of a CALL).  ESP is updated after
// the store, so a #PF on the stack slot leaves it unchanged.
static void emit_push_imm32(Emitter& e, uint32_t value) {
    emit_push_slot_to_r14(e);
    emit_guest_access(e, GuestAccess{4, false, true});
    uint32_t patch_start = (uint32_t)e.pos;
    emit_fastmem_store_imm32(e, value);
    emit_pad_to(e, patch_start, 5);
    e.add_mem_site(patch_start, e.fault_eip, (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, GuestAccess{4, false, true});
    emit_sub_ctx_esp(e, 4);
}

// ---------------------------------------------------------------------------
// emit_handler_push â€” PUSH r32 / PUSH imm (dispatch based on operand)
// ---------------------------------------------------------------------------
bool emit_handler_push(Emitter& e, const ZydisDecodedInstruction& /*insn*/,
                       const ZydisDecodedOperand* ops, const uint8_t* /*raw*/,
                       GuestContext* /*ctx*/, bool save_flags) {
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
            if (save_flags) emit_save_flags(e);
            emit_save_all_gp(e);
            emit_ccall_arg0_ctx(e);
            emit_call_abs(e, reinterpret_cast<void*>(push_esp_helper));
            emit_load_all_gp(e);
            if (save_flags) emit_restore_flags(e);
            return true;
        }

        emit_push_slot_to_r14(e);
        emit_guest_access(e, GuestAccess{4, false, true});

        uint32_t patch_start = (uint32_t)e.pos;
        emit_fastmem_op(e, reg_enc, 32, false);
        emit_pad_to(e, patch_start, 5);
        e.add_mem_site(patch_start, e.fault_eip,
                       (uint8_t)(e.pos - patch_start));
        emit_guest_access_done(e, GuestAccess{4, false, true});
        emit_sub_ctx_esp(e, 4);
        return true;
    }

    // PUSH [mem]: load the operand, park it in ctx->scratch (the store's
    // translation may call C), then store it in the new stack slot.
    if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
        if (!emit_ea_to_r14(e, ops[0])) return false;
        emit_guest_access(e, GuestAccess{4, true, false});
        e.add_mem_site((uint32_t)e.pos, e.fault_eip);
        x64::mov(e, x64::R8d, x64::mem(x64::R12, x64::R14, 1));
        x64::mov(e, x64::mem(x64::R13, offsetof(GuestContext, scratch)), x64::R8d);

        emit_push_slot_to_r14(e);
        emit_guest_access(e, GuestAccess{4, false, true});
        x64::mov(e, x64::R8d, x64::mem(x64::R13, offsetof(GuestContext, scratch)));
        e.add_mem_site((uint32_t)e.pos, e.fault_eip);
        x64::mov(e, x64::mem(x64::R12, x64::R14, 1), x64::R8d);
        emit_guest_access_done(e, GuestAccess{4, false, true});
        emit_sub_ctx_esp(e, 4);
        return true;
    }

    return false;
}

// ---------------------------------------------------------------------------
// emit_handler_pop â€” POP r32
// ---------------------------------------------------------------------------
bool emit_handler_pop(Emitter& e, const ZydisDecodedInstruction& /*insn*/,
                      const ZydisDecodedOperand* ops, const uint8_t* /*raw*/,
                      GuestContext* /*ctx*/, bool save_flags) {
    // POP r32
    if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        uint8_t reg_enc = 0;
        if (!reg32_enc(ops[0].reg.value, reg_enc)) return false;

        // POP ESP special case: ESP is not in a host register, so the
        // generic fastmem_op path would incorrectly load into host RSP.
        // On real x86, POP ESP sets ESP = [old ESP] (the +4 is overwritten).
        if (reg_enc == GP_ESP) {
            if (save_flags) emit_save_flags(e);
            emit_save_all_gp(e);
            emit_ccall_arg0_ctx(e);
            emit_call_abs(e, reinterpret_cast<void*>(pop_esp_helper));
            emit_load_all_gp(e);
            if (save_flags) emit_restore_flags(e);
            return true;
        }

        emit_load_esp_to_r14(e);
        emit_guest_access(e, GuestAccess{4, true, false});

        uint32_t patch_start = (uint32_t)e.pos;
        emit_fastmem_op(e, reg_enc, 32, true);
        emit_pad_to(e, patch_start, 5);
        e.add_mem_site(patch_start, e.fault_eip,
                       (uint8_t)(e.pos - patch_start));
        emit_guest_access_done(e, GuestAccess{4, true, false});
        emit_add_ctx_esp(e, 4);
        return true;
    }

    // POP [mem]: load [ESP] and park it in ctx->scratch; the destination
    // address is computed with ESP already incremented (as on hardware), but
    // ESP is only committed after the store, so a #PF leaves it unchanged.
    if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
        emit_load_esp_to_r14(e);
        emit_guest_access(e, GuestAccess{4, true, false});
        e.add_mem_site((uint32_t)e.pos, e.fault_eip);
        x64::mov(e, x64::R8d, x64::mem(x64::R12, x64::R14, 1));
        x64::mov(e, x64::mem(x64::R13, offsetof(GuestContext, scratch)), x64::R8d);

        const bool esp_based = ops[0].mem.base == ZYDIS_REGISTER_ESP;
        if (esp_based) emit_add_ctx_esp(e, 4);
        const bool ea_ok = emit_ea_to_r14(e, ops[0]);
        if (esp_based) emit_sub_ctx_esp(e, 4);
        if (!ea_ok) return false;
        emit_guest_access(e, GuestAccess{4, false, true});
        x64::mov(e, x64::R8d, x64::mem(x64::R13, offsetof(GuestContext, scratch)));
        e.add_mem_site((uint32_t)e.pos, e.fault_eip);
        x64::mov(e, x64::mem(x64::R12, x64::R14, 1), x64::R8d);
        emit_guest_access_done(e, GuestAccess{4, false, true});
        emit_add_ctx_esp(e, 4);
        return true;
    }

    return false;
}

// ---------------------------------------------------------------------------
// emit_handler_push_imm â€” PUSH imm routes through the general PUSH handler.
// ---------------------------------------------------------------------------
bool emit_handler_push_imm(Emitter& e, const ZydisDecodedInstruction& insn,
                           const ZydisDecodedOperand* ops, const uint8_t* raw,
                           GuestContext* ctx, bool save_flags) {
    return emit_handler_push(e, insn, ops, raw, ctx, save_flags);
}

// ---------------------------------------------------------------------------
// emit_handler_pushad â€” PUSHAD: push all 8 GP regs onto guest stack.
// ---------------------------------------------------------------------------
bool emit_handler_pushad(Emitter& e, const ZydisDecodedInstruction& /*insn*/,
                         const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                         GuestContext* /*ctx*/, bool save_flags) {
    if (save_flags) emit_save_flags(e);
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_call_abs(e, reinterpret_cast<void*>(pushad_helper));
    emit_load_all_gp(e);
    if (save_flags) emit_restore_flags(e);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_popad â€” POPAD: pop all 8 GP regs from guest stack (skip ESP).
// ---------------------------------------------------------------------------
bool emit_handler_popad(Emitter& e, const ZydisDecodedInstruction& /*insn*/,
                        const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                        GuestContext* /*ctx*/, bool save_flags) {
    if (save_flags) emit_save_flags(e);
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_call_abs(e, reinterpret_cast<void*>(popad_helper));
    emit_load_all_gp(e);
    if (save_flags) emit_restore_flags(e);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_leave â€” LEAVE = MOV ESP, EBP; POP EBP
// ---------------------------------------------------------------------------
bool emit_handler_leave(Emitter& e, const ZydisDecodedInstruction& /*insn*/,
                        const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                        GuestContext* /*ctx*/, bool /*save_flags*/) {
    // Step 1: ctx->gp[ESP] = EBP (host EBP register, which is guest EBP)
    // MOV [R13 + gp_offset(ESP)], EBP:  REX.B=0x41, 0x89, mod=01 reg=EBP(5) rm=R13(5), disp8
    e.emit8(0x41); e.emit8(0x89);
    e.emit8(uint8_t(0x45u | (GP_EBP << 3)));  // mod=01, reg=EBP=5, rm=R13&7=5
    e.emit8(gp_offset(GP_ESP));

    // Step 2: POP EBP â€” read dword from [ESP], write to EBP, ESP += 4
    emit_load_esp_to_r14(e);
    emit_guest_access(e, GuestAccess{4, true, false});

    uint32_t patch_start = (uint32_t)e.pos;
    emit_fastmem_op(e, GP_EBP, 32, true);
    emit_pad_to(e, patch_start, 5);
    e.add_mem_site(patch_start, e.fault_eip,
                   (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, GuestAccess{4, true, false});
    emit_add_ctx_esp(e, 4);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_pushfd â€” PUSHFD: push EFLAGS onto guest stack.
//
// 1. Capture host EFLAGS into R14 (PUSHFQ + POP R14).
// 2. Save all GP registers, call pushfd_helper(ctx, R14D), restore GP.
// 3. The helper decrements guest ESP and stores EFLAGS at [fastmem+ESP].
//
// PUSHFD is read-only w.r.t. EFLAGS, so the save_flags wrapper preserves
// them for subsequent instructions.
// ---------------------------------------------------------------------------
bool emit_handler_pushfd(Emitter& e, const ZydisDecodedInstruction& /*insn*/,
                         const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                         GuestContext* /*ctx*/, bool save_flags) {
    // Capture EFLAGS â†’ R14D
    e.emit8(0x9C);                      // PUSHFQ
    e.emit8(0x41); e.emit8(0x5E);      // POP R14

    if (save_flags) emit_save_flags(e);

    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);             // arg0 = ctx
    emit_ccall_arg1_pa(e);              // arg1 = R14D (captured EFLAGS)
    emit_call_abs(e, reinterpret_cast<void*>(pushfd_helper));
    emit_load_all_gp(e);

    if (save_flags) emit_restore_flags(e);
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_popfd â€” POPFD: pop EFLAGS from guest stack.
//
// 1. Save all GP, call popfd_helper(ctx) â†’ returns EFLAGS in EAX.
// 2. PUSH RAX + POPFQ to set host EFLAGS from returned value.
// 3. Restore all GP registers (MOV does not affect EFLAGS).
//
// POPFD DEFINES new EFLAGS, so save_flags from a prior instruction is moot â€”
// we still wrap to protect the call sequence, but the final POPFQ sets the
// new flag state.
// ---------------------------------------------------------------------------
bool emit_handler_popfd(Emitter& e, const ZydisDecodedInstruction& /*insn*/,
                        const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                        GuestContext* /*ctx*/, bool /*save_flags*/) {
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);             // arg0 = ctx
    emit_call_abs(e, reinterpret_cast<void*>(popfd_helper));
    // EAX = popped EFLAGS value
    e.emit8(0x50);                      // PUSH RAX
    e.emit8(0x9D);                      // POPFQ  â€” sets host EFLAGS
    emit_load_all_gp(e);               // MOVs don't touch flags
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_string â€” MOVS/STOS/LODS/CMPS/SCAS (Â± REP/REPE/REPNE).
//
// 1. Capture host EFLAGS â†’ R14 (for DF direction bit).
// 2. Save GP, call the appropriate C helper(ctx, eflags, elem_size, rep_mode).
// 3. CMPS/SCAS: helper returns new EFLAGS in EAX â†’ save to R14.
//    MOVS/STOS/LODS: helper returns input EFLAGS unchanged â†’ R14 is still good.
// 4. Load GP (ESI/EDI/ECX updated by helper), PUSH R14 + POPFQ to set flags.
// ---------------------------------------------------------------------------
bool emit_handler_string(Emitter& e, const ZydisDecodedInstruction& insn,
                         const ZydisDecodedOperand* /*ops*/, const uint8_t* /*raw*/,
                         GuestContext* /*ctx*/, bool /*save_flags*/) {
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

    // Capture EFLAGS (need DF for direction)
    e.emit8(0x9C);                     // PUSHFQ
    e.emit8(0x41); e.emit8(0x5E);      // POP R14

    // Save GP to ctx
    emit_save_all_gp(e);

    // Call helper(ctx, eflags, elem_size, rep_mode)
    emit_ccall_arg0_ctx(e);
    emit_ccall_arg1_pa(e);              // arg1 = R14D (captured EFLAGS)
    emit_ccall_arg2_imm(e, elem_size);
    emit_ccall_arg3_imm(e, rep_mode);
    emit_call_abs(e, helper);

    // All helpers return EFLAGS in EAX; save before load_all_gp clobbers EAX
    e.emit8(0x41); e.emit8(0x89); e.emit8(0xC6); // MOV R14D, EAX

    // Load updated GP (ESI/EDI/ECX/EAX modified by helper)
    emit_load_all_gp(e);

    // Set host EFLAGS from R14 (original or new comparison result)
    e.emit8(0x41); e.emit8(0x56);      // PUSH R14
    e.emit8(0x9D);                     // POPFQ

    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_movzx_mem â€” MOVZX r32, [m] (byte/word source)
// ---------------------------------------------------------------------------
bool emit_handler_movzx_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                            const ZydisDecodedOperand* ops, const uint8_t* raw,
                            GuestContext* /*ctx*/, bool /*save_flags*/) {
    if (insn.operand_count < 2) return false;
    if (ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER) return false;

    // Register-register form: verbatim copy (works natively in 64-bit mode)
    // except MOVZX ESP, r8 which would corrupt host RSP.
    if (ops[1].type != ZYDIS_OPERAND_TYPE_MEMORY) {
        if (ops[0].reg.value == ZYDIS_REGISTER_ESP)
            return emit_alu_esp_reg(e, insn, ops, raw);
        e.copy(raw, insn.length);
        return true;
    }

    uint8_t dst_enc = 0;
    if (!reg32_enc(ops[0].reg.value, dst_enc)) {
        // 16-bit dest (MOVZX AX, BYTE [mem]): the 66-prefixed host form
        // writes only the low 16 bits, exactly as on x86-32.
        if (!guest_reg_enc(ops[0].reg.value, dst_enc) || dst_enc == GP_ESP)
            return false;
        if (!emit_ea_to_r14(e, ops[1])) return false;
        emit_guest_access(e, guest_access_of(ops[1]));
        uint32_t patch_start = (uint32_t)e.pos;
        emit_fastmem_movzx(e, dst_enc, 8, /*esp_in_r8=*/false, /*dst16=*/true);
        emit_pad_to(e, patch_start, 5);
        e.add_mem_site(patch_start, e.fault_eip,
                       (uint8_t)(e.pos - patch_start));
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
    e.add_mem_site(patch_start, e.fault_eip,
                   (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, guest_access_of(ops[1]));
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_movsx_mem â€” MOVSX r32, [m] (byte/word source)
// ---------------------------------------------------------------------------
bool emit_handler_movsx_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                            const ZydisDecodedOperand* ops, const uint8_t* raw,
                            GuestContext* /*ctx*/, bool /*save_flags*/) {
    if (insn.operand_count < 2) return false;
    if (ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER) return false;

    // Register-register form: verbatim copy (works natively in 64-bit mode)
    // except MOVSX ESP, r8 which would corrupt host RSP.
    if (ops[1].type != ZYDIS_OPERAND_TYPE_MEMORY) {
        if (ops[0].reg.value == ZYDIS_REGISTER_ESP)
            return emit_alu_esp_reg(e, insn, ops, raw);
        e.copy(raw, insn.length);
        return true;
    }

    uint8_t dst_enc = 0;
    if (!reg32_enc(ops[0].reg.value, dst_enc)) {
        // 16-bit dest (MOVSX AX, BYTE [mem]): 66-prefixed host form.
        if (!guest_reg_enc(ops[0].reg.value, dst_enc) || dst_enc == GP_ESP)
            return false;
        if (!emit_ea_to_r14(e, ops[1])) return false;
        emit_guest_access(e, guest_access_of(ops[1]));
        uint32_t patch_start = (uint32_t)e.pos;
        emit_fastmem_movsx(e, dst_enc, 8, /*esp_in_r8=*/false, /*dst16=*/true);
        emit_pad_to(e, patch_start, 5);
        e.add_mem_site(patch_start, e.fault_eip,
                       (uint8_t)(e.pos - patch_start));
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
    e.add_mem_site(patch_start, e.fault_eip,
                   (uint8_t)(e.pos - patch_start));
    emit_guest_access_done(e, guest_access_of(ops[1]));
    return true;
}

// ---------------------------------------------------------------------------
// emit_handler_fpu_mem â€” x87 instructions with memory operand forms.
// Register-only forms (FADD ST(i),ST(0) etc.) are verbatim-copied.
// Memory forms use the generic rewriter to access [R12+R14].
// ---------------------------------------------------------------------------
bool emit_handler_fpu_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                          const ZydisDecodedOperand* ops, const uint8_t* raw,
                          GuestContext* /*ctx*/, bool /*save_flags*/) {
    // Check if this instance actually has a memory operand.
    int mem_idx = -1;
    if (!TraceBuilder::has_mem_operand(ops, insn.operand_count, mem_idx)) {
        // Register-only form: verbatim copy (works natively in 64-bit mode)
        e.copy(raw, insn.length);
        return true;
    }

    // Memory form: compute EA, bounds check, rewrite for fastmem.
    // FPU/SSE MMIO is not patchable; VEH will log and crash.
    if (!emit_ea_to_r14(e, ops[mem_idx])) return false;
    emit_guest_access(e, guest_access_of(ops[mem_idx]));

    // Also used for unclassified memory instructions, some of which write
    // flags (e.g. CMPXCHG8B): never save/restore flags around the rewrite.
    const int64_t site = emit_rewrite_mem_to_fastmem(e, insn, ops, raw);
    if (site < 0) return false;
    e.add_mem_site((uint32_t)site, e.fault_eip);
    emit_guest_access_done(e, guest_access_of(ops[mem_idx]));
    return true;
}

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
                // Call read_guest_mem32(ctx, R14D) â†’ EAX = target
                emit_ccall_arg0_ctx(e);
                emit_ccall_arg1_pa(e);
                emit_call_abs(e, reinterpret_cast<void*>(read_guest_mem32));
                // EAX = target. Write directly to ctx->next_eip.
                // MOV [R13+next_eip], EAX : REX.B=0x41, 0x89, mod=01 reg=0 rm=5
                e.emit8(0x41); e.emit8(0x89); e.emit8(0x45); e.emit8(CTX_NEXT_EIP);
                // Reload guest regs from ctx (C call clobbered host regs)
                emit_load_all_gp(e);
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
                // Call call_mem_helper(ctx, R14D, pc_after) â†’ EAX = target
                emit_ccall_arg0_ctx(e);
                emit_ccall_arg1_pa(e);
                emit_ccall_arg2_imm(e, pc_after);
                emit_call_abs(e, reinterpret_cast<void*>(call_mem_helper));
                // EAX = target. Write to ctx->next_eip.
                e.emit8(0x41); e.emit8(0x89); e.emit8(0x45); e.emit8(CTX_NEXT_EIP);
                // Reload guest regs from ctx (C call clobbered host regs)
                emit_load_all_gp(e);
                emit_exit_dynamic(e);
                return;
            }
        }
    }
    xlog::print(xlog::Level::error, "[trace] unhandled CALL operand at %08X\n", pc_after);
    emit_epilog_static(e, pc_after);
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

    // Step 3: fastmem load (padded to â‰¥5 bytes for CALL rel32 patching).
    emit_guest_access(e, GuestAccess{4, true, false});
    // EAX = [R12 + R14]  â€” return address from guest stack.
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
    //   MOV [R13+next_eip], EAX  â†’  REX.B=0x41  MOV-store=0x89  ModRM mod=01 reg=0 rm=5=0x45
    e.emit8(0x41); e.emit8(0x89); e.emit8(0x45); e.emit8(CTX_NEXT_EIP);

    // Step 7: restore EAX from ctx->gp[0] (the value saved in Step 1).
    // The trampoline will re-save it, but now it will see the correct value.
    emit_load_gp(e, GP_EAX, gp_offset(GP_EAX));

    emit_exit_dynamic(e);  // to the cache or the trampoline
}

// ---------------------------------------------------------------------------
// Build entry point
// ---------------------------------------------------------------------------

static constexpr size_t MAX_TRACE_BYTES = 65536;
static constexpr size_t MAX_INSN_COUNT  = 512;

// Arithmetic flags clobbered by the inline SUB/ADD ctx->gp[ESP] in
// PUSH/POP sequences and by MMIO slow-path CALL sequences in generated stubs.
static constexpr uint32_t ARITH_FLAGS =
    ZYDIS_CPUFLAG_CF | ZYDIS_CPUFLAG_PF | ZYDIS_CPUFLAG_AF |
    ZYDIS_CPUFLAG_ZF | ZYDIS_CPUFLAG_SF | ZYDIS_CPUFLAG_OF;

// A trace continues through an unconditional direct JMP or CALL whose target
// is forward on the same page (so no cycles, and the page tracking still
// covers it) and inside the code buffer.  Returns the target, or 0.
static constexpr int MAX_FOLLOWED = 8;  // jumps followed per trace
static uint32_t follow_target(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops,
                              uint32_t guest_pc, uint32_t guest_eip, uint32_t code_len,
                              const std::unordered_set<uint32_t>* hooks) {
    if (insn.mnemonic != ZYDIS_MNEMONIC_JMP && insn.mnemonic != ZYDIS_MNEMONIC_CALL) return 0;
    if (insn.operand_width != 32 || insn.operand_count_visible < 1) return 0;
    if (ops[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ops[0].imm.is_relative) return 0;
    const uint32_t target = guest_pc + insn.length + (uint32_t)(int32_t)ops[0].imm.value.s;
    if (target <= guest_pc) return 0;
    if ((target ^ guest_eip) & ~0xFFFu) return 0;
    if (target - guest_eip >= code_len) return 0;
    if (hooks && hooks->count(target)) return 0;
    return target;
}

Trace* TraceBuilder::build(uint32_t            guest_eip,
                            const uint8_t*      code,
                            uint32_t            code_len,
                            const uint8_t*      /*ram*/,
                            CodeCache&          cc,
                            TraceArena&         arena,
                            GuestContext*       ctx) {
    if (code_len == 0) {
        xlog::print(xlog::Level::error, "[trace] EIP %08X - no code bytes available\n", guest_eip);
        return nullptr;
    }

    // =================================================================
    // Phase 1: Pre-scan â€” decode instructions, extract flag metadata.
    // =================================================================
    struct InsnMeta {
        uint8_t  length;
        uint32_t flags_tested;
        uint32_t flags_written;
        bool     has_dispatch;  // (informational) instruction has a memory dispatch
        bool     flags_live_in;  // set by Phase 2: guest status flags live
        bool     flags_live_out; //   before / after the instruction
    };

    InsnMeta meta[MAX_INSN_COUNT];
    size_t   n_insns = 0;

    {
        const uint8_t* scan_pc       = code;
        uint32_t       scan_off      = 0;  // offset into code buffer
        uint32_t       scan_guest_pc = guest_eip;
        const uint32_t scan_page     = guest_eip & ~0xFFFu;
        int            scan_followed = 0;

        for (size_t i = 0; i < MAX_INSN_COUNT; ++i) {
            if (scan_off >= code_len) break;

            ZydisDecodedInstruction insn;
            ZydisDecodedOperand     ops[ZYDIS_MAX_OPERAND_COUNT];
            ZyanUSize avail = code_len - scan_off;
            if (avail > 15) avail = 15;

            ZyanStatus st = ZydisDecoderDecodeFull(&decoder_, scan_pc, avail,
                                                   &insn, ops);
            if (!ZYAN_SUCCESS(st)) break;

            uint32_t tested = 0, written = 0;
            if (insn.cpu_flags) {
                tested  = insn.cpu_flags->tested;
                // Not `undefined`: real CPUs often leave such flags unchanged
                // (BT* keeps OF/SF/AF/PF, for example), so the value from
                // before may still be what a later instruction sees.
                written = insn.cpu_flags->modified | insn.cpu_flags->set_0 |
                          insn.cpu_flags->set_1;
            }
            // Shifts and rotates leave every flag unchanged when the masked
            // count is 0, which a CL count may be at run time: then they do
            // not reliably write flags.
            switch (insn.mnemonic) {
            case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR:
            case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR:
            case ZYDIS_MNEMONIC_RCL: case ZYDIS_MNEMONIC_RCR:
            case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD: {
                const ZydisDecodedOperand& count = ops[insn.operand_count_visible - 1];
                if (count.type != ZYDIS_OPERAND_TYPE_IMMEDIATE ||
                    (count.imm.value.u & 0x1F) == 0)
                    written = 0;
                break;
            }
            default:
                break;
            }

            InsnClassFlags icf = lookup_flags(insn.mnemonic);
            // Instructions with ICF_HAS_DISPATCH may clobber flags via the
            // SUB/ADD ESP sequences in PUSH/POP, or when the NOP sled is
            // patched to a CALL that invokes an MMIO stub.
            bool dispatch = (icf & ICF_HAS_DISPATCH) != 0;

            meta[n_insns++] = { insn.length, tested, written, dispatch, true, true };

            if (scan_followed < MAX_FOLLOWED) {
                if (uint32_t target = follow_target(insn, ops, scan_guest_pc, guest_eip, code_len, hooks)) {
                    ++scan_followed;
                    scan_off      = target - guest_eip;
                    scan_pc       = code + scan_off;
                    scan_guest_pc = target;
                    continue;
                }
            }
            if (icf & (ICF_TERMINATOR | ICF_PRIVILEGED))
                break;

            scan_pc       += insn.length;
            scan_off      += insn.length;
            scan_guest_pc += insn.length;
            if ((scan_guest_pc & ~0xFFFu) != scan_page) break;
        }
    }

    // =================================================================
    // Phase 2: Backward flag-liveness analysis.
    //
    // `live` tracks flags that are alive AFTER the current instruction.
    // At the trace exit every flag is live: the next trace may read them
    // (a trace can end between a CMP and its Jcc, e.g. at a page boundary).
    // For each instruction: live_before = (live_after & ~written) | tested.
    // Where the status flags are dead, the inline memory checks need not
    // save and restore them (Emitter::flags_live).
    // =================================================================
    {
        uint32_t live = ARITH_FLAGS;
        for (int i = (int)n_insns - 1; i >= 0; --i) {
            uint32_t live_before =
                (live & ~meta[i].flags_written) | meta[i].flags_tested;
            meta[i].flags_live_out = (live & ARITH_FLAGS) != 0;
            meta[i].flags_live_in  = (live_before & ARITH_FLAGS) != 0;
            live = live_before;
        }
    }

    // =================================================================
    // Phase 3: Emit â€” re-decode and generate host code.
    // =================================================================
    uint8_t* emit_buf = cc.alloc(MAX_TRACE_BYTES);
    if (!emit_buf) { xlog::print(xlog::Level::warning, "[trace] code cache full\n"); return nullptr; }

    // The instruction map follows the code in the same allocation.
    uint32_t insn_map[MAX_INSN_COUNT];
    uint32_t num_mapped = 0;
    Emitter  e(emit_buf, MAX_TRACE_BYTES - sizeof insn_map - 4);
    static_assert(MAX_TRACE_BYTES <= 0x10000, "insn_map stores 16-bit host offsets");
    e.paging       = (ctx->cr0 & 0x80000000u) != 0;  // CR0.PG at build time
    e.mem_handlers = ctx->mem_handlers;
    e.link_back_edges = ctx->link_back_edges;
    // Without loop linking (Xbox spin heuristics) the budget is 0: no use.
    e.indirect_exit   = ctx->link_back_edges ? ctx->indirect_exit : nullptr;
    e.trace_eip    = guest_eip;
    e.ram_size     = ctx->ram_size;
    const uint8_t* pc        = code;
    uint32_t       emit_off  = 0;  // offset into code buffer
    uint32_t       guest_pc  = guest_eip;
    const uint32_t page_base = guest_eip & ~0xFFFu;
    bool           done_flag = false;
    size_t         insn_idx  = 0;
    int            followed  = 0;

    for (size_t n = 0; n < MAX_INSN_COUNT && !done_flag; ++n) {
        // Safety: stop trace if buffer is nearly full.  Worst-case
        // per-instruction expansion with paging is ~300 bytes
        // (emit_translate_r14 + rewrite + epilog).
        if (e.pos + 512 > e.cap) {
            emit_epilog_static(e, guest_pc);
            break;
        }

        if (emit_off >= code_len) {
            emit_epilog_static(e, guest_pc);
            break;
        }

        ZydisDecodedInstruction insn;
        ZydisDecodedOperand     ops[ZYDIS_MAX_OPERAND_COUNT];
        ZyanUSize avail = code_len - emit_off;
        if (avail > 15) avail = 15;

        ZyanStatus st = ZydisDecoderDecodeFull(&decoder_, pc, avail, &insn, ops);
        if (!ZYAN_SUCCESS(st)) {
            // Decode failed. If we are near the end of the available code
            // (page boundary), just end the trace â†’ the instruction may
            // span into the next page. The run loop will re-enter on the
            // next iteration with the correct page mapping.
            if (avail < 15) {
                emit_epilog_static(e, guest_pc);
                break;
            }
            // Truly undecodable instruction â†’ #UD.
            emit_save_all_gp(e);
            emit_save_eflags(e);
            emit_write_next_eip_imm(e, guest_pc);
            emit_set_stop_reason(e, StopReason::invalid_opcode);
            e.emit8(0xC3);
            break;
        }

        uint32_t pc_after = guest_pc + insn.length;
        e.fault_eip = guest_pc; // for paging fault exit stubs
        insn_map[num_mapped++] = uint32_t(e.pos) | ((guest_pc - guest_eip) << 16);
        // Flag liveness from Phase 2 (conservative past its scan).
        const bool known = insn_idx < n_insns;
        e.flags_live_in  = !known || meta[insn_idx].flags_live_in;
        e.flags_live_out = !known || meta[insn_idx].flags_live_out;
        e.park_flags     = e.flags_live_in;

        // Look up the instruction's class via O(1) dispatch table
        InsnClassFlags icf = lookup_flags(insn.mnemonic);

        // ---- JMP/CALL the trace continues through ----
        if (followed < MAX_FOLLOWED) {
            if (uint32_t target = follow_target(insn, ops, guest_pc, guest_eip, code_len, hooks)) {
                ++followed;
                if (insn.mnemonic == ZYDIS_MNEMONIC_CALL)
                    emit_push_imm32(e, pc_after);  // the return address
                emit_off = target - guest_eip;
                pc       = code + emit_off;
                guest_pc = target;
                ++insn_idx;
                continue;
            }
        }

        // ---- Terminator ----
        if (icf & ICF_TERMINATOR) {
            done_flag = true;
            switch (insn.mnemonic) {
            case ZYDIS_MNEMONIC_RET: {
                // RET or RET imm16: pop return address, optionally pop extra bytes.
                // Far return (RETF/RETFQ) also uses ZYDIS_MNEMONIC_RET with
                // branch_type == ZYDIS_BRANCH_TYPE_FAR.
                uint16_t extra = 0;
                for (int oi = 0; oi < (int)insn.operand_count; ++oi) {
                    if (ops[oi].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
                        extra = (uint16_t)(uint32_t)ops[oi].imm.value.u;
                        break;
                    }
                }
                if (insn.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR) {
                    // RETF: pop EIP and CS via helper.
                    emit_save_all_gp(e);
                    emit_ccall_arg0_ctx(e);
                    emit_ccall_arg1_imm(e, (uint32_t)extra);
                    emit_call_abs(e, reinterpret_cast<void*>(retf_helper));
                    emit_load_all_gp(e);
                    e.emit8(0xC3);
                } else {
                    emit_ret_exit(e, ctx, extra);
                }
                break;
            }
            case ZYDIS_MNEMONIC_IRETD:
                // IRET: pop EIP, CS, EFLAGS via C helper
                emit_save_all_gp(e);
                emit_ccall_arg0_ctx(e);
                emit_call_abs(e, reinterpret_cast<void*>(iret_helper));
                // Restore guest EFLAGS into host RFLAGS from ctx->eflags.
                // MOV R14D, [R13+eflags]  (REX=0x45, MOV r,r/m, mod=01 reg=6 rm=5)
                e.emit8(0x45); e.emit8(0x8B);
                e.emit8(uint8_t(0x40u | (6u << 3) | 5u));
                e.emit8(CTX_EFLAGS);
                e.emit8(0x41); e.emit8(0x56);  // PUSH R14
                e.emit8(0x9D);                  // POPFQ â€” set host EFLAGS
                // Reload GP regs from ctx (C call clobbered EAX/ECX/EDX).
                emit_load_all_gp(e);
                e.emit8(0xC3);
                break;
            case ZYDIS_MNEMONIC_CALL:
                emit_call_exit(e, insn, ops, pc_after, ctx);
                break;
            case ZYDIS_MNEMONIC_JMP:
                emit_jmp_exit(e, insn, ops, pc_after, ctx);
                break;
            case ZYDIS_MNEMONIC_JCXZ:
            case ZYDIS_MNEMONIC_JECXZ: {
                // JECXZ/JCXZ: jump if ECX == 0 (no decrement).
                uint32_t taken_eip = pc_after;
                for (int i = 0; i < (int)insn.operand_count; ++i) {
                    if (ops[i].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                        ops[i].imm.is_relative) {
                        taken_eip = pc_after +
                            (uint32_t)(int32_t)ops[i].imm.value.s;
                        break;
                    }
                }
                // TEST ECX, ECX — sets ZF if ECX==0
                e.emit8(0x85); e.emit8(0xC9);
                emit_epilog_conditional(e, 0x74 /*JZ*/, taken_eip, pc_after);
                break;
            }
            case ZYDIS_MNEMONIC_LOOP:
            case ZYDIS_MNEMONIC_LOOPE:
            case ZYDIS_MNEMONIC_LOOPNE: {
                // Resolve target address from the relative immediate.
                uint32_t taken_eip = pc_after;
                for (int i = 0; i < (int)insn.operand_count; ++i) {
                    if (ops[i].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                        ops[i].imm.is_relative) {
                        taken_eip = pc_after +
                            (uint32_t)(int32_t)ops[i].imm.value.s;
                        break;
                    }
                }
                // LOOP: DEC ECX, jump if ECX != 0.
                // LOOPE: DEC ECX, jump if ECX != 0 AND ZF == 1.
                // LOOPNE: DEC ECX, jump if ECX != 0 AND ZF == 0.
                // All three do NOT modify EFLAGS per the ISA, but we are at a
                // trace boundary so corrupting flags is acceptable.
                if (insn.mnemonic == ZYDIS_MNEMONIC_LOOP) {
                    // DEC ECX (ModRM form: 0xFF /1 â†’ 0xFF 0xC9)
                    e.emit8(0xFF); e.emit8(0xC9);
                    // TEST ECX, ECX (0x85 0xC9) â€” sets ZF if ECX==0
                    e.emit8(0x85); e.emit8(0xC9);
                    emit_epilog_conditional(e, 0x75 /*JNZ*/, taken_eip,
                                            pc_after);
                } else if (insn.mnemonic == ZYDIS_MNEMONIC_LOOPE) {
                    // Check original ZF before DEC clobbers it.
                    // ZF==0 â†’ not taken (skip to DEC + fallthrough).
                    e.emit8(0x0F); e.emit8(0x85);  // JNZ rel32
                    uint8_t* zf_fail = e.reserve_rel32();
                    e.emit8(0xFF); e.emit8(0xC9);  // DEC ECX
                    e.emit8(0x85); e.emit8(0xC9);  // TEST ECX, ECX
                    emit_epilog_conditional(e, 0x75 /*JNZ*/, taken_eip,
                                            pc_after);
                    // ZF==0 landing: still DEC ECX, then fallthrough.
                    Emitter::patch_rel32(zf_fail, e.cur());
                    e.emit8(0xFF); e.emit8(0xC9);  // DEC ECX
                    emit_epilog_static(e, pc_after);
                } else {
                    // LOOPNE: check original ZF before DEC clobbers it.
                    // ZF==1 â†’ not taken (skip to DEC + fallthrough).
                    e.emit8(0x0F); e.emit8(0x84);  // JZ rel32
                    uint8_t* zf_fail = e.reserve_rel32();
                    e.emit8(0xFF); e.emit8(0xC9);  // DEC ECX
                    e.emit8(0x85); e.emit8(0xC9);  // TEST ECX, ECX
                    emit_epilog_conditional(e, 0x75 /*JNZ*/, taken_eip,
                                            pc_after);
                    // ZF==1 landing: still DEC ECX, then fallthrough.
                    Emitter::patch_rel32(zf_fail, e.cur());
                    e.emit8(0xFF); e.emit8(0xC9);  // DEC ECX
                    emit_epilog_static(e, pc_after);
                }
                break;
            }
            default: {
                uint8_t jcc = jcc_short_opcode(insn.mnemonic);
                if (jcc)
                    emit_cond_exit(e, insn, ops, pc_after);
                else {
                    xlog::print(xlog::Level::error, "[trace] unhandled terminator %d at %08X\n",
                            insn.mnemonic, guest_pc);
                    emit_epilog_static(e, guest_pc);
                }
                break;
            }
            }
            break;
        }

        // ---- UD2: intentional #UD ----
        if (insn.mnemonic == ZYDIS_MNEMONIC_UD2) {
            emit_save_all_gp(e);
            emit_save_eflags(e);
            emit_write_next_eip_imm(e, guest_pc);
            emit_set_stop_reason(e, StopReason::invalid_opcode);
            e.emit8(0xC3);
            done_flag = true;
            goto advance;
        }

        // ---- Privileged ----
        if (icf & ICF_PRIVILEGED) {
            emit_save_all_gp(e);
            emit_save_eflags(e);
            emit_write_next_eip_imm(e, guest_pc);
            emit_set_stop_reason(e, StopReason::privileged);
            e.emit8(0xC3); // RET â€” run loop calls handle_privileged()
            done_flag = true;
            goto advance;
        }

        // ---- PUSH/POP sreg: the run loop emulates them (selectors live in
        //      GuestContext, and FS/GS loads update the segment base) ----
        if ((insn.mnemonic == ZYDIS_MNEMONIC_PUSH || insn.mnemonic == ZYDIS_MNEMONIC_POP) &&
            ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            is_segment_register(ops[0].reg.value)) {
            emit_save_all_gp(e);
            emit_save_eflags(e);
            emit_write_next_eip_imm(e, guest_pc);
            emit_set_stop_reason(e, StopReason::privileged);
            e.emit8(0xC3);
            done_flag = true;
            goto advance;
        }

        // ---- MOV CRn / MOV DRn â€” privileged, but shares MNEMONIC_MOV ----
        if (insn.mnemonic == ZYDIS_MNEMONIC_MOV) {
            bool has_cr_dr = false;
            for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
                if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                    (is_control_register(ops[i].reg.value) ||
                     is_debug_register(ops[i].reg.value))) {
                    has_cr_dr = true;
                    break;
                }
            }
            if (has_cr_dr) {
                emit_save_all_gp(e);
                emit_save_eflags(e);
                emit_write_next_eip_imm(e, guest_pc);
                emit_set_stop_reason(e, StopReason::privileged);
                e.emit8(0xC3);
                done_flag = true;
                goto advance;
            }

            // MOV to/from segment registers (DS, ES, SS, FS, GS, CS).
            bool has_seg = false;
            for (int i = 0; i < (int)insn.operand_count_visible; ++i) {
                if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                    is_segment_register(ops[i].reg.value)) {
                    has_seg = true;
                    break;
                }
            }
            if (has_seg) {
                emit_save_all_gp(e);
                emit_save_eflags(e);
                emit_write_next_eip_imm(e, guest_pc);
                emit_set_stop_reason(e, StopReason::privileged);
                e.emit8(0xC3);
                done_flag = true;
                goto advance;
            }
        }

        // ---- Dispatch table handler ----
        {
            const InsnClass* ic = lookup_insn_class(insn.mnemonic);
            if (ic && ic->handler) {
                bool save = false;  // helper calls preserve flags (emit_call_abs)
                if (!ic->handler(e, insn, ops, pc, ctx, save)) {
                    // Handler rejected this form â†’ #UD.
                    emit_save_all_gp(e);
                    emit_save_eflags(e);
                    emit_write_next_eip_imm(e, guest_pc);
                    emit_set_stop_reason(e, StopReason::invalid_opcode);
                    e.emit8(0xC3);
                    done_flag = true;
                }
                goto advance;
            }

            // ---- No dispatch entry ----
            // An instruction that accesses memory must not be copied
            // verbatim: its operand would address host memory (absolute
            // [disp32] even becomes RIP-relative in 64-bit mode).  Rewrite it
            // to [R12+R14] like the x87/SSE forms.  Operands without an
            // access (multi-byte NOP, PREFETCH) are harmless as they are.
            int mem_idx = -1;
            if (TraceBuilder::has_mem_operand(ops, insn.operand_count, mem_idx) &&
                (ops[mem_idx].actions & (ZYDIS_OPERAND_ACTION_MASK_READ |
                                         ZYDIS_OPERAND_ACTION_MASK_WRITE))) {
                bool save = false;  // helper calls preserve flags (emit_call_abs)
                if (!emit_handler_fpu_mem(e, insn, ops, pc, ctx, save)) {
                    emit_save_all_gp(e);
                    emit_save_eflags(e);
                    emit_write_next_eip_imm(e, guest_pc);
                    emit_set_stop_reason(e, StopReason::invalid_opcode);
                    e.emit8(0xC3);
                    done_flag = true;
                }
                goto advance;
            }
            emit_clean_insn(e, insn, ops, pc);
        }

    advance:
        pc       += insn.length;
        emit_off += insn.length;
        guest_pc  = pc_after;
        ++insn_idx;

        if (!done_flag && (guest_pc & ~0xFFFu) != page_base) {
            emit_epilog_static(e, guest_pc);
            done_flag = true;
        }
        // Stop the trace if mem_sites table is getting full (leave headroom
        // for the next instruction which may record multiple sites).
        if (!done_flag && e.num_mem_sites >= Emitter::MAX_MEM_SITES - 8) {
            emit_epilog_static(e, guest_pc);
            done_flag = true;
        }
    }

    if (!done_flag)
        emit_epilog_static(e, guest_pc);

    Trace* t = arena.alloc();
    if (!t) return nullptr;

    t->guest_eip = guest_eip;
    t->code_pa   = guest_eip;
    t->guest_len = guest_pc - guest_eip;
    t->host_code = emit_buf;
    t->host_size = (uint32_t)e.pos;
    {
        const size_t map_at = (e.pos + 3) & ~size_t(3);
        std::memcpy(emit_buf + map_at, insn_map, num_mapped * sizeof *insn_map);
        t->insn_map  = reinterpret_cast<const uint32_t*>(emit_buf + map_at);
        t->num_insns = num_mapped;
        cc.shrink_last(emit_buf, map_at + num_mapped * sizeof *insn_map);
    }
    t->valid     = true;


    // Transfer pending link slots from the emitter to the trace.
    t->num_links = 0;
    {
        int start = (e.num_pending_links > Trace::MAX_LINKS)
                  ? e.num_pending_links - Trace::MAX_LINKS : 0;
        for (int i = start; i < e.num_pending_links; ++i)
            t->add_link(e.pending_links[i].patch_site,
                         e.pending_links[i].target_eip,
                         e.pending_links[i].budgeted);
    }

    // Transfer memory-op site table from emitter to trace (for VEH lookup).
    t->num_mem_sites = 0;
    for (int i = 0; i < e.num_mem_sites; ++i) {
        const auto& ms = e.mem_sites[i];
        t->add_mem_site(ms.host_offset, ms.guest_eip, ms.patch_len);
    }

    return t;
}

// ---------------------------------------------------------------------------
// generate_shared_stubs â€” pre-generate shared MMIO slow-path stubs.
//
// Layout:
//   3 shared tails (read_tail, write_tail, write_imm_tail) ~56 bytes each.
//   24 read helpers  = 8 regs Ã— 3 sizes (1, 2, 4 bytes)
//   24 write helpers = 8 regs Ã— 3 sizes
//   3 write_imm entries = 3 sizes (reads imm from R15D, set by per-site thunk)
//
// Each helper entry:
//   PUSHFQ; LEA RSP,[RSP-8]; save_all_gp; setup_args; JMP tail
// Each shared tail:
//   SUB RSP,32; MOVABS RAX,fn; CALL RAX; ADD RSP,32; load_all_gp;
//   LEA RSP,[RSP+8]; POPFQ; RET
//
// Total ~3 KB, fits in the 4 KB helper page.
// ---------------------------------------------------------------------------

void generate_shared_stubs(uint8_t* page, size_t page_cap, SharedStubs& out) {
    Emitter e(page, page_cap);

    // --- shared tails (one per MMIO dispatch function) ---

    auto emit_shared_tail = [&](void* fn) -> uint8_t* {
        uint8_t* entry = e.cur();
        // The helper is reached by CALL from a trace (RSP = 0 mod 16 inside
        // traces), so after its PUSHFQ + LEA-8 prologue RSP = 8 mod 16.
#ifdef _WIN32
        // 40 = 32 (shadow space) + 8 (realign to 16).
        e.emit8(0x48); e.emit8(0x83); e.emit8(0xEC); e.emit8(0x28); // SUB RSP, 40
#else
        // SysV: no shadow space, but the call still needs RSP = 0 mod 16.
        e.emit8(0x48); e.emit8(0x83); e.emit8(0xEC); e.emit8(0x08); // SUB RSP, 8
#endif
        e.emit8(0xFC);  // CLD: C code requires DF = 0 (POPFQ below restores it)
        // MOVABS RAX, fn  (REX.W=0x48, B8+0=0xB8, imm64)
        e.emit8(0x48); e.emit8(0xB8); e.emit64((uint64_t)(uintptr_t)fn);
        // CALL RAX  (FF /2 D0)
        e.emit8(0xFF); e.emit8(0xD0);
#ifdef _WIN32
        e.emit8(0x48); e.emit8(0x83); e.emit8(0xC4); e.emit8(0x28); // ADD RSP, 40
#else
        e.emit8(0x48); e.emit8(0x83); e.emit8(0xC4); e.emit8(0x08); // ADD RSP, 8
#endif
        emit_load_all_gp(e);
        emit_restore_flags(e);  // LEA RSP,[RSP+8]; POPFQ
        e.emit8(0xC3);          // RET
        return entry;
    };

    uint8_t* read_tail      = emit_shared_tail(reinterpret_cast<void*>(mmio_dispatch_read));
    uint8_t* write_tail     = emit_shared_tail(reinterpret_cast<void*>(mmio_dispatch_write));
    uint8_t* write_imm_tail = emit_shared_tail(reinterpret_cast<void*>(mmio_dispatch_write_imm));

    // --- helper entry emitter ---

    // arg2_from_r15: arg2 comes from R15D (set by a per-site thunk) instead
    // of an immediate: the store value for write_imm, or the destination
    // register plus MMIO_READ_* flags for extending loads.
    auto emit_helper_entry = [&](uint8_t reg_enc_or_r15, uint8_t size,
                                  bool is_load, bool is_write_imm,
                                  bool arg2_from_r15 = false) -> uint8_t* {
        uint8_t* entry = e.cur();

        // Prologue: save guest EFLAGS + all GP regs.
        emit_save_flags(e);     // PUSHFQ; LEA RSP,[RSP-8]
        emit_save_all_gp(e);

        // Setup C-call arguments.
        emit_ccall_arg0_ctx(e);          // arg0 = ctx  (R13)
        emit_ccall_arg1_pa(e);           // arg1 = PA   (R14D)

        if (is_write_imm || arg2_from_r15) {
            // arg2 = R15D (loaded by the per-site thunk)
#ifdef _WIN32
            // MOV R8D, R15D: REX=0x45(R+B), 0x89, mod=11 reg=7(R15) rm=0(R8) = 0xF8
            e.emit8(0x45); e.emit8(0x89); e.emit8(0xF8);
#else
            // MOV EDX, R15D: REX=0x44(R), 0x89, mod=11 reg=7(R15) rm=2(EDX) = 0xFA
            e.emit8(0x44); e.emit8(0x89); e.emit8(0xFA);
#endif
        } else {
            emit_ccall_arg2_imm(e, reg_enc_or_r15); // arg2 = reg_enc (immediate)
        }
        emit_ccall_arg3_imm(e, size);   // arg3 = size  (immediate)

        // JMP rel32 â†’ shared tail
        uint8_t* tail = is_write_imm ? write_imm_tail
                      : is_load      ? read_tail
                                     : write_tail;
        e.emit8(0xE9);
        int32_t rel = (int32_t)(tail - (e.cur() + 4));
        e.emit32((uint32_t)rel);

        return entry;
    };

    // --- emit 24 read helpers ---
    uint8_t sizes[] = { 1, 2, 4 };
    for (int r = 0; r < 8; ++r) {
        for (int si = 0; si < 3; ++si) {
            out.read_helpers[r][si] = emit_helper_entry(
                (uint8_t)r, sizes[si], /*is_load=*/true, /*is_write_imm=*/false);
        }
    }

    // --- emit 24 write helpers ---
    for (int r = 0; r < 8; ++r) {
        for (int si = 0; si < 3; ++si) {
            out.write_helpers[r][si] = emit_helper_entry(
                (uint8_t)r, sizes[si], /*is_load=*/false, /*is_write_imm=*/false);
        }
    }

    // --- emit 2 extending-load entries (MOVZX/MOVSX, byte and word source) ---
    for (int si = 0; si < 2; ++si) {
        out.read_ext_entries[si] = emit_helper_entry(
            0, sizes[si], /*is_load=*/true, /*is_write_imm=*/false,
            /*arg2_from_r15=*/true);
    }

    // --- emit 3 write_imm tail entries ---
    for (int si = 0; si < 3; ++si) {
        out.write_imm_tails[si] = emit_helper_entry(
            0, sizes[si], /*is_load=*/false, /*is_write_imm=*/true);
    }

    // --- exception exit stub ---
    // VEH redirects RIP here when a synchronous fault (e.g. #DE) occurs
    // mid-trace.  Saves all guest GP regs and returns to dispatch_trace
    // which will read stop_reason + next_eip set by the VEH handler.
    {
        out.exception_exit = e.cur();
        emit_save_all_gp(e);
        e.emit8(0xC3); // RET
    }

    // Indirect branch cache lookup.  Entered by JMP from a dynamic exit with
    // the guest registers saved to ctx (and still live), the target in
    // ctx->next_eip and the guest flags in RFLAGS.  Takes a cached target
    // while the link budget lasts and no stop is pending:
    //     mov ecx, [r13+link_budget] ; jrcxz ret
    //     lahf ; seto al ; mov r11d, eax           ; park the flags
    //     mov edx, [r13+next_eip] ; mov r9d, edx
    //     and r9d, IBTC_SIZE-1 ; shl r9d, 4 ; mov r10, [r13+ibtc]
    //     cmp [r10+r9], edx ; jne miss
    //     cmp dword [r13+stop_reason], 0 ; jne miss
    //     lea ecx, [rcx-1] ; mov [r13+link_budget], ecx
    //     mov r10, [r10+r9+8]
    //     mov eax, r11d ; add al, 0x7F ; sahf ; <load guest regs> ; jmp r10
    //   miss: mov eax, r11d ; add al, 0x7F ; sahf
    //   ret:  <load guest regs> ; ret
    {
        using namespace x64;
        static_assert(sizeof(GuestContext::IbtcEntry) == 16);
        out.indirect_exit = e.cur();
        mov(e, ECX, mem(R13, offsetof(GuestContext, link_budget)));
        e.emit8(0xE3); uint8_t* to_ret = e.cur(); e.emit8(0);        // JRCXZ ret
        lahf(e); seto_al(e);
        mov(e, R11d, EAX);
        mov(e, EDX, mem(R13, CTX_NEXT_EIP));
        mov(e, R9d, EDX);
        and_(e, R9d, int32_t(GuestContext::IBTC_SIZE - 1));
        e.emit8(0x41); e.emit8(0xC1); e.emit8(0xE1); e.emit8(4);     // SHL R9D, 4
        mov(e, R10, mem(R13, offsetof(GuestContext, ibtc)));
        cmp(e, EDX, mem(R10, R9, 1));
        e.emit8(0x75); uint8_t* miss1 = e.cur(); e.emit8(0);         // JNE miss
        cmp_dword(e, mem(R13, offsetof(GuestContext, stop_reason)), 0);
        e.emit8(0x75); uint8_t* miss2 = e.cur(); e.emit8(0);         // JNE miss
        lea(e, ECX, mem(RCX, -1));
        mov(e, mem(R13, offsetof(GuestContext, link_budget)), ECX);
        mov(e, R10, mem(R10, R9, 1, 8));
        mov(e, EAX, R11d); add_al(e, 0x7F); sahf(e);
        emit_load_all_gp(e);
        e.emit8(0x41); e.emit8(0xFF); e.emit8(0xE2);                 // JMP R10
        *miss1 = uint8_t(e.cur() - miss1 - 1);
        *miss2 = uint8_t(e.cur() - miss2 - 1);
        mov(e, EAX, R11d); add_al(e, 0x7F); sahf(e);
        *to_ret = uint8_t(e.cur() - to_ret - 1);
        emit_load_all_gp(e);
        e.emit8(0xC3);
    }

    xlog::print(xlog::Level::debug, "[mmio] generated %zu bytes of helpers in %zu-byte page\n",
            e.pos, page_cap);
}
