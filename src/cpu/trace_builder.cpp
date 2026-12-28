// TraceBuilder: decodes a run of guest instructions, computes flag
// liveness and emits host code for it, through the emit handlers
// (emit_handlers.cpp) and trace exits (trace_exits.cpp).

#include "trace_builder.hpp"
#include "trace_emit.hpp"
#include "log.hpp"
#include "executor.hpp"
#include "insn_dispatch.hpp"
#include "jit_helpers.hpp"
#include "disasm.hpp"
#include "cycle_cost.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

// BMI2 (SHRX) on the host, for the flag-free soft-TLB lookup;
// XERMU_NO_BMI2=1 turns it off (to compare the two lookups).
static bool host_has_bmi2() {
    static const bool has = [] {
#ifdef _MSC_VER
#pragma warning(suppress : 4996)
#endif
        if (const char* v = std::getenv("XERMU_NO_BMI2"); v && *v && *v != '0') return false;
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
        int r[4];
        __cpuidex(r, 0, 0);
        if (r[0] < 7) return false;
        __cpuidex(r, 7, 0);
        return (r[1] & (1 << 8)) != 0;
#elif defined(__x86_64__) || defined(__i386__)
        unsigned a, b, c, d;
        if (!__get_cpuid_count(7, 0, &a, &b, &c, &d)) return false;
        return (b & (1u << 8)) != 0;
#else
        return false;   // not an x86 host (no JIT backend there)
#endif
    }();
    return has;
}

TraceBuilder::TraceBuilder() {
    init_guest_decoder(decoder_);
    init_mnemonic_table();
#ifndef NDEBUG
    verify_decode = true;
#endif
#ifdef _MSC_VER
#pragma warning(suppress : 4996)
#endif
    if (const char* v = std::getenv("XERMU_DECODE_VERIFY")) verify_decode = *v && *v != '0';
}

// ---------------------------------------------------------------------------
// Static helpers — defined as class members to match the .hpp declarations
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

// ---------------------------------------------------------------------------
// Build entry point
// ---------------------------------------------------------------------------

// Whether the instruction stores to memory (explicit or implicit operands,
// e.g. PUSH, CALL, STOS; not LEA-style address operands).
static bool writes_memory(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    for (int i = 0; i < insn.operand_count; ++i)
        if (ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[i].mem.type == ZYDIS_MEMOP_TYPE_MEM &&
            (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE))
            return true;
    return false;
}

// Room for the host code of a trace at the guest limits (MAX_INSN_COUNT
// instructions, each with its memory sites and cold stubs):
// where a trace ends must depend on the guest code alone, never on how many
// host bytes it took (trace ends are where device ticks and interrupts can
// land under cycle time).  The host-buffer check in the emit loop is only a
// safety net, and warns.
static constexpr size_t MAX_TRACE_BYTES = size_t(1) << 20;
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

// XERMU_DECODE_VERIFY: decode `code` again and check that it gives the
// record the scan pass kept (Zydis zeroes the whole instruction and every
// operand slot, so the records compare bytewise).
void TraceBuilder::verify_reused_decode(const DecodedInsn& d, const uint8_t* code, size_t avail,
                                        uint32_t guest_pc) const {
    DecodedInsn again;
    const GuestDecode gd = decode_guest(decoder_, code, avail, again.insn, again.ops, &again.bytes);
    const bool same = gd == GuestDecode::ok &&
                      std::memcmp(&again.insn, &d.insn, sizeof again.insn) == 0 &&
                      std::memcmp(again.ops, d.ops, sizeof again.ops) == 0 &&
                      (again.bytes.raw == code) == (d.bytes.raw == code) &&
                      std::memcmp(again.bytes.raw, d.bytes.raw, d.insn.length) == 0;
    if (!same) {
        xlog::print(xlog::Level::error, "[trace] reused decode differs at %08X\n", guest_pc);
        std::abort();
    }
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
    // Phase 1: Pre-scan — decode instructions, extract flag metadata.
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
    // decoded_[i]: the scan's decode of instruction i (i < n_insns), which
    // the emit pass reuses; decoded_[MAX_INSN_COUNT]: the emit pass's own.
    if (!decoded_) decoded_.reset(new DecodedInsn[MAX_INSN_COUNT + 1]);

    // A trace ends before a hooked address (the run loop's hook check sees
    // it at the trace boundary); without hooks, the code is unchanged.
    const bool split_at_hooks = hooks && !hooks->empty();
    {
        const uint8_t* scan_pc       = code;
        uint32_t       scan_off      = 0;  // offset into code buffer
        uint32_t       scan_guest_pc = guest_eip;
        const uint32_t scan_page     = guest_eip & ~0xFFFu;
        int            scan_followed = 0;

        for (size_t i = 0; i < MAX_INSN_COUNT && i < max_insns; ++i) {
            if (scan_off >= code_len) break;
            if (split_at_hooks && scan_guest_pc != guest_eip && hooks->count(scan_guest_pc)) break;

            DecodedInsn&             d    = decoded_[n_insns];   // n_insns == i
            ZydisDecodedInstruction& insn = d.insn;
            ZydisDecodedOperand*     ops  = d.ops;
            const ZyanUSize avail = code_len - scan_off;   // decode_guest clamps to 15
            d.off = scan_off;

            // Undecodable or #UD (not on a Pentium III): see the emit phase.
            if (decode_guest(decoder_, scan_pc, avail, insn, ops, &d.bytes) != GuestDecode::ok) break;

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
            // An inline CLI/STI (cycle time) may leave the trace (the
            // privileged stop path), where every flag is live.
            if (ctx->cycle_time && (insn.mnemonic == ZYDIS_MNEMONIC_CLI || insn.mnemonic == ZYDIS_MNEMONIC_STI))
                tested |= ARITH_FLAGS;
            // REP string instructions do nothing (flags unchanged) when ECX = 0.
            if (insn.attributes & (ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE |
                                   ZYDIS_ATTRIB_HAS_REPNE))
                written = 0;

            InsnClassFlags icf = lookup_flags(insn.mnemonic);
            // Instructions with ICF_HAS_DISPATCH may clobber flags via the
            // SUB/ADD ESP sequences in PUSH/POP, or when the NOP sled is
            // patched to a CALL that invokes an MMIO stub.
            bool dispatch = (icf & ICF_HAS_DISPATCH) != 0;

            meta[n_insns++] = { insn.length, tested, written, dispatch, true, true };

            // The emit phase ends the trace here (end_after_store): the
            // flags must then be live after this instruction.
            if (end_after_store) {
                if (writes_memory(insn, ops)) break;
            }

            if (follow && scan_followed < MAX_FOLLOWED) {
                if (uint32_t target = follow_target(insn, ops, scan_guest_pc, guest_eip, code_len, hooks)) {
                    ++scan_followed;
                    scan_off      = target - guest_eip;
                    scan_pc       = code + scan_off;
                    scan_guest_pc = target;
                    continue;
                }
            }
            if ((icf & ICF_TERMINATOR) ||
                ((icf & ICF_PRIVILEGED) && !(ctx->cycle_time &&
                                             (insn.mnemonic == ZYDIS_MNEMONIC_CLI ||
                                              insn.mnemonic == ZYDIS_MNEMONIC_STI) && scan_guest_pc != guest_eip)))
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
    // Phase 3: Emit — generate host code, reusing the scan's decodes.
    // =================================================================
    uint8_t* emit_buf = cc.alloc(MAX_TRACE_BYTES);
    if (!emit_buf) { xlog::print(xlog::Level::warning, "[trace] code cache full\n"); return nullptr; }

    // The instruction map follows the code in the same allocation.
    uint64_t insn_map[MAX_INSN_COUNT];
    uint32_t num_mapped = 0;
    Emitter  e(emit_buf, MAX_TRACE_BYTES - sizeof insn_map - 8);
    e.paging       = (ctx->cr0 & 0x80000000u) != 0;  // CR0.PG at build time
    e.vwin         = e.paging && ctx->paged_fastmem;
    e.tlb_mask     = ctx->soft_tlb ? ctx->soft_tlb->mask : 0;
    if (ctx->soft_tlb) {
        // Addressed from R13 when it fits a disp32 with the entries' reach.
        const int64_t d = reinterpret_cast<intptr_t>(ctx->soft_tlb) - reinterpret_cast<intptr_t>(ctx);
        e.tlb_from_ctx = d > INT32_MIN + 0x400000 && d < INT32_MAX - 0x400000;
        e.tlb_disp     = e.tlb_from_ctx ? int32_t(d) : 0;
    }
    e.bmi2         = host_has_bmi2();
    std::vector<Emitter::ColdStub> cold_stubs;
    e.cold         = &cold_stubs;
    sites_.clear();
    e.sites        = &sites_;
    e.mem_handlers = ctx->mem_handlers;
    e.count_tlb_hits = ctx->stats != nullptr;
    e.link_back_edges = ctx->link_back_edges;
    // Without loop linking (spin heuristics) the budget is 0: no use.
    e.indirect_exit   = ctx->link_back_edges ? ctx->indirect_exit : nullptr;
    e.trace_eip    = guest_eip;
    e.ram_size     = ctx->ram_size;
    e.remap_va     = ctx->remap_va;
    e.remap_size   = ctx->remap_size;
    e.cycle_time   = ctx->cycle_time;
    const uint8_t* pc        = code;
    uint32_t       emit_off  = 0;  // offset into code buffer
    uint32_t       guest_pc  = guest_eip;
    const uint32_t page_base = guest_eip & ~0xFFFu;
    bool           done_flag = false;
    size_t         insn_idx  = 0;
    int            followed  = 0;
    uint32_t       guest_end = guest_eip;  // end of the last instruction translated
    // #NM checks (ctx->nm_checks): one before the first x87/MMX/SSE
    // instruction and one before the first WAIT.  CR0.TS only changes in the
    // run loop (MOV CR0, CLTS end the trace), so one check holds for the rest
    // of the trace; a TS-clear check also covers a later WAIT.
    const bool nm_checks = ctx->nm_checks;
    bool       nm_fpu_checked = false, nm_wait_checked = false;
    uint32_t   decodes_reused = 0, decodes_redone = 0;   // XERMU_CPU_STATS

    for (size_t n = 0; n < MAX_INSN_COUNT && n < max_insns && !done_flag; ++n) {
        // Safety: stop trace if buffer is nearly full.  Worst-case
        // per-instruction expansion with paging is ~300 bytes
        // (emit_translate_r14 + rewrite + epilog), plus its cold stubs
        // (emit_cold_stubs) and those of the instructions before it.
        if (e.pos + e.cold_reserve + 4 * sites_.size() + 512 + 2048 > e.cap) {
            static bool warned = false;
            if (!warned) {
                warned = true;
                xlog::print(xlog::Level::warning,
                            "[trace] host buffer full at %08X: this trace's end depends on host code size\n",
                            guest_pc);
            }
            emit_epilog_static(e, guest_pc);
            break;
        }

        if (emit_off >= code_len ||
            (split_at_hooks && guest_pc != guest_eip && hooks->count(guest_pc))) {
            emit_epilog_static(e, guest_pc);
            break;
        }

        ZyanUSize avail = code_len - emit_off;
        if (avail > 15) avail = 15;

        // The scan decoded instruction insn_idx at the same offset of the
        // same bytes with the same decoder and the same `avail` (clamped to
        // 15 alike), so its record is what decoding again would give; where
        // the paths could part (they follow the same rules, but this does
        // not rely on it), decode again.
        const DecodedInsn* d;
        GuestDecode        gd;
        if (insn_idx < n_insns && decoded_[insn_idx].off == emit_off) {
            d  = &decoded_[insn_idx];
            gd = GuestDecode::ok;   // the scan keeps only ok decodes
            ++decodes_reused;
            if (verify_decode) verify_reused_decode(*d, pc, avail, guest_pc);
        } else {
            DecodedInsn& own = decoded_[MAX_INSN_COUNT];
            gd = decode_guest(decoder_, pc, avail, own.insn, own.ops, &own.bytes);
            d  = &own;
            ++decodes_redone;
        }
        const ZydisDecodedInstruction& insn = d->insn;
        const ZydisDecodedOperand*     ops  = d->ops;
        const uint8_t* insn_raw = d->bytes.raw;   // pc, or the bytes with 66h dropped (decode_guest)
        if (gd == GuestDecode::undecodable) {
            // Decode failed. If we are near the end of the available code
            // (page boundary), just end the trace → the instruction may
            // span into the next page. The run loop will re-enter on the
            // next iteration with the correct page mapping.
            if (avail < 15) {
                emit_epilog_static(e, guest_pc);
                break;
            }
            // Truly undecodable instruction → #UD.
            emit_save_all_gp(e);
            emit_save_eflags(e);
            emit_write_next_eip_imm(e, guest_pc);
            emit_stop_exit(e, StopReason::invalid_opcode);
            x64::ret(e);
            break;
        }

        if (log_insns) {
            char text[160];
            format_guest_insn(text, sizeof text, guest_pc, pc, insn, ops);
            xlog::print(xlog::Level::info, "[insn] %s%s\n", text,
                        gd == GuestDecode::not_p3 ? "  (#UD: not on the guest CPU)" : "");
        }

        // An extension the guest CPU lacks (SSE2 on a Pentium III...) → #UD.
        if (gd == GuestDecode::not_p3) {
            emit_save_all_gp(e);
            emit_save_eflags(e);
            emit_write_next_eip_imm(e, guest_pc);
            emit_stop_exit(e, StopReason::invalid_opcode);
            x64::ret(e);
            break;
        }

        uint32_t pc_after = guest_pc + insn.length;
        guest_end = pc_after;
        if (e.cycle_time) {
            e.cyc_exit = e.cyc_sum.add(insn, ops);
        }
        e.fault_eip = guest_pc; // for paging fault exit stubs
        insn_map[num_mapped++] = uint64_t(e.pos) | (uint64_t(guest_pc - guest_eip) << 32);
        for (unsigned p = 0; p < ctx->host_pad; ++p) e.emit8(0x90);
        // Paged fastmem: an instruction whose accesses met a page the window
        // does not map (Executor::vwin_tlb_eips_) resolves them through the
        // soft TLB, as AH..BH forms do (HighByteResolve), not by faulting.
        if (e.vwin && !ctx->mem_handlers) {
            const bool tlb = tlb_eips && tlb_eips->count(guest_pc) != 0;
            e.mem_handlers = tlb;
            e.resolve_mmio_only = tlb;
        }
        // Flag liveness from Phase 2 (conservative past its scan).
        const bool known = insn_idx < n_insns;
        e.flags_live_in  = !known || meta[insn_idx].flags_live_in;
        e.flags_live_out = !known || meta[insn_idx].flags_live_out;
        e.park_flags     = e.flags_live_in;
        if (nm_checks && !nm_fpu_checked) {
            const NmClass nc = nm_class(insn);
            if (nc == NmClass::fpu) {
                emit_nm_check(e, CTX_NM_TRAP, guest_pc, e.flags_live_in);
                nm_fpu_checked = true;
            } else if (nc == NmClass::wait && !nm_wait_checked) {
                emit_nm_check(e, CTX_NM_WAIT, guest_pc, e.flags_live_in);
                nm_wait_checked = true;
            }
        }

        // Look up the instruction's class via O(1) dispatch table
        InsnClassFlags icf = lookup_flags(insn.mnemonic);

        // ---- Near branch with a 16-bit operand size: interpreted ----
        if ((icf & ICF_TERMINATOR) && is_near_branch16(insn)) {
            emit_save_all_gp(e);
            emit_save_eflags(e);
            emit_write_next_eip_imm(e, guest_pc);
            emit_stop_exit(e, StopReason::privileged);
            x64::ret(e);
            done_flag = true;
            goto advance;
        }

        // ---- Far JMP ptr16:32: the run loop loads CS (a pushed CS, an
        //      interrupt frame's, carries the selector) ----
        if (insn.mnemonic == ZYDIS_MNEMONIC_JMP && ops[0].type == ZYDIS_OPERAND_TYPE_POINTER) {
            emit_save_all_gp(e);
            emit_save_eflags(e);
            emit_write_next_eip_imm(e, guest_pc);
            emit_stop_exit(e, StopReason::privileged);
            x64::ret(e);
            done_flag = true;
            goto advance;
        }

        // ---- JMP/CALL the trace continues through ----
        if (follow && followed < MAX_FOLLOWED) {
            if (uint32_t target = follow_target(insn, ops, guest_pc, guest_eip, code_len, hooks)) {
                ++followed;
                if (insn.mnemonic == ZYDIS_MNEMONIC_CALL)
                    emit_push_imm32(e, pc_after);  // the return address
                emit_off = target - guest_eip;
                pc       = code + emit_off;
                guest_pc = target;
                ++insn_idx;
                e.cyc_pre = e.cyc_exit;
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
                    emit_helper_fault_check(e);
                    emit_charge_cycles(e, e.cyc_exit);
                    x64::ret(e);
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
                // Reload GP regs from ctx (C call clobbered EAX/ECX/EDX).
                emit_load_all_gp(e);
                emit_helper_fault_check(e);
                // Restore guest EFLAGS into host RFLAGS from ctx->eflags.
                x64::mov(e, x64::R14d, x64::mem(x64::R13, CTX_EFLAGS));
                x64::push(e, x64::R14);
                x64::popfq(e);  // set host EFLAGS
                emit_charge_cycles(e, e.cyc_exit);
                x64::ret(e);
                break;
            case ZYDIS_MNEMONIC_CALL:
                emit_call_exit(e, insn, ops, pc_after, ctx);
                break;
            case ZYDIS_MNEMONIC_JMP:
                emit_jmp_exit(e, insn, ops, pc_after, ctx);
                break;
            case ZYDIS_MNEMONIC_JCXZ:
            case ZYDIS_MNEMONIC_JECXZ:
            case ZYDIS_MNEMONIC_LOOP:
            case ZYDIS_MNEMONIC_LOOPE:
            case ZYDIS_MNEMONIC_LOOPNE: {
                uint32_t taken_eip = pc_after;
                for (int i = 0; i < (int)insn.operand_count; ++i) {
                    if (ops[i].type == ZYDIS_OPERAND_TYPE_IMMEDIATE &&
                        ops[i].imm.is_relative) {
                        taken_eip = pc_after +
                            (uint32_t)(int32_t)ops[i].imm.value.s;
                        break;
                    }
                }
                emit_counter_branch_exit(e, insn.mnemonic, insn.address_width == 16,
                                         taken_eip, pc_after);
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
            emit_stop_exit(e, StopReason::invalid_opcode);
            x64::ret(e);
            done_flag = true;
            goto advance;
        }

        // ---- CLI / STI: in the trace where that is exact (cycle time) ----
        // if_inline_helper sets IF and charges the cycles the privileged
        // stop would have charged (the trace's so far, the CLI/STI's
        // included; the sum then starts again, as at a new trace), or
        // returns 0 when the stop would have done more (a device tick, I/O
        // costs, an interrupt for STI to let in): then the stop path below
        // runs as before.
        // Not without cycle time: there guest time counts dispatches, whose
        // ends depend on where traces end and which are linked, so a trace
        // that runs on past the CLI/STI would move device ticks.
        // Not as the trace's first instruction: a stop there leaves EIP at
        // the trace's start, and the run loop's spin heuristics would judge
        // the trace's code after the CLI/STI; such a trace stays the stop
        // alone, as before.
        // STI only with another instruction of the trace after it: an STI
        // that sets IF lets interrupts in only after the next instruction
        // (the interrupt shadow), and interrupts are taken between
        // dispatches, so that instruction must run in this one.  (An STI
        // that finds an interrupt waiting takes the stop, and the run loop
        // runs the next instruction alone before taking it.)
        if (e.cycle_time && (insn.mnemonic == ZYDIS_MNEMONIC_CLI ||
                             (insn.mnemonic == ZYDIS_MNEMONIC_STI && insn_idx + 1 < n_insns)) &&
            guest_pc != guest_eip) {
            const uint32_t arg = (insn.mnemonic == ZYDIS_MNEMONIC_STI ? 0x80000000u : 0u) |
                                 (e.cyc_exit & 0x7FFFFFFFu);
            emit_save_all_gp(e);
            emit_ccall_arg0_ctx(e);
            emit_ccall_arg1_imm(e, arg);
            emit_call_abs(e, reinterpret_cast<void*>(if_inline_helper));  // keeps RFLAGS
            x64::mov(e, x64::ECX, x64::EAX);
            x64::jrcxz(e);                    // 0: the stop path
            uint8_t* to_stop = e.cur() - 1;
            emit_load_all_gp(e);
            x64::jmp32(e);
            uint8_t* to_cont = e.cur() - 4;
            *to_stop = uint8_t(e.cur() - to_stop - 1);
            // The stop: the guest registers back in host registers (the
            // call clobbered them), its flags are in RFLAGS.
            emit_load_all_gp(e);
            emit_save_all_gp(e);
            emit_save_eflags(e);
            emit_write_next_eip_imm(e, guest_pc);
            emit_stop_exit(e, StopReason::privileged);
            x64::ret(e);
            const int32_t rel = int32_t(e.cur() - (to_cont + 4));
            std::memcpy(to_cont, &rel, 4);
            e.cyc_committed += e.cyc_exit;
            e.cyc_sum  = {};
            e.cyc_exit = 0;
            goto advance;
        }

        // ---- Privileged ----
        if (icf & ICF_PRIVILEGED) {
            emit_save_all_gp(e);
            emit_save_eflags(e);
            emit_write_next_eip_imm(e, guest_pc);
            emit_stop_exit(e, StopReason::privileged);
            x64::ret(e); // RET — run loop calls handle_privileged()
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
            emit_stop_exit(e, StopReason::privileged);
            x64::ret(e);
            done_flag = true;
            goto advance;
        }

        // ---- MOV CRn / MOV DRn — privileged, but shares MNEMONIC_MOV ----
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
                emit_stop_exit(e, StopReason::privileged);
                x64::ret(e);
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
                emit_stop_exit(e, StopReason::privileged);
                x64::ret(e);
                done_flag = true;
                goto advance;
            }
        }

        // ---- NOP, in every form: 90, 66 90, the multi-byte 0F 1F /0 with
        //      any prefixes, ModRM, SIB and displacement (compilers' padding,
        //      e.g. 66 2E 0F 1F 84 00 00 00 00 00), the 0F 19..1E hint
        //      space.  Its memory operand is never accessed, so nothing is
        //      rewritten: a one-byte host NOP keeps the instruction map
        //      distinct.  (F3 90 decodes as PAUSE.) ----
        if (insn.mnemonic == ZYDIS_MNEMONIC_NOP) {
            e.emit8(0x90);
            goto advance;
        }

        // ---- PREFETCHh (SSE): a hint that never faults and has no
        //      architectural effect, so nothing touches guest memory (Linux
        //      prefetches through NULL list pointers and would retry a #PF
        //      forever in its prefetch-erratum check). ----
        if (insn.mnemonic == ZYDIS_MNEMONIC_PREFETCHNTA || insn.mnemonic == ZYDIS_MNEMONIC_PREFETCHT0 ||
            insn.mnemonic == ZYDIS_MNEMONIC_PREFETCHT1 || insn.mnemonic == ZYDIS_MNEMONIC_PREFETCHT2) {
            e.emit8(0x90);
            goto advance;
        }

        // ---- Dispatch table handler ----
        {
            // A REP prefix on BSF/BSR is ignored by a Pentium III, but the
            // host reads F3 0F BC/BD as TZCNT/LZCNT.  Copy the bytes with
            // that prefix turned into DS (0x3E, a null prefix in 64-bit
            // mode), so the length and every decoded offset stay the same.
            const uint8_t* raw = insn_raw;
            uint8_t patched[ZYDIS_MAX_INSTRUCTION_LENGTH];
            if (insn.mnemonic == ZYDIS_MNEMONIC_BSF || insn.mnemonic == ZYDIS_MNEMONIC_BSR) {
                std::memcpy(patched, insn_raw, insn.length);
                for (uint8_t i = 0; i < insn.raw.prefix_count; ++i)
                    if (patched[i] == 0xF3 || patched[i] == 0xF2) patched[i] = 0x3E;
                raw = patched;
            }
            const InsnClass* ic = lookup_insn_class(insn.mnemonic);
            if (ic && ic->handler) {
                bool save = false;  // helper calls preserve flags (emit_call_abs)
                if (!ic->handler(e, insn, ops, raw, ctx, save)) {
                    // Handler rejected this form → #UD.
                    emit_save_all_gp(e);
                    emit_save_eflags(e);
                    emit_write_next_eip_imm(e, guest_pc);
                    emit_stop_exit(e, StopReason::invalid_opcode);
                    x64::ret(e);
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
                if (!emit_handler_fpu_mem(e, insn, ops, raw, ctx, save)) {
                    emit_save_all_gp(e);
                    emit_save_eflags(e);
                    emit_write_next_eip_imm(e, guest_pc);
                    emit_stop_exit(e, StopReason::invalid_opcode);
                    x64::ret(e);
                    done_flag = true;
                }
                goto advance;
            }
            emit_register_form(e, insn, ops, raw);
        }

    advance:
        e.cyc_pre = e.cyc_exit;
        pc       += insn.length;
        emit_off += insn.length;
        guest_pc  = pc_after;
        ++insn_idx;

        if (end_after_store && !done_flag && writes_memory(insn, ops)) {
            emit_epilog_static(e, guest_pc);
            done_flag = true;
        }

        if (!done_flag && (guest_pc & ~0xFFFu) != page_base) {
            emit_epilog_static(e, guest_pc);
            done_flag = true;
        }
    }

    if (e.vwin && !ctx->mem_handlers) e.mem_handlers = e.resolve_mmio_only = false;
    if (ctx->stats) {
        ctx->stats->add(CpuStats::DECODE_REUSED, decodes_reused);
        ctx->stats->add(CpuStats::DECODE_REDONE, decodes_redone);
    }
    if (!done_flag)
        emit_epilog_static(e, guest_pc);
    emit_cold_stubs(e);   // after the last exit: reached only by their jumps

    Trace* t = arena.alloc();
    if (!t) return nullptr;

    t->guest_eip = guest_eip;
    t->code_pa   = guest_eip;
    // The span of guest code bytes, including the terminator (followed
    // jumps only go forward on the page, so this covers them all).
    t->guest_len = guest_end - guest_eip;
    t->host_code = emit_buf;
    t->host_size = (uint32_t)e.pos;
    // XERMU_JIT_DUMP=<dir>: each trace's host code as <dir>/<eip>_<n>.bin
    // (e.g. ndisasm -b 64), for debugging the emitters.
    static const char* const dump_dir = [] {
#ifdef _MSC_VER
#pragma warning(suppress : 4996)
#endif
        const char* d = std::getenv("XERMU_JIT_DUMP");
        return d && *d ? d : nullptr;
    }();
    if (dump_dir) {
        static uint32_t dumped = 0;
        char path[512];
        std::snprintf(path, sizeof path, "%s/%08X_%u.bin", dump_dir, guest_eip, dumped++);
#ifdef _MSC_VER
#pragma warning(suppress : 4996)
#endif
        if (FILE* f = std::fopen(path, "wb")) { std::fwrite(emit_buf, 1, e.pos, f); std::fclose(f); }
    }
    {   // insn_map, then the mem sites, after the code
        const size_t map_at   = (e.pos + 7) & ~size_t(7);
        const size_t sites_at = map_at + num_mapped * sizeof *insn_map;
        const size_t end      = sites_at + sites_.size() * sizeof(Trace::MemSite);
        assert(end <= MAX_TRACE_BYTES);
        std::memcpy(emit_buf + map_at, insn_map, num_mapped * sizeof *insn_map);
        t->insn_map      = reinterpret_cast<const uint64_t*>(emit_buf + map_at);
        t->num_insns     = num_mapped;
        t->mem_sites     = reinterpret_cast<Trace::MemSite*>(emit_buf + sites_at);
        std::copy(sites_.begin(), sites_.end(), t->mem_sites);
        t->num_mem_sites = uint32_t(sites_.size());
        cc.shrink_last(emit_buf, end);
    }
    t->valid     = true;
    t->loop_cycles = e.loop_cycles;


    // Transfer pending link slots from the emitter to the trace.
    t->num_links = 0;
    {
        int start = (e.num_pending_links > Trace::MAX_LINKS)
                  ? e.num_pending_links - Trace::MAX_LINKS : 0;
        for (int i = start; i < e.num_pending_links; ++i)
            t->add_link(e.pending_links[i].patch_site,
                         e.pending_links[i].target_eip,
                         e.pending_links[i].budgeted,
                         e.pending_links[i].ic);
    }

    return t;
}

