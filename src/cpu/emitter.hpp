#pragma once
#include "context.hpp"
#include "x64.hpp"
#include "cycle_cost.hpp"
#include "trace.hpp"
#include <cstdint>
#include <cstring>
#include <cassert>
#include <vector>
#include <Zydis/Zydis.h>

// ---------------------------------------------------------------------------
// Raw byte emitter
// ---------------------------------------------------------------------------

struct Emitter {
    uint8_t* buf;
    size_t   pos;
    size_t   cap;
    bool     paging   = false; // true when CR0.PG is set at build time
    bool     vwin     = false; // paging on paged fastmem: R12 = ctx->jit_base, [R12+VA]
    uint32_t tlb_mask = 0;     // SoftTlb::mask (with paging)
    // The soft TLB as a displacement from R13 (ctx->soft_tlb - ctx), when
    // it fits a disp32 (tlb_from_ctx); else the JIT code loads the pointer.
    bool     tlb_from_ctx = false;
    int32_t  tlb_disp     = 0;
    bool     bmi2         = false;  // host has SHRX: flag-free lookups
    bool     mem_handlers = false; // MemoryMode::handlers: resolve every access
    bool     resolve_mmio_only = false; // fastmem AH..BH form: resolve only MMIO (HighByteResolve)
    bool     count_tlb_hits = false; // XERMU_CPU_STATS: soft-TLB hits counted inline
    bool     link_back_edges = false; // budget-check backward link slots
    // Guest status flags live before / after the current instruction, and
    // whether the inline checks must preserve them (emit_park_flags).
    bool     flags_live_in  = true;
    bool     flags_live_out = true;
    bool     park_flags     = true;
    uint32_t trace_eip    = 0;     // guest EIP of the trace being built
    uint32_t ram_size     = 0;     // guest RAM bytes (handler-mode RAM check)
    uint32_t remap_va     = 0;     // identity remap (GuestContext::remap_*):
    uint32_t remap_size   = 0;     //   not plain RAM for the inline check
    // Cold code: the soft-TLB miss and page-straddle paths of the paged
    // accesses, emitted after the trace's last exit (emit_cold_stubs) so that
    // a TLB hit runs straight through.  Each stub returns into the trace.
    struct ColdStub {
        uint8_t* miss_rel;      // rel32 of the tag compare's JNE
        uint8_t* resume;        // after the hit path: R14D = PA
        uint32_t fault_eip;
        uint32_t size;          // > 1: the access may straddle pages
        uint32_t split_access;  // mem_access_split's access bits (size > 1)
        bool     is_write;      // write TLB
        bool     parked;        // guest flags parked (emit_park_flags)
        bool     flag_free;     // flag-free lookup: guest RCX in R15, flags intact
        bool     store;         // the straddling path runs a copy of the store
        uint8_t* split_done;    // load: after the access setup (R14 = host pointer)
        uint8_t* store_resume;  // store: after the store and its commit check
        std::vector<uint8_t> store_code;  // store: the instruction's code
    };
    std::vector<ColdStub>* cold = nullptr;   // required with paging
    size_t   cold_reserve = 0;               // bytes the stubs may take
    // Paged store that may straddle pages: its stub (filled in by
    // emit_guest_access_done), and where the instruction's code starts.
    int      split_store_stub = -1;
    size_t   split_store_op   = 0;
    uint32_t fault_eip = 0;    // guest EIP for #PF exit on translate fault
    uint8_t* indirect_exit = nullptr;  // indirect branch cache stub, or null
    // Cycle time (GuestContext::cycle_time): Pentium III cycles of the
    // trace's instructions before the current one (cyc_pre) and including it
    // (cyc_exit, what an exit after it charges), and what an exit back to
    // the trace's start charges (Trace::loop_cycles).  cyc_sum sums the
    // instructions (cycle_cost.hpp); cyc_exit is its cycles.
    bool     cycle_time  = false;
    p6_cost::TraceCycles cyc_sum;
    uint32_t cyc_pre     = 0;
    uint32_t cyc_exit    = 0;
    uint32_t loop_cycles = 0;
    uint32_t cyc_committed = 0;   // charged by inline CLI/STI before cyc_sum restarted

    // Pending link slots collected during trace emission.
    // Transferred to the Trace after building.
    struct PendingLink {
        uint8_t* patch_site;
        uint32_t target_eip;
        bool     budgeted;
        uint8_t* ic;   // Trace::LinkSlot::ic
    };
    static constexpr int MAX_PENDING_LINKS = 4;
    PendingLink pending_links[MAX_PENDING_LINKS] = {};
    int num_pending_links = 0;

    // The trace's memory-op sites (Trace::MemSite), in host order: a
    // scratch table the builder reuses (none in thunks).  For patchable
    // sites host_off is the start of the region and plen its bytes
    // (fastmem insn + pad NOPs); plen 0: not patchable (ALU/FPU/SSE).
    std::vector<Trace::MemSite>* sites = nullptr;
    void add_mem_site(uint32_t host_off, uint32_t plen = 0, bool rmw = false) {
        assert(host_off < (1u << 20) && plen < 64);
        assert(!sites || sites->empty() || sites->back().host_offset() < host_off);
        if (sites) sites->push_back(Trace::MemSite::make(host_off, plen, rmw));
    }

    void add_pending_link(uint8_t* site, uint32_t target, bool budgeted = false, uint8_t* ic = nullptr) {
        if (num_pending_links < MAX_PENDING_LINKS)
            pending_links[num_pending_links++] = { site, target, budgeted, ic };
    }

    Emitter(uint8_t* b, size_t c) : buf(b), pos(0), cap(c) {}

    void emit8 (uint8_t  v) { assert(pos < cap); buf[pos++] = v; }
    void emit32(uint32_t v) {
        assert(pos + 4 <= cap);
        memcpy(buf + pos, &v, 4); pos += 4;
    }
    void emit64(uint64_t v) {
        assert(pos + 8 <= cap);
        memcpy(buf + pos, &v, 8); pos += 8;
    }
    void copy(const uint8_t* src, size_t n) {
        assert(pos + n <= cap);
        memcpy(buf + pos, src, n); pos += n;
    }

    uint8_t* cur() const { return buf + pos; }

    // Reserve 4 bytes for a rel32 patch site and return its address.
    uint8_t* reserve_rel32() {
        uint8_t* p = cur(); emit32(0); return p;
    }

    // Backpatch a rel32 to jump to `target`.
    // The rel32 field is at `site`; the instruction ends 4 bytes after it.
    static void patch_rel32(uint8_t* site, const uint8_t* target) {
        int32_t delta = (int32_t)(target - (site + 4));
        memcpy(site, &delta, 4);
    }
};

// Pad the current emission point up to `min_len` bytes from `start_pos`
// with single-byte NOPs (0x90).  Used to ensure patchable fastmem regions
// are at least 5 bytes (enough for a CALL rel32).
inline void emit_pad_to(Emitter& e, size_t start_pos, size_t min_len) {
    while (e.pos - start_pos < min_len) e.emit8(0x90);
}

// ---------------------------------------------------------------------------
// x86-64 REX prefix constants (0x40 | W<<3 | R<<2 | X<<1 | B)
// ---------------------------------------------------------------------------
constexpr uint8_t REX_B   = 0x41;   // R13/R14/R15 in r/m or SIB base
constexpr uint8_t REX_XB  = 0x43;   // R13 base + extended SIB index (R12)
constexpr uint8_t REX_R   = 0x44;   // R8-R15 in ModRM.reg
constexpr uint8_t REX_RB  = 0x45;   // extended reg + extended r/m (R14/R13)
constexpr uint8_t REX_W   = 0x48;   // 64-bit operand size
constexpr uint8_t REX_WB  = 0x49;   // 64-bit + extended r/m
constexpr uint8_t REX_WR  = 0x4C;   // 64-bit + extended reg
constexpr uint8_t REX_WRB = 0x4D;   // 64-bit + extended reg + extended r/m

// ---------------------------------------------------------------------------
// Register helpers
// ---------------------------------------------------------------------------

// Map Zydis 32-bit register enum to [0..7] x86 encoding index.
// Returns false for registers we don't handle (segment, MMX, XMM, etc.).
inline bool reg32_enc(ZydisRegister r, uint8_t& out) {
    switch (r) {
        case ZYDIS_REGISTER_EAX: out = 0; return true;
        case ZYDIS_REGISTER_ECX: out = 1; return true;
        case ZYDIS_REGISTER_EDX: out = 2; return true;
        case ZYDIS_REGISTER_EBX: out = 3; return true;
        case ZYDIS_REGISTER_ESP: out = 4; return true;
        case ZYDIS_REGISTER_EBP: out = 5; return true;
        case ZYDIS_REGISTER_ESI: out = 6; return true;
        case ZYDIS_REGISTER_EDI: out = 7; return true;
        default: return false;
    }
}

// Map any guest GP register (8/16/32-bit) to its 3-bit encoding.
// For 8-bit: only low registers (AL/CL/DL/BL) are supported because
// AH/CH/DH/BH encodings conflict with REX prefix (become SPL/BPL/SIL/DIL).
// For 16-bit and 32-bit: all registers including SP/ESP map correctly.
inline bool guest_reg_enc(ZydisRegister r, uint8_t& out) {
    switch (r) {
        // 32-bit
        case ZYDIS_REGISTER_EAX: out = 0; return true;
        case ZYDIS_REGISTER_ECX: out = 1; return true;
        case ZYDIS_REGISTER_EDX: out = 2; return true;
        case ZYDIS_REGISTER_EBX: out = 3; return true;
        case ZYDIS_REGISTER_ESP: out = 4; return true;
        case ZYDIS_REGISTER_EBP: out = 5; return true;
        case ZYDIS_REGISTER_ESI: out = 6; return true;
        case ZYDIS_REGISTER_EDI: out = 7; return true;
        // 16-bit
        case ZYDIS_REGISTER_AX:  out = 0; return true;
        case ZYDIS_REGISTER_CX:  out = 1; return true;
        case ZYDIS_REGISTER_DX:  out = 2; return true;
        case ZYDIS_REGISTER_BX:  out = 3; return true;
        case ZYDIS_REGISTER_SP:  out = 4; return true;
        case ZYDIS_REGISTER_BP:  out = 5; return true;
        case ZYDIS_REGISTER_SI:  out = 6; return true;
        case ZYDIS_REGISTER_DI:  out = 7; return true;
        // 8-bit low (safe with REX prefix)
        case ZYDIS_REGISTER_AL:  out = 0; return true;
        case ZYDIS_REGISTER_CL:  out = 1; return true;
        case ZYDIS_REGISTER_DL:  out = 2; return true;
        case ZYDIS_REGISTER_BL:  out = 3; return true;
        default: return false; // AH/CH/DH/BH not supported (REX conflict)
    }
}

// Map Zydis register to GP array index (same as encoding for EAX-EDI).
inline int reg32_gp(ZydisRegister r) {
    uint8_t enc;
    return reg32_enc(r, enc) ? enc : -1;
}

// ---------------------------------------------------------------------------
// Sequence: save/load all guest GP registers to/from GuestContext
//
// MOV [R13 + gp_offset(i)], reg_i
// Encoding: REX.B (R13 base), 0x89, ModRM, disp8
//   ModRM = mod=01 | (reg_enc<<3) | 5   (rm=5 = R13&7, mod=01 = disp8)
// ---------------------------------------------------------------------------

// The guest register with encoding `reg_enc` (EAX..EDI) as a host register.
inline x64::Gpr guest_gpr(uint8_t reg_enc) { return x64::Gpr{x64::Reg(reg_enc), false}; }

// MOV [R13 + offset], reg / MOV reg, [R13 + offset]
inline void emit_save_gp(Emitter& e, uint8_t reg_enc, uint8_t offset) {
    x64::mov(e, x64::mem(x64::R13, offset), guest_gpr(reg_enc));
}

inline void emit_load_gp(Emitter& e, uint8_t reg_enc, uint8_t offset) {
    x64::mov(e, guest_gpr(reg_enc), x64::mem(x64::R13, offset));
}

// Save all guest GP regs except ESP (index 4).
// ESP lives exclusively in ctx->gp[GP_ESP] and is managed by inline
// emit_sub/add_ctx_esp sequences.  Host RSP is the host call stack.
inline void emit_save_all_gp(Emitter& e) {
    for (int i = 0; i < 8; ++i) {
        if (i == GP_ESP) continue;
        emit_save_gp(e, uint8_t(i), gp_offset(i));
    }
}

// Reload all guest GP regs except ESP.
inline void emit_load_all_gp(Emitter& e) {
    for (int i = 0; i < 8; ++i) {
        if (i == GP_ESP) continue;
        emit_load_gp(e, uint8_t(i), gp_offset(i));
    }
}

// ---------------------------------------------------------------------------
// Write ctx->next_eip = imm32
//   MOV R14D, imm32   (REX.B=1: 0x41 0xBE imm32)
//   MOV [R13+40], R14D (REX.R=1,REX.B=1: 0x45 0x89 0x75 0x28)
// ---------------------------------------------------------------------------

inline void emit_write_next_eip_imm(Emitter& e, uint32_t eip) {
    x64::mov(e, x64::R14d, eip);
    x64::mov(e, x64::mem(x64::R13, CTX_NEXT_EIP), x64::R14d);
}

// ---------------------------------------------------------------------------
// Write ctx->stop_reason = imm32   (offset 44)
//   MOV DWORD [R13 + 44], imm32
//   REX.B=1: 0x41  opcode: 0xC7  ModRM: 0x45 (mod=01 /0 rm=5)  disp8: 0x2C
// ---------------------------------------------------------------------------

inline void emit_set_stop_reason(Emitter& e, StopReason reason) {
    x64::mov_imm32(e, x64::mem(x64::R13, CTX_STOP_REASON), static_cast<uint32_t>(reason));
}

// Cycle time: subtract `cycles` from ctx->cycles_left, leaving the flags
// alone (R10 is scratch at every trace exit):
//     mov r10, [r13+cycles_left] ; lea r10, [r10-cycles] ; mov [r13+cycles_left], r10
inline void emit_charge_cycles(Emitter& e, uint32_t cycles) {
    if (!e.cycle_time || !cycles) return;
    const int32_t off = (int32_t)offsetof(GuestContext, cycles_left);
    x64::mov(e, x64::R10, x64::mem(x64::R13, off));
    x64::lea(e, x64::R10, x64::mem(x64::R10, -int32_t(cycles)));
    x64::mov(e, x64::mem(x64::R13, off), x64::R10);
}

// A stop in the middle of a trace: the instructions before the current one
// ran; a privileged one (emulated by the run loop) counts as run too.
inline void emit_stop_exit(Emitter& e, StopReason reason) {
    emit_charge_cycles(e, reason == StopReason::privileged ? e.cyc_exit : e.cyc_pre);
    emit_set_stop_reason(e, reason);
}

// ---------------------------------------------------------------------------
// Save host EFLAGS → ctx->eflags (offset 36).
// Used before privileged-instruction traps so that deliver_interrupt() can
// push the correct EFLAGS (including flags set by the last guest instruction).
//   PUSHFQ            ; capture RFLAGS
//   POP R14           ; R14 = RFLAGS (R14 is EA scratch, freely clobberable)
//   MOV [R13+36], R14D
// ---------------------------------------------------------------------------

inline void emit_save_eflags(Emitter& e) {
    x64::pushfq(e);
    x64::pop(e, x64::R14);
    x64::mov(e, x64::mem(x64::R13, CTX_EFLAGS), x64::R14d);
}

// Write ctx->next_eip from a guest register already in ctx (via its gp index).
// Precondition: emit_save_all_gp has stored the live value into ctx->gp[gp_idx].
//
//   MOV R14D, [R13 + gp_offset(gp_idx)]   ; load saved guest reg
//   MOV [R13 + 40], R14D                   ; store to ctx->next_eip
//
// REX = 0x45 (REX.R for R14 dest/src, REX.B for R13 base).
// Note: emit_load_gp cannot be reused here because it hardcodes REX=0x41
// (REX.B only), which is wrong when the destination is R14 (needs REX.R too).
inline void emit_write_next_eip_gpreg(Emitter& e, uint8_t gp_idx) {
    x64::mov(e, x64::R14d, x64::mem(x64::R13, gp_offset(gp_idx)));
    x64::mov(e, x64::mem(x64::R13, CTX_NEXT_EIP), x64::R14d);
}

// ---------------------------------------------------------------------------
// Trace epilog: save all GP regs, write next_eip, RET.
//
// Block linking: static epilogs emit a JMP rel32 before the save/write/RET
// sequence.  Initially the JMP targets the fallback (next instruction).
// The caller records the JMP's rel32 address as a "link slot" — when the
// target trace is later compiled the JMP is patched to go directly there,
// bypassing the save/exit/trampoline/run-loop overhead entirely.
//
// Linkable epilog layout:
//   JMP rel32   → fallback (5 bytes, rel32 initially = 0)
//   fallback:     save_all_gp + write_next_eip + RET
//
// `patch_site` is set to the address of the rel32 in the JMP, or nullptr
// for dynamic/unlinkable exits.
// ---------------------------------------------------------------------------

// Emit a link slot (JMP rel32, initially falling through) for an exit to
// `target`.  A backward edge (a loop) gets a link-budget check in front, so
// that a linked loop still returns to the run loop after ctx.link_budget
// iterations.  The check uses only R9 and RCX (restored) and leaves the
// guest's flags alone:
//     mov r9, rcx ; mov ecx, [r13+link_budget] ; jrcxz out
//     lea ecx, [rcx-1] ; mov [r13+link_budget], ecx ; mov rcx, r9
//     jmp rel32            ; link slot
//   out: mov rcx, r9       ; then the fallback exit
// With cycle time every exit first charges the trace's cycles, and the check
// tests cycles_left instead: its high dword is 0 while it is not negative
// (and above -2^32), all ones once it is, so ECX+1 is zero exactly then:
//     <charge> ; mov r9, rcx ; mov ecx, [r13+cycles_left+4] ; lea ecx, [rcx+1]
//     jrcxz out ; mov rcx, r9
// With cycle time every link is checked, forward ones too: a device tick
// crossed in a trace is then taken at that trace's end whether the next trace
// is linked or not, so link state (which code-cache flushes reset) does not
// move interrupts.
// The check in front of a budgeted slot; returns its JRCXZ's rel8 (out).
inline uint8_t* emit_link_check(Emitter& e) {
    x64::mov(e, x64::R9, x64::RCX);
    if (e.cycle_time) {
        const int32_t left_hi = (int32_t)offsetof(GuestContext, cycles_left) + 4;
        if (e.bmi2 && e.cyc_exit)     // the charge left cycles_left in R10:
            x64::rorx64(e, x64::RCX, x64::R10, 32);   // no reload of the store
        else
            x64::mov(e, x64::ECX, x64::mem(x64::R13, left_hi));
        x64::lea(e, x64::ECX, x64::mem(x64::RCX, 1));
        x64::jrcxz(e);                                             // JRCXZ out
    } else {
        const uint32_t budget = (uint32_t)offsetof(GuestContext, link_budget);
        x64::mov(e, x64::ECX, x64::mem(x64::R13, budget));
        x64::jrcxz(e);                                             // JRCXZ out
        uint8_t* out = e.cur() - 1;
        x64::lea(e, x64::ECX, x64::mem(x64::RCX, -1));
        x64::mov(e, x64::mem(x64::R13, budget), x64::ECX);
        x64::mov(e, x64::RCX, x64::R9);
        return out;
    }
    uint8_t* out = e.cur() - 1;
    x64::mov(e, x64::RCX, x64::R9);
    return out;
}

// Not linked (yet): tell the run loop which slot this exit is.
//     mov r10, slot ; mov [r13+exit_slot], r10
// Returns where the slot's address goes (its imm64).
inline uint8_t* emit_note_exit_slot(Emitter& e, uint8_t* slot, int32_t field) {
    x64::movabs(e, x64::R10, (uint64_t)(uintptr_t)slot);
    uint8_t* imm = e.cur() - 8;
    x64::mov(e, x64::mem(x64::R13, field), x64::R10);
    return imm;
}
// (An overload, not a default argument: MSVC refuses offsetof there, C2587.)
inline uint8_t* emit_note_exit_slot(Emitter& e, uint8_t* slot) {
    return emit_note_exit_slot(e, slot, (int32_t)offsetof(GuestContext, exit_slot));
}

inline uint8_t* emit_link_slot(Emitter& e, uint32_t target) {
    const bool budgeted = e.link_back_edges && (target <= e.trace_eip || e.cycle_time);
    // A jump back to the trace's own start charges one pass of a run of
    // passes (TraceCycles::loop_cycles), other exits what the trace ran.
    const uint32_t cycles = target == e.trace_eip ? e.cyc_sum.loop_cycles() : e.cyc_exit;
    emit_charge_cycles(e, cycles);
    if (target == e.trace_eip) e.loop_cycles = e.cyc_committed + cycles;
    uint8_t* out = budgeted ? emit_link_check(e) : nullptr;
    x64::jmp32(e);  // rel32 = 0 -> falls through to the fallback exit
    uint8_t* patch_site = e.cur() - 4;
    if (budgeted) {
        *out = (uint8_t)(e.cur() - out - 1);
        x64::mov(e, x64::RCX, x64::R9);                            // out:
    }
    emit_note_exit_slot(e, patch_site);
    e.add_pending_link(patch_site, target, budgeted);
    return patch_site;
}

inline uint8_t* emit_epilog_static(Emitter& e, uint32_t next_eip) {
    uint8_t* patch_site = emit_link_slot(e, next_eip);

    // Fallback exit path
    emit_save_all_gp(e);
    emit_write_next_eip_imm(e, next_eip);
    x64::ret(e);
    return patch_site;
}

// Leave the trace for the target in ctx->next_eip (guest registers saved
// and still live), through the indirect branch cache when available.  An
// inline cache in front takes the exit's usual target through a budgeted
// link slot, without the flags, a register reload or an indirect jump, and
// exactly when the cache's lookup would take it there: the target and that
// target's cache entry match, no stop is pending, the budget lasts.  All
// else goes to the lookup, which decides as without this cache:
//     mov r9, rcx ; mov ecx, [r13+next_eip] ; lea ecx, [rcx-target] ; jrcxz hit
//     jmp miss                    ; the lookup once armed (rel32 0 until then)
//     mov r10, slot ; mov [r13+ic_site], r10       ; unarmed: note the exit
//     mov ecx, [r13+next_eip] ; mov [r13+ic_eip], ecx ; jmp lookup
//   hit: mov r11, &ibtc[target] ; mov ecx, [r11] ; lea ecx, [rcx-target]
//     jrcxz tag ; jmp lookup
//   tag: mov ecx, [r13+stop_reason] ; jrcxz go ; jmp lookup
//   go:  mov rcx, r9 ; <link check> ; jmp rel32 (slot) ; out: jmp lookup
// The run loop arms a noted exit with the target the lookup took
// (Executor::arm_inline_cache); unarmed, its target compare matches only ~0u
// and its entry compare nothing (Trace::ic_never).
inline void emit_exit_dynamic(Emitter& e) {
    emit_charge_cycles(e, e.cyc_exit);
    if (!e.indirect_exit) {
        x64::ret(e);
        return;
    }
    using namespace x64;
    auto to_lookup = [&] { jmp32(e); Emitter::patch_rel32(e.cur() - 4, e.indirect_exit); };
    auto lea_disp32 = [&] { e.emit8(0x8D); e.emit8(0x89); e.emit32(uint32_t(Trace::IC_UNSET)); };  // LEA ECX, [RCX+disp32]
    mov(e, R9, RCX);
    mov(e, ECX, mem(R13, CTX_NEXT_EIP));
    lea_disp32();
    uint8_t* ic = e.cur() - 4;
    jrcxz(e); uint8_t* hit = e.cur() - 1;                          // JRCXZ hit
    jmp32(e);                                                      // JMP miss
    assert(e.cur() - 4 == ic + Trace::IC_MISS);
    uint8_t* slot_imm = emit_note_exit_slot(e, nullptr, (int32_t)offsetof(GuestContext, ic_site));
    mov(e, ECX, mem(R13, CTX_NEXT_EIP));
    mov(e, mem(R13, (int32_t)offsetof(GuestContext, ic_eip)), ECX);
    to_lookup();
    *hit = (uint8_t)(e.cur() - hit - 1);
    movabs(e, R11, (uint64_t)(uintptr_t)&Trace::ic_never);        // hit:
    assert(e.cur() - 8 == ic + Trace::IC_ENTRY);
    mov(e, ECX, mem(R11, 0));
    lea_disp32();
    assert(e.cur() - 4 == ic + Trace::IC_TAG);
    jrcxz(e, 5);
    to_lookup();
    mov(e, ECX, mem(R13, CTX_STOP_REASON));                        // tag:
    jrcxz(e, 5);
    to_lookup();
    mov(e, RCX, R9);                                               // go:
    uint8_t* out = emit_link_check(e);
    jmp32(e);
    uint8_t* slot = e.cur() - 4;
    *out = (uint8_t)(e.cur() - out - 1);
    to_lookup();                                                   // out:
    memcpy(slot_imm, &slot, 8);
    e.add_pending_link(slot, ~0u, true, ic);
}

inline void emit_epilog_dynamic(Emitter& e, uint8_t eip_gp_idx) {
    emit_save_all_gp(e);
    emit_write_next_eip_gpreg(e, eip_gp_idx);
    emit_exit_dynamic(e);
}

// ---------------------------------------------------------------------------
// Conditional trace exit:  save regs, Jcc taken/not-taken, then epilog each.
// Both paths get linkable JMP rel32 slots.
//
// Returns {fallthrough_patch, taken_patch} via out parameters.
// ---------------------------------------------------------------------------

inline void emit_epilog_conditional(Emitter& e,
                                     uint8_t  jcc_short,
                                     uint32_t taken_eip,
                                     uint32_t fallthrough_eip,
                                     uint8_t** out_ft_patch = nullptr,
                                     uint8_t** out_tk_patch = nullptr) {
    // Near Jcc with the condition of the guest's short Jcc (0x70 + cc)
    x64::jcc32(e, x64::Cond(jcc_short & 0xF));
    uint8_t* taken_site = e.cur() - 4;

    // Each path: a linkable JMP, then the fallback exit.  The guest
    // registers are saved on the fallback only: a linked exit goes on with
    // them in the host registers, as the next trace expects.
    uint8_t* ft_patch = emit_link_slot(e, fallthrough_eip);
    emit_save_all_gp(e);
    emit_write_next_eip_imm(e, fallthrough_eip);
    x64::ret(e);

    Emitter::patch_rel32(taken_site, e.cur());
    uint8_t* tk_patch = emit_link_slot(e, taken_eip);
    emit_save_all_gp(e);
    emit_write_next_eip_imm(e, taken_eip);
    x64::ret(e);

    if (out_ft_patch) *out_ft_patch = ft_patch;
    if (out_tk_patch) *out_tk_patch = tk_patch;
}

// ---------------------------------------------------------------------------
// EA synthesis: LEA R14D, [guest memory operand]
//
// R14 = register 14: reg field = R14&7 = 6, requires REX.R=1 → REX base 0x44
// All guest base/index are EAX–EDI (indices 0-7), no REX.B/REX.X needed.
// ---------------------------------------------------------------------------
// Forward declarations for helpers used in emit_ea_to_r14 (defined below).
inline void emit_load_esp_to_r14(Emitter& e);
inline void emit_store_r14_to_esp(Emitter& e);

inline bool emit_ea_to_r14(Emitter& e, const ZydisDecodedOperand& op) {
    assert(op.type == ZYDIS_OPERAND_TYPE_MEMORY);
    const auto& m = op.mem;

    // Segment base: FS/GS add their ctx field; CS, DS, ES and SS are flat
    // (base 0), as the guest sets them up, so an override such as 2E (CS:)
    // addresses the same memory as DS.
    int seg_ctx_offset = -1; // -1 = no segment base adjustment needed
    if (m.segment == ZYDIS_REGISTER_FS) {
        seg_ctx_offset = CTX_FS_BASE;
    } else if (m.segment == ZYDIS_REGISTER_GS) {
        seg_ctx_offset = CTX_GS_BASE;
    } else if (m.segment != ZYDIS_REGISTER_NONE && m.segment != ZYDIS_REGISTER_DS &&
               m.segment != ZYDIS_REGISTER_SS && m.segment != ZYDIS_REGISTER_CS &&
               m.segment != ZYDIS_REGISTER_ES) {
        return false;
    }

    const bool    has_base  = m.base != ZYDIS_REGISTER_NONE && m.base != ZYDIS_REGISTER_EIP;
    const bool    has_index = m.index != ZYDIS_REGISTER_NONE;
    const int32_t disp      = m.disp.has_displacement ? (int32_t)m.disp.value : 0;

    uint8_t base_enc = 0, index_enc = 0;
    if (has_base && !reg32_enc(m.base, base_enc)) return false;
    if (has_index && (!reg32_enc(m.index, index_enc) || index_enc == GP_ESP)) return false;
    const uint8_t scale = m.scale ? (uint8_t)m.scale : 1;

    // The address is computed with 64-bit registers (guest values are
    // zero-extended) and truncated to 32 bits by the 32-bit destination.
    // Guest ESP is not in a host register: load it into R14 and use that.
    x64::Gpr base = x64::Gpr{x64::Reg(base_enc), true};
    if (has_base && base_enc == GP_ESP) {
        emit_load_esp_to_r14(e);
        base = x64::R14;
    }
    const x64::Gpr index{x64::Reg(index_enc), true};

    if (!has_base && !has_index) {
        x64::mov(e, x64::R14d, (uint32_t)disp);                         // absolute
    } else if (!has_base) {
        x64::lea(e, x64::R14d, x64::mem_index(index, scale, disp));     // [index*s + disp32]
    } else if (has_index) {
        x64::lea(e, x64::R14d, x64::mem(base, index, scale, disp));
    } else if (disp != 0) {
        x64::lea(e, x64::R14d, x64::mem(base, disp));
    } else if (base.reg != x64::Reg::r14) {
        x64::mov(e, x64::R14d, x64::Gpr{base.reg, false});              // [base]
    }

    // FS/GS: add the segment base without touching the guest flags
    // (they may be live; the access checks that save them come later).
    if (seg_ctx_offset >= 0) {
        x64::mov(e, x64::R9d, x64::mem(x64::R13, seg_ctx_offset));
        x64::lea(e, x64::R14d, x64::mem(x64::R14, x64::R9, 1));
    }
    return true;
}

// ---------------------------------------------------------------------------
// Generic memory-operand rewriter: rewrites any instruction to use [R12+R14]
// instead of its original memory addressing. Handles x87, SSE, and integer
// instructions uniformly.
//
// Precondition: EA has been computed into R14 by emit_ea_to_r14().
//
// Strategy:
//   1. Copy legacy prefixes (skip address-size override and segment overrides)
//   2. Emit REX = REX_XB (REX.X for R14 index, REX.B for R12 base)
//   3. Copy opcode escape bytes (0F, 0F38, 0F3A) + opcode byte
//   4. Emit new ModRM: mod=00, reg=original, rm=100 (SIB follows)
//   5. Emit SIB = 0x34 (base=R12, index=R14, scale=1)
//   6. Copy any immediate bytes
//
// AH/CH/DH/BH cannot be encoded together with a REX prefix (they would
// become SPL/BPL/SIL/DIL).  Instructions naming one address memory through
// RSI instead, with the guest ESI parked in R11 (none of these instructions
// uses ESI, and R14 still holds the offset for the fault handler):
//
//   MOV R11, RSI;  LEA RSI, [R12+R14];  <op> ..., [RSI];  MOV RSI, R11
//
// Returns the offset of the instruction that accesses memory (for
// add_mem_site), or -1 if the instruction cannot be rewritten.
// ---------------------------------------------------------------------------

inline bool names_high_byte_reg(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    for (int i = 0; ops && i < (int)insn.operand_count_visible; ++i) {
        if (ops[i].type != ZYDIS_OPERAND_TYPE_REGISTER) continue;
        const ZydisRegister r = ops[i].reg.value;
        if (r == ZYDIS_REGISTER_AH || r == ZYDIS_REGISTER_CH ||
            r == ZYDIS_REGISTER_DH || r == ZYDIS_REGISTER_BH)
            return true;
    }
    return false;
}

// An AH..BH form ([RSI], above) can't be patched into a helper call, so in
// fastmem mode every MMIO access of it faulted and the fault handler ran it
// (a host signal per access, and the guest flags carried through the host's
// signal frame: Rosetta 2 has returned AF set there that was clear before).
// It resolves its address as in handler mode instead (emit_resolve_r14 and
// the commit check: no fault, flags kept without the signal frame), through
// mem_resolve_mmio: what the fastmem window doesn't back goes to the bounce
// buffer, the rest stays the direct access fastmem makes of it.
struct HighByteResolve {
    Emitter& e;
    bool     was;
    HighByteResolve(Emitter& em, const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops)
        : e(em), was(em.mem_handlers) {
        if (!was && names_high_byte_reg(insn, ops)) { e.mem_handlers = true; e.resolve_mmio_only = true; }
    }
    ~HighByteResolve() { e.mem_handlers = was; e.resolve_mmio_only = false; }
};

inline int64_t emit_rewrite_mem_to_fastmem(Emitter& e,
                                            const ZydisDecodedInstruction& insn,
                                            const ZydisDecodedOperand* ops,
                                            const uint8_t* raw,
                                            bool esp_in_r8 = false) {
    const bool via_rsi = names_high_byte_reg(insn, ops);
    if (via_rsi) {
        x64::mov(e, x64::R11, x64::RSI);
        // (Paged window: R14 is rebased to it, emit_guest_access.)
        x64::lea(e, x64::RSI, x64::mem(x64::R12, x64::R14, 1));
    }
    const int64_t site = (int64_t)e.pos;

    // 1. Copy legacy prefixes (skip address-size, segment overrides, REX)
    for (uint8_t i = 0; i < insn.raw.prefix_count; ++i) {
        uint8_t val = insn.raw.prefixes[i].value;
        // Skip address-size override (not needed in 64-bit rewritten form)
        if (val == 0x67) continue;
        // Skip segment overrides (EA already resolved by emit_ea_to_r14)
        if (val == 0x26 || val == 0x2E || val == 0x36 || val == 0x3E ||
            val == 0x64 || val == 0x65) continue;
        // Skip REX (guest is 32-bit, shouldn't have one; we emit our own)
        if (val >= 0x40 && val <= 0x4F) continue;
        e.emit8(val);
    }

    // 2. Emit REX: 0x43 = REX.X(R14)+REX.B(R12)
    //    When esp_in_r8: 0x47 = REX.R(R8)+REX.X(R14)+REX.B(R12)
    if (!via_rsi) e.emit8(esp_in_r8 ? 0x47u : 0x43u);

    // 3. Emit opcode escape bytes + opcode
    switch (insn.opcode_map) {
    case ZYDIS_OPCODE_MAP_DEFAULT: break;
    case ZYDIS_OPCODE_MAP_0F:     e.emit8(0x0F); break;
    case ZYDIS_OPCODE_MAP_0F38:   e.emit8(0x0F); e.emit8(0x38); break;
    case ZYDIS_OPCODE_MAP_0F3A:   e.emit8(0x0F); e.emit8(0x3A); break;
    default: return -1; // VEX/EVEX/XOP not supported
    }
    e.emit8(insn.opcode);

    // 4./5. ModRM (+SIB): [R12+R14] = mod=00 rm=100, SIB 0x34 (scale=0,
    //    index=R14, base=R12); or [RSI] = mod=00 rm=110.
    //    When esp_in_r8: reg=0 (R8 low bits) instead of original reg field (4=RSP)
    uint8_t reg = esp_in_r8 ? 0u : insn.raw.modrm.reg;
    if (via_rsi) {
        e.emit8(uint8_t((reg << 3) | 0x06));
    } else {
        e.emit8(uint8_t((reg << 3) | 0x04));
        e.emit8(0x34);
    }

    // 6. Displacement is absorbed into R14 — skip it.

    // 7. Copy immediate bytes (if any, e.g. SHUFPS xmm, [mem], imm8)
    for (int j = 0; j < 2; ++j) {
        if (insn.raw.imm[j].size > 0) {
            e.copy(raw + insn.raw.imm[j].offset, insn.raw.imm[j].size / 8);
        }
    }

    if (via_rsi) x64::mov(e, x64::RSI, x64::R11);
    return site;
}

// JMP rel32
inline uint8_t* emit_jmp_fwd(Emitter& e) {
    x64::jmp32(e); return e.cur() - 4;
}

// ---------------------------------------------------------------------------
// EFLAGS save/restore — wraps memory dispatch sequences so that the inline
// SUB/ADD for ESP management does not clobber guest flags.
//
// PUSHFQ shifts RSP by 8, breaking 16-byte alignment.  We fix that with
// LEA RSP, [RSP ± 8] which does NOT affect EFLAGS.
// ---------------------------------------------------------------------------

inline void emit_save_flags(Emitter& e) {
    x64::pushfq(e);
    x64::lea(e, x64::RSP, x64::mem(x64::RSP, -8));  // keep RSP 16-byte aligned (flag-neutral)
}

inline void emit_restore_flags(Emitter& e) {
    x64::lea(e, x64::RSP, x64::mem(x64::RSP, 8));
    x64::popfq(e);
}

// ---------------------------------------------------------------------------
// Fastmem access: OP reg, [R12+R14]  or  OP [R12+R14], reg
//
// R12 (base, REX.B=1) + R14 (index, REX.X=1): REX = REX_XB
// SIB: scale=0, index=6(R14&7), base=4(R12&7) → 0x34
// ModRM: mod=00, reg=guest_enc, rm=4(SIB) → guest_enc<<3 | 4
// ---------------------------------------------------------------------------

inline void emit_fastmem_op(Emitter& e, uint8_t guest_enc,
                              unsigned size_bits, bool is_load) {
    if (size_bits == 16) e.emit8(0x66);
    uint8_t rex = REX_XB; // REX.B(R12) | REX.X(R14)
    uint8_t opc = is_load ? 0x8B : 0x89;
    if (size_bits == 8) opc = is_load ? 0x8A : 0x88;

    e.emit8(rex);
    e.emit8(opc);
    e.emit8(uint8_t((guest_enc << 3) | 4u)); // mod=00, reg=guest_enc, rm=4
    e.emit8(0x34);                            // SIB: scale=0 idx=R14 base=R12
}

// MOVZX r32, [R12+R14]  for 8/16-bit loads with zero-extension
// When esp_in_r8=true: use R8D as destination (REX.R=1, reg=0) for guest ESP.
// dst16: 16-bit destination (66 prefix).
inline void emit_fastmem_movzx(Emitter& e, uint8_t guest_enc, unsigned src_bits,
                                bool esp_in_r8 = false, bool dst16 = false) {
    uint8_t rex = esp_in_r8 ? 0x47u : 0x43u;
    uint8_t enc = esp_in_r8 ? 0u : guest_enc;
    if (dst16) e.emit8(0x66);
    e.emit8(rex); e.emit8(0x0F);
    e.emit8(src_bits == 8 ? 0xB6u : 0xB7u);
    e.emit8(uint8_t((enc << 3) | 4u));
    e.emit8(0x34);
}

// MOVSX r32, [R12+R14]  for 8/16-bit loads with sign-extension
// When esp_in_r8=true: use R8D as destination (REX.R=1, reg=0) for guest ESP.
inline void emit_fastmem_movsx(Emitter& e, uint8_t guest_enc, unsigned src_bits,
                                bool esp_in_r8 = false, bool dst16 = false) {
    uint8_t rex = esp_in_r8 ? 0x47u : 0x43u;
    uint8_t enc = esp_in_r8 ? 0u : guest_enc;
    if (dst16) e.emit8(0x66);
    e.emit8(rex); e.emit8(0x0F);
    e.emit8(src_bits == 8 ? 0xBEu : 0xBFu);
    e.emit8(uint8_t((enc << 3) | 4u));
    e.emit8(0x34);
}

// MOV DWORD PTR [R12+R14], imm32
// REX=0x43, opcode=0xC7, ModRM=mod=00 reg=0 rm=4(SIB), SIB=0x34, imm32
inline void emit_fastmem_store_imm32(Emitter& e, uint32_t imm) {
    e.emit8(REX_XB); e.emit8(0xC7);
    e.emit8(0x04); e.emit8(0x34);
    e.emit32(imm);
}

// MOV WORD PTR [R12+R14], imm16
inline void emit_fastmem_store_imm16(Emitter& e, uint16_t imm) {
    e.emit8(0x66);  // operand-size prefix
    e.emit8(REX_XB); e.emit8(0xC7);
    e.emit8(0x04); e.emit8(0x34);
    e.emit8(uint8_t(imm & 0xFF));
    e.emit8(uint8_t(imm >> 8));
}

// MOV BYTE PTR [R12+R14], imm8
inline void emit_fastmem_store_imm8(Emitter& e, uint8_t imm) {
    e.emit8(REX_XB); e.emit8(0xC6);
    e.emit8(0x04); e.emit8(0x34);
    e.emit8(imm);
}

// ---------------------------------------------------------------------------
// Absolute call via RAX (preserves R14 upper bits — R14 holds the guest EA/PA
// and must always have a zero upper dword).
//   MOVABS RAX, imm64 + CALL RAX
// On Windows, allocates/frees the required 32-byte shadow space.
// ---------------------------------------------------------------------------

inline void emit_save_flags(Emitter& e);
inline void emit_restore_flags(Emitter& e);

// Save / restore the guest's XMM0-7 around a call into C.
inline void emit_spill_xmm(Emitter& e) {
    for (uint8_t i = 0; i < 8; ++i)
        x64::movups(e, x64::mem(x64::R13, int32_t(offsetof(GuestContext, xmm_spill) + 16 * i)), i);
}
inline void emit_reload_xmm(Emitter& e) {
    for (uint8_t i = 0; i < 8; ++i)
        x64::movups(e, i, x64::mem(x64::R13, int32_t(offsetof(GuestContext, xmm_spill) + 16 * i)));
}

inline void emit_call_abs(Emitter& e, const void* target);

// After a C helper that may raise #PF (it sets ctx->stop_reason): leave the
// trace at the instruction, which the run loop restarts after delivering
// #PF.  Needs the guest registers in host registers, the guest's flags in
// RFLAGS and RSP balanced.  Leaves the flags alone:
//     mov r9, rcx ; mov ecx, [r13+stop_reason] ; jrcxz ok
//     mov rcx, r9 ; mov dword [r13+next_eip], fault_eip ; ret
//   ok: mov rcx, r9
inline void emit_helper_fault_check(Emitter& e) {
    x64::mov(e, x64::R9, x64::RCX);
    x64::mov(e, x64::ECX, x64::mem(x64::R13, CTX_STOP_REASON));
    x64::jrcxz(e);
    uint8_t* ok = e.cur() - 1;
    x64::mov(e, x64::RCX, x64::R9);
    x64::mov_imm32(e, x64::mem(x64::R13, CTX_NEXT_EIP), e.fault_eip);
    x64::ret(e);
    *ok = uint8_t(e.cur() - ok - 1);
    x64::mov(e, x64::RCX, x64::R9);
}

// #NM check before an instruction at guest_pc (ctx_off: CTX_NM_TRAP or
// CTX_NM_WAIT, nonzero = raise).  Leaves the trace with
// StopReason::device_not_available and EIP = guest_pc, before the
// instruction ran.  With the guest's flags live it is flag-neutral:
//     mov r9, rcx ; mov ecx, [r13+ctx_off] ; jrcxz ok ; mov rcx, r9 ; <exit>
//   ok: mov rcx, r9
// else:
//     cmp dword [r13+ctx_off], 0 ; je ok ; <exit>
//   ok:
inline void emit_nm_check(Emitter& e, int ctx_off, uint32_t guest_pc, bool flags_live) {
    uint8_t* ok;
    if (flags_live) {
        x64::mov(e, x64::R9, x64::RCX);
        x64::mov(e, x64::ECX, x64::mem(x64::R13, ctx_off));
        x64::jrcxz(e);
        ok = e.cur() - 1;
        x64::mov(e, x64::RCX, x64::R9);
    } else {
        x64::cmp_dword(e, x64::mem(x64::R13, ctx_off), 0);
        x64::jcc8(e, x64::Cond::e);
        ok = e.cur() - 1;
    }
    emit_save_all_gp(e);
    emit_save_eflags(e);
    emit_write_next_eip_imm(e, guest_pc);
    emit_stop_exit(e, StopReason::device_not_available);
    x64::ret(e);
    *ok = uint8_t(e.cur() - ok - 1);
    if (flags_live) x64::mov(e, x64::RCX, x64::R9);
}

// ctx->jit_call_rsp = 0 (flag-neutral).
inline void emit_clear_jit_call_rsp(Emitter& e) {
    const int32_t off = (int32_t)offsetof(GuestContext, jit_call_rsp);
    x64::mov_imm32(e, x64::mem(x64::R13, off), 0);
    x64::mov_imm32(e, x64::mem(x64::R13, off + 4), 0);
}

inline void emit_call_abs(Emitter& e, const void* target) {
    // C code requires DF = 0, but the guest may have set it (STD) and may
    // still need it after the call, even where its status flags are dead.
    // Save RFLAGS, clear DF, and restore RFLAGS afterwards.  The helpers'
    // own EFLAGS results are applied by the call sites after this returns.
    emit_save_flags(e);
    x64::cld(e);
#ifdef _WIN32
    x64::alu(e, x64::Alu::sub, x64::RSP, 0x20);  // shadow space
#endif
    emit_spill_xmm(e);                           // guest SSE state survives the call
    x64::movabs(e, x64::RAX, (uint64_t)(uintptr_t)target);
    x64::mov(e, x64::mem(x64::R13, (int32_t)offsetof(GuestContext, jit_call_rsp)), x64::RSP);
    x64::call(e, x64::RAX);
    emit_clear_jit_call_rsp(e);  // no longer inside a call from JIT code
    emit_reload_xmm(e);
#ifdef _WIN32
    x64::alu(e, x64::Alu::add, x64::RSP, 0x20);
#endif
    emit_restore_flags(e);
}

// emit_call_abs for a call site that sets the guest flags itself afterwards
// (emit_set_flags_from_r14): no RFLAGS save/restore around the call (POPFQ
// is slow), DF cleared for C.  RSP stays 16-byte aligned as there.
inline void emit_call_abs_flags_dead(Emitter& e, const void* target) {
    x64::lea(e, x64::RSP, x64::mem(x64::RSP, -16));
    x64::cld(e);
#ifdef _WIN32
    x64::alu(e, x64::Alu::sub, x64::RSP, 0x20);  // shadow space
#endif
    emit_spill_xmm(e);
    x64::movabs(e, x64::RAX, (uint64_t)(uintptr_t)target);
    x64::mov(e, x64::mem(x64::R13, (int32_t)offsetof(GuestContext, jit_call_rsp)), x64::RSP);
    x64::call(e, x64::RAX);
    emit_clear_jit_call_rsp(e);
    emit_reload_xmm(e);
#ifdef _WIN32
    x64::alu(e, x64::Alu::add, x64::RSP, 0x20);
#endif
    x64::lea(e, x64::RSP, x64::mem(x64::RSP, 16));
}

// Host RFLAGS (the guest's EFLAGS) := R14D for the bits a trace keeps there,
// DF and the status flags, without POPFQ: STD if DF is set (after CLD from
// emit_call_abs_flags_dead), then SAHF for SF ZF AF PF CF and ADD AL,7F for
// OF, as emit_unpark_flags.  Guest RAX is parked in R15 meanwhile; R9 is
// clobbered.  The guest registers must be loaded.
inline void emit_df_from_r14(Emitter& e) {
    e.emit8(0x41); e.emit8(0x0F); e.emit8(0xBA); e.emit8(0xE6); e.emit8(10);   // bt r14d, 10
    e.emit8(0x73); e.emit8(0x01);                                              // jnc +1
    e.emit8(0xFD);                                                             // std
}
inline void emit_set_flags_from_r14(Emitter& e) {
    emit_df_from_r14(e);
    x64::xchg(e, x64::RAX, x64::R15);                                          // park guest RAX
    e.emit8(0x44); e.emit8(0x89); e.emit8(0xF0);                               // mov eax, r14d
    e.emit8(0x45); e.emit8(0x89); e.emit8(0xF1);                               // mov r9d, r14d
    e.emit8(0x41); e.emit8(0xC1); e.emit8(0xE9); e.emit8(11);                  // shr r9d, 11
    e.emit8(0x88); e.emit8(0xC4);                                              // mov ah, al
    e.emit8(0x44); e.emit8(0x88); e.emit8(0xC8);                               // mov al, r9b
    e.emit8(0x24); e.emit8(0x01);                                              // and al, 1
    x64::add_al(e, 0x7F);                                                      // OF = AL
    x64::sahf(e);                                                              // SF ZF AF PF CF = AH
    x64::xchg(e, x64::RAX, x64::R15);
}

// A C helper call for an instruction that leaves the guest's flags as they
// were, without PUSHFQ/POPFQ around it (POPFQ is slow): RFLAGS into R14
// (callee-saved, so kept over the call), the call with DF clear.  Once the
// guest registers are loaded again, emit_restore_kept_flags puts DF back,
// and the status flags where they are live after the instruction.
inline void emit_call_abs_keep_flags(Emitter& e, const void* target) {
    x64::pushfq(e);
    x64::pop(e, x64::R14);
    emit_call_abs_flags_dead(e, target);
}
inline void emit_restore_kept_flags(Emitter& e) {
    if (e.flags_live_out) emit_set_flags_from_r14(e);
    else emit_df_from_r14(e);
}

// ---------------------------------------------------------------------------
// Guest ESP adjustment.  Real PUSH/POP/CALL/RET leave the flags alone, and
// the guest flags live in host RFLAGS, so this uses MOV/LEA rather than
// ADD/SUB.
// ---------------------------------------------------------------------------

// ctx->gp[ESP] += delta without touching the guest flags (LEA; R9 is
// scratch here):  mov r9d, [r13+esp] ; lea r9d, [r9+delta] ; mov [r13+esp], r9d
inline void emit_adjust_ctx_esp(Emitter& e, int32_t delta) {
    x64::mov(e, x64::R9d, x64::mem(x64::R13, gp_offset(GP_ESP)));
    x64::lea(e, x64::R9d, x64::mem(x64::R9, delta));
    x64::mov(e, x64::mem(x64::R13, gp_offset(GP_ESP)), x64::R9d);
}

inline void emit_sub_ctx_esp(Emitter& e, uint32_t amount) {
    emit_adjust_ctx_esp(e, -int32_t(amount));
}

// R14D = guest ESP - size: the slot a push writes.  ESP itself is updated
// (emit_sub_ctx_esp) only after the store, so a #PF leaves it unchanged.
inline void emit_push_slot_to_r14(Emitter& e, int32_t size = 4) {
    x64::mov(e, x64::R14d, x64::mem(x64::R13, gp_offset(GP_ESP)));
    x64::lea(e, x64::R14d, x64::mem(x64::R14, -size));
}

inline void emit_add_ctx_esp(Emitter& e, uint32_t amount) {
    emit_adjust_ctx_esp(e, int32_t(amount));
}

// Load ctx->esp into R14D:
//   MOV R14D, [R13 + gp_offset(GP_ESP)]
//   REX=0x45 (REX.R R14, REX.B R13), 0x8B, mod=01 reg=6(R14&7) rm=5(R13&7), disp8
inline void emit_load_esp_to_r14(Emitter& e) {
    x64::mov(e, x64::R14d, x64::mem(x64::R13, gp_offset(GP_ESP)));
}

// Store R14D back to ctx->gp[GP_ESP]:
//   MOV [R13 + gp_offset(GP_ESP)], R14D
//   REX=0x45 (REX.R R14, REX.B R13), 0x89, mod=01 reg=6(R14&7) rm=5(R13&7), disp8
inline void emit_store_r14_to_esp(Emitter& e) {
    x64::mov(e, x64::mem(x64::R13, gp_offset(GP_ESP)), x64::R14d);
}

// Load ctx->esp into R8D (scratch for ESP-in-reg memory operations):
//   MOV R8D, [R13 + gp_offset(GP_ESP)]
//   REX=0x45 (REX.R R8, REX.B R13), 0x8B, mod=01 reg=0(R8&7) rm=5(R13&7), disp8
inline void emit_load_esp_to_r8(Emitter& e) {
    x64::mov(e, x64::R8d, x64::mem(x64::R13, gp_offset(GP_ESP)));
}

// Store R8D back to ctx->gp[GP_ESP]:
//   MOV [R13 + gp_offset(GP_ESP)], R8D
//   REX=0x45 (REX.R R8, REX.B R13), 0x89, mod=01 reg=0(R8&7) rm=5(R13&7), disp8
inline void emit_store_r8_to_esp(Emitter& e) {
    x64::mov(e, x64::mem(x64::R13, gp_offset(GP_ESP)), x64::R8d);
}

// ---------------------------------------------------------------------------
// MMIO slow-path call helpers.
// Called after emit_save_all_gp so all guest-mapped host registers are free.
// Each helper emits the correct register for the current platform's ABI.
//
// System V AMD64 ABI:  args in RDI, RSI, RDX, RCX
// Windows x64 ABI:     args in RCX, RDX, R8,  R9
//
// Both ABIs: R13 = ctx (callee-saved, not clobbered by the call).
// ---------------------------------------------------------------------------

// C argument registers of the host ABI.
#ifdef _WIN32
inline constexpr x64::Reg ABI_ARG[4] = { x64::Reg::rcx, x64::Reg::rdx, x64::Reg::r8, x64::Reg::r9 };
#else
inline constexpr x64::Reg ABI_ARG[4] = { x64::Reg::rdi, x64::Reg::rsi, x64::Reg::rdx, x64::Reg::rcx };
#endif

// arg0 = GuestContext* (from R13)
inline void emit_ccall_arg0_ctx(Emitter& e) {
    x64::mov(e, x64::Gpr{ABI_ARG[0], true}, x64::R13);
}

// arg1 = PA (from R14D, zero-extended)
inline void emit_ccall_arg1_pa(Emitter& e) {
    x64::mov(e, x64::Gpr{ABI_ARG[1], false}, x64::R14d);
}

inline void emit_ccall_arg1_imm(Emitter& e, uint32_t v) { x64::mov(e, x64::Gpr{ABI_ARG[1], false}, v); }
inline void emit_ccall_arg2_imm(Emitter& e, uint32_t v) { x64::mov(e, x64::Gpr{ABI_ARG[2], false}, v); }
inline void emit_ccall_arg3_imm(Emitter& e, uint32_t v) { x64::mov(e, x64::Gpr{ABI_ARG[3], false}, v); }

// ---------------------------------------------------------------------------
// VA→PA translation call emitted inline when paging (CR0.PG) is active.
//
// After emit_ea_to_r14() has synthesized the guest VA into R14, this emits
// a call to translate_va_jit(ctx, VA, is_write) → PA.  If the translation
// faults (returns ~0u), the trace exits with StopReason::page_fault.
//
// The caller is responsible for saving/restoring GP regs around this if they
// are live (typically emit_save_all_gp has already been called, or we call
// it here).
// ---------------------------------------------------------------------------
extern "C" uint32_t translate_va_jit(GuestContext*, uint32_t, uint32_t);

// Emit: PUSHFQ → save GP → translate_va_jit(ctx, R14, is_write) →
//       check fault → MOV R14D,EAX → load GP → POPFQ.
//
// Saves/restores both guest flags (RFLAGS) and GP regs around the C call.
// On fault: writes StopReason::page_fault + fault_eip to ctx, POPFQs, RETs cleanly.
// MUST be called BEFORE any emit_save_flags to keep the stack clean on fault.
inline void emit_translate_r14(Emitter& e, bool is_write, uint32_t fault_eip) {
    // Save guest RFLAGS before C call (C ABI clobbers flags).  PUSHFQ + LEA-8
    // keeps RSP 16-byte aligned for the call, as both ABIs require.
    emit_save_flags(e);

    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);        // arg0 = ctx
    emit_ccall_arg1_pa(e);         // arg1 = R14D = VA
    emit_ccall_arg2_imm(e, is_write ? 1 : 0); // arg2 = is_write
    emit_call_abs(e, reinterpret_cast<void*>(translate_va_jit));

    // Check for fault: translate_va_jit sets ctx->stop_reason on failure.
    // We cannot use the return value (~0u) as sentinel because PA 0xFFFFFFFF
    // is a legitimate MMIO address returned by page table walks.
    x64::cmp_dword(e, x64::mem(x64::R13, CTX_STOP_REASON), 0);   // StopReason::none?
    x64::jcc8(e, x64::Cond::e);
    uint8_t* skip = e.cur() - 1;

    // Fault path: stop_reason + CR2 already set by translate_va_jit.
    // Store fault_eip as the guest EIP for the run loop's #PF delivery,
    // restore GP regs + RFLAGS, then RET (clean stack: only the flags slot).
    x64::mov_imm32(e, x64::mem(x64::R13, CTX_NEXT_EIP), fault_eip);
    emit_load_all_gp(e);
    emit_restore_flags(e);
    x64::ret(e);
    *skip = (uint8_t)(e.cur() - skip - 1);

    // Normal path: R14D = EAX (PA)
    x64::mov(e, x64::R14d, x64::EAX);
    emit_load_all_gp(e);
    // Restore guest RFLAGS (preserved across C call)
    emit_restore_flags(e);
}

// Translate R14 from VA→PA if paging is active. No-op when paging is off.
// MUST be called BEFORE emit_save_flags to keep the stack clean on fault.
inline void emit_park_flags(Emitter& e);
inline void emit_unpark_flags(Emitter& e);
inline uint8_t* emit_jcc32(Emitter& e, uint8_t cc);
inline uint8_t* emit_jmp32(Emitter& e);
inline void emit_patch_rel32(Emitter& e, uint8_t* rel);

// Translate R14D from VA to PA with paging on.  The soft-TLB lookup is
// inline (R9-R11 as scratch, flags parked); a hit runs straight through:
//   mov r11d,r14d / shr r11d,12 / and r11d,mask        index (first byte)
//   lea r9d,[r14+size-1] / shr r9d,12                   VPN of the last byte
//   cmp r9d,[tlb+r11*8] / jne cold                      tag
//   add r14d,[tlb+r11*8+4]                              PA = VA + pa_delta
// The tag is compared with the page of the access's last byte, so an access
// crossing into the next page misses too: the cold stub (emit_cold_stubs)
// tells the two apart and either calls translate_va_jit, which walks the
// page tables, sets A/D bits, fills the TLB or raises #PF, or takes the
// split path.  The write TLB is filled only by write walks, so a hit there
// means the dirty bit is already set, as in the C lookup.
// With the guest flags live (and BMI2, the full-size TLB), the lookup keeps
// them instead of parking them, whose LAHF/SAHF chain costs more than the
// lookup: guest RCX moves to R15 for a JRCXZ on (last VPN - tag),
//   mov r15,rcx / mov r10d,12 / shrx r11d,r14d,r10d / movzx r11d,r11w
//   lea ecx,[r14+size-1] / shrx ecx,ecx,r10d / mov r9d,[tlb+r11*8]
//   not r9d / lea ecx,[rcx+r9+1] / jrcxz hit / jmp cold
//   hit: mov r9d,[tlb+r11*8+4] / lea r14d,[r14+r9] / mov rcx,r15
// The cold stub of a lookup that just ended (resuming here), its miss jump's
// rel32 at `miss`; returns its index.
inline int emit_tlb_cold_stub(Emitter& e, uint8_t* miss, bool is_write, uint32_t size, bool flag_free) {
    Emitter::ColdStub s{};
    s.miss_rel  = miss;
    s.resume    = e.cur();
    s.fault_eip = e.fault_eip;
    s.size      = size;
    s.is_write  = is_write;
    s.parked    = flag_free || e.park_flags;   // flag-free: the stub parks them
    s.flag_free = flag_free;
    e.cold->push_back(std::move(s));
    e.cold_reserve += size > 1 ? 1024 : 384;
    return int(e.cold->size() - 1);
}

// Returns the stub's index (emit_guest_access adds the split path to it).
inline int emit_tlb_lookup_r14(Emitter& e, bool is_write, uint32_t size = 1) {
    using namespace x64;
    assert(e.cold && "paged JIT code needs the cold-stub sink");
    const int32_t entries = is_write ? (int32_t)offsetof(SoftTlb, write_tlb) : 0;
    const Gpr B = e.tlb_from_ctx ? R13 : R10;
    const int32_t disp = e.tlb_from_ctx ? e.tlb_disp : 0;
    const int32_t hits = disp + int32_t(offsetof(SoftTlb, hits) + (is_write ? 8 : 0) + (e.park_flags ? 16 : 0));
    if (e.park_flags && e.bmi2 && e.tlb_from_ctx && e.tlb_mask == 0xFFFF) {
        mov(e, R15, RCX);                                                   // park guest RCX
        mov(e, R10d, uint32_t(12));
        shrx(e, R11d, R14d, R10d);
        movzx_w(e, R11d, R11d);                                             // R11D = index
        lea(e, ECX, mem(R14, int32_t(size - 1)));
        shrx(e, ECX, ECX, R10d);                                            // ECX = last byte's VPN
        mov(e, R9d, mem(B, R11, 8, disp + entries));
        not_(e, R9d);
        lea(e, ECX, mem(RCX, R9, 1, 1));                                    // ECX = VPN - tag
        jrcxz8(e, 5);                                                       // hit: over the JMP
        uint8_t* miss = emit_jmp32(e);
        if (e.count_tlb_hits) {                                             // INC would write the flags
            mov(e, R9, mem(B, hits));
            lea(e, R9, mem(R9, 1));
            mov(e, mem(B, hits), R9);
        }
        mov(e, R9d, mem(B, R11, 8, disp + entries + 4));
        lea(e, R14d, mem(R14, R9, 1));                                      // R14D = PA
        mov(e, RCX, R15);
        return emit_tlb_cold_stub(e, miss, is_write, size, true);
    }
    emit_park_flags(e);
    if (!e.tlb_from_ctx)
        mov(e, R10, mem(R13, (int32_t)offsetof(GuestContext, soft_tlb)));   // R10 = SoftTlb*
    if (size > 1) {
        mov(e, R11d, R14d);
        shr(e, R11d, 12);
        and_(e, R11d, int32_t(e.tlb_mask));                                 // R11D = index
        lea(e, R9d, mem(R14, int32_t(size - 1)));
        shr(e, R9d, 12);                                                    // R9D = last byte's VPN
    } else {
        mov(e, R9d, R14d);
        shr(e, R9d, 12);                                                    // R9D = VPN
        mov(e, R11d, R9d);
        and_(e, R11d, int32_t(e.tlb_mask));                                 // R11D = index
    }
    cmp(e, R9d, mem(B, R11, 8, disp + entries));                            // tag
    uint8_t* miss = emit_jcc32(e, 0x5);  // JNE
    if (e.count_tlb_hits)                // the flags are parked or dead here
        inc_qword(e, mem(B, hits));
    add(e, R14d, mem(B, R11, 8, disp + entries + 4));                       // R14D = PA
    emit_unpark_flags(e);
    return emit_tlb_cold_stub(e, miss, is_write, size, false);
}

inline void emit_paging_translate(Emitter& e, bool is_write) {
    if (e.paging) emit_tlb_lookup_r14(e, is_write);
}

// ---------------------------------------------------------------------------
// Guest accesses by inline [R12+R14] instructions.
//
// Every site that executes a rewritten instruction against [R12+R14] brackets
// it with emit_guest_access() / emit_guest_access_done():
//
//   fastmem  — translate VA→PA when paging; nothing afterwards.  MMIO faults
//              and is handled by the fault handler.
//   handlers — additionally call mem_resolve(), which leaves R14 pointing at
//              RAM or at the bounce buffer (filled from MMIO for reads), and
//              after a writing instruction call mem_commit() if the access
//              went to the bounce buffer.
// ---------------------------------------------------------------------------

extern "C" uint64_t mem_resolve(GuestContext*, uint32_t, uint32_t);
extern "C" uint64_t mem_resolve_mmio(GuestContext*, uint32_t, uint32_t);
extern "C" void     mem_commit(GuestContext*);

struct GuestAccess {
    uint32_t size;   // bytes
    bool     read;
    bool     write;
};

// Access performed through a decoded memory operand.
inline GuestAccess guest_access_of(const ZydisDecodedOperand& mem_op) {
    GuestAccess a;
    a.size  = mem_op.size / 8 ? mem_op.size / 8 : 4;
    a.read  = (mem_op.actions & ZYDIS_OPERAND_ACTION_MASK_READ)  != 0;
    a.write = (mem_op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0;
    if (!a.read && !a.write) a.read = true;  // e.g. PREFETCH
    return a;
}

// Cheap flag save around a compare-and-branch: guest RAX is parked in R15
// (unused by traces), then LAHF + SETO capture SF/ZF/AF/PF/CF and OF in
// AH/AL.  ADD AL,0x7F re-creates OF and SAHF the rest.  Much cheaper than
// PUSHFQ/POPFQ; needs LAHF/SAHF in 64-bit mode (every x86-64 CPU since 2006).
// Both are no-ops while e.park_flags is false (guest flags dead there).
inline void emit_park_flags(Emitter& e) {
    if (!e.park_flags) return;
    x64::mov(e, x64::R15, x64::RAX);    // park guest RAX
    x64::lahf(e);                       // AH = SF ZF AF PF CF
    x64::seto_al(e);                    // AL = OF
}
inline void emit_unpark_flags(Emitter& e) {
    if (!e.park_flags) return;
    x64::add_al(e, 0x7F);               // OF = AL
    x64::sahf(e);
    x64::mov(e, x64::RAX, x64::R15);
}

// Jcc rel32 / JMP rel32 with the rel32 patched later by emit_patch_rel32.
inline uint8_t* emit_jcc32(Emitter& e, uint8_t cc) {
    x64::jcc32(e, x64::Cond(cc)); return e.cur() - 4;
}
inline uint8_t* emit_jmp32(Emitter& e) {
    x64::jmp32(e); return e.cur() - 4;
}
inline void emit_patch_rel32(Emitter& e, uint8_t* rel) {
    int32_t d = (int32_t)(e.cur() - (rel + 4));
    memcpy(rel, &d, 4);
}

// Leave R14 = R14D if the access lies in RAM, else R14 = mem_resolve(ctx,
// R14D, access).  Flag- and register-neutral.  The RAM check is inline and
// avoids PUSHFQ/POPFQ, so a RAM access costs a few cheap instructions; only
// non-RAM accesses call into C.
inline void emit_resolve_r14(Emitter& e, GuestAccess a) {
    uint32_t access = (a.size & MEM_ACCESS_SIZE_MASK) |
                      (a.read  ? MEM_ACCESS_READ  : 0) |
                      (a.write ? MEM_ACCESS_WRITE : 0);
    uint8_t* done = nullptr;
    if (a.size <= e.ram_size) {
        emit_park_flags(e);
        // JA slow when pa + size > ram (unsigned)
        x64::cmp(e, x64::R14d, int32_t(e.ram_size - a.size));
        uint8_t* slow = emit_jcc32(e, 0x7);   // JA
        // An access touching the identity remap goes through mem_resolve
        // (unpaged_alias): R14 - start < len, with LEA keeping the flags.
        uint8_t* slow_remap = nullptr;
        if (e.remap_size) {
            const uint32_t start = e.remap_va > a.size - 1 ? e.remap_va - (a.size - 1) : 0;
            const uint32_t len = e.remap_size + (e.remap_va - start);
            x64::lea(e, x64::R14d, x64::mem(x64::R14, -int32_t(start)));
            x64::cmp(e, x64::R14d, int32_t(len));
            x64::lea(e, x64::R14d, x64::mem(x64::R14, int32_t(start)));
            slow_remap = emit_jcc32(e, 0x2);   // JB
        }
        emit_unpark_flags(e);
        done = emit_jmp32(e);
        emit_patch_rel32(e, slow);
        if (slow_remap) emit_patch_rel32(e, slow_remap);
        emit_unpark_flags(e);
    }
    emit_save_flags(e);
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_ccall_arg1_pa(e);
    emit_ccall_arg2_imm(e, access);
    emit_call_abs(e, e.resolve_mmio_only ? reinterpret_cast<void*>(mem_resolve_mmio)
                                     : reinterpret_cast<void*>(mem_resolve));
    x64::mov(e, x64::R14, x64::RAX);
    emit_load_all_gp(e);
    emit_restore_flags(e);
    if (done) emit_patch_rel32(e, done);
}

extern "C" uint64_t mem_access_split(GuestContext*, uint32_t, uint32_t);

// Paging: R14 = mem_access_split(ctx, R14D, access) for an access crossing a
// page boundary.  On #PF leaves the trace like emit_translate_r14.
inline void emit_split_access_r14(Emitter& e, GuestAccess a) {
    uint32_t access = (a.size & MEM_ACCESS_SIZE_MASK) |
                      (a.read  ? MEM_ACCESS_READ  : 0) |
                      (a.write ? MEM_ACCESS_WRITE : 0);
    emit_save_flags(e);
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_ccall_arg1_pa(e);
    emit_ccall_arg2_imm(e, access);
    emit_call_abs(e, reinterpret_cast<void*>(mem_access_split));
    // JE ok unless the helper reported a #PF.
    x64::cmp_dword(e, x64::mem(x64::R13, (int32_t)offsetof(GuestContext, stop_reason)), 0);
    x64::jcc8(e, x64::Cond::e);
    uint8_t* ok = e.cur() - 1;
    // #PF: report the faulting instruction and leave the trace.
    x64::mov_imm32(e, x64::mem(x64::R13, (int32_t)offsetof(GuestContext, next_eip)), e.fault_eip);
    emit_load_all_gp(e);
    emit_restore_flags(e);
    x64::ret(e);
    *ok = (uint8_t)(e.cur() - ok - 1);
    x64::mov(e, x64::R14, x64::RAX);
    emit_load_all_gp(e);
    emit_restore_flags(e);
}

// Before an inline [R12+R14] access, with R14D = guest linear address.
// Paged window, an access resolved through the soft TLB: R14 (the offset
// from fastmem_base) + fastmem_base - jit_base, so that [R12+R14] lands in
// the PA window.  R11 is scratch here (as in the TLB lookup); LEA keeps
// the flags.
inline void emit_vwin_rebase_r14(Emitter& e) {
    if (!e.vwin) return;
    x64::mov(e, x64::R11, x64::mem(x64::R13, CTX_PA_WINDOW_FROM_JIT));
    x64::lea(e, x64::R14, x64::mem(x64::R14, x64::R11, 1));
}

inline void emit_guest_access(Emitter& e, GuestAccess a) {
    // Paged fastmem: [R12+R14] with R14 = the VA, R12 the window of mapped
    // guest pages; the host MMU translates and faults in what is missing.
    // (Not for the AH..BH sites and the instructions in vwin_tlb_eips_,
    // which resolve in line: they take the TLB path against the PA window,
    // emit_vwin_rebase_r14.)
    if (e.vwin && !e.mem_handlers) return;
    if (!e.paging || a.size <= 1) {
        emit_paging_translate(e, a.write);
        if (e.mem_handlers) emit_resolve_r14(e, a);
        emit_vwin_rebase_r14(e);
        return;
    }
    // Paging: an access that crosses a page boundary may span two
    // non-contiguous physical pages; the TLB lookup's cold stub sends it to
    // the split path, which returns here (loads) or runs its own copy of
    // the store and returns after it (stores, see emit_guest_access_done),
    // so that the common path needs no write-back check.
    const int stub = emit_tlb_lookup_r14(e, a.write, a.size);
    if (e.mem_handlers) emit_resolve_r14(e, a);
    Emitter::ColdStub& s = (*e.cold)[stub];
    s.split_access = (a.size & MEM_ACCESS_SIZE_MASK) | (a.read ? MEM_ACCESS_READ : 0) |
                     (a.write ? MEM_ACCESS_WRITE : 0);
    s.store      = a.write;
    s.split_done = e.cur();
    if (a.write) e.split_store_stub = stub;
    e.split_store_op = e.pos;
    emit_vwin_rebase_r14(e);   // both paths: loads return before it, stores copy it
}

// After the access (and after anything that still needs R8/R14 from it).
// Calls mem_commit() only when the store went to the bounce buffer.
inline void emit_commit_check(Emitter& e);

inline void emit_guest_access_done(Emitter& e, GuestAccess a) {
    if (!a.write) return;
    const size_t op_end = e.pos;
    if (e.mem_handlers) {                       // MMIO bounce on the common path
        const bool park = e.park_flags;
        e.park_flags = e.flags_live_out;        // the check runs after the instruction
        emit_commit_check(e);
        e.park_flags = park;
    }
    if (e.split_store_stub >= 0) {
        // The cold copy of the store for the page-straddling path:
        // [split_store_op, op_end) is position independent (absolute
        // calls, [R12+R14] addressing) and R14 points at the bounce buffer
        // or contiguous RAM there, so it cannot fault into MMIO/SMC handling.
        Emitter::ColdStub& s = (*e.cold)[e.split_store_stub];
        e.split_store_stub = -1;
        s.store_code.assign(e.buf + e.split_store_op, e.buf + op_end);
        s.store_resume = e.cur();
        e.cold_reserve += s.store_code.size() + 2 * 11;   // and its two cold_store_eip stores
    }
}

// The cold stubs of the trace (Emitter::cold), after its last exit.
inline void emit_cold_stubs(Emitter& e) {
    if (!e.cold) return;
    const bool park = e.park_flags;
    const uint32_t fault_eip = e.fault_eip;
    for (Emitter::ColdStub& s : *e.cold) {
        emit_patch_rel32(e, s.miss_rel);
        e.park_flags = s.parked;
        e.fault_eip  = s.fault_eip;
        if (s.flag_free) {               // guest RCX back; then as a parked lookup
            x64::mov(e, x64::RCX, x64::R15);
            emit_park_flags(e);
        }
        uint8_t* split = nullptr;
        if (s.size > 1) {
            // (R14D & 0xFFF) > 4096 - size: the access crosses into the next page
            x64::mov(e, x64::R9d, x64::R14d);
            x64::and_(e, x64::R9d, 0xFFF);
            x64::cmp(e, x64::R9d, int32_t(0x1000u - s.size));
            split = emit_jcc32(e, 0x7);   // JA
        }
        emit_unpark_flags(e);
        emit_translate_r14(e, s.is_write, s.fault_eip);
        Emitter::patch_rel32(emit_jmp32(e), s.resume);
        if (!split) continue;
        emit_patch_rel32(e, split);
        emit_unpark_flags(e);
        emit_split_access_r14(e, GuestAccess{ s.split_access & MEM_ACCESS_SIZE_MASK,
                                              (s.split_access & MEM_ACCESS_READ) != 0,
                                              (s.split_access & MEM_ACCESS_WRITE) != 0 });
        if (!s.store) {
            Emitter::patch_rel32(emit_jmp32(e), s.split_done);
            continue;
        }
        assert(s.store_resume && "a paged store without emit_guest_access_done");
        const int32_t eip_at = (int32_t)offsetof(GuestContext, cold_store_eip);
        x64::mov_imm32(e, x64::mem(x64::R13, eip_at), s.fault_eip);
        e.copy(s.store_code.data(), s.store_code.size());
        x64::mov_imm32(e, x64::mem(x64::R13, eip_at), 0);
        emit_save_flags(e);
        emit_save_all_gp(e);
        emit_ccall_arg0_ctx(e);
        emit_call_abs(e, reinterpret_cast<void*>(mem_commit));
        emit_load_all_gp(e);
        emit_restore_flags(e);
        Emitter::patch_rel32(emit_jmp32(e), s.store_resume);
    }
    e.cold->clear();
    e.cold_reserve = 0;
    e.park_flags = park;
    e.fault_eip  = fault_eip;
}

// Call mem_commit() if a bounce-buffer store is outstanding.
inline void emit_commit_check(Emitter& e) {
    emit_park_flags(e);
    x64::cmp_byte(e, x64::mem(x64::R13, (int32_t)offsetof(GuestContext, bounce_pending)), 0);
    uint8_t* commit = emit_jcc32(e, 0x5);  // JNE
    emit_unpark_flags(e);
    uint8_t* done = emit_jmp32(e);
    emit_patch_rel32(e, commit);
    emit_unpark_flags(e);
    emit_save_flags(e);
    emit_save_all_gp(e);
    emit_ccall_arg0_ctx(e);
    emit_call_abs(e, reinterpret_cast<void*>(mem_commit));
    emit_load_all_gp(e);
    emit_restore_flags(e);
    emit_patch_rel32(e, done);
}

// ---------------------------------------------------------------------------
// emit_clean_insn — copy a "clean" (no memory, not privileged) instruction,
// re-encoding the cases that differ between 32-bit and 64-bit mode.
//
// Problem: short-form INC/DEC (opcodes 0x40-0x4F) are REX prefixes in x86-64.
//   DEC ECX = 0x49 in 32-bit → REX.WB in 64-bit (wrong!)
//
// Fix: detect via Zydis mnemonic, emit the ModRM two-byte forms instead.
//   INC r32: FF /0  → REX(none), 0xFF, ModRM(mod=11 reg=0 rm=enc)
//   DEC r32: FF /1  → REX(none), 0xFF, ModRM(mod=11 reg=1 rm=enc)
//
// All other clean instructions (no REX-space conflict) are verbatim-copied.
// ---------------------------------------------------------------------------

inline bool emit_clean_insn(Emitter& e,
                              const ZydisDecodedInstruction& insn,
                              const ZydisDecodedOperand* ops,
                              const uint8_t* raw_bytes) {
    // INC r32 (short form: 0x40..0x47 in 32-bit)
    // INC r16 (short form with 0x66 prefix: 0x66 0x40..0x47)
    // In 64-bit mode 0x40..0x4F are REX prefixes, so we must re-encode as
    // FF /0 (INC) or FF /1 (DEC) with ModRM mod=11.
    if (insn.mnemonic == ZYDIS_MNEMONIC_INC &&
        insn.operand_count >= 1 &&
        ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        uint8_t enc = 0;
        if (reg32_enc(ops[0].reg.value, enc)) {
            x64::inc(e, x64::Gpr{x64::Reg(enc), false});        // FF /0
            return true;
        }
        // 16-bit form: 0x66 prefix + same encoding
        ZydisRegister r16 = ops[0].reg.value;
        if (r16 >= ZYDIS_REGISTER_AX && r16 <= ZYDIS_REGISTER_DI) {
            enc = (uint8_t)(r16 - ZYDIS_REGISTER_AX);
            e.emit8(0x66);                                    // operand size: 16 bits
            x64::inc(e, x64::Gpr{x64::Reg(enc), false});
            return true;
        }
    }
    // DEC r32 (short form: 0x48..0x4F in 32-bit)
    // DEC r16 (short form with 0x66 prefix: 0x66 0x48..0x4F)
    if (insn.mnemonic == ZYDIS_MNEMONIC_DEC &&
        insn.operand_count >= 1 &&
        ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        uint8_t enc = 0;
        if (reg32_enc(ops[0].reg.value, enc)) {
            x64::dec(e, x64::Gpr{x64::Reg(enc), false});        // FF /1
            return true;
        }
        // 16-bit form: 0x66 prefix + same encoding
        ZydisRegister r16 = ops[0].reg.value;
        if (r16 >= ZYDIS_REGISTER_AX && r16 <= ZYDIS_REGISTER_DI) {
            enc = (uint8_t)(r16 - ZYDIS_REGISTER_AX);
            e.emit8(0x66);                                    // operand size: 16 bits
            x64::dec(e, x64::Gpr{x64::Reg(enc), false});
            return true;
        }
    }
    // Default: verbatim copy
    e.copy(raw_bytes, insn.length);
    return true;
}
