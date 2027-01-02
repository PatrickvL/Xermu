// ---------------------------------------------------------------------------
// privileged.cpp — Privileged instruction handler for the JIT executor.
//
// Decodes and emulates ring-0 instructions that the JIT cannot execute
// natively: HLT, CLI, STI, CPUID, RDTSC, RDMSR, WRMSR, LGDT, LIDT,
// MOV CR/DR/SEG, IN, OUT, INS/OUTS, INT, SYSENTER/SYSEXIT, etc.
//
// Also contains load_segment_base() and the compute_ea() helper.
// ---------------------------------------------------------------------------

#include "executor.hpp"
#include "log.hpp"
#include "insn_dispatch.hpp"
#include <Zydis/Zydis.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#endif

static constexpr uint32_t CR0_TS       = 0x00000008u;
static constexpr uint32_t CR0_ET       = 0x00000010u;
static constexpr uint32_t CR0_FPU_BITS = 0x0000000Eu;  // MP | EM | TS
static constexpr uint32_t CR0_PG       = 0x80000000u;

// ---------------------------------------------------------------------------
// Helper: compute effective address from a Zydis memory operand.
// ---------------------------------------------------------------------------
static uint32_t compute_ea(const ZydisDecodedOperand& op, const GuestContext& ctx) {
    // FS/GS add their base; the other segments are flat (emit_ea_to_r14).
    uint32_t ea = op.mem.segment == ZYDIS_REGISTER_FS ? ctx.fs_base
                : op.mem.segment == ZYDIS_REGISTER_GS ? ctx.gs_base : 0;
    if (op.mem.disp.has_displacement)
        ea += (uint32_t)(int32_t)op.mem.disp.value;
    if (op.mem.base != ZYDIS_REGISTER_NONE) {
        uint8_t enc;
        if (reg32_enc(op.mem.base, enc))
            ea += ctx.gp[enc];
    }
    if (op.mem.index != ZYDIS_REGISTER_NONE) {
        uint8_t enc;
        if (reg32_enc(op.mem.index, enc))
            ea += ctx.gp[enc] * op.mem.scale;
    }
    return ea;
}

// REP or REPNE: on INS/OUTS both repeat (F2 acts as REP).
static bool rep_prefixed(const ZydisDecodedInstruction& insn) {
    for (uint8_t i = 0; i < insn.raw.prefix_count; ++i)
        if (insn.raw.prefixes[i].value == 0xF2 || insn.raw.prefixes[i].value == 0xF3) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Helper: load segment base from GDT descriptor given a selector.
// Returns 0 for null selector or if GDT is out of guest RAM.
// ---------------------------------------------------------------------------
static uint32_t descriptor_base(const uint8_t d[8]) {
    return (uint32_t)d[2] | ((uint32_t)d[3] << 8) | ((uint32_t)d[4] << 16) | ((uint32_t)d[7] << 24);
}
static uint32_t descriptor_limit(const uint8_t d[8]) {
    const uint32_t limit = (uint32_t)d[0] | ((uint32_t)d[1] << 8) | ((uint32_t)(d[6] & 0x0F) << 16);
    return (d[6] & 0x80) ? (limit << 12) | 0xFFF : limit;
}

bool Executor::read_gdt_descriptor(uint16_t sel, uint8_t desc[8]) {
    return read_descriptor_at(ctx.gdtr_base + (uint32_t)(sel >> 3) * 8, desc);
}

// The 8 descriptor bytes at linear address `la`: from RAM or, for a table in
// ROM (a boot ROM's GDT at the top of 4 GB), through the MMIO bus.
bool Executor::read_descriptor_at(uint32_t la, uint8_t desc[8]) {
    uint32_t pa = la;
    if (paging_enabled() && (pa = translate_va(la, false)) == ~0u) return false;
    if (in_ram(pa, 8)) {
        memcpy(desc, phys + pa, 8);
    } else if (ctx.mmio) {
        for (int i = 0; i < 8; ++i)
            desc[i] = (uint8_t)ctx.mmio->read(pa + i, 1);
    } else {
        return false;
    }
    return true;
}

uint32_t Executor::load_segment_base(uint16_t sel) {
    if (sel == 0) return 0;  // null selector → base 0
    uint8_t desc[8];
    if (!read_gdt_descriptor(sel, desc)) return 0;

    return descriptor_base(desc);
}

bool Executor::read_table_descriptor(uint16_t sel, uint8_t desc[8]) {
    const uint32_t off = sel & ~7u;
    uint32_t base = ctx.gdtr_base, limit = ctx.gdtr_limit;
    if (sel & 4) {   // the LDT, from its GDT descriptor
        uint8_t ld[8];
        if ((ctx.ldtr_sel & ~3u) == 0 || (ctx.ldtr_sel & 4) || (ctx.ldtr_sel | 7u) > ctx.gdtr_limit ||
            !read_gdt_descriptor(ctx.ldtr_sel, ld) || !(ld[5] & 0x80) || (ld[5] & 0x1F) != 0x02)
            return false;
        base = descriptor_base(ld);
        limit = descriptor_limit(ld);
    } else if (off == 0) {
        return false;   // the null selector
    }
    if (off + 7 > limit) return false;
    return read_descriptor_at(base + off, desc);
}

static uint32_t selector_fault(uint32_t vector, uint16_t sel) { return (vector << 16) | (sel & 0xFFFCu); }

// The code segment a transfer to privilege level `level` lands in: a
// present code descriptor, of DPL `level` (conforming: at most `level`).
static uint32_t code_descriptor_check(Executor& x, uint16_t cs, unsigned level) {
    uint8_t d[8];
    if ((cs & ~3u) == 0) return selector_fault(13, 0);
    if (!x.read_table_descriptor(cs, d)) return selector_fault(13, cs);
    const unsigned type = d[5] & 0x1F, dpl = (d[5] >> 5) & 3;
    if ((type & 0x18) != 0x18) return selector_fault(13, cs);                     // not code
    if ((type & 0x04) ? dpl > level : dpl != level) return selector_fault(13, cs);  // conforming / not
    if (!(d[5] & 0x80)) return selector_fault(11, cs);                            // #NP
    return 0;
}

// MOV / POP / LDS / LES of DS, ES, FS or GS: a non-null selector names a
// present data or readable code segment the CPL and RPL may use (SDM, MOV).
uint32_t Executor::data_seg_check(uint16_t sel) {
    if (ctx.gdtr_limit == 0 || (sel & ~3u) == 0) return 0;   // HLE flat model, null selector
    uint8_t d[8];
    if (!read_table_descriptor(sel, d)) return selector_fault(13, sel);
    const unsigned type = d[5] & 0x1F, dpl = (d[5] >> 5) & 3, cpl = ctx.cs_sel & 3u;
    if (!(type & 0x10) || (type & 0x0A) == 0x08) return selector_fault(13, sel);  // system, execute-only
    if ((type & 0x0C) != 0x0C && (dpl < cpl || dpl < (sel & 3u))) return selector_fault(13, sel);
    if (!(d[5] & 0x80)) return selector_fault(11, sel);                         // #NP
    return 0;
}

uint32_t Executor::far_cs_check(uint16_t cs, bool ret) {
    const unsigned cpl = ctx.cs_sel & 3u, rpl = cs & 3u;
    // No GDT loaded (the HLE flat model): only the running code segment,
    // or the kernel's 0x08, is one; any other selector is beyond the limit.
    if (ctx.gdtr_limit == 0)
        return (cs == ctx.cs_sel || (cs & ~3u) == 0x08) ? 0 : selector_fault(13, cs);
    if (ret) return rpl < cpl ? selector_fault(13, cs) : code_descriptor_check(*this, cs, rpl);
    // A far JMP stays at the CPL; a non-conforming target also needs RPL <= CPL.
    uint8_t d[8];
    if (rpl > cpl && read_table_descriptor(cs, d) && !(d[5] & 0x04)) return selector_fault(13, cs);
    return code_descriptor_check(*this, cs, cpl);
}

uint32_t Executor::iret_outer_check(uint16_t cs, uint16_t ss) {
    auto fault = selector_fault;
    const unsigned rpl = cs & 3u;
    uint8_t d[8];
    if (const uint32_t f = code_descriptor_check(*this, cs, rpl)) return f;
    if ((ss & ~3u) == 0 || (ss & 3u) != rpl || !read_table_descriptor(ss, d)) return fault(13, ss);
    const unsigned stype = d[5] & 0x1F, sdpl = (d[5] >> 5) & 3;
    if ((stype & 0x1A) != 0x12 || sdpl != rpl) return fault(13, ss);     // writable data, DPL = CPL
    if (!(d[5] & 0x80)) return fault(12, ss);                            // #SS
    return 0;
}

// LAR, LSL, VERR, VERW: ZF says whether the selector passes; LAR and LSL
// then load the access rights or the limit.  Only ZF changes.
void Executor::segment_check(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    const ZydisDecodedOperand& src = insn.mnemonic == ZYDIS_MNEMONIC_LAR || insn.mnemonic == ZYDIS_MNEMONIC_LSL
                                   ? ops[1] : ops[0];
    uint32_t sel = 0;
    if (src.type == ZYDIS_OPERAND_TYPE_REGISTER) {
        uint8_t enc;
        if (guest_reg_enc(src.reg.value, enc)) sel = ctx.gp[enc] & 0xFFFF;
    } else {
        const uint32_t ea = compute_ea(src, ctx);
        uint32_t pa = ea;
        if (paging_enabled() && (pa = translate_va(ea, false)) == ~0u) {
            deliver_interrupt(14, ctx.eip, true, (ctx.cs_sel & 3u) ? 4u : 0u);
            return;
        }
        uint16_t v = 0;
        if (in_ram(pa, 2)) memcpy(&v, ram + pa, 2);
        sel = v;
    }
    uint8_t d[8];
    bool ok = read_table_descriptor(uint16_t(sel), d);
    if (ok) {
        const unsigned type = d[5] & 0x1F, dpl = (d[5] >> 5) & 3;
        const unsigned cpl = ctx.cs_sel & 3u, rpl = sel & 3u;
        const bool code_data = (type & 0x10) != 0;
        const bool conforming = code_data && (type & 0x0C) == 0x0C;
        const bool priv_ok = conforming || (dpl >= cpl && dpl >= rpl);
        switch (insn.mnemonic) {
        case ZYDIS_MNEMONIC_LAR:   // code/data; TSS, LDT, call/task gates
            ok = priv_ok && (code_data || (0x1A3E >> type & 1));
            break;
        case ZYDIS_MNEMONIC_LSL:   // code/data; TSS, LDT
            ok = priv_ok && (code_data || (0x0A0E >> type & 1));
            break;
        case ZYDIS_MNEMONIC_VERR:  // data, or readable code
            ok = priv_ok && code_data && (!(type & 0x08) || (type & 0x02));
            break;
        default:                   // VERW: writable data
            ok = priv_ok && code_data && !(type & 0x08) && (type & 0x02);
            break;
        }
    }
    if (ok && (insn.mnemonic == ZYDIS_MNEMONIC_LAR || insn.mnemonic == ZYDIS_MNEMONIC_LSL)) {
        uint32_t v;
        if (insn.mnemonic == ZYDIS_MNEMONIC_LAR) {
            memcpy(&v, d + 4, 4);
            v &= 0x00F0FF00u;
        } else {
            v = descriptor_limit(d);
        }
        uint8_t enc;
        if (guest_reg_enc(ops[0].reg.value, enc)) {
            if (ops[0].size == 16) ctx.gp[enc] = (ctx.gp[enc] & 0xFFFF0000u) | (v & 0xFFFFu);
            else                   ctx.gp[enc] = v;
        }
    }
    ctx.eflags = (ctx.eflags & ~0x40u) | (ok ? 0x40u : 0u);
    ctx.eip += insn.length;
}

// The TSS I/O bitmap: one bit per port, 0 = allowed; its offset is the
// word at TSS + 0x66, and bits past the TSS limit deny.
bool Executor::io_permitted(uint16_t port, unsigned size) {
    if ((ctx.cs_sel & 3u) <= guest_iopl(ctx.guest_vflags)) return true;
    uint8_t desc[8];
    if (ctx.tr_sel == 0 || !read_gdt_descriptor(ctx.tr_sel, desc)) return false;
    const uint32_t base = descriptor_base(desc), limit = descriptor_limit(desc);
    auto read_byte = [&](uint32_t off, uint8_t& v) {
        const uint32_t pa = paging_enabled() ? translate_va(base + off, false) : base + off;
        if (pa == ~0u || !in_ram(pa, 1)) return false;
        v = ram[pa];
        return true;
    };
    uint8_t lo = 0, hi = 0;
    if (limit < 0x67 || !read_byte(0x66, lo) || !read_byte(0x67, hi)) return false;
    const uint32_t map = (uint32_t)lo | ((uint32_t)hi << 8);
    for (uint32_t p = port; p < uint32_t(port) + size; ++p) {
        uint8_t bits = 0;
        if (map + p / 8 > limit || !read_byte(map + p / 8, bits) || (bits >> (p % 8) & 1)) return false;
    }
    return true;
}

bool Executor::user_may_run(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    switch (insn.mnemonic) {
    case ZYDIS_MNEMONIC_HLT:    case ZYDIS_MNEMONIC_LGDT:   case ZYDIS_MNEMONIC_LIDT:
    case ZYDIS_MNEMONIC_LLDT:   case ZYDIS_MNEMONIC_LTR:    case ZYDIS_MNEMONIC_LMSW:
    case ZYDIS_MNEMONIC_CLTS:   case ZYDIS_MNEMONIC_INVD:   case ZYDIS_MNEMONIC_WBINVD:
    case ZYDIS_MNEMONIC_INVLPG: case ZYDIS_MNEMONIC_RDMSR:  case ZYDIS_MNEMONIC_WRMSR:
    case ZYDIS_MNEMONIC_SYSEXIT:
        return false;
    case ZYDIS_MNEMONIC_CLI: case ZYDIS_MNEMONIC_STI:
        return guest_iopl(ctx.guest_vflags) == 3;
    case ZYDIS_MNEMONIC_RDTSC:
        return !(ctx.cr4 & 0x4u);     // CR4.TSD
    case ZYDIS_MNEMONIC_RDPMC:
        return (ctx.cr4 & 0x100u) != 0;   // CR4.PCE
    case ZYDIS_MNEMONIC_MOV:
        for (unsigned i = 0; i < 2; ++i) {
            if (ops[i].type != ZYDIS_OPERAND_TYPE_REGISTER) continue;
            const ZydisRegisterClass rc = ZydisRegisterGetClass(ops[i].reg.value);
            if (rc == ZYDIS_REGCLASS_CONTROL || rc == ZYDIS_REGCLASS_DEBUG) return false;
        }
        return true;
    default:
        return true;
    }
}

// Near JMP/CALL/RET/Jcc/LOOPcc/JCXZ with a 16-bit operand size (66h): the
// new EIP is truncated to 16 bits and CALL/RET move 2-byte stack slots
// (SDM Vol. 2: JMP, CALL, RET, Jcc, LOOP).  The trace builder sends only
// these forms here (is_near_branch16).
void Executor::near_branch16(const ZydisDecodedInstruction& insn, const ZydisDecodedOperand* ops) {
    const ZydisMnemonic m = insn.mnemonic;
    const uint32_t next = ctx.eip + insn.length;
    uint32_t& esp = ctx.gp[GP_ESP];
    auto page_fault = [&] {
        deliver_interrupt(14, ctx.eip, true, ctx.pf_error_code | ((ctx.cs_sel & 3u) ? 4u : 0u));
    };
    if (m == ZYDIS_MNEMONIC_RET) {
        uint16_t ip;
        if (!read_guest_block(esp, 2, &ip)) return page_fault();
        esp += 2 + (insn.operand_count_visible ? uint32_t(ops[0].imm.value.u) : 0u);
        ctx.eip = ip;
        return;
    }
    uint32_t target;
    if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        target = next + uint32_t(ops[0].imm.value.s);
    } else if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
        target = ctx.gp[ops[0].reg.value - ZYDIS_REGISTER_AX];
    } else {
        uint16_t v;
        if (!read_guest_block(compute_ea(ops[0], ctx), 2, &v)) return page_fault();
        target = v;
    }
    bool taken = true;
    const bool zf = ctx.eflags & 0x40u;
    const uint32_t count_mask = insn.address_width == 16 ? 0xFFFFu : ~0u;
    uint32_t& ecx = ctx.gp[GP_ECX];
    switch (m) {
    case ZYDIS_MNEMONIC_JCXZ: case ZYDIS_MNEMONIC_JECXZ:
        taken = (ecx & count_mask) == 0;
        break;
    case ZYDIS_MNEMONIC_LOOP: case ZYDIS_MNEMONIC_LOOPE: case ZYDIS_MNEMONIC_LOOPNE:
        ecx = (ecx & ~count_mask) | ((ecx - 1) & count_mask);
        taken = (ecx & count_mask) != 0 && (m != ZYDIS_MNEMONIC_LOOPE || zf) &&
                (m != ZYDIS_MNEMONIC_LOOPNE || !zf);
        break;
    case ZYDIS_MNEMONIC_CALL: {
        const uint16_t ip = uint16_t(next);
        if (!write_guest_block(esp - 2, 2, &ip)) return page_fault();
        esp -= 2;
        break;
    }
    case ZYDIS_MNEMONIC_JMP:
        break;
    default:
        taken = cond_true(m, ctx.eflags);
        break;
    }
    ctx.eip = taken ? target & 0xFFFFu : next;
}

// ---------------------------------------------------------------------------
// Privileged instruction handler — decode and dispatch HLT, IN, OUT, etc.
// Called from run loop when a trace exits with StopReason::privileged.
// ctx.eip == address of the privileged instruction.
// ---------------------------------------------------------------------------

// The guest's time-stamp counter: the machine's clock when it provides one
// (guest_tsc: deterministic, e.g. the Xbox device clock), else the host's.
// Device steps since the dispatch's start tick: the cycles its traces
// charged (the MMIO costs and the interrupt exit pushed into cycles_left
// are in io_steps_, or no time at all) and `pre`.
uint64_t Executor::trace_time_steps(uint32_t pre) const {
    const int64_t ran = ctx.cycles_start - (ctx.cycles_left + dispatch_bias_);
    return uint64_t(tick_counter) + uint64_t(ran > 0 ? ran : 0) + io_steps_ + pre;
}

void Executor::trace_time_enter(uint32_t pre) {
    trace_time_saved_ = tick_counter;
    if (!ctx.cycle_time || !tick_period) return;
    tick_counter = uint32_t(std::min<uint64_t>(trace_time_steps(pre), tick_period - 1));
}

// The device timers stop at the next device tick until the dispatch ends
// (trace_time_enter); the time-stamp counter, the CPU's own count, runs on
// past it when a dispatch overshoots the tick (a long trace, a REP string
// helper, code with interrupts off), so code timed with RDTSC sees the
// cycles it ran.
uint64_t Executor::read_tsc_in_trace(uint32_t pre) {
    trace_time_saved_ = tick_counter;
    if (ctx.cycle_time && tick_period)
        tick_counter = uint32_t(std::min<uint64_t>(trace_time_steps(pre), UINT32_MAX));
    const uint64_t tsc = read_tsc();
    trace_time_leave();
    return tsc;
}

uint64_t Executor::read_tsc() {
    if (guest_tsc) return guest_tsc(guest_tsc_user);
#if defined(_MSC_VER) && defined(_M_X64)
    return __rdtsc();
#elif defined(__x86_64__)
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
#else
    // Other hosts: nanoseconds of a monotonic clock stand in for the TSC.
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}

void Executor::handle_privileged() {
    last_priv_ = PrivKind::other;
    static const ZydisDecoder decoder = [] { ZydisDecoder d; init_guest_decoder(d); return d; }();

    // Fetch instruction bytes (from RAM or via MMIO for flash ROM).
    uint8_t ibuf[15];
    const uint8_t* pc;
    ZyanUSize avail;

    uint32_t code_pa = unpaged_alias(ctx, ctx.eip);
    if (paging_enabled()) {
        code_pa = translate_va(ctx.eip, false);
        if (code_pa == ~0u) {
            xlog::print(xlog::Level::error, "[exec] #PF translating privileged EIP=%08X\n", ctx.eip);
            ctx.halted = true;
            return;
        }
    }

    if (code_pa < ram_size) {
        pc = phys + code_pa;
        avail = ram_size - code_pa;
        if (avail > 15) avail = 15;
    } else if (ctx.mmio) {
        // Fetch up to 15 bytes via MMIO (e.g. flash ROM)
        avail = 15;
        for (ZyanUSize i = 0; i < avail; ++i)
            ibuf[i] = (uint8_t)ctx.mmio->read(code_pa + (uint32_t)i, 1);
        pc = ibuf;
    } else {
        xlog::print(xlog::Level::error, "[exec] privileged EIP=%08X (PA=%08X) out of range\n",
                ctx.eip, code_pa);
        ctx.halted = true;
        return;
    }

    // Polling loops and the HLE kernel stubs run the same instructions over
    // and over: decode into a cache slot by EIP and use it in place while the
    // instruction bytes there are unchanged (copying the decode out on every
    // hit cost more than the rest of a kernel call's dispatch).
    // Indexed so that the HLE kernel stubs (8 bytes apart) do not share
    // slots: EIP % size alone put all of them in 8 of them.
    // A nested call (a handler running guest code that reaches another
    // privileged instruction) could reuse the slot while this call still
    // reads it, so nested calls decode into their own frame.
    static thread_local int depth = 0;
    struct DepthGuard { DepthGuard() { ++depth; } ~DepthGuard() { --depth; } } depth_guard;
    std::unique_ptr<PrivilegedDecode> nested;
    if (depth > 1) nested = std::make_unique<PrivilegedDecode>();
    PrivilegedDecode& cached = nested ? *nested
                             : priv_decode_[((ctx.eip >> 3) ^ ctx.eip) % priv_decode_.size()];
    if (!(cached.eip == ctx.eip && cached.insn.length && cached.insn.length <= avail &&
          std::memcmp(cached.bytes, pc, cached.insn.length) == 0)) {
        cached.eip = 0;
        const GuestDecode gd = decode_guest(decoder, pc, avail, cached.insn, cached.ops);
        if (gd == GuestDecode::undecodable) {
            cached.insn.length = 0;
            xlog::print(xlog::Level::error, "[exec] decode failed at privileged EIP=%08X\n", ctx.eip);
            ctx.halted = true;
            return;
        }
        if (gd == GuestDecode::not_p3) {
            // Not on a Pentium III (the code changed since the trace was
            // built, which rejects these): #UD, as the run loop raises it.
            cached.insn.length = 0;
            ctx.stop_reason = StopReason::invalid_opcode;
            return;
        }
        cached.eip = ctx.eip;
        std::memcpy(cached.bytes, pc, cached.insn.length);
    }
    const ZydisDecodedInstruction& insn = cached.insn;
    const ZydisDecodedOperand*     ops  = cached.ops;
    // CPL 3: privileged instructions raise #GP(0).
    if ((ctx.cs_sel & 3u) && !user_may_run(insn, ops)) {
        deliver_interrupt(13, ctx.eip, true, 0);
        return;
    }

    if (is_near_branch16(insn)) return near_branch16(insn, ops);

    switch (insn.mnemonic) {
    case ZYDIS_MNEMONIC_HLT:
        ctx.eip += insn.length;  // resume after the HLT once woken
        ctx.halted = true;
        return;

    case ZYDIS_MNEMONIC_CLI:
        last_priv_ = PrivKind::if_flag;
        ctx.virtual_if = false;
        ctx.eip += insn.length;
        return;

    case ZYDIS_MNEMONIC_STI:
        last_priv_ = PrivKind::if_flag;
        if (!ctx.virtual_if) boundary_flags_ |= BOUNDARY_STI_SHADOW;   // the interrupt shadow (executor.hpp)
        ctx.virtual_if = true;
        ctx.eip += insn.length;
        return;

    case ZYDIS_MNEMONIC_CPUID: {
        uint32_t leaf = ctx.gp[GP_EAX];
        // Pentium III Coppermine as the Xbox's: family 6, model 8, stepping
        // 0Ah, and leaf 2's cache and TLB descriptors (128 KB L2) - read on a
        // console (Emusyne hardware research, raddad772: sy_cpuid).
        switch (leaf) {
        case 0:
            ctx.gp[GP_EAX] = 2;               // max standard leaf
            ctx.gp[GP_EBX] = 0x756E6547;       // "Genu"
            ctx.gp[GP_EDX] = 0x49656E69;       // "ineI"
            ctx.gp[GP_ECX] = 0x6C65746E;       // "ntel"
            break;
        case 1:
            ctx.gp[GP_EAX] = 0x0000068A;       // family=6 model=8 stepping=0Ah
            ctx.gp[GP_EBX] = 0x00000000;
            ctx.gp[GP_ECX] = 0x00000000;
            // EDX: FPU, DE, PSE, TSC, MSR, PAE, MCE, CX8, SEP, MTRR,
            //       PGE, MCA, CMOV, PAT, PSE-36, MMX, FXSR, SSE
            ctx.gp[GP_EDX] = 0x0383F9FF;
            break;
        case 2:
            ctx.gp[GP_EAX] = 0x03020101;       // one pass; ITLB 4K, ITLB 4M, DTLB 4K
            ctx.gp[GP_EBX] = 0x00000000;
            ctx.gp[GP_ECX] = 0x00000000;
            ctx.gp[GP_EDX] = 0x0C040841;       // L2 128 KB, L1 I 16 KB, DTLB 4M, L1 D 16 KB
            break;
        default:
            ctx.gp[GP_EAX] = 0;
            ctx.gp[GP_EBX] = 0;
            ctx.gp[GP_ECX] = 0;
            ctx.gp[GP_EDX] = 0;
            break;
        }
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_RDTSC: {
        const uint64_t tsc = read_tsc();
        ctx.gp[GP_EAX] = (uint32_t)tsc;
        ctx.gp[GP_EDX] = (uint32_t)(tsc >> 32);
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_RDMSR: {
        // MSR index in ECX, result in EDX:EAX
        uint32_t msr = ctx.gp[GP_ECX];
        uint64_t val = 0;
        switch (msr) {
        case MSR_SYSENTER_CS:  val = ctx.sysenter_cs;  break;
        case MSR_SYSENTER_ESP: val = ctx.sysenter_esp; break;
        case MSR_SYSENTER_EIP: val = ctx.sysenter_eip; break;
        case MSR_PERFCTR0: case MSR_PERFCTR1:       val = ctx.perfctr[msr - MSR_PERFCTR0]; break;
        case MSR_PERFEVTSEL0: case MSR_PERFEVTSEL1: val = ctx.perfevtsel[msr - MSR_PERFEVTSEL0]; break;
        case MSR_TSC:
            val = read_tsc();
            break;
        case MSR_EBL_CR_POWERON:
            // The Xbox's 733 MHz Pentium III runs at 5.5 x 133.33 MHz: the
            // ratio field (bits 25:22 and 27) 0b000100 is 5.5 in the
            // Pentium III's table (as nxdk reads it).  No other bit is
            // modelled (the others read 0; not measured on a console).
            val = 0b000100u << 22;
            break;
        // MTRR MSRs
        case MSR_MTRR_DEF_TYPE:     val = ctx.mtrr_def_type; break;
        case MSR_PAT:               val = ctx.pat; break;
        case MSR_MTRRCAP:           val = 0x0000000000000508ULL; break; // 8 VR, FIX, WC
        case MSR_MTRR_FIX64K:       val = ctx.mtrr_fix64k; break;
        case MSR_MTRR_FIX16K_80000: val = ctx.mtrr_fix16k[0]; break;
        case MSR_MTRR_FIX16K_A0000: val = ctx.mtrr_fix16k[1]; break;
        default:
            if (msr >= MSR_MTRR_PHYSBASE0 && msr <= 0x20F) {
                int idx = (msr - MSR_MTRR_PHYSBASE0) / 2;
                val = (msr & 1) ? ctx.mtrr_physmask[idx] : ctx.mtrr_physbase[idx];
            } else if (msr >= MSR_MTRR_FIX4K_BASE && msr <= MSR_MTRR_FIX4K_END) {
                val = ctx.mtrr_fix4k[msr - MSR_MTRR_FIX4K_BASE];
            } else if (!p6_unmodelled_msr(msr)) {
                deliver_interrupt(13, ctx.eip, true, 0);   // #GP(0): no such MSR
                return;
            }
            break;
        }
        ctx.gp[GP_EAX] = (uint32_t)val;
        ctx.gp[GP_EDX] = (uint32_t)(val >> 32);
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_WRMSR: {
        uint32_t msr = ctx.gp[GP_ECX];
        uint64_t val = ((uint64_t)ctx.gp[GP_EDX] << 32) | ctx.gp[GP_EAX];
        switch (msr) {
        case MSR_SYSENTER_CS:  ctx.sysenter_cs  = (uint32_t)val; break;
        case MSR_SYSENTER_ESP: ctx.sysenter_esp = (uint32_t)val; break;
        case MSR_SYSENTER_EIP: ctx.sysenter_eip = (uint32_t)val; break;
        case MSR_PERFCTR0: case MSR_PERFCTR1:
            ctx.perfctr[msr - MSR_PERFCTR0] = uint64_t(int64_t(int32_t(uint32_t(val)))) & 0xFFFFFFFFFFull;
            break;
        case MSR_PERFEVTSEL0: case MSR_PERFEVTSEL1: ctx.perfevtsel[msr - MSR_PERFEVTSEL0] = (uint32_t)val; break;
        // MTRR MSRs
        case MSR_MTRR_DEF_TYPE:     ctx.mtrr_def_type = val; break;
        case MSR_PAT:               ctx.pat = val; break;
        case MSR_MTRR_FIX64K:       ctx.mtrr_fix64k = val; break;
        case MSR_MTRR_FIX16K_80000: ctx.mtrr_fix16k[0] = val; break;
        case MSR_MTRR_FIX16K_A0000: ctx.mtrr_fix16k[1] = val; break;
        default:
            if (msr >= MSR_MTRR_PHYSBASE0 && msr <= 0x20F) {
                int idx = (msr - MSR_MTRR_PHYSBASE0) / 2;
                if (msr & 1) ctx.mtrr_physmask[idx] = val;
                else         ctx.mtrr_physbase[idx] = val;
            } else if (msr >= MSR_MTRR_FIX4K_BASE && msr <= MSR_MTRR_FIX4K_END) {
                ctx.mtrr_fix4k[msr - MSR_MTRR_FIX4K_BASE] = val;
            } else if (msr != MSR_TSC && msr != MSR_EBL_CR_POWERON && !p6_unmodelled_msr(msr)) {
                deliver_interrupt(13, ctx.eip, true, 0);   // #GP(0): no such MSR (or read-only MTRRcap)
                return;
            }
            break;
        }
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_LGDT: {
        // LGDT [mem] — load GDT base+limit from 6-byte memory operand
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint32_t ea = compute_ea(ops[0], ctx);
            uint32_t pa = unpaged_alias(ctx, ea);   // (linear: the views of RAM unpaged)
            if (paging_enabled()) {
                pa = translate_va(ea, false);
                if (pa == ~0u) { deliver_interrupt(14, ctx.eip, true, 0); return; }
            }
            if (in_ram(pa, 6)) {
                memcpy(&ctx.gdtr_limit, phys + pa, 2);
                memcpy(&ctx.gdtr_base,  phys + pa + 2, 4);
            } else if (ctx.mmio) {
                ctx.gdtr_limit = (uint16_t)ctx.mmio->read(pa, 2);
                ctx.gdtr_base  = ctx.mmio->read(pa + 2, 4);
            }
        }
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_LIDT: {
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint32_t ea = compute_ea(ops[0], ctx);
            uint32_t pa = unpaged_alias(ctx, ea);
            if (paging_enabled()) {
                pa = translate_va(ea, false);
                if (pa == ~0u) { deliver_interrupt(14, ctx.eip, true, 0); return; }
            }
            if (in_ram(pa, 6)) {
                memcpy(&ctx.idtr_limit, phys + pa, 2);
                memcpy(&ctx.idtr_base,  phys + pa + 2, 4);
            } else if (ctx.mmio) {
                ctx.idtr_limit = (uint16_t)ctx.mmio->read(pa, 2);
                ctx.idtr_base  = ctx.mmio->read(pa + 2, 4);
            }
        }
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_LLDT: {
        // LLDT r/m16 — load LDT register selector
        uint16_t sel = 0;
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            uint8_t enc;
            if (guest_reg_enc(ops[0].reg.value, enc))
                sel = (uint16_t)ctx.gp[enc];
        } else if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint32_t ea = compute_ea(ops[0], ctx);
            uint32_t pa = ea;
            if (paging_enabled()) {
                pa = translate_va(ea, false);
                if (pa == ~0u) { deliver_interrupt(14, ctx.eip, true, 0); return; }
            }
            if (in_ram(pa, 2))
                memcpy(&sel, phys + pa, 2);
            else if (ctx.mmio)
                sel = (uint16_t)ctx.mmio->read(pa, 2);
        }
        ctx.ldtr_sel = sel;
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_LTR: {
        // LTR r/m16 — load task register selector
        uint16_t sel = 0;
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            uint8_t enc;
            if (guest_reg_enc(ops[0].reg.value, enc))
                sel = (uint16_t)ctx.gp[enc];
        } else if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint32_t ea = compute_ea(ops[0], ctx);
            uint32_t pa = ea;
            if (paging_enabled()) {
                pa = translate_va(ea, false);
                if (pa == ~0u) { deliver_interrupt(14, ctx.eip, true, 0); return; }
            }
            if (in_ram(pa, 2))
                memcpy(&sel, phys + pa, 2);
            else if (ctx.mmio)
                sel = (uint16_t)ctx.mmio->read(pa, 2);
        }
        ctx.tr_sel = sel;
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_LAR: case ZYDIS_MNEMONIC_LSL:
    case ZYDIS_MNEMONIC_VERR: case ZYDIS_MNEMONIC_VERW:
        segment_check(insn, ops);
        return;

    case ZYDIS_MNEMONIC_SLDT: {
        // SLDT r/m16 — store LDT register selector
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            uint8_t enc;
            if (guest_reg_enc(ops[0].reg.value, enc))
                ctx.gp[enc] = ctx.ldtr_sel;
        } else if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint32_t ea = compute_ea(ops[0], ctx);
            uint32_t pa = ea;
            if (paging_enabled()) {
                pa = translate_va(ea, true);
                if (pa == ~0u) { deliver_interrupt(14, ctx.eip, true, 2); return; }
            }
            if (in_ram(pa, 2)) {
                uint16_t v = ctx.ldtr_sel;
                memcpy(phys + pa, &v, 2);
            } else if (ctx.mmio) {
                ctx.mmio->write(pa, ctx.ldtr_sel, 2);
            }
        }
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_STR: {
        // STR r/m16 — store task register selector
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            uint8_t enc;
            if (guest_reg_enc(ops[0].reg.value, enc))
                ctx.gp[enc] = ctx.tr_sel;
        } else if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint32_t ea = compute_ea(ops[0], ctx);
            uint32_t pa = ea;
            if (paging_enabled()) {
                pa = translate_va(ea, true);
                if (pa == ~0u) { deliver_interrupt(14, ctx.eip, true, 2); return; }
            }
            if (in_ram(pa, 2)) {
                uint16_t v = ctx.tr_sel;
                memcpy(phys + pa, &v, 2);
            } else if (ctx.mmio) {
                ctx.mmio->write(pa, ctx.tr_sel, 2);
            }
        }
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_SGDT: {
        // SGDT [mem] — store GDT base+limit to 6-byte memory operand
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint32_t ea = compute_ea(ops[0], ctx);
            uint32_t pa = unpaged_alias(ctx, ea);
            if (paging_enabled()) {
                pa = translate_va(ea, true);
                if (pa == ~0u) { deliver_interrupt(14, ctx.eip, true, 2); return; }
            }
            if (in_ram(pa, 6)) {
                memcpy(phys + pa, &ctx.gdtr_limit, 2);
                memcpy(phys + pa + 2, &ctx.gdtr_base, 4);
            } else if (ctx.mmio) {
                ctx.mmio->write(pa, ctx.gdtr_limit, 2);
                ctx.mmio->write(pa + 2, ctx.gdtr_base, 4);
            }
        }
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_SIDT: {
        // SIDT [mem] — store IDT base+limit to 6-byte memory operand
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint32_t ea = compute_ea(ops[0], ctx);
            uint32_t pa = unpaged_alias(ctx, ea);
            if (paging_enabled()) {
                pa = translate_va(ea, true);
                if (pa == ~0u) { deliver_interrupt(14, ctx.eip, true, 2); return; }
            }
            if (ctx.idtr_limit == 0 && hle_paging && !paging_enabled()) {   // the HLE's IDT becomes the IDTR
                hle_paging(hle_paging_user, SIDT, 0);
                if (hle_idt_base) { ctx.idtr_base = hle_idt_base; ctx.idtr_limit = 0x7FF; }
            }
            const uint16_t limit = ctx.idtr_limit;
            const uint32_t base = ctx.idtr_base;
            if (in_ram(pa, 6)) {
                memcpy(phys + pa, &limit, 2);
                memcpy(phys + pa + 2, &base, 4);
            } else if (ctx.mmio) {
                ctx.mmio->write(pa, limit, 2);
                ctx.mmio->write(pa + 2, base, 4);
            }
        }
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_MOV: {
        // MOV CRn, r32  or  MOV r32, CRn
        // ops[0] = destination, ops[1] = source
        auto cr_to_ptr = [&](ZydisRegister r) -> uint32_t* {
            switch (r) {
            case ZYDIS_REGISTER_CR0: return &ctx.cr0;
            case ZYDIS_REGISTER_CR2: return &ctx.cr2;
            case ZYDIS_REGISTER_CR3: return &ctx.cr3;
            case ZYDIS_REGISTER_CR4: return &ctx.cr4;
            default: return nullptr;
            }
        };
        auto gp_index = [](ZydisRegister r) -> int {
            uint8_t enc;
            return reg32_enc(r, enc) ? (int)enc : -1;
        };

        // MOV CRn, r32 (write to CR)
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            uint32_t* cr = cr_to_ptr(ops[0].reg.value);
            int gp = gp_index(ops[1].reg.value);
            if (cr && gp >= 0) {
                const uint32_t old = *cr;
                *cr = ctx.gp[gp];
                // CR0.ET is hardwired to 1 on the P6 family.  Under the HLE
                // page tables paging stays off whatever the title writes
                // (it reads PG set: see the read below).
                if (ops[0].reg.value == ZYDIS_REGISTER_CR0) {
                    *cr |= CR0_ET;
                    if (hle_paging) *cr &= ~CR0_PG;
                }
                // Flush TLB on CR3 write; invalidate all traces when a CR0 write
                // changes a bit that emitted code depends on (CR0.PG is baked in
                // at build time).  MP/EM/TS (0x0E) are not: kernels with lazy FPU
                // switching (nboxkrnl) rewrite TS on every context switch, and a
                // full translation reset there cost the whole code cache each time
                // (the #NM checks read TS at run time: sync_nm).
                if (ops[0].reg.value == ZYDIS_REGISTER_CR3) {
                    tlb_flush_all();
                    unlink_all();  // linked targets may now map other code
                    if (hle_paging && !paging_enabled()) hle_paging(hle_paging_user, CR3_LOAD, 0);
                }
                if (ops[0].reg.value == ZYDIS_REGISTER_CR0 &&
                    ((old ^ ctx.cr0) & ~CR0_FPU_BITS) != 0) {
                    tlb_flush_all();
                    reset_translations();
                }
                if (ops[0].reg.value == ZYDIS_REGISTER_CR0) sync_nm();
                ctx.eip += insn.length;
                return;
            }
            // MOV r32, CRn (read from CR)
            cr = cr_to_ptr(ops[1].reg.value);
            gp = gp_index(ops[0].reg.value);
            if (cr && gp >= 0) {
                if (cr == &ctx.cr3 && hle_paging && !paging_enabled()) hle_paging(hle_paging_user, CR3_READ, 0);
                // Under HlePaging CR0 reads PG set, as the console kernel's: the
                // HLE page tables stand in for the CPU's.
                ctx.gp[gp] = *cr | (cr == &ctx.cr0 && hle_paging && !paging_enabled() ? CR0_PG : 0u);
                ctx.eip += insn.length;
                return;
            }
        }

        // MOV DRn, r32 / MOV r32, DRn — debug registers.
        auto dr_index = [](ZydisRegister r) -> int {
            switch (r) {
            case ZYDIS_REGISTER_DR0: return 0;
            case ZYDIS_REGISTER_DR1: return 1;
            case ZYDIS_REGISTER_DR2: return 2;
            case ZYDIS_REGISTER_DR3: return 3;
            case ZYDIS_REGISTER_DR4: return 4; // alias for DR6 when CR4.DE=0
            case ZYDIS_REGISTER_DR5: return 5; // alias for DR7 when CR4.DE=0
            case ZYDIS_REGISTER_DR6: return 6;
            case ZYDIS_REGISTER_DR7: return 7;
            default: return -1;
            }
        };

        // MOV DRn, r32
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            int di = dr_index(ops[0].reg.value);
            int gp = gp_index(ops[1].reg.value);
            if (di >= 0 && gp >= 0) {
                // DR4/DR5 alias to DR6/DR7 when CR4.DE (bit 3) is clear
                if (di == 4 && !(ctx.cr4 & 8)) di = 6;
                if (di == 5 && !(ctx.cr4 & 8)) di = 7;
                ctx.dr[di] = ctx.gp[gp];
                ctx.eip += insn.length;
                return;
            }
            // MOV r32, DRn
            di = dr_index(ops[1].reg.value);
            gp = gp_index(ops[0].reg.value);
            if (di >= 0 && gp >= 0) {
                if (di == 4 && !(ctx.cr4 & 8)) di = 6;
                if (di == 5 && !(ctx.cr4 & 8)) di = 7;
                ctx.gp[gp] = ctx.dr[di];
                ctx.eip += insn.length;
                return;
            }
        }

        // MOV sreg, r/m16 — load segment register.
        // Xbox flat model: selector value stored, base stays 0 (except FS/GS).
        auto seg_sel_ptr = [&](ZydisRegister r) -> uint16_t* {
            switch (r) {
            case ZYDIS_REGISTER_ES: return &ctx.es_sel;
            case ZYDIS_REGISTER_CS: return &ctx.cs_sel;
            case ZYDIS_REGISTER_SS: return &ctx.ss_sel;
            case ZYDIS_REGISTER_DS: return &ctx.ds_sel;
            case ZYDIS_REGISTER_FS: return &ctx.fs_sel;
            case ZYDIS_REGISTER_GS: return &ctx.gs_sel;
            default: return nullptr;
            }
        };

        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            // MOV sreg, r16
            uint16_t* sp = seg_sel_ptr(ops[0].reg.value);
            if (sp) {
                uint16_t val = 0;
                if (ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                    int gi = gp_index(ops[1].reg.value);
                    // Accept both 16-bit and 32-bit forms (Zydis may decode as AX or EAX)
                    if (gi < 0) {
                        // Try 16-bit register → same encoding
                        uint8_t enc;
                        if (reg32_enc((ZydisRegister)(ops[1].reg.value +
                            (ZYDIS_REGISTER_EAX - ZYDIS_REGISTER_AX)), enc))
                            gi = (int)enc;
                    }
                    if (gi >= 0) val = (uint16_t)ctx.gp[gi];
                } else if (ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                    // MOV sreg, [mem] — read 16 bits from guest memory
                    uint32_t ea = compute_ea(ops[1], ctx);
                    uint32_t pa = ea;
                    if (paging_enabled()) {
                        pa = translate_va(ea, false);
                        if (pa == ~0u) {
                            deliver_interrupt(14, ctx.eip, true, 0);
                            return;
                        }
                    }
                    if (pa < ram_size)
                        memcpy(&val, phys + pa, 2);
                    else if (ctx.mmio)
                        val = (uint16_t)ctx.mmio->read(pa, 2);
                }
                if (sp != &ctx.ss_sel && sp != &ctx.cs_sel)
                    if (const uint32_t f = data_seg_check(val)) {
                        deliver_interrupt(uint8_t(f >> 16), ctx.eip, true, f & 0xFFFFu);
                        return;
                    }
                *sp = val;
                // Update segment base for FS/GS from GDT.
                if (ops[0].reg.value == ZYDIS_REGISTER_FS ||
                    ops[0].reg.value == ZYDIS_REGISTER_GS) {
                    uint32_t base = load_segment_base(val);
                    if (ops[0].reg.value == ZYDIS_REGISTER_FS)
                        ctx.fs_base = base;
                    else
                        ctx.gs_base = base;
                }
                ctx.eip += insn.length;
                return;
            }

            // MOV r16, sreg — read segment register.  MOV r32, sreg: a P6
            // zeroes the upper word (SDM, MOV).
            int gi = gp_index(ops[0].reg.value);
            const uint32_t keep = gi < 0 ? 0xFFFF0000u : 0u;
            if (gi < 0) {
                uint8_t enc;
                if (reg32_enc((ZydisRegister)(ops[0].reg.value +
                    (ZYDIS_REGISTER_EAX - ZYDIS_REGISTER_AX)), enc))
                    gi = (int)enc;
            }
            if (gi >= 0) {
                uint16_t* sp = seg_sel_ptr(ops[1].reg.value);
                if (sp) {
                    ctx.gp[gi] = (ctx.gp[gi] & keep) | *sp;
                    ctx.eip += insn.length;
                    return;
                }
            }
        }

        // MOV m16, sreg — store the selector.
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            if (const uint16_t* sp = seg_sel_ptr(ops[1].reg.value)) {
                const uint32_t ea = compute_ea(ops[0], ctx);
                uint32_t pa = ea;
                if (paging_enabled() && (pa = translate_va(ea, true)) == ~0u) {
                    deliver_interrupt(14, ctx.eip, true, (ctx.cs_sel & 3u) ? 6u : 2u);
                    return;
                }
                if (pa + 2 <= ram_size) memcpy(phys + pa, sp, 2);
                else if (ctx.mmio)      ctx.mmio->write(pa, *sp, 2);
                ctx.eip += insn.length;
                return;
            }
        }

        xlog::print(xlog::Level::error, "[exec] unhandled MOV CR/DR/SEG at EIP=%08X\n", ctx.eip);
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_INVLPG: {
        // INVLPG m — invalidate TLB entry for the page containing EA.
        if (ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint32_t ea = compute_ea(ops[0], ctx);
            tlb_flush_va(ea);
            unlink_virtual_page(ea);  // the page may now map other code
            if (hle_paging && !paging_enabled()) hle_paging(hle_paging_user, PAGE, ea);
        }
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_RDPMC: {
        // RDPMC: read performance counter ECX (0 or 1) into EDX:EAX.
        const uint64_t v = ctx.gp[GP_ECX] < 2 ? ctx.perfctr[ctx.gp[GP_ECX]] : 0;
        ctx.gp[GP_EAX] = (uint32_t)v;
        ctx.gp[GP_EDX] = (uint32_t)(v >> 32);
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_CLTS:
        // CLTS clears CR0.TS (lazy FPU switching: the #NM handler).
        ctx.cr0 &= ~CR0_TS;
        sync_nm();
        ctx.eip += insn.length;
        return;

    case ZYDIS_MNEMONIC_WBINVD:
    case ZYDIS_MNEMONIC_INVD:
        // Empties the caches: the stores they kept for devices that ignore
        // writes are lost (CachedStores).
        ++ctx.cache_flushes;
        ctx.eip += insn.length;
        return;
    case ZYDIS_MNEMONIC_LMSW:
        // Stub: ignore task state instructions
        ctx.eip += insn.length;
        return;

    case ZYDIS_MNEMONIC_SYSENTER: {
        // SYSENTER: fast ring-3 → ring-0 transition.
        // CS = SYSENTER_CS_MSR, SS = SYSENTER_CS_MSR + 8
        // EIP = SYSENTER_EIP_MSR, ESP = SYSENTER_ESP_MSR
        // IF cleared, VM cleared.
        if (ctx.sysenter_cs == 0) {
            // #GP(0) if SYSENTER_CS_MSR is 0
            deliver_interrupt(13, ctx.eip, true, 0);
            return;
        }
        ctx.virtual_if = false;
        inline_if_cpl0_ = inline_if;
        ctx.cs_sel = (uint16_t)(ctx.sysenter_cs & ~3u);
        ctx.ss_sel = (uint16_t)((ctx.sysenter_cs & ~3u) + 8);
        ctx.gp[GP_ESP] = ctx.sysenter_esp;
        ctx.eip = ctx.sysenter_eip;
        return;
    }

    case ZYDIS_MNEMONIC_SYSEXIT: {
        // SYSEXIT: fast ring-0 → ring-3 return.
        // CS = SYSENTER_CS_MSR + 16, SS = SYSENTER_CS_MSR + 24
        // EIP = EDX, ESP = ECX
        if (ctx.sysenter_cs == 0) {
            deliver_interrupt(13, ctx.eip, true, 0);
            return;
        }
        inline_if_cpl0_ = false;
        ctx.cs_sel = (uint16_t)((ctx.sysenter_cs + 16) | 3);
        ctx.ss_sel = (uint16_t)((ctx.sysenter_cs + 24) | 3);
        ctx.eip = ctx.gp[GP_EDX];
        ctx.gp[GP_ESP] = ctx.gp[GP_ECX];
        return;
    }

    case ZYDIS_MNEMONIC_INT3:
    case ZYDIS_MNEMONIC_INT1:
        // Debug traps: deliver through IDT.
        // In HLE/XBE mode with no IDT set up, treat INT3 as "thread exit":
        // halt so the test_runner can dispatch pending threads.
        if (hle_handler && hle_takes(insn.mnemonic == ZYDIS_MNEMONIC_INT3 ? 3 : 1)) {
            ctx.eip += insn.length;
            ctx.halted = true;
            return;
        }
        // INT3 is vector 3, return address = instruction AFTER the INT3.
        // INT1 is vector 1.
        deliver_interrupt(insn.mnemonic == ZYDIS_MNEMONIC_INT3 ? 3 : 1,
                          ctx.eip + insn.length);
        return;

    case ZYDIS_MNEMONIC_INT: {
        // Software interrupt: INT imm8
        uint8_t vector = (uint8_t)ops[0].imm.value.u;
        // HLE intercept: if this vector matches the HLE trap vector,
        // call the handler instead of delivering through the IDT.
        if (hle_handler && vector == hle_vector) {
            uint32_t ordinal = ctx.gp[GP_EAX];
            ctx.eip += insn.length; // advance past INT
            if (stats) stats->add(CpuStats::HLE_CALL);
            HlePureResult pure_result;
            const bool pure = hle_pure_call && hle_pure_call(hle_user, ordinal, pure_result);
            if (hle_handler(*this, ordinal, hle_user)) {
                hle_halted_ = ctx.halted;
                if (pure) last_priv_ = PrivKind::pure_in;   // (the polling-loop skip's anchor)
                return;
            }
            // Handler returned false — fall through to IDT delivery.
            ctx.eip -= insn.length; // undo advance
        }
        // HLE without an IDT: INT 2Dh is the kernel debug service (DbgPrint
        // and friends).  With no debugger attached the Xbox kernel returns to
        // the next instruction; print BREAKPOINT_PRINT (EAX = 1) strings,
        // ECX -> ANSI_STRING {USHORT Length, MaximumLength; PCHAR Buffer}.
        if (hle_handler && vector == 0x2D && hle_takes(0x2D)) {
            if (ctx.gp[GP_EAX] == 1 && in_ram(ctx.gp[GP_ECX], 8)) {
                uint16_t len;
                uint32_t buf;
                memcpy(&len, ram + ctx.gp[GP_ECX], 2);
                memcpy(&buf, ram + ctx.gp[GP_ECX] + 4, 4);
                if (len && in_ram(buf, len)) {
                    std::string text(reinterpret_cast<const char*>(ram + buf), len);
                    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
                    xlog::print(xlog::Level::info, "[DbgPrint] %s\n", text.c_str());
                }
            }
            ctx.eip += insn.length;
            return;
        }
        deliver_interrupt(vector, ctx.eip + insn.length);
        return;
    }

    case ZYDIS_MNEMONIC_INTO:
        // INTO: interrupt on overflow — deliver vector 4 if OF is set.
        if (ctx.eflags & 0x800u) {
            deliver_interrupt(4, ctx.eip + insn.length);
        } else {
            ctx.eip += insn.length;
        }
        return;

    case ZYDIS_MNEMONIC_OUT: {
        // OUT imm8, AL:   ops[0]=imm, ops[1]=reg(AL/AX/EAX)
        // OUT DX, AL:     ops[0]=DX,  ops[1]=reg(AL/AX/EAX)
        uint16_t port;
        if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
            port = (uint16_t)ops[0].imm.value.u;
        else
            port = (uint16_t)(ctx.gp[GP_EDX] & 0xFFFF);

        unsigned size = ops[1].size / 8;
        if (!io_permitted(port, size)) { deliver_interrupt(13, ctx.eip, true, 0); return; }
        uint32_t value = ctx.gp[GP_EAX];
        if (size == 1) value &= 0xFF;
        else if (size == 2) value &= 0xFFFF;

        io_write(port, value, size);
        io_steps_ += io_cost(port, size);
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_IN: {
        // IN AL, imm8:   ops[0]=reg(AL/AX/EAX), ops[1]=imm
        // IN AL, DX:     ops[0]=reg(AL/AX/EAX), ops[1]=DX
        uint16_t port;
        if (ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
            port = (uint16_t)ops[1].imm.value.u;
        else
            port = (uint16_t)(ctx.gp[GP_EDX] & 0xFFFF);

        unsigned size = ops[0].size / 8;
        if (!io_permitted(port, size)) { deliver_interrupt(13, ctx.eip, true, 0); return; }
        uint32_t value = io_read(port, size);
        io_steps_ += io_cost(port, size);
        if (io_read_is_pure(port)) last_priv_ = PrivKind::pure_in;

        if (size == 1)
            ctx.gp[GP_EAX] = (ctx.gp[GP_EAX] & ~0xFFu) | (value & 0xFF);
        else if (size == 2)
            ctx.gp[GP_EAX] = (ctx.gp[GP_EAX] & ~0xFFFFu) | (value & 0xFFFF);
        else
            ctx.gp[GP_EAX] = value;

        ctx.eip += insn.length;
        return;
    }

    // String I/O: INSB/INSW/INSD (with optional REP prefix)
    case ZYDIS_MNEMONIC_INSB:
    case ZYDIS_MNEMONIC_INSW:
    case ZYDIS_MNEMONIC_INSD: {
        uint16_t port = (uint16_t)ctx.gp[GP_EDX];
        unsigned sz = (insn.mnemonic == ZYDIS_MNEMONIC_INSB) ? 1 :
                      (insn.mnemonic == ZYDIS_MNEMONIC_INSW) ? 2 : 4;
        if (!io_permitted(port, sz)) { deliver_interrupt(13, ctx.eip, true, 0); return; }
        bool has_rep = rep_prefixed(insn);
        uint32_t count = has_rep ? ctx.gp[GP_ECX] : 1;
        bool df = (ctx.eflags & 0x400) != 0; // direction flag
        int step = df ? -(int)sz : (int)sz;
        const uint32_t cost = io_cost(port, sz);   // per element

        // A page fault restarts the instruction with the elements done so
        // far counted off ECX, so translate before reading the port.
        // An element that straddles a page boundary (an odd buffer) has its
        // bytes on two pages, which need not be physically adjacent.
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t ea = ctx.gp[GP_EDI];
            uint32_t pa = ea;
            const uint32_t first = 0x1000u - (ea & 0xFFFu);   // bytes on ea's page
            uint32_t pa2 = ea + first;
            if (paging_enabled()) {
                pa = translate_va(ea, true);
                if (pa == ~0u) { deliver_interrupt(14, ctx.eip, true, 2); return; }
                if (first < sz) {
                    pa2 = translate_va(ea + first, true);
                    if (pa2 == ~0u) { deliver_interrupt(14, ctx.eip, true, 2); return; }
                }
            }
            uint32_t val = io_read(port, sz);
            io_steps_ += cost;
            if (first < sz) {
                const uint8_t* b = reinterpret_cast<const uint8_t*>(&val);
                for (unsigned k = 0; k < sz; ++k) {
                    const uint32_t a = k < first ? pa + k : pa2 + (k - first);
                    if (a < ram_size) phys[a] = b[k];
                    else if (ctx.mmio) ctx.mmio->write(a, b[k], 1);
                }
            } else if (pa < ram_size) memcpy(phys + pa, &val, sz);
            else if (ctx.mmio) ctx.mmio->write(pa, val, sz);
            ctx.gp[GP_EDI] += step;
            if (has_rep) --ctx.gp[GP_ECX];
        }
        ctx.eip += insn.length;
        return;
    }

    // String I/O: OUTSB/OUTSW/OUTSD (with optional REP prefix)
    case ZYDIS_MNEMONIC_OUTSB:
    case ZYDIS_MNEMONIC_OUTSW:
    case ZYDIS_MNEMONIC_OUTSD: {
        uint16_t port = (uint16_t)ctx.gp[GP_EDX];
        unsigned sz = (insn.mnemonic == ZYDIS_MNEMONIC_OUTSB) ? 1 :
                      (insn.mnemonic == ZYDIS_MNEMONIC_OUTSW) ? 2 : 4;
        if (!io_permitted(port, sz)) { deliver_interrupt(13, ctx.eip, true, 0); return; }
        bool has_rep = rep_prefixed(insn);
        uint32_t count = has_rep ? ctx.gp[GP_ECX] : 1;
        bool df = (ctx.eflags & 0x400) != 0;
        int step = df ? -(int)sz : (int)sz;
        const uint32_t cost = io_cost(port, sz);   // per element

        for (uint32_t i = 0; i < count; ++i) {
            uint32_t ea = ctx.gp[GP_ESI];
            uint32_t pa = ea;
            const uint32_t first = 0x1000u - (ea & 0xFFFu);   // bytes on ea's page
            uint32_t pa2 = ea + first;
            if (paging_enabled()) {
                pa = translate_va(ea, false);
                if (pa == ~0u) { deliver_interrupt(14, ctx.eip, true, 0); return; }
                if (first < sz) {
                    pa2 = translate_va(ea + first, false);
                    if (pa2 == ~0u) { deliver_interrupt(14, ctx.eip, true, 0); return; }
                }
            }
            uint32_t val = 0;
            if (first < sz) {
                uint8_t* b = reinterpret_cast<uint8_t*>(&val);
                for (unsigned k = 0; k < sz; ++k) {
                    const uint32_t a = k < first ? pa + k : pa2 + (k - first);
                    if (a < ram_size) b[k] = phys[a];
                    else if (ctx.mmio) b[k] = uint8_t(ctx.mmio->read(a, 1));
                }
            } else if (pa < ram_size) memcpy(&val, phys + pa, sz);
            else if (ctx.mmio) val = ctx.mmio->read(pa, sz);
            io_write(port, val, sz);
            io_steps_ += cost;
            ctx.gp[GP_ESI] += step;
            if (has_rep) --ctx.gp[GP_ECX];
        }
        ctx.eip += insn.length;
        return;
    }

    // LES/LDS r32, m16:32 — load far pointer.
    // C4/C5 opcodes are VEX prefix in 64-bit mode, so these can't be
    // clean-copied by the JIT.  In Xbox flat mode the segment value is
    // irrelevant; just load the 32-bit offset into the register and
    // store the 16-bit segment selector into ES/DS.
    // Far JMP ptr16:32 (the trace builder routes only this form here).
    case ZYDIS_MNEMONIC_JMP:
        if (ops[0].type == ZYDIS_OPERAND_TYPE_POINTER) {
            if (const uint32_t f = far_cs_check(ops[0].ptr.segment, false)) {
                deliver_interrupt(uint8_t(f >> 16), ctx.eip, true, f & 0xFFFFu);
                return;
            }
            ctx.cs_sel = ops[0].ptr.segment;
            ctx.eip    = uint32_t(ops[0].ptr.offset);
        } else {
            xlog::print(xlog::Level::error, "[exec] unexpected JMP form at EIP=%08X\n", ctx.eip);
            ctx.halted = true;
        }
        return;

    // PUSH/POP sreg (the trace builder routes only these forms here).
    case ZYDIS_MNEMONIC_PUSH:
    case ZYDIS_MNEMONIC_POP: {
        uint16_t* sel = nullptr;
        switch (ops[0].reg.value) {
        case ZYDIS_REGISTER_ES: sel = &ctx.es_sel; break;
        case ZYDIS_REGISTER_CS: sel = &ctx.cs_sel; break;
        case ZYDIS_REGISTER_SS: sel = &ctx.ss_sel; break;
        case ZYDIS_REGISTER_DS: sel = &ctx.ds_sel; break;
        case ZYDIS_REGISTER_FS: sel = &ctx.fs_sel; break;
        case ZYDIS_REGISTER_GS: sel = &ctx.gs_sel; break;
        default: break;
        }
        if (ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER || !sel) {
            xlog::print(xlog::Level::error, "[exec] unexpected PUSH/POP form at EIP=%08X\n", ctx.eip);
            ctx.halted = true;
            return;
        }
        // Stack slot size follows the operand size (66 prefix: 2 bytes).
        const uint32_t slot = insn.operand_width == 16 ? 2u : 4u;
        const bool push = insn.mnemonic == ZYDIS_MNEMONIC_PUSH;
        uint32_t sp = ctx.gp[GP_ESP];
        uint32_t va = push ? sp - slot : sp;
        uint32_t pa = va;
        if (paging_enabled()) {
            pa = translate_va(va, push);
            if (pa == ~0u) { deliver_interrupt(14, ctx.eip, true, push ? 2u : 0u); return; }
        }
        if (push) {
            uint32_t val = *sel;  // zero-extended to the slot size
            if (in_ram(pa, slot)) memcpy(phys + pa, &val, slot);
            else if (ctx.mmio)    ctx.mmio->write(pa, val, slot);
            ctx.gp[GP_ESP] = sp - slot;
        } else {
            uint16_t val = 0;
            if (in_ram(pa, 2))  memcpy(&val, phys + pa, 2);
            else if (ctx.mmio)  val = (uint16_t)ctx.mmio->read(pa, 2);
            if (sel != &ctx.ss_sel)
                if (const uint32_t f = data_seg_check(val)) {
                    deliver_interrupt(uint8_t(f >> 16), ctx.eip, true, f & 0xFFFFu);
                    return;
                }
            *sel = val;
            if (ops[0].reg.value == ZYDIS_REGISTER_FS) ctx.fs_base = load_segment_base(val);
            if (ops[0].reg.value == ZYDIS_REGISTER_GS) ctx.gs_base = load_segment_base(val);
            ctx.gp[GP_ESP] = sp + slot;
        }
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_LES:
    case ZYDIS_MNEMONIC_LDS: {
        // ops[0] = register destination, ops[1] = memory source (m16:32)
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ops[1].type == ZYDIS_OPERAND_TYPE_MEMORY) {
            uint8_t dst_enc;
            if (!reg32_enc(ops[0].reg.value, dst_enc)) {
                xlog::print(xlog::Level::error, "[exec] LES/LDS bad reg at EIP=%08X\n", ctx.eip);
                ctx.halted = true;
                return;
            }
            uint32_t ea = compute_ea(ops[1], ctx);
            uint32_t pa = ea;
            if (paging_enabled()) {
                pa = translate_va(ea, false);
                if (pa == ~0u) { deliver_interrupt(14, ctx.eip, true, 0); return; }
            }
            // Read 6 bytes: 4-byte offset + 2-byte selector
            uint32_t offset = 0;
            uint16_t sel    = 0;
            if (in_ram(pa, 6)) {
                memcpy(&offset, phys + pa, 4);
                memcpy(&sel,    phys + pa + 4, 2);
            } else if (ctx.mmio) {
                offset = ctx.mmio->read(pa, 4);
                sel    = (uint16_t)ctx.mmio->read(pa + 4, 2);
            }
            if (const uint32_t f = data_seg_check(sel)) {
                deliver_interrupt(uint8_t(f >> 16), ctx.eip, true, f & 0xFFFFu);
                return;
            }
            ctx.gp[dst_enc] = offset;
            if (insn.mnemonic == ZYDIS_MNEMONIC_LES)
                ctx.es_sel = sel;
            else
                ctx.ds_sel = sel;
        }
        ctx.eip += insn.length;
        return;
    }

    // ---- BCD instructions: invalid in 64-bit long mode ----

    // DAA/DAS (SDM): the high-digit adjust tests the AL the instruction
    // started with, not the one the low-digit adjust left.
    case ZYDIS_MNEMONIC_DAA: {
        const uint8_t old_al = (uint8_t)ctx.gp[GP_EAX];
        uint8_t al = old_al;
        uint32_t ef = ctx.eflags;
        bool old_cf = (ef & 1) != 0;
        bool old_af = (ef & 0x10) != 0;
        ef &= ~1u; // clear CF
        if ((al & 0x0F) > 9 || old_af) {
            al += 6;
            ef |= 0x10; // AF
        } else {
            ef &= ~0x10u;
        }
        if (old_al > 0x99 || old_cf) {
            al += 0x60;
            ef |= 1; // CF
        }
        // SF/ZF/PF
        ef &= ~(0x80u | 0x40u | 0x04u);
        if (al == 0) ef |= 0x40;
        if (al & 0x80) ef |= 0x80;
        { uint8_t p = al; p ^= p >> 4; p ^= p >> 2; p ^= p >> 1;
          if (!(p & 1)) ef |= 0x04; }
        ctx.gp[GP_EAX] = (ctx.gp[GP_EAX] & ~0xFFu) | al;
        ctx.eflags = ef;
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_DAS: {
        const uint8_t old_al = (uint8_t)ctx.gp[GP_EAX];
        uint8_t al = old_al;
        uint32_t ef = ctx.eflags;
        bool old_cf = (ef & 1) != 0;
        bool old_af = (ef & 0x10) != 0;
        ef &= ~1u;
        if ((al & 0x0F) > 9 || old_af) {
            uint8_t new_al = al - 6;
            ef |= 0x10;
            if (old_cf || al < 6) ef |= 1;
            al = new_al;
        } else {
            ef &= ~0x10u;
        }
        if (old_al > 0x99 || old_cf) {
            al -= 0x60;
            ef |= 1;
        }
        ef &= ~(0x80u | 0x40u | 0x04u);
        if (al == 0) ef |= 0x40;
        if (al & 0x80) ef |= 0x80;
        { uint8_t p = al; p ^= p >> 4; p ^= p >> 2; p ^= p >> 1;
          if (!(p & 1)) ef |= 0x04; }
        ctx.gp[GP_EAX] = (ctx.gp[GP_EAX] & ~0xFFu) | al;
        ctx.eflags = ef;
        ctx.eip += insn.length;
        return;
    }

    // AAA/AAS (SDM): AX + 106h / AX - 6, AH - 1: the AL adjust carries or
    // borrows into AH.
    case ZYDIS_MNEMONIC_AAA: {
        uint16_t ax = (uint16_t)ctx.gp[GP_EAX];
        uint32_t ef = ctx.eflags;
        if ((ax & 0x0F) > 9 || (ef & 0x10)) {
            ax += 0x106;
            ef |= 0x11; // AF + CF
        } else {
            ef &= ~0x11u;
        }
        ax &= 0xFF0F;
        ctx.gp[GP_EAX] = (ctx.gp[GP_EAX] & ~0xFFFFu) | ax;
        ctx.eflags = ef;
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_AAS: {
        uint16_t ax = (uint16_t)ctx.gp[GP_EAX];
        uint32_t ef = ctx.eflags;
        if ((ax & 0x0F) > 9 || (ef & 0x10)) {
            ax = uint16_t(ax - 6 - 0x100);
            ef |= 0x11;
        } else {
            ef &= ~0x11u;
        }
        ax &= 0xFF0F;
        ctx.gp[GP_EAX] = (ctx.gp[GP_EAX] & ~0xFFFFu) | ax;
        ctx.eflags = ef;
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_AAM: {
        // AAM imm8 (default base = 10)
        uint8_t base = 10;
        if (insn.operand_count_visible >= 1 &&
            ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
            base = (uint8_t)ops[0].imm.value.u;
        if (base == 0) {
            deliver_interrupt(0, ctx.eip); // #DE
            return;
        }
        uint8_t al = (uint8_t)ctx.gp[GP_EAX];
        uint8_t ah = al / base;
        al = al % base;
        ctx.gp[GP_EAX] = (ctx.gp[GP_EAX] & ~0xFFFFu) | al | ((uint32_t)ah << 8);
        // SF/ZF/PF on AL
        uint32_t ef = ctx.eflags & ~(0x80u | 0x40u | 0x04u);
        if (al == 0) ef |= 0x40;
        if (al & 0x80) ef |= 0x80;
        { uint8_t p = al; p ^= p >> 4; p ^= p >> 2; p ^= p >> 1;
          if (!(p & 1)) ef |= 0x04; }
        ctx.eflags = ef;
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_AAD: {
        uint8_t base = 10;
        if (insn.operand_count_visible >= 1 &&
            ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
            base = (uint8_t)ops[0].imm.value.u;
        uint8_t al = (uint8_t)ctx.gp[GP_EAX];
        uint8_t ah = (uint8_t)(ctx.gp[GP_EAX] >> 8);
        al = (uint8_t)(ah * base + al);
        ah = 0;
        ctx.gp[GP_EAX] = (ctx.gp[GP_EAX] & ~0xFFFFu) | al;
        uint32_t ef = ctx.eflags & ~(0x80u | 0x40u | 0x04u);
        if (al == 0) ef |= 0x40;
        if (al & 0x80) ef |= 0x80;
        { uint8_t p = al; p ^= p >> 4; p ^= p >> 2; p ^= p >> 1;
          if (!(p & 1)) ef |= 0x04; }
        ctx.eflags = ef;
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_SALC:
        // SALC (D6): set AL to 0xFF if CF set, 0x00 otherwise.
        ctx.gp[GP_EAX] = (ctx.gp[GP_EAX] & ~0xFFu) |
                          ((ctx.eflags & 1) ? 0xFF : 0x00);
        ctx.eip += insn.length;
        return;

    case ZYDIS_MNEMONIC_BOUND: {
        // BOUND r, m: #BR (vector 5, a fault) unless lower <= index <= upper,
        // signed, the bounds a pair of operand-size words at m.
        const unsigned size = insn.operand_width / 8;
        uint8_t bounds[8] = {};
        if (!read_guest_block(compute_ea(ops[1], ctx), 2 * size, bounds)) {
            deliver_interrupt(14, ctx.eip, true, ctx.pf_error_code | ((ctx.cs_sel & 3u) ? 4u : 0u));
            return;
        }
        int32_t index, lower, upper;
        if (size == 2) {
            int16_t w[2];
            std::memcpy(w, bounds, 4);
            index = int16_t(ctx.gp[ops[0].reg.value - ZYDIS_REGISTER_AX]);
            lower = w[0]; upper = w[1];
        } else {
            index = int32_t(ctx.gp[ops[0].reg.value - ZYDIS_REGISTER_EAX]);
            std::memcpy(&lower, bounds, 4);
            std::memcpy(&upper, bounds + 4, 4);
        }
        if (index < lower || index > upper) {
            deliver_interrupt(5, ctx.eip, false, 0);
            return;
        }
        ctx.eip += insn.length;
        return;
    }

    case ZYDIS_MNEMONIC_ARPL: {
        // ARPL r/m16, r16: adjust RPL field.  Rarely used on Xbox.
        // Just set ZF if source RPL > dest RPL.
        uint16_t dst = 0, src = 0;
        if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            uint8_t enc;
            if (reg32_enc(ops[0].reg.value, enc)) dst = (uint16_t)ctx.gp[enc];
        }
        if (ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            uint8_t enc;
            if (reg32_enc(ops[1].reg.value, enc)) src = (uint16_t)ctx.gp[enc];
        }
        if ((dst & 3) < (src & 3)) {
            dst = (dst & ~3u) | (src & 3);
            ctx.eflags |= 0x40; // ZF
            if (ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER) {
                uint8_t enc;
                if (reg32_enc(ops[0].reg.value, enc))
                    ctx.gp[enc] = (ctx.gp[enc] & 0xFFFF0000u) | dst;
            }
        } else {
            ctx.eflags &= ~0x40u;
        }
        ctx.eip += insn.length;
        return;
    }

    default:
        xlog::print(xlog::Level::error, "[exec] unhandled privileged mnem=%d at EIP=%08X\n",
                insn.mnemonic, ctx.eip);
        ctx.halted = true;
        return;
    }
}
