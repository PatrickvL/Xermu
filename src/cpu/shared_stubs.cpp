// The shared stubs in the helper page next to the code cache.

#include "trace_builder.hpp"
#include "trace_emit.hpp"
#include "log.hpp"
#include "executor.hpp"
#include "insn_dispatch.hpp"
#include "jit_helpers.hpp"
#include <cstdio>
#include <cstring>
#include <cstdlib>

// ---------------------------------------------------------------------------
// generate_shared_stubs — pre-generate shared MMIO slow-path stubs.
//
// Layout:
//   3 shared tails (read_tail, write_tail, write_imm_tail) ~56 bytes each.
//   24 read helpers  = 8 regs × 3 sizes (1, 2, 4 bytes)
//   24 write helpers = 8 regs × 3 sizes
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

void generate_shared_stubs(uint8_t* page, size_t page_cap, SharedStubs& out, bool cycle_time) {
    Emitter e(page, page_cap);

    // --- shared tails (one per MMIO dispatch function) ---

    auto emit_shared_tail = [&](void* fn) -> uint8_t* {
        uint8_t* entry = e.cur();
        // The helper is reached by CALL from a trace (RSP = 0 mod 16 inside
        // traces), so after its PUSHFQ + LEA-8 prologue RSP = 8 mod 16.
#ifdef _WIN32
        // 40 = 32 (shadow space) + 8 (realign to 16).
        x64::alu(e, x64::Alu::sub, x64::RSP, 40);
#else
        // SysV: no shadow space, but the call still needs RSP = 0 mod 16.
        x64::alu(e, x64::Alu::sub, x64::RSP, 8);
#endif
        x64::cld(e);  // C code requires DF = 0 (POPFQ below restores it)
        emit_spill_xmm(e);  // guest SSE state survives the call
        x64::movabs(e, x64::RAX, (uint64_t)(uintptr_t)fn);
        x64::call(e, x64::RAX);
        emit_clear_jit_call_rsp(e);
        emit_reload_xmm(e);
#ifdef _WIN32
        x64::alu(e, x64::Alu::add, x64::RSP, 40);
#else
        x64::alu(e, x64::Alu::add, x64::RSP, 8);
#endif
        emit_load_all_gp(e);
        emit_restore_flags(e);  // LEA RSP,[RSP+8]; POPFQ
        x64::ret(e);          // RET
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

        // [RSP] is the return address into the trace: record it for fault
        // attribution (lea r9, [rsp + 8]; mov [r13 + jit_call_rsp], r9).
        x64::lea(e, x64::R9, x64::mem(x64::RSP, 8));
        x64::mov(e, x64::mem(x64::R13, (int32_t)offsetof(GuestContext, jit_call_rsp)), x64::R9);

        // Prologue: save guest EFLAGS + all GP regs.
        emit_save_flags(e);     // PUSHFQ; LEA RSP,[RSP-8]
        emit_save_all_gp(e);

        // Setup C-call arguments.
        emit_ccall_arg0_ctx(e);          // arg0 = ctx  (R13)
        emit_ccall_arg1_pa(e);           // arg1 = PA   (R14D)

        if (is_write_imm || arg2_from_r15) {
            // arg2 = R15D (loaded by the per-site thunk)
#ifdef _WIN32
            x64::mov(e, x64::R8d, x64::R15d);
#else
            x64::mov(e, x64::EDX, x64::R15d);
#endif
        } else {
            emit_ccall_arg2_imm(e, reg_enc_or_r15); // arg2 = reg_enc (immediate)
        }
        emit_ccall_arg3_imm(e, size);   // arg3 = size  (immediate)

        // JMP rel32 → shared tail
        uint8_t* tail = is_write_imm ? write_imm_tail
                      : is_load      ? read_tail
                                     : write_tail;
        x64::jmp32(e, (int32_t)(tail - (e.cur() + 5)));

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
        x64::ret(e); // RET
    }

    // Indirect branch cache lookup.  Entered by JMP from a dynamic exit with
    // the guest registers saved to ctx (and still live), the target in
    // ctx->next_eip and the guest flags in RFLAGS.  Takes a cached target
    // while the link budget lasts and no stop is pending:
    //     mov ecx, [r13+link_budget] ; jrcxz ret
    //     lahf ; seto al ; mov r11d, eax           ; park the flags
    //     mov edx, [r13+next_eip] ; imul r9d, edx, IBTC_HASH
    //     shr r9d, 32-IBTC_BITS ; shl r9d, 5           ; the set (ibtc_set)
    //     mov r10, [r13+ibtc]
    //     cmp [r10+r9], edx ; je hit ; add r9d, 16    ; way 0, else way 1
    //     cmp [r10+r9], edx ; jne miss
    //   hit:
    //     cmp dword [r13+stop_reason], 0 ; jne miss
    //     lea ecx, [rcx-1] ; mov [r13+link_budget], ecx
    //     mov r10, [r10+r9+8]
    //     mov eax, r11d ; add al, 0x7F ; sahf ; <load guest regs> ; jmp r10
    //   miss: mov eax, r11d ; add al, 0x7F ; sahf
    //   ret:  <load guest regs> ; ret
    // With cycle time the exit has charged its cycles, and the stub follows
    // the cache while cycles_left is not negative (see emit_link_slot):
    //     mov ecx, [r13+cycles_left+4] ; lea ecx, [rcx+1] ; jrcxz ret
    // and leaves link_budget alone.
    {
        using namespace x64;
        static_assert(sizeof(GuestContext::IbtcEntry) == 16 && GuestContext::IBTC_WAYS == 2);
        out.indirect_exit = e.cur();
        if (cycle_time) {
            mov(e, ECX, mem(R13, int32_t(offsetof(GuestContext, cycles_left) + 4)));
            lea(e, ECX, mem(RCX, 1));
        } else {
            mov(e, ECX, mem(R13, offsetof(GuestContext, link_budget)));
        }
        jrcxz(e); uint8_t* to_ret = e.cur() - 1;                      // JRCXZ ret
        lahf(e); seto_al(e);
        mov(e, R11d, EAX);
        mov(e, EDX, mem(R13, CTX_NEXT_EIP));
        imul(e, R9d, EDX, int32_t(GuestContext::IBTC_HASH));
        shr(e, R9d, uint8_t(32 - GuestContext::IBTC_BITS));
        shl(e, R9d, 5);
        mov(e, R10, mem(R13, offsetof(GuestContext, ibtc)));
        cmp(e, EDX, mem(R10, R9, 1));
        jcc8(e, Cond::e); uint8_t* hit = e.cur() - 1;                // JE hit
        alu(e, Alu::add, R9d, 16);
        cmp(e, EDX, mem(R10, R9, 1));
        jcc8(e, Cond::ne); uint8_t* miss1 = e.cur() - 1;             // JNE miss
        *hit = uint8_t(e.cur() - hit - 1);
        cmp_dword(e, mem(R13, offsetof(GuestContext, stop_reason)), 0);
        jcc8(e, Cond::ne); uint8_t* miss2 = e.cur() - 1;             // JNE miss
        if (!cycle_time) {
            lea(e, ECX, mem(RCX, -1));
            mov(e, mem(R13, offsetof(GuestContext, link_budget)), ECX);
        }
        mov(e, R10, mem(R10, R9, 1, 8));
        mov(e, EAX, R11d); add_al(e, 0x7F); sahf(e);
        emit_load_all_gp(e);
        jmp(e, R10);
        *miss1 = uint8_t(e.cur() - miss1 - 1);
        *miss2 = uint8_t(e.cur() - miss2 - 1);
        mov(e, EAX, R11d); add_al(e, 0x7F); sahf(e);
        *to_ret = uint8_t(e.cur() - to_ret - 1);
        emit_load_all_gp(e);
        x64::ret(e);
    }

    xlog::print(xlog::Level::debug, "[mmio] generated %zu bytes of helpers in %zu-byte page\n",
            e.pos, page_cap);
    if (e.pos > page_cap) {  // Emitter checks bounds only in debug builds
        xlog::print(xlog::Level::error, "[mmio] shared stubs overflow the helper page (%zu > %zu bytes)\n",
                    e.pos, page_cap);
        std::abort();
    }
}
