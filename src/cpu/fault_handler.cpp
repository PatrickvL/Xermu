// ---------------------------------------------------------------------------
// fault_handler.cpp — host fault handling for JIT code.
//
// fault::handle() is platform-neutral; the Windows VEH and POSIX (Linux,
// FreeBSD, macOS) sigaction front ends at the bottom of this file translate the OS
// register context to and from fault::HostRegs.
//
// Handles:
//   1. #DE (divide-by-zero) from native DIV/IDIV in JIT code
//   2. Access violations in the fastmem window (MMIO dispatch)
//      a. SMC write-protect detection
//      b. Non-patchable MMIO software emulation (ALU/TEST/CMP/etc.)
//      c. Patchable fastmem → CALL rel32 hot-patching
// ---------------------------------------------------------------------------

#include "executor.hpp"
#include "log.hpp"
#include "fault_handler.hpp"
#include <Zydis/Zydis.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <atomic>
#include <mutex>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#elif (defined(__linux__) || defined(__FreeBSD__) || defined(__APPLE__)) && defined(__x86_64__)
#  include <csignal>
#  ifdef __APPLE__
#    include <sys/ucontext.h>   // <ucontext.h> is deprecated on macOS
#  else
#    include <ucontext.h>
#  endif
#  include <unistd.h>
#  ifdef __FreeBSD__
#    include <machine/trap.h>   // T_PAGEFLT, T_PROTFLT
#  endif
#endif

namespace fault {

// ---------------------------------------------------------------------------
// Executor registry.  Written under a mutex by attach/detach; read without
// locking from the fault front ends (which may run in a signal handler).
// ---------------------------------------------------------------------------

static bool install();
static void uninstall();

namespace {

constexpr int MAX_EXECUTORS = 16;
std::atomic<Executor*> g_executors[MAX_EXECUTORS];
std::mutex             g_registry_mutex;
int                    g_attached = 0;

// The executor that owns a fault: its code cache contains the faulting
// instruction, or (for access violations) its fastmem window contains the
// faulting address.
// A store into a code page that misses the page's code bytes runs with the
// page writable and the trap flag set; the trap restores the protection.
// Thread-local: the step may run in C code (a helper, an HLE handler).
struct SmcStep {
    Executor* exec = nullptr;
    uint32_t  page = 0;
};
thread_local SmcStep tl_smc_step;

// The physical address of `addr` in the physical RAM view when that is a
// mapping of its own (Executor::phys with an identity remap), else ~0u.
uint32_t phys_view_pa(const Executor& exec, uint64_t addr) {
    const uintptr_t p = (uintptr_t)exec.phys;
    if (!p || exec.phys == exec.ram || addr < p || addr - p >= exec.ram_size) return ~0u;
    return uint32_t(addr - p);
}

[[maybe_unused]]  // only the fault front ends call it; hosts without one have none
Executor* find_owner(const Info& info, uint64_t rip) {
    if (info.kind == Kind::single_step && tl_smc_step.exec)
        return tl_smc_step.exec;
    for (auto& slot : g_executors) {
        Executor* exec = slot.load(std::memory_order_acquire);
        if (!exec) continue;
        if (exec->cc.contains(reinterpret_cast<const uint8_t*>(rip)))
            return exec;
        if (info.kind == Kind::access_violation) {
            uintptr_t base = (uintptr_t)exec->ctx.fastmem_base;
            if (info.address >= base && info.address - base < 0x100000000ULL)
                return exec;
            if (phys_view_pa(*exec, info.address) != ~0u)
                return exec;
        }
    }
    return nullptr;
}

} // namespace

bool attach(Executor& exec) {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    if (g_attached == 0 && !install())
        return false;
    for (auto& slot : g_executors) {
        Executor* expected = nullptr;
        if (slot.compare_exchange_strong(expected, &exec, std::memory_order_acq_rel)) {
            ++g_attached;
            return true;
        }
    }
    if (g_attached == 0) uninstall();
    return false;
}

void detach(Executor& exec) {
    std::lock_guard<std::mutex> lock(g_registry_mutex);
    for (auto& slot : g_executors) {
        Executor* expected = &exec;
        if (slot.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel)) {
            if (--g_attached == 0) uninstall();
            return;
        }
    }
}

// Decode one host (x86-64) instruction of the JIT's code at `rip` (reads up
// to 15 bytes).  The decoder is set up once, at static initialisation: the
// callers run inside the fault handler.
static const ZydisDecoder g_host_decoder = [] {
    ZydisDecoder d;
    ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    return d;
}();

static bool decode_host(const void* rip, ZydisDecodedInstruction& insn, ZydisDecodedOperand* ops) {
    return ZYAN_SUCCESS(ZydisDecoderDecodeFull(&g_host_decoder, rip, ZYDIS_MAX_INSTRUCTION_LENGTH, &insn, ops));
}

// A thunk for a generic [R12+R14] instruction that accessed MMIO: resolve
// the access like handler mode (RAM, or the bounce buffer filled from the
// device), run a copy of the instruction, write the buffer back if it
// wrote, and jump back after the site.  The site is then patched to jump
// here, so later accesses do not fault.  Returns null if it cannot be built.
static uint8_t* build_rmw_thunk(Executor& exec, const uint8_t* site, uint8_t region_len) {
    ZydisDecodedInstruction insn;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    if (!decode_host(site, insn, ops) || insn.length > region_len)
        return nullptr;
    GuestAccess a{0, false, false};
    for (int i = 0; i < insn.operand_count; ++i) {
        if (ops[i].type != ZYDIS_OPERAND_TYPE_MEMORY || ops[i].mem.type != ZYDIS_MEMOP_TYPE_MEM) continue;
        if (ops[i].mem.base != ZYDIS_REGISTER_R12 || ops[i].mem.index != ZYDIS_REGISTER_R14) return nullptr;
        a.size  = ops[i].size / 8;
        a.read  = (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0;
        a.write = (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0;
    }
    if (a.size == 0 || a.size > GuestContext::BOUNCE_MAX) return nullptr;

    constexpr size_t CAP = 1024;  // resolve + instruction + commit, with their slow paths
    uint8_t* t = exec.cc.alloc_thunk(CAP);
    if (!t) return nullptr;
    Emitter e(t, CAP);
    e.ram_size       = exec.ctx.ram_size;
    e.remap_va       = exec.ctx.remap_va;
    e.remap_size     = exec.ctx.remap_size;
    e.park_flags     = true;   // the guest flags may be live: keep them
    e.flags_live_out = true;
    emit_resolve_r14(e, a);
    e.copy(site, insn.length);
    if (a.write) emit_commit_check(e);
    x64::jmp32(e, int32_t((site + region_len) - (e.cur() + 5)));
    exec.cc.thunk_used = size_t(t - exec.cc.thunk_base) + ((e.pos + 15) & ~size_t(15));
    return t;
}

// Paged fastmem (Executor::vwin_): a thunk for an [R12+R14] site whose
// page is not mapped there (its PA is not RAM, or the host could not map
// it): with R12 back at the PA window, the access as a trace without paged
// fastmem makes it (soft-TLB lookup, #PF exit, page-straddling path,
// handler-mode resolve, commit), then R12 = the paged window again and back
// after the site.  Not for sites naming R8 (ESP) or [RSI]: they are
// emulated (the TLB path calls C).  Null if it cannot be built.
static uint8_t* build_vwin_thunk(Executor& exec, const uint8_t* site, uint8_t region_len, uint32_t fault_eip) {
    ZydisDecodedInstruction insn;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    if (!decode_host(site, insn, ops) || insn.length > region_len)
        return nullptr;
    GuestAccess a{0, false, false};
    for (int i = 0; i < insn.operand_count; ++i) {
        const ZydisDecodedOperand& o = ops[i];
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, o.reg.value) == ZYDIS_REGISTER_R8)
            return nullptr;
        if (o.type != ZYDIS_OPERAND_TYPE_MEMORY || o.mem.type != ZYDIS_MEMOP_TYPE_MEM) continue;
        if (o.mem.base != ZYDIS_REGISTER_R12 || o.mem.index != ZYDIS_REGISTER_R14) return nullptr;
        a.size  = o.size / 8;
        a.read  = (o.actions & ZYDIS_OPERAND_ACTION_MASK_READ) != 0;
        a.write = (o.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0;
    }
    if (a.size == 0 || a.size > GuestContext::BOUNCE_MAX) return nullptr;

    constexpr size_t CAP = 3072;   // lookup, resolve, instruction, commit, cold paths
    uint8_t* t = exec.cc.alloc_thunk(CAP);
    if (!t) return nullptr;
    std::vector<Emitter::ColdStub> cold;
    Emitter e(t, CAP);
    const GuestContext& c = exec.ctx;
    e.paging       = true;
    e.tlb_mask     = c.soft_tlb->mask;
    const int64_t d = reinterpret_cast<intptr_t>(c.soft_tlb) - reinterpret_cast<intptr_t>(&c);
    e.tlb_from_ctx = d > INT32_MIN + 0x400000 && d < INT32_MAX - 0x400000;
    e.tlb_disp     = e.tlb_from_ctx ? int32_t(d) : 0;
    e.cold         = &cold;
    e.mem_handlers = true;
    e.ram_size     = c.ram_size;
    e.remap_va     = c.remap_va;
    e.remap_size   = c.remap_size;
    e.park_flags     = true;   // the guest flags may be live: keep them
    e.flags_live_in  = true;
    e.flags_live_out = true;
    e.fault_eip    = fault_eip;
    x64::mov(e, x64::R12, x64::mem(x64::R13, CTX_FASTMEM_BASE));
    emit_guest_access(e, a);
    e.copy(site, insn.length);
    emit_guest_access_done(e, a);
    x64::mov(e, x64::R12, x64::mem(x64::R13, (int32_t)offsetof(GuestContext, jit_base)));
    x64::jmp32(e, int32_t((site + region_len) - (e.cur() + 5)));
    emit_cold_stubs(e);
    if (e.pos > CAP) return nullptr;   // (cannot happen: CAP covers the largest)
    exec.cc.thunk_used = size_t(t - exec.cc.thunk_base) + ((e.pos + 15) & ~size_t(15));
    return t;
}

// The bytes a faulting store may write from `pa` on: the size of the host
// instruction's written memory operand (for string instructions, one
// element: the trap comes after each iteration), else a conservative 64.
// Clipped to the page.
static uint32_t store_bytes(uint64_t rip, uint32_t pa) {
    uint32_t n = 64;
    ZydisDecodedInstruction insn;
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
    if (decode_host(reinterpret_cast<const void*>(rip), insn, ops))
        for (int i = 0; i < insn.operand_count; ++i)
            if (ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && ops[i].size >= 8)
                n = ops[i].size / 8;
    const uint32_t room = GUEST_PAGE_SIZE - (pa & 0xFFF);
    return n < room ? n : room;
}

// The trace code `rip` stands for: an instruction whose site was patched to
// an MMIO thunk runs there, and the site stands for it.  Null for a thunk
// address no site jumps to.
static const uint8_t* trace_site(const Executor& exec, const uint8_t* rip) {
    if (rip < exec.cc.thunk_base) return rip;
    const auto& th = exec.mmio_thunks_;
    auto it = std::upper_bound(th.begin(), th.end(), rip,
                               [](const uint8_t* r, const auto& e) { return r < e.first; });
    return it == th.begin() ? nullptr : std::prev(it)->second;
}

// The trace whose host code contains `rip` (see Executor::trace_at).
static Trace* find_trace(Executor& exec, const uint8_t* rip) {
    return exec.trace_at(rip);
}

// A write watch's report of the store at `rip` into `pa` (cold: armed
// watched pages only).  A store from a C helper called by JIT code is
// attributed to the JIT code's instruction, with ctx.gp for its registers.
static Executor::WatchSite watch_site(Executor& exec, const HostRegs& regs, uint32_t pa) {
    Executor::WatchSite site;
    const uint8_t* rip = (const uint8_t*)(uintptr_t)regs.rip;
    if (exec.cc.contains(rip)) {
        const uint8_t* at = trace_site(exec, rip);
        if (const Trace* t = at ? find_trace(exec, at) : nullptr) site.eip = t->guest_eip_at(at);
        site.size = store_bytes(regs.rip, pa);
        for (int i = 0; i < 8; ++i) site.gp[i] = uint32_t(regs.gpr[i]);
        site.gp[GP_ESP] = exec.ctx.gp[GP_ESP];
        return site;
    }
    if (const uint64_t rsp = exec.ctx.jit_call_rsp) {
        const uint8_t* ret;
        std::memcpy(&ret, reinterpret_cast<const void*>(rsp - 8), sizeof ret);
        if (exec.cc.contains(ret))
            if (const Trace* t = find_trace(exec, ret)) site.eip = t->guest_eip_at(ret - 1);
        std::memcpy(site.gp, exec.ctx.gp, sizeof site.gp);
        site.helper = true;
    }
    return site;
}

static Result handle_fault(Executor& executor, const Info& info, HostRegs& regs);

// XERMU_CPU_STATS: the time spent here (the causes are counted inside).
Result handle(Executor& executor, const Info& info, HostRegs& regs) {
    CpuStats* stats = executor.stats.get();
    if (!stats) return handle_fault(executor, info, regs);
    const uint64_t t0 = CpuStats::now_ns();
    const Result r = handle_fault(executor, info, regs);
    stats->add_shared(CpuStats::FAULT_NS, CpuStats::now_ns() - t0);
    return r;
}

static Result handle_fault(Executor& executor, const Info& info, HostRegs& regs) {
    auto* exec = &executor;
    auto count = [exec](CpuStats::Counter c) {
        if (exec->stats) exec->stats->add_shared(c);
    };

    // The trap after a data store into a code page: protect it again.
    if (info.kind == Kind::single_step && tl_smc_step.exec == exec) {
        if (exec->is_code_page(tl_smc_step.page))
            exec->set_code_page_writable(tl_smc_step.page, false);
        tl_smc_step = {};
        regs.rflags &= ~0x100ull;
        return Result::resume;
    }

    // The trap after an MMIO instruction run against the bounce buffer.
    if (info.kind == Kind::single_step) {
        Executor::MmioStep& st = exec->mmio_step_;
        if (!st.pending) return Result::not_handled;
        st.pending = false;
        count(CpuStats::FAULT_MMIO_STEP);
        if (st.write)
            for (uint32_t off = 0; off < st.size;) {
                const unsigned n = st.size - off >= 4 ? 4 : st.size - off >= 2 ? 2 : 1;
                uint32_t v = 0;
                std::memcpy(&v, exec->ctx.bounce + exec->ctx.bounce_off + off, n);
                exec->ctx.mmio->write(st.pa + off, v, n);
                off += n;
            }
        regs.gpr[14] = st.r14;
        regs.rflags &= ~0x100ull;
        return Result::resume;
    }

    // -----------------------------------------------------------------------
    // #DE (divide-by-zero): DIV/IDIV executed natively on host faulted.
    // Map back to guest EIP, set StopReason::divide_error, redirect to exit stub.
    // -----------------------------------------------------------------------
    if (info.kind == Kind::divide_error) {
        auto rip = (uint8_t*)(uintptr_t)regs.rip;
        if (!exec->cc.contains(rip))
            return Result::not_handled;

        const uint8_t* at = trace_site(*exec, rip);
        if (!at) return Result::not_handled;
        Trace* t = find_trace(*exec, at);
        if (!t) return Result::not_handled;

        const Trace::MemSite* site = t->find_mem_site(at, 8);
        if (!site) return Result::not_handled;
        const uint32_t guest_eip = t->guest_eip_at(t->host_code + site->host_offset());
        count(CpuStats::FAULT_OTHER);

        // Write stop_reason and next_eip into GuestContext via R13.
        auto* gctx = reinterpret_cast<GuestContext*>(regs.gpr[13]);
        gctx->next_eip    = guest_eip;
        gctx->stop_reason  = StopReason::divide_error;

        // Redirect to exception_exit stub (save_all_gp + RET).
        regs.rip = (uint64_t)(uintptr_t)exec->stubs.exception_exit;
        return Result::resume;
    }

    // -----------------------------------------------------------------------
    // Illegal instruction (#UD): a guest instruction copied into the trace
    // that the host does not execute (e.g. UD1, or an extension the host
    // lacks).  Instructions fault before changing any state, so the guest
    // gets #UD at that instruction, like on real hardware.
    // -----------------------------------------------------------------------
    if (info.kind == Kind::illegal_instruction) {
        count(CpuStats::FAULT_OTHER);
        auto rip = (uint8_t*)(uintptr_t)regs.rip;
        if (exec->cc.contains(rip)) {
            auto* gctx = reinterpret_cast<GuestContext*>(regs.gpr[13]);
            const Trace* t = find_trace(*exec, rip);
            const uint32_t guest_eip = t ? t->guest_eip_at(rip) : ~0u;
            if (guest_eip != ~0u) {
                gctx->next_eip    = guest_eip;
                gctx->stop_reason = StopReason::invalid_opcode;
            } else {
                // Not guest code (a helper, or code Xermu emitted itself).
                xlog::print(xlog::Level::error, "[fault] ILLEGAL_INSTRUCTION in JIT code at RIP=%p bytes:",
                        (void*)rip);
                for (int i = 0; i < 16; ++i)
                    xlog::print(xlog::Level::error, " %02X", rip[i]);
                xlog::print(xlog::Level::error, "\n");
                gctx->halted = true;
                gctx->stop_reason = StopReason::invalid_opcode;
            }
            regs.rip = (uint64_t)(uintptr_t)exec->stubs.exception_exit;
            return Result::resume;
        }
        xlog::print(xlog::Level::error, "[fault] ILLEGAL_INSTRUCTION outside code cache at RIP=%p\n",
                (void*)rip);
        return Result::not_handled;
    }

    // -----------------------------------------------------------------------
    // #GP from a guest SSE instruction in a trace: a 16-byte memory operand
    // that is not 16-byte aligned (MOVAPS, or a legacy-SSE operand).  Guest
    // addresses keep their alignment in the host windows (4 GB-aligned base,
    // page-granular mappings), so the host faults exactly where the guest
    // CPU would: the guest gets #GP(0) at that instruction.
    // -----------------------------------------------------------------------
    if (info.kind == Kind::general_protection) {
        auto rip = (uint8_t*)(uintptr_t)regs.rip;
        if (!exec->cc.contains(rip)) return Result::not_handled;
        ZydisDecodedInstruction insn;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        const uint8_t* at = trace_site(*exec, rip);
        const Trace* t = at ? find_trace(*exec, at) : nullptr;
        auto* gctx = reinterpret_cast<GuestContext*>(regs.gpr[13]);
        // (A page-straddling store runs as a copy in the trace's cold code.)
        const uint32_t guest_eip = !t ? ~0u : gctx->cold_store_eip ? gctx->cold_store_eip : t->guest_eip_at(at);
        if (guest_eip == ~0u || !decode_host(rip, insn, ops) || insn.meta.exception_class == ZYDIS_EXCEPTION_CLASS_NONE) {
            xlog::print(xlog::Level::error, "[fault] #GP in JIT code at RIP=%p - aborting\n", (void*)rip);
            xlog::flush();
            return Result::fatal;
        }
        count(CpuStats::FAULT_OTHER);
        gctx->cold_store_eip = 0;
        // The access faulted before it wrote: no bounce-buffer store to
        // commit, no single-stepped MMIO access to finish.
        gctx->bounce_pending = false;
        gctx->bounce_split   = false;
        if (exec->mmio_step_.pending) {
            exec->mmio_step_.pending = false;
            regs.rflags &= ~0x100ull;
        }
        gctx->next_eip    = guest_eip;
        gctx->fault_code  = 13u << 16;   // #GP, error code 0
        gctx->stop_reason = StopReason::protection;
        regs.rip = (uint64_t)(uintptr_t)exec->stubs.exception_exit;
        return Result::resume;
    }

    // Only access violations remain.
    auto fault_addr = info.address;
    auto base = (uintptr_t)exec->ctx.fastmem_base;

    // Paged fastmem: a JIT access to a guest page not (or not writably)
    // mapped in the paged window is a TLB miss.
    uint32_t vwin_pa = ~0u;          // a page whose PA is not RAM: its PA
    bool     vwin_store = false;     // an access to a protected RAM page: as through the PA window
    if (exec->vwin_contains(fault_addr)) {
        auto* jit_rip = (uint8_t*)(uintptr_t)regs.rip;
        Trace* t = exec->cc.contains(jit_rip) ? find_trace(*exec, jit_rip) : nullptr;
        if (!t) {
            xlog::print(xlog::Level::error, "[fault] paged-window access outside a trace: fault=0x%llX RIP=%p\n",
                        (unsigned long long)fault_addr, (void*)jit_rip);
            xlog::flush();
            return Result::fatal;
        }
        uint32_t va = uint32_t(fault_addr - (uintptr_t)exec->vwin_.base);
        // An access running into the next page: its first page first, as
        // the TLB path walks them.
        const uint32_t ea = (uint32_t)regs.gpr[14];
        if (((ea ^ va) & ~0xFFFu) && va - ea < GUEST_PAGE_SIZE && !exec->vwin_mapped(ea, info.is_write)) va = ea;
        uint32_t pa = 0;
        switch (exec->vwin_fault_in(va, info.is_write, pa)) {
        case Executor::VwinFault::mapped:
            count(CpuStats::FAULT_OTHER);
            return Result::resume;
        case Executor::VwinFault::page_fault: {   // stop_reason, CR2, error code: set by the walk
            const uint32_t geip = t->guest_eip_at(jit_rip);
            exec->ctx.next_eip = geip != ~0u ? geip : t->guest_eip;
            regs.rip = (uint64_t)(uintptr_t)exec->stubs.exception_exit;
            return Result::resume;
        }
        case Executor::VwinFault::protected_write:
        case Executor::VwinFault::guarded:
            fault_addr = base + pa;   // SMC / write watch / GPU write guard: as through the PA window
            vwin_store = true;
            break;
        case Executor::VwinFault::failed: {
            // A RAM page the window could not map or open for writing (the
            // host's mapping limits): the instruction takes the TLB path in
            // line (its trace is built anew) and runs again from there, so
            // its access reaches RAM with the TLB path's page crossing, SMC
            // and RAM watches.  Not emulated: the MMIO map has no RAM.
            const uint32_t geip = t->guest_eip_at(jit_rip);
            if (geip != ~0u) {
                count(CpuStats::FAULT_OTHER);
                exec->vwin_resolve_in_line(t, geip);
                exec->ctx.next_eip = geip;
                regs.rip = (uint64_t)(uintptr_t)exec->stubs.exception_exit;
                return Result::resume;
            }
            vwin_pa = pa;
            break;
        }
        case Executor::VwinFault::not_ram:
            vwin_pa = pa;
            break;
        }
    }

    // A missing page of the HLE's paged user range that the title's own
    // page-fault handler takes (Executor::hle_paging): a #PF at the access,
    // which runs again after the handler's IRET.  A page the title's page
    // tables map only now runs again at once when the window has it; a fault
    // on a page that was mapped already (a write-watched or code page) goes
    // on to the steps below.
    if (vwin_pa == ~0u && exec->hle_paging && fault_addr - base - USER_PAGED_BASE < USER_PAGED_SIZE) {
        auto* jit_rip = (uint8_t*)(uintptr_t)regs.rip;
        const Trace* t = exec->cc.contains(jit_rip) ? find_trace(*exec, jit_rip) : nullptr;
        const uint32_t va = uint32_t(fault_addr - base);
        const bool was_mapped = exec->user_page_mapped(va);
        if (t && exec->hle_paging(exec->hle_paging_user, Executor::PAGE, va)) {
            count(CpuStats::FAULT_OTHER);
            const uint32_t geip = t->guest_eip_at(jit_rip);
            exec->ctx.cr2 = va;
            exec->ctx.pf_error_code = info.is_write ? 2u : 0u;   // not present, W/R, supervisor
            exec->ctx.stop_reason = StopReason::page_fault;
            exec->ctx.next_eip = geip != ~0u ? geip : t->guest_eip;
            regs.rip = (uint64_t)(uintptr_t)exec->stubs.exception_exit;
            return Result::resume;
        }
        if (!was_mapped && exec->user_page_mapped(va) && exec->user_host_view(system_alias(exec->ctx, va) & ~0xFFFu) == (va & ~0xFFFu))
            return Result::resume;
    }

    // Step 1: Is the fault within the fastmem window (or the physical view)?
    const uint32_t phys_pa = vwin_pa != ~0u ? ~0u : phys_view_pa(*exec, fault_addr);
    if (vwin_pa == ~0u && phys_pa == ~0u && (fault_addr < base || fault_addr >= base + 0x100000000ULL)) {
        // Not a guest memory access.  Faults from JIT code here mean the
        // emitted code is broken: report and stop instead of cascading.
        // Anything else (a bug elsewhere in the process) is not ours.
        auto rip_outside = (uint8_t*)(uintptr_t)regs.rip;
        if (!exec->cc.contains(rip_outside))
            return Result::not_handled;
        xlog::print(xlog::Level::error, "[fault] AV outside fastmem from JIT code: fault=0x%llX RIP=%p\n",
                (unsigned long long)fault_addr, (void*)rip_outside);
        xlog::print(xlog::Level::error, "[fault]   R12=%p R13=%p R14=0x%llX - aborting\n",
                (void*)(uintptr_t)regs.gpr[12], (void*)(uintptr_t)regs.gpr[13],
                (unsigned long long)regs.gpr[14]);
        xlog::flush();
        return Result::fatal;
    }

    // Step 1a: a page the GPU still writes (Executor::guard_gpu_writes), any
    // access from any thread: wait for that GPU work, lift the guard, and
    // let the access run again.
    // (Also when no page is guarded any more: a lift that just ended.)
    if (vwin_pa == ~0u && exec->gpu_guard_pages_set.load(std::memory_order_relaxed)) {
        const uint32_t gpa = phys_pa != ~0u ? phys_pa : exec->ram_pa_of_window_offset(fault_addr - base);
        if (gpa != ~0u && (exec->gpu_guard_fault(gpa) || exec->gpu_guard_just_lifted(gpa, info.is_write)))
            return Result::resume;
    }

    // Step 1b: SMC detection — write to a protected code page in RAM,
    // through the RAM mapping or an alias of it (the MCPX's RAM mirror).
    uint32_t guest_pa = vwin_pa != ~0u ? vwin_pa : phys_pa != ~0u ? phys_pa : (uint32_t)(fault_addr - base);
    if (info.is_write && vwin_pa == ~0u) {
        uint32_t ram_pa = phys_pa != ~0u ? phys_pa : exec->ram_pa_of_window_offset(fault_addr - base);
        if (phys_pa != ~0u) exec->phys_write_faults.fetch_add(1, std::memory_order_relaxed);
        // GPU work pending that may read the page (Executor::gpu_flush):
        // leave the trace before the store, which runs again after the
        // flush (and then lifts the watch below).  Only a store from JIT
        // code on the CPU thread can wait.
        bool flush_rerun = false;   // (counters only: the store a flush just ran for)
        bool run_lift = false;      // JIT store, CPU thread, no flush wanted: lift the GPU-read run
        // (Statistics, XERMU_PB_STORE_STATS=1: the store, counted once, before a flush.)
        const bool store_probe = exec->ram_store_probe && ram_pa != ~0u && exec->ram_write_watched(ram_pa);
        if (exec->gpu_flush_inline) {
            // (A host wait only, Executor::gpu_flush_inline: no trace exit.)
            if (ram_pa != ~0u && exec->gpu_flush_wanted && exec->gpu_read_watched(ram_pa) && exec->on_cpu_thread() &&
                exec->gpu_flush_wanted(exec->gpu_flush_user)) {
                exec->watch_fault_flush.fetch_add(1, std::memory_order_relaxed);
                // (A page only vertex fetches read: they copy it at the parse.
                // A parse may have found the page read by the GPU after all:
                // then the full flush too.)
                if (exec->gpu_flush_parse && exec->gpu_page_vertex_only(ram_pa)) {
                    exec->gpu_flush_parse(exec->gpu_flush_user, ram_pa, 1);
                    if (!exec->gpu_page_vertex_only(ram_pa))
                        exec->gpu_flush_timed(exec->ram_gpu_kind_[ram_pa >> 12].load(std::memory_order_relaxed), ram_pa, 1);
                } else {
                    exec->gpu_flush_timed(ram_pa < MAX_GUEST_RAM_SIZE ? exec->ram_gpu_kind_[ram_pa >> 12].load(std::memory_order_relaxed) : 0,
                                          ram_pa, 1);
                }
            }
        } else if (ram_pa != ~0u && exec->gpu_flush_wanted && exec->gpu_read_watched(ram_pa) && exec->on_cpu_thread() &&
                   !tl_smc_step.exec) {
            auto* jit_rip = (uint8_t*)(uintptr_t)regs.rip;
            const Trace* t = exec->cc.contains(jit_rip) ? find_trace(*exec, jit_rip) : nullptr;
            const uint32_t geip = t ? t->guest_eip_at(jit_rip) : ~0u;
            if (geip != ~0u && geip != exec->gpu_flush_eip_ && exec->gpu_flush_wanted(exec->gpu_flush_user)) {
                exec->watch_fault_flush.fetch_add(1, std::memory_order_relaxed);
                if (store_probe) exec->ram_store_probe(exec->ram_store_probe_user, ram_pa);
                exec->ctx.next_eip    = geip;
                exec->ctx.stop_reason = StopReason::gpu_flush;
                regs.rip = (uint64_t)(uintptr_t)exec->stubs.exception_exit;
                return Result::resume;
            }
            flush_rerun = geip != ~0u && geip == exec->gpu_flush_eip_;
            // (Asked again, also for the re-run: only the CPU thread sets
            // it, at a kick, and no pusher sync runs under JIT code.)
            // Opt-in (XERMU_GPU_RUN_LIFT=1; off by default): lift the whole run.
            static const bool run_lift_on = [] { const char* v = getenv("XERMU_GPU_RUN_LIFT"); return v && v[0] == '1'; }();
            run_lift = run_lift_on && geip != ~0u && !exec->gpu_flush_wanted(exec->gpu_flush_user);
        }
        // A host cache's RAM watch (watch_ram_writes): note the store and
        // lift it; then as below.
        bool gpu_read_lift = false;
        const bool ram_watch = ram_pa != ~0u && exec->ram_watch_written(ram_pa, &gpu_read_lift, run_lift,
                                                                           vwin_store ? 0 : fault_addr);
        if (ram_watch)
            (gpu_read_lift && !flush_rerun ? exec->watch_fault_gpu_read : exec->watch_fault_other)
                .fetch_add(1, std::memory_order_relaxed);
        if (store_probe && ram_watch && !flush_rerun) exec->ram_store_probe(exec->ram_store_probe_user, ram_pa);
        // A write watch: report the store, then let it through (below, if
        // the page also holds code).
        if (ram_pa != ~0u && exec->watch_armed(ram_pa) &&
            exec->watched_page_written(ram_pa, watch_site(*exec, regs, ram_pa)) && !exec->is_code_page(ram_pa)) {
            count(CpuStats::FAULT_WATCH);
            return Result::resume;
        }
        if (ram_watch && !exec->is_code_page(ram_pa)) return Result::resume;
        if (ram_pa != ~0u && exec->is_code_page(ram_pa)) {
            // Data that shares the page with code (common in XBE sections
            // that are writable and executable): if the store misses every
            // code byte, let it through without dropping the page's traces.
            // Only on the CPU thread, which owns the trace lists.
            if (exec->on_cpu_thread() && !tl_smc_step.exec &&
                !exec->code_overlaps(ram_pa, store_bytes(regs.rip, ram_pa))) {
                count(CpuStats::FAULT_SMC_DATA);
                // Written this way too often: the page stays writable and
                // its traces check their code instead.  The store runs again
                // on the writable page; the running trace may go on (the
                // store missed its code).
                if (exec->note_data_write_fault(ram_pa))
                    return Result::resume;
                exec->set_code_page_writable(ram_pa, true);
                tl_smc_step = { exec, ram_pa & GUEST_PAGE_MASK };
                regs.rflags |= 0x100;  // TF: trap after this one instruction
                return Result::resume;
            }
            count(CpuStats::FAULT_SMC_CODE);
            exec->code_page_written(ram_pa);
            if (!exec->on_cpu_thread()) return Result::resume;  // a device thread's write
            // A store into the trace that is running: let the store complete,
            // then leave the trace so the modified code is translated anew.
            // A store made by a C helper (handler-mode commit, REP MOVS, ...)
            // is attributed to the JIT code that called it.  Only traces this write
            // just invalidated are patched, so a stray match is harmless.
            auto* store_rip = (const uint8_t*)(uintptr_t)regs.rip;
            if (!exec->cc.contains(store_rip)) {
                store_rip = nullptr;
                // A call from JIT code into C in progress (exact).
                if (const uint64_t rsp = exec->ctx.jit_call_rsp) {
                    const uint8_t* ret;
                    std::memcpy(&ret, reinterpret_cast<const void*>(rsp - 8), sizeof ret);
                    if (exec->cc.contains(ret) && find_trace(*exec, ret)) store_rip = ret - 1;
                }
                // Otherwise the store does not come from a trace (the run
                // loop, an HLE handler, a device thread): nothing is running.
            }
            if (store_rip)
                if (Trace* t = find_trace(*exec, store_rip); t && !t->valid)
                    exec->exit_after_current_insn(t, store_rip);
            return Result::resume;
        }
    }

    // An access to a page the PA window protects that none of the above
    // handled: its protection was lifted meanwhile (another thread).
    if (vwin_store) return Result::resume;

    // Step 2: Is the faulting RIP within our code cache?
    auto rip = (uint8_t*)(uintptr_t)regs.rip;
    if (!exec->cc.contains(rip)) {
        // Not JIT code: R13 is not necessarily the context; use the owner's.
        const GuestContext* gctx = &exec->ctx;
        xlog::print(xlog::Level::error, "[fault] AV in fastmem but RIP=%p outside code cache, PA=0x%08X write=%d\n",
                (void*)rip, guest_pa, (int)info.is_write);
        if (gctx) {
            xlog::print(xlog::Level::error, "[fault]   guest EIP=0x%08X next_eip=0x%08X ESP=0x%08X\n",
                    gctx->eip, gctx->next_eip, gctx->gp[4]);
            xlog::print(xlog::Level::error, "[fault]   EAX=0x%08X ECX=0x%08X EDX=0x%08X EBX=0x%08X\n",
                    gctx->gp[0], gctx->gp[1], gctx->gp[2], gctx->gp[3]);
            xlog::print(xlog::Level::error, "[fault]   ESI=0x%08X EDI=0x%08X CR3=0x%08X\n",
                    gctx->gp[6], gctx->gp[7], gctx->cr3);
            xlog::print(xlog::Level::error, "[fault]   R14D(EA)=0x%08X\n", (uint32_t)regs.gpr[14]);
        }
        xlog::flush();
        return Result::not_handled;
    }

    // Step 3: Find the trace containing RIP.
    Trace* faulting_trace = find_trace(*exec, rip);

    if (!faulting_trace) {
        xlog::print(xlog::Level::error, "[fault] FAULT at RIP=%p - no matching trace\n", (void*)rip);
        return Result::not_handled;
    }

    // Step 4: Look up the mem site of this faulting instruction: the fault
    // may be a few bytes into its region (prefix bytes, or non-patchable
    // rewrites where the offset is approximate).
    Trace::MemSite* site = faulting_trace->find_mem_site(rip, 16);
    if (!site) {
        xlog::print(xlog::Level::error, "[fault] FAULT in trace @%08X - no mem site for RIP %p (off=%u, %u sites)\n",
                faulting_trace->guest_eip, (void*)rip, uint32_t(rip - faulting_trace->host_code),
                faulting_trace->num_mem_sites);
        return Result::not_handled;
    }
    uint8_t* const site_ptr = faulting_trace->host_code + site->host_offset();
    const uint32_t site_eip = faulting_trace->guest_eip_at(site_ptr);

    // Out of thunk space (e.g. runaway code full of MMIO read-modify-writes):
    // emulate this access and drop all translations at the next trace
    // boundary, which empties the slab.
    constexpr size_t THUNK_RESERVE = 1024;  // the largest thunk (build_rmw_thunk)
    const bool slab_full = exec->cc.thunk_cap - exec->cc.thunk_used < THUNK_RESERVE;
    if (slab_full) exec->request_translation_reset();

    // Generic site padded for patching: jump to a resolve thunk from now on.
    // Paged fastmem, a page that is not RAM: the site takes the TLB path
    // in a thunk from now on.
    uint8_t* thunk = nullptr;
    if (vwin_pa != ~0u && site->patch_len() >= 5 && !slab_full)
        thunk = build_vwin_thunk(*exec, site_ptr, uint8_t(site->patch_len()), site_eip);
    else if (site->rmw() && !slab_full && vwin_pa == ~0u)
        thunk = build_rmw_thunk(*exec, site_ptr, uint8_t(site->patch_len()));
    if (thunk) {
        exec->mmio_thunks_.emplace_back(thunk, site_ptr);
        faulting_trace->patch_mem_site(*site, thunk);  // later faults (none expected) are emulated
        count(CpuStats::FAULT_MMIO_PATCHED);
        regs.rip = (uint64_t)(uintptr_t)site_ptr;
        return Result::resume;
    }

    // Non-patchable site (ALU/TEST/SETcc/CMOVcc/FPU/SSE MMIO).
    // Software-emulate: decode host instruction, perform MMIO read/write,
    // update registers + EFLAGS in CONTEXT, advance RIP.
    if (site->patch_len() == 0 || site->rmw() || slab_full || vwin_pa != ~0u) {
        count(CpuStats::FAULT_MMIO_EMULATED);
        // Through the paged window, a page it does not map (MMIO) at a site
        // no thunk can take: this access is emulated, the instruction's next
        // ones resolve in line (its trace is built anew), not by a fault each.
        if (vwin_pa != ~0u) exec->vwin_resolve_in_line(faulting_trace, site_eip);
        uint32_t mmio_pa = vwin_pa != ~0u ? vwin_pa : (uint32_t)regs.gpr[14];
        auto* mmio = exec->ctx.mmio;

        // Decode the host instruction with a 64-bit Zydis decoder.
        ZydisDecodedInstruction hinsn;
        ZydisDecodedOperand hops[ZYDIS_MAX_OPERAND_COUNT];
        if (!decode_host(rip, hinsn, hops))
            return Result::not_handled;

        // Map host 64-bit register to a pointer into the CONTEXT struct.
        auto reg_ptr64 = [&](ZydisRegister r) -> uint64_t* {
            switch (ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r)) {
            case ZYDIS_REGISTER_RAX: return &regs.gpr[0];
            case ZYDIS_REGISTER_RCX: return &regs.gpr[1];
            case ZYDIS_REGISTER_RDX: return &regs.gpr[2];
            case ZYDIS_REGISTER_RBX: return &regs.gpr[3];
            case ZYDIS_REGISTER_RBP: return &regs.gpr[5];
            case ZYDIS_REGISTER_RSI: return &regs.gpr[6];
            case ZYDIS_REGISTER_RDI: return &regs.gpr[7];
            case ZYDIS_REGISTER_R8:  return &regs.gpr[8];
            default: return nullptr;
            }
        };

        // Read a guest register value (masked to operand size).
        auto read_reg = [&](ZydisRegister r, unsigned sz) -> uint32_t {
            uint64_t* p = reg_ptr64(r);
            if (!p) return 0;
            uint64_t v = *p;
            // For 8-bit high registers (AH/CH/DH/BH), shift right 8.
            if (r == ZYDIS_REGISTER_AH || r == ZYDIS_REGISTER_CH ||
                r == ZYDIS_REGISTER_DH || r == ZYDIS_REGISTER_BH)
                v >>= 8;
            return (uint32_t)(v & ((1ULL << (sz * 8)) - 1));
        };

        // Write a value to a guest register.
        auto write_reg = [&](ZydisRegister r, uint32_t val, unsigned sz) {
            uint64_t* p = reg_ptr64(r);
            if (!p) return;
            if (r == ZYDIS_REGISTER_AH || r == ZYDIS_REGISTER_CH ||
                r == ZYDIS_REGISTER_DH || r == ZYDIS_REGISTER_BH) {
                *p = (*p & ~0xFF00ULL) | ((uint64_t)(val & 0xFF) << 8);
            } else if (sz == 1) {
                *p = (*p & ~0xFFULL) | (val & 0xFF);
            } else if (sz == 2) {
                *p = (*p & ~0xFFFFULL) | (val & 0xFFFF);
            } else {
                *p = val; // 32-bit write zero-extends to 64 in x64
            }
        };

        // Compute standard flags for result of given size.
        auto compute_logical_flags = [](uint32_t result, unsigned sz) -> uint32_t {
            uint32_t fl = 0;
            uint32_t mask = (sz == 4) ? 0xFFFFFFFF : (1u << (sz * 8)) - 1;
            result &= mask;
            if (result == 0) fl |= 0x40;   // ZF
            if (result & (1u << (sz * 8 - 1))) fl |= 0x80; // SF
            // PF: parity of low byte
            uint8_t pb = (uint8_t)result;
            pb ^= pb >> 4; pb ^= pb >> 2; pb ^= pb >> 1;
            if (!(pb & 1)) fl |= 0x04;     // PF (set if even parity)
            return fl;
        };

        // Compute full arithmetic flags (CF, OF, AF, ZF, SF, PF).
        auto compute_add_flags = [&](uint32_t a, uint32_t b, unsigned sz) -> uint32_t {
            uint64_t sum = (uint64_t)a + b;
            uint32_t result = (uint32_t)sum;
            uint32_t fl = compute_logical_flags(result, sz);
            unsigned bits = sz * 8;
            if (sum >> bits) fl |= 0x01; // CF
            // OF: sign of a == sign of b && sign of result != sign of a
            uint32_t sign_mask = 1u << (bits - 1);
            if (~(a ^ b) & (a ^ result) & sign_mask) fl |= 0x800; // OF
            if ((a ^ b ^ result) & 0x10) fl |= 0x10; // AF
            return fl;
        };

        auto compute_sub_flags = [&](uint32_t a, uint32_t b, unsigned sz) -> uint32_t {
            uint32_t result = a - b;
            uint32_t fl = compute_logical_flags(result, sz);
            unsigned bits = sz * 8;
            if (a < b) fl |= 0x01; // CF (borrow)
            uint32_t sign_mask = 1u << (bits - 1);
            if ((a ^ b) & (a ^ result) & sign_mask) fl |= 0x800; // OF
            if ((a ^ b ^ result) & 0x10) fl |= 0x10; // AF
            return fl;
        };

        // Update EFLAGS: preserve non-arithmetic flags, replace status flags.
        constexpr uint32_t STATUS_MASK = 0x8D5; // CF|PF|AF|ZF|SF|OF
        auto set_status_flags = [&](uint32_t fl) {
            regs.rflags = (regs.rflags & ~STATUS_MASK) | (fl & STATUS_MASK);
        };

        // Determine operand size.  For non-patchable fastmem the encoding is:
        //   [66?] REX opcode ModRM SIB [disp] [imm]
        // Zydis gives us operand sizes directly.
        unsigned op_size = 4;
        // Find memory operand to determine size.
        for (int i = 0; i < (int)hinsn.operand_count_visible; ++i) {
            if (hops[i].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                op_size = hops[i].size / 8;
                if (op_size == 0) op_size = 4;
                break;
            }
        }

        // Identify the instruction category and emulate.
        auto mnem = hinsn.mnemonic;

        // --- TEST reg/imm, [mem] or TEST [mem], reg/imm ---
        if (mnem == ZYDIS_MNEMONIC_TEST) {
            uint32_t mem_val = mmio->read(mmio_pa, op_size);
            uint32_t other = 0;
            for (int i = 0; i < (int)hinsn.operand_count_visible; ++i) {
                if (hops[i].type == ZYDIS_OPERAND_TYPE_REGISTER)
                    other = read_reg(hops[i].reg.value, op_size);
                else if (hops[i].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                    other = (uint32_t)hops[i].imm.value.u;
            }
            uint32_t result = mem_val & other;
            set_status_flags(compute_logical_flags(result, op_size));
            regs.rip += hinsn.length;
            return Result::resume;
        }

        // --- CMP [mem], reg/imm  or  CMP reg, [mem] ---
        if (mnem == ZYDIS_MNEMONIC_CMP) {
            uint32_t mem_val = mmio->read(mmio_pa, op_size);
            // CMP op0, op1 → op0 - op1
            uint32_t a, b;
            if (hops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                a = mem_val;
                if (hops[1].type == ZYDIS_OPERAND_TYPE_REGISTER)
                    b = read_reg(hops[1].reg.value, op_size);
                else
                    b = (uint32_t)hops[1].imm.value.u;
            } else {
                a = read_reg(hops[0].reg.value, op_size);
                b = mem_val;
            }
            set_status_flags(compute_sub_flags(a, b, op_size));
            regs.rip += hinsn.length;
            return Result::resume;
        }

        // --- Logical ALU: AND/OR/XOR [mem], reg/imm  or  reg, [mem] ---
        if (mnem == ZYDIS_MNEMONIC_AND || mnem == ZYDIS_MNEMONIC_OR ||
            mnem == ZYDIS_MNEMONIC_XOR) {
            uint32_t mem_val = mmio->read(mmio_pa, op_size);
            bool mem_is_dst = (hops[0].type == ZYDIS_OPERAND_TYPE_MEMORY);
            uint32_t other;
            if (mem_is_dst) {
                if (hops[1].type == ZYDIS_OPERAND_TYPE_REGISTER)
                    other = read_reg(hops[1].reg.value, op_size);
                else
                    other = (uint32_t)hops[1].imm.value.u;
            } else {
                other = read_reg(hops[0].reg.value, op_size);
            }
            uint32_t result;
            if (mnem == ZYDIS_MNEMONIC_AND) result = mem_val & other;
            else if (mnem == ZYDIS_MNEMONIC_OR) result = mem_val | other;
            else result = mem_val ^ other;

            set_status_flags(compute_logical_flags(result, op_size));
            if (mem_is_dst)
                mmio->write(mmio_pa, result, op_size);
            else
                write_reg(hops[0].reg.value, result, op_size);
            regs.rip += hinsn.length;
            return Result::resume;
        }

        // --- Arithmetic ALU: ADD/SUB/ADC/SBB [mem], reg/imm  or  reg, [mem] ---
        if (mnem == ZYDIS_MNEMONIC_ADD || mnem == ZYDIS_MNEMONIC_SUB ||
            mnem == ZYDIS_MNEMONIC_ADC || mnem == ZYDIS_MNEMONIC_SBB) {
            uint32_t mem_val = mmio->read(mmio_pa, op_size);
            bool mem_is_dst = (hops[0].type == ZYDIS_OPERAND_TYPE_MEMORY);
            uint32_t a, b;
            if (mem_is_dst) {
                a = mem_val;
                if (hops[1].type == ZYDIS_OPERAND_TYPE_REGISTER)
                    b = read_reg(hops[1].reg.value, op_size);
                else
                    b = (uint32_t)hops[1].imm.value.u;
            } else {
                a = read_reg(hops[0].reg.value, op_size);
                b = mem_val;
            }
            uint32_t carry = (regs.rflags & 0x01u); // current CF
            uint32_t result;
            uint32_t fl;
            if (mnem == ZYDIS_MNEMONIC_ADD) {
                result = a + b;
                fl = compute_add_flags(a, b, op_size);
            } else if (mnem == ZYDIS_MNEMONIC_ADC) {
                uint64_t sum = (uint64_t)a + b + carry;
                result = (uint32_t)sum;
                fl = compute_logical_flags(result, op_size);
                unsigned bits = op_size * 8;
                if (sum >> bits) fl |= 0x01; // CF
                uint32_t sign_mask = 1u << (bits - 1);
                if (~(a ^ b) & (a ^ result) & sign_mask) fl |= 0x800; // OF
                if ((a ^ b ^ result) & 0x10) fl |= 0x10; // AF
            } else if (mnem == ZYDIS_MNEMONIC_SUB) {
                result = a - b;
                fl = compute_sub_flags(a, b, op_size);
            } else { // SBB
                uint64_t diff = (uint64_t)a - b - carry;
                result = (uint32_t)diff;
                fl = compute_logical_flags(result, op_size);
                unsigned bits = op_size * 8;
                if (a < (uint64_t)b + carry) fl |= 0x01; // CF (borrow)
                uint32_t sign_mask = 1u << (bits - 1);
                if ((a ^ b) & (a ^ result) & sign_mask) fl |= 0x800; // OF
                if ((a ^ b ^ result) & 0x10) fl |= 0x10; // AF
            }
            set_status_flags(fl);
            if (mem_is_dst)
                mmio->write(mmio_pa, result, op_size);
            else
                write_reg(hops[0].reg.value, result, op_size);
            regs.rip += hinsn.length;
            return Result::resume;
        }

        // --- BT/BTS/BTR/BTC [mem], reg/imm ---
        if (mnem == ZYDIS_MNEMONIC_BT  || mnem == ZYDIS_MNEMONIC_BTS ||
            mnem == ZYDIS_MNEMONIC_BTR || mnem == ZYDIS_MNEMONIC_BTC) {
            uint32_t mem_val = mmio->read(mmio_pa, op_size);
            uint32_t bit;
            if (hops[1].type == ZYDIS_OPERAND_TYPE_REGISTER)
                bit = read_reg(hops[1].reg.value, op_size);
            else
                bit = (uint32_t)hops[1].imm.value.u;
            bit &= (op_size * 8 - 1);
            uint32_t mask = 1u << bit;
            // CF = selected bit
            uint32_t fl = (regs.rflags & ~0x01u) | ((mem_val >> bit) & 1);
            regs.rflags = fl;
            if (mnem == ZYDIS_MNEMONIC_BTS)
                mmio->write(mmio_pa, mem_val | mask, op_size);
            else if (mnem == ZYDIS_MNEMONIC_BTR)
                mmio->write(mmio_pa, mem_val & ~mask, op_size);
            else if (mnem == ZYDIS_MNEMONIC_BTC)
                mmio->write(mmio_pa, mem_val ^ mask, op_size);
            // BT: no write-back
            regs.rip += hinsn.length;
            return Result::resume;
        }

        // --- INC/DEC [mem] ---
        if (mnem == ZYDIS_MNEMONIC_INC || mnem == ZYDIS_MNEMONIC_DEC) {
            uint32_t mem_val = mmio->read(mmio_pa, op_size);
            uint32_t result;
            uint32_t fl;
            if (mnem == ZYDIS_MNEMONIC_INC) {
                result = mem_val + 1;
                fl = compute_add_flags(mem_val, 1, op_size);
            } else {
                result = mem_val - 1;
                fl = compute_sub_flags(mem_val, 1, op_size);
            }
            // INC/DEC preserve CF.
            fl = (fl & ~0x01u) | (regs.rflags & 0x01u);
            set_status_flags(fl);
            mmio->write(mmio_pa, result, op_size);
            regs.rip += hinsn.length;
            return Result::resume;
        }

        // --- NOT [mem] (no flags affected) ---
        if (mnem == ZYDIS_MNEMONIC_NOT) {
            uint32_t mem_val = mmio->read(mmio_pa, op_size);
            mmio->write(mmio_pa, ~mem_val, op_size);
            regs.rip += hinsn.length;
            return Result::resume;
        }

        // --- NEG [mem] ---
        if (mnem == ZYDIS_MNEMONIC_NEG) {
            uint32_t mem_val = mmio->read(mmio_pa, op_size);
            uint32_t result = (uint32_t)(-(int32_t)mem_val);
            uint32_t fl = compute_sub_flags(0, mem_val, op_size);
            set_status_flags(fl);
            mmio->write(mmio_pa, result, op_size);
            regs.rip += hinsn.length;
            return Result::resume;
        }

        // --- MOV [mem], reg/imm  or  MOV reg, [mem] (shouldn't normally be
        //     non-patchable, but handle for safety) ---
        if (mnem == ZYDIS_MNEMONIC_MOV) {
            if (hops[0].type == ZYDIS_OPERAND_TYPE_MEMORY) {
                uint32_t val;
                if (hops[1].type == ZYDIS_OPERAND_TYPE_REGISTER)
                    val = read_reg(hops[1].reg.value, op_size);
                else
                    val = (uint32_t)hops[1].imm.value.u;
                mmio->write(mmio_pa, val, op_size);
            } else {
                uint32_t val = mmio->read(mmio_pa, op_size);
                write_reg(hops[0].reg.value, val, op_size);
            }
            regs.rip += hinsn.length;
            return Result::resume;
        }

        // --- SHL/SHR/SAR [mem], imm/CL ---
        // Shifts by 1 (flags fully defined); other counts leave OF
        // undefined and run on the CPU through the single-step path below.
        const uint32_t shift_count =
            hinsn.operand_count_visible < 2 ? 0
            : hops[1].type == ZYDIS_OPERAND_TYPE_REGISTER ? read_reg(hops[1].reg.value, 1) & 0x1F
            : (uint32_t)hops[1].imm.value.u & 0x1F;
        if ((mnem == ZYDIS_MNEMONIC_SHL || mnem == ZYDIS_MNEMONIC_SHR ||
             mnem == ZYDIS_MNEMONIC_SAR) && shift_count <= 1) {
            uint32_t mem_val = mmio->read(mmio_pa, op_size);
            const uint32_t count = shift_count;
            if (count == 0) {
                regs.rip += hinsn.length;
                return Result::resume;
            }
            unsigned bits = op_size * 8;
            uint32_t result;
            uint32_t fl = 0;
            // CF is the last bit shifted out; OF (defined for a count of 1,
            // computed the same way otherwise, as Intel CPUs do); AF is
            // cleared, as on Intel CPUs.
            const uint32_t mask = bits == 32 ? 0xFFFFFFFFu : (1u << bits) - 1;
            if (mnem == ZYDIS_MNEMONIC_SHL) {
                result = (count < 32 ? mem_val << count : 0) & mask;
                const uint32_t cf = count <= bits ? (mem_val >> (bits - count)) & 1 : 0;
                fl |= cf;
                if (((result >> (bits - 1)) & 1) ^ cf) fl |= 0x800;
            } else if (mnem == ZYDIS_MNEMONIC_SHR) {
                result = (mem_val & mask) >> count;
                fl |= (mem_val >> (count - 1)) & 1; // CF
                if (count == 1 && ((mem_val >> (bits - 1)) & 1)) fl |= 0x800;
            } else { // SAR
                int32_t sval = (int32_t)(mem_val << (32 - bits)) >> (32 - bits); // sign extend
                result = (uint32_t)(sval >> count);
                fl |= (mem_val >> (count - 1)) & 1; // CF
            }
            fl |= compute_logical_flags(result, op_size) & ~0x01u; // ZF/SF/PF, keep CF from above
            set_status_flags(fl);
            mmio->write(mmio_pa, result, op_size);
            regs.rip += hinsn.length;
            return Result::resume;
        }

        // Anything else: run the instruction once against the bounce buffer
        // (filled from the device if it reads), single-stepped; the trap
        // writes the buffer back if it writes.  The memory operand is
        // [R12+R14] (or [RSI] for AH..BH forms, RSI = R12 + R14).
        for (int i = 0; i < (int)hinsn.operand_count; ++i) {
            const ZydisDecodedOperand& m = hops[i];
            if (m.type != ZYDIS_OPERAND_TYPE_MEMORY || m.mem.type != ZYDIS_MEMOP_TYPE_MEM) continue;
            const uint32_t size = m.size / 8;
            auto* gctx = &exec->ctx;
            if (size == 0 || size > GuestContext::BOUNCE_MAX || exec->mmio_step_.pending) break;
            uint8_t* const bounce = gctx->bounce_for(mmio_pa);
            if (m.actions & ZYDIS_OPERAND_ACTION_MASK_READ)
                for (uint32_t off = 0; off < size;) {
                    const unsigned n = size - off >= 4 ? 4 : size - off >= 2 ? 2 : 1;
                    const uint32_t v = mmio->read(mmio_pa + off, n);
                    std::memcpy(bounce + off, &v, n);
                    off += n;
                }
            exec->mmio_step_ = { true, (m.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0,
                                 mmio_pa, size, regs.gpr[14] };
            const uint64_t buf = (uint64_t)(uintptr_t)bounce;
            if (m.mem.base == ZYDIS_REGISTER_RSI) regs.gpr[6] = buf;
            else regs.gpr[14] = buf - regs.gpr[12];
            regs.rflags |= 0x100;  // TF: trap after this one instruction
            return Result::resume;
        }

        // Unhandled non-patchable mnemonic — halt gracefully instead of crashing.
        xlog::print(xlog::Level::error, "[fault] MMIO fault at guest EIP %08X - unhandled non-patchable op (mnemonic=%d)\n",
                site_eip, (int)mnem);
        // Set halt flag and stop_reason so the run loop can terminate cleanly.
        // Redirect to exception_exit stub to stop immediately (avoiding
        // cascading faults from subsequent instructions in this trace).
        exec->ctx.halted = true;
        exec->ctx.stop_reason = StopReason::invalid_opcode;
        exec->ctx.next_eip = site_eip;
        regs.rip = (uint64_t)(uintptr_t)exec->stubs.exception_exit;
        return Result::resume;
    }

    // Step 5: Decode the faulting fastmem instruction to derive the helper.
    // The instruction bytes are still intact (we read before patching).
    //
    // Fastmem encodings (all use [R12+R14] via SIB 0x34):
    //   [66] 43 opcode ModRM 34 [imm...]
    //   REX.R=1 (0x47) signals esp_in_r8 (dest = ESP via R8D)
    //
    // Decode: direction (load/store), register, size → helper address.

    const uint8_t* ip = rip;
    uint8_t  decoded_reg  = 0;
    uint8_t  decoded_size = 4;
    bool     decoded_load = true;
    bool     decoded_write_imm = false;
    uint32_t decoded_ext = 0;  // MMIO_READ_* flags for MOVZX/MOVSX

    // Check for 0x66 operand-size prefix (16-bit).
    bool has_66 = (ip[0] == 0x66);
    const uint8_t* p = has_66 ? ip + 1 : ip;

    uint8_t rex   = p[0];           // REX byte (0x43 or 0x47)
    uint8_t opc   = p[1];           // primary opcode
    bool    rex_r = (rex & 0x04);   // REX.R set → ESP-in-R8 for MOVZX/MOVSX

    if (opc == 0x0F) {
        // Two-byte opcode: MOVZX or MOVSX
        uint8_t opc2 = p[2];
        uint8_t modrm = p[3];
        decoded_reg  = (modrm >> 3) & 7;
        decoded_load = true;
        decoded_write_imm = false;
        if (opc2 == 0xB6 || opc2 == 0xBE) decoded_size = 1; // byte src
        else                                decoded_size = 2; // word src
        decoded_ext = (opc2 == 0xBE || opc2 == 0xBF) ? MMIO_READ_SIGN_EXTEND
                                                     : MMIO_READ_ZERO_EXTEND;
        if (has_66) decoded_ext |= MMIO_READ_DST16;  // MOVZX/MOVSX r16, m8
        if (rex_r) decoded_reg = GP_ESP; // R8 dest → ESP
    } else {
        uint8_t modrm = p[2];
        decoded_reg = (modrm >> 3) & 7;

        switch (opc) {
        case 0x8B: decoded_load = true;  decoded_size = has_66 ? 2 : 4; break;
        case 0x89: decoded_load = false; decoded_size = has_66 ? 2 : 4; break;
        case 0x8A: decoded_load = true;  decoded_size = 1; break;
        case 0x88: decoded_load = false; decoded_size = 1; break;
        case 0xC7: decoded_load = false; decoded_write_imm = true;
                   decoded_size = has_66 ? 2 : 4; break;
        case 0xC6: decoded_load = false; decoded_write_imm = true;
                   decoded_size = 1; break;
        default:
            xlog::print(xlog::Level::error, "[fault] unknown fastmem opcode %02X at RIP %p\n",
                    opc, (void*)rip);
            return Result::not_handled;
        }
    }

    // Step 6: Resolve the helper target.
    uint8_t* call_target = nullptr;

    if (decoded_write_imm) {
        // Extract the immediate from the (still-intact) instruction bytes.
        // Layout: [66?] 43 C7/C6 04 34 imm...
        const uint8_t* imm_ptr = p + 4; // after REX opcode ModRM SIB
        uint32_t imm_val = 0;
        memcpy(&imm_val, imm_ptr, decoded_size);

        // Allocate a per-site thunk: MOV R15D,imm32 + JMP write_imm_tail.
        uint8_t* thunk = exec->cc.alloc_thunk(16);
        if (!thunk) {
            xlog::print(xlog::Level::error, "[fault] thunk slab exhausted\n");
            return Result::not_handled;
        }
        // MOV R15D, imm32: 41 BF imm32 (6 bytes)
        thunk[0] = 0x41; thunk[1] = 0xBF;
        memcpy(thunk + 2, &imm_val, 4);
        // JMP rel32: E9 rel32 (5 bytes)
        uint8_t* write_imm_helper = exec->stubs.lookup_write_imm(decoded_size);
        thunk[6] = 0xE9;
        int32_t jmp_rel = (int32_t)(write_imm_helper - (thunk + 6 + 5));
        memcpy(thunk + 7, &jmp_rel, 4);

        call_target = thunk;
    } else if (decoded_ext) {
        // Per-site thunk: MOV R15D, reg|flags + JMP read_ext entry.
        uint8_t* thunk = exec->cc.alloc_thunk(16);
        if (!thunk) {
            xlog::print(xlog::Level::error, "[fault] thunk slab exhausted\n");
            return Result::not_handled;
        }
        uint32_t arg = decoded_reg | decoded_ext;
        thunk[0] = 0x41; thunk[1] = 0xBF;  // MOV R15D, imm32
        memcpy(thunk + 2, &arg, 4);
        uint8_t* entry = exec->stubs.read_ext_entries[decoded_size == 1 ? 0 : 1];
        thunk[6] = 0xE9;                   // JMP rel32
        int32_t jmp_rel = (int32_t)(entry - (thunk + 6 + 5));
        memcpy(thunk + 7, &jmp_rel, 4);
        call_target = thunk;
    } else if (decoded_load) {
        call_target = exec->stubs.lookup_read(decoded_reg, decoded_size);
    } else {
        call_target = exec->stubs.lookup_write(decoded_reg, decoded_size);
    }

    if (!call_target) {
        xlog::print(xlog::Level::error, "[fault] no helper for reg=%d size=%d\n",
                decoded_reg, decoded_size);
        return Result::not_handled;
    }

    // Step 7: Patch the patchable region with CALL rel32 + trailing NOPs.
    // The CALL's return address (rip + 5) lands in the NOP'd tail, which
    // slides execution to the code after the patchable region.
    uint8_t patch_len = uint8_t(site->patch_len());
    int32_t call_rel = (int32_t)(call_target - (rip + 5));
    rip[0] = 0xE8;
    memcpy(rip + 1, &call_rel, 4);
    for (int i = 5; i < patch_len; ++i)
        rip[i] = 0x90;

    // Step 8: Redirect RIP to the patched CALL so it executes on resume.
    regs.rip = (uint64_t)(uintptr_t)rip;
    count(CpuStats::FAULT_MMIO_PATCHED);

    return Result::resume;
}

// ===========================================================================
// OS front ends
// ===========================================================================

#ifdef _WIN32

namespace {

PVOID g_veh_handle = nullptr;

LONG CALLBACK on_exception(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    Info info{Kind::access_violation};
    switch (rec->ExceptionCode) {
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:          // IDIV quotient overflow is #DE too
        info.kind = Kind::divide_error;
        break;
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        info.kind = Kind::illegal_instruction;
        break;
    case EXCEPTION_SINGLE_STEP:
        info.kind = Kind::single_step;
        break;
    case EXCEPTION_ACCESS_VIOLATION:
        // ExceptionInformation[0]: 0 = read, 1 = write, 8 = DEP; a #GP
        // (no faulting address) reports address ~0.
        if (rec->ExceptionInformation[1] == ~(ULONG_PTR)0) {
            info.kind = Kind::general_protection;
            break;
        }
        info.address  = (uintptr_t)rec->ExceptionInformation[1];
        info.is_write = rec->ExceptionInformation[0] == 1;
        break;
    default:
        return EXCEPTION_CONTINUE_SEARCH;
    }

    CONTEXT* c = ep->ContextRecord;
    Executor* exec = find_owner(info, c->Rip);
    if (!exec) return EXCEPTION_CONTINUE_SEARCH;

    DWORD64* const gpr[16] = {
        &c->Rax, &c->Rcx, &c->Rdx, &c->Rbx, &c->Rsp, &c->Rbp, &c->Rsi, &c->Rdi,
        &c->R8,  &c->R9,  &c->R10, &c->R11, &c->R12, &c->R13, &c->R14, &c->R15,
    };
    HostRegs regs;
    for (int i = 0; i < 16; ++i) regs.gpr[i] = *gpr[i];
    regs.rip    = c->Rip;
    regs.rflags = c->EFlags;

    switch (handle(*exec, info, regs)) {
    case Result::resume:
        for (int i = 0; i < 16; ++i) *gpr[i] = regs.gpr[i];
        c->Rip    = regs.rip;
        c->EFlags = (DWORD)regs.rflags;
        return EXCEPTION_CONTINUE_EXECUTION;
    case Result::fatal:
        _exit(99);
    case Result::not_handled:
        break;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

static bool install() {
    if (!g_veh_handle)
        g_veh_handle = AddVectoredExceptionHandler(1 /*first*/, on_exception);
    return g_veh_handle != nullptr;
}

static void uninstall() {
    if (g_veh_handle) {
        RemoveVectoredExceptionHandler(g_veh_handle);
        g_veh_handle = nullptr;
    }
}

#elif (defined(__linux__) || defined(__FreeBSD__) || defined(__APPLE__)) && defined(__x86_64__)

namespace {

constexpr int k_signals[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP };
constexpr int k_signal_count = sizeof(k_signals) / sizeof(k_signals[0]);
struct sigaction g_previous[k_signal_count];
bool g_installed = false;

// The trap number of a #GP in the signal context.
#  ifdef __FreeBSD__
constexpr int k_trap_gp = T_PROTFLT;
#  else
constexpr int k_trap_gp = 13;
#  endif

// The interrupted thread's registers in the signal context, by x86-64
// register number, plus RIP, RFLAGS and the exception's vector and error
// code.  All layouts hold 64-bit slots, written back on resume.
//   Linux:   uc_mcontext.gregs[REG_*]
//   FreeBSD: named uc_mcontext fields (a copy of the trap frame); some
//            protection faults arrive as SIGBUS.
//   macOS:   uc_mcontext->__ss (thread state) and ->__es (exception state);
//            under Rosetta 2 on Apple silicon the same x86-64 layout.  macOS
//            reports a protection fault on a mapped page as SIGBUS, an
//            unmapped one as SIGSEGV: both are handled alike.
struct SignalRegs {
    uint64_t* gpr[16];
    uint64_t* rip;
    uint64_t* rflags;
    uint64_t  err;     // page-fault error code (bit 1: write)
    int       trapno;  // exception vector, -1 if unknown
};

SignalRegs signal_regs(void* ucv) {
    auto* uc = static_cast<ucontext_t*>(ucv);
    SignalRegs r;
#  ifdef __APPLE__
    auto& ss = uc->uc_mcontext->__ss;
    uint64_t* slots[16] = {
        &ss.__rax, &ss.__rcx, &ss.__rdx, &ss.__rbx, &ss.__rsp, &ss.__rbp, &ss.__rsi, &ss.__rdi,
        &ss.__r8,  &ss.__r9,  &ss.__r10, &ss.__r11, &ss.__r12, &ss.__r13, &ss.__r14, &ss.__r15,
    };
    for (int i = 0; i < 16; ++i) r.gpr[i] = slots[i];
    r.rip    = &ss.__rip;
    r.rflags = &ss.__rflags;
    r.err    = uc->uc_mcontext->__es.__err;
    r.trapno = (int)uc->uc_mcontext->__es.__trapno;
#  elif defined(__FreeBSD__)
    auto& mc = uc->uc_mcontext;
    __register_t* slots[16] = {
        &mc.mc_rax, &mc.mc_rcx, &mc.mc_rdx, &mc.mc_rbx, &mc.mc_rsp, &mc.mc_rbp, &mc.mc_rsi, &mc.mc_rdi,
        &mc.mc_r8,  &mc.mc_r9,  &mc.mc_r10, &mc.mc_r11, &mc.mc_r12, &mc.mc_r13, &mc.mc_r14, &mc.mc_r15,
    };
    for (int i = 0; i < 16; ++i) r.gpr[i] = reinterpret_cast<uint64_t*>(slots[i]);
    r.rip    = reinterpret_cast<uint64_t*>(&mc.mc_rip);
    r.rflags = reinterpret_cast<uint64_t*>(&mc.mc_rflags);
    r.trapno = (int)mc.mc_trapno;
    // mc_err's W bit only means something for a page fault (a #GP from a
    // non-canonical address carries a selector code).
    r.err    = r.trapno == T_PAGEFLT ? (uint64_t)mc.mc_err : 0;
#  else
    static constexpr int k_greg_index[16] = {
        REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
        REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15,
    };
    greg_t* g = uc->uc_mcontext.gregs;
    for (int i = 0; i < 16; ++i) r.gpr[i] = reinterpret_cast<uint64_t*>(&g[k_greg_index[i]]);
    r.rip    = reinterpret_cast<uint64_t*>(&g[REG_RIP]);
    r.rflags = reinterpret_cast<uint64_t*>(&g[REG_EFL]);
    r.err    = (uint64_t)g[REG_ERR];
    r.trapno = (int)g[REG_TRAPNO];
#  endif
    return r;
}

// Pass a signal we don't own to whatever handler was installed before us.
void forward(int sig, siginfo_t* si, void* uc) {
    for (int i = 0; i < k_signal_count; ++i) {
        if (k_signals[i] != sig) continue;
        const struct sigaction& prev = g_previous[i];
        if (prev.sa_flags & SA_SIGINFO) {
            if (prev.sa_sigaction) {
                prev.sa_sigaction(sig, si, uc);
                return;
            }
        } else if (prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN) {
            prev.sa_handler(sig);
            return;
        }
        // Default action: restore it and return.  The faulting instruction
        // re-executes and the kernel delivers the signal with SIG_DFL.
        signal(sig, SIG_DFL);
        return;
    }
}

void on_signal(int sig, siginfo_t* si, void* ucv) {
    SignalRegs ctx = signal_regs(ucv);

    Info info{Kind::access_violation};
    switch (sig) {
    case SIGFPE:
        // #DE (divide by zero and quotient overflow) is FPE_INTDIV, INTO
        // FPE_INTOVF; anything else is x87/SSE.  Vector 0 is #DE as well,
        // for hosts that leave si_code unset.
        if (si->si_code != FPE_INTDIV && si->si_code != FPE_INTOVF && ctx.trapno != 0) {
            forward(sig, si, ucv);
            return;
        }
        info.kind = Kind::divide_error;
        break;
    case SIGILL:
        info.kind = Kind::illegal_instruction;
        break;
    case SIGTRAP:
        info.kind = Kind::single_step;
        break;
    default:  // SIGSEGV, SIGBUS (FreeBSD reports some protection faults as SIGBUS)
        if (ctx.trapno == k_trap_gp) {
            info.kind = Kind::general_protection;
            break;
        }
        info.address  = (uintptr_t)si->si_addr;
        info.is_write = (ctx.err & 2) != 0;  // page-fault error code W bit
        break;
    }

    Executor* exec = find_owner(info, *ctx.rip);
    if (!exec) { forward(sig, si, ucv); return; }

    HostRegs regs;
    for (int i = 0; i < 16; ++i) regs.gpr[i] = *ctx.gpr[i];
    regs.rip    = *ctx.rip;
    regs.rflags = *ctx.rflags;

    switch (handle(*exec, info, regs)) {
    case Result::resume:
        // FreeBSD's sigreturn rejects a context whose RFLAGS differ in bits
        // user mode cannot change; handle() only touches the status flags
        // and TF.
        for (int i = 0; i < 16; ++i) *ctx.gpr[i] = regs.gpr[i];
        *ctx.rip    = regs.rip;
        *ctx.rflags = regs.rflags;
        return;
    case Result::fatal:
        _exit(99);
    case Result::not_handled:
        break;
    }
    forward(sig, si, ucv);
}

} // namespace

static bool install() {
    if (g_installed) return true;
    struct sigaction sa = {};
    sa.sa_sigaction = on_signal;
    // SA_NODEFER: device handlers called from an MMIO fault may themselves
    // fault (e.g. a DMA write to a write-protected code page).
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    for (int i = 0; i < k_signal_count; ++i) {
        if (sigaction(k_signals[i], &sa, &g_previous[i]) != 0) {
            while (--i >= 0) sigaction(k_signals[i], &g_previous[i], nullptr);
            return false;
        }
    }
    g_installed = true;
    return true;
}

static void uninstall() {
    if (!g_installed) return;
    for (int i = 0; i < k_signal_count; ++i)
        sigaction(k_signals[i], &g_previous[i], nullptr);
    g_installed = false;
}

#else

// No fault front end for this host yet: fastmem MMIO, SMC detection and
// native #DE/#UD delivery are unavailable.
static bool install() { return false; }
static void uninstall() {}

#endif

} // namespace fault
