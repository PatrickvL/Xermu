#include "executor.hpp"
#include "log.hpp"
#include "fault_handler.hpp"
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cassert>
#ifdef _MSC_VER
#include <intrin.h>
#include <immintrin.h>
#endif

// ---------------------------------------------------------------------------
// dispatch_trace — naked asm trampoline (GCC / Clang, x86-64)
//
// System V AMD64 ABI entry:
//   RDI = GuestContext*
//   RSI = void* host_code
//
// Pinned registers inside a trace:
//   R12 = fastmem_base   (callee-saved — preserved across the call)
//   R13 = GuestContext*  (callee-saved)
//   R14 = EA scratch     (callee-saved — we push/pop it ourselves)
//   R15 = parks guest RAX while flags are saved (callee-saved: pushed here)
//
// Guest GP registers live in host EAXâ€“EDI while a trace runs.
// ESP is NOT mapped to host RSP; it stays in ctx->gp[GP_ESP] and is
// accessed by the inline sequences emitted for PUSH/POP/CALL/RET.
//
// Windows x64 note:
//   Swap RDIâ†”RCX and RSIâ†”RDX in the prolog; also push/pop RDI and RSI
//   (they are callee-saved on Windows but not on SysV).
// ---------------------------------------------------------------------------

#if defined(__GNUC__) || defined(__clang__)
__attribute__((naked))
void dispatch_trace([[maybe_unused]] GuestContext* ctx,
                    [[maybe_unused]] void*         host_code) {
    __asm__ volatile(
        // ---- Prolog: save callee-saved host registers --------------------
        "push %%rbx\n\t"
        "push %%rbp\n\t"
        "push %%r12\n\t"
        "push %%r13\n\t"
        "push %%r14\n\t"
        "push %%r15\n\t"
#ifdef _WIN32
        // RDI and RSI are callee-saved on Windows x64.
        "push %%rdi\n\t"
        "push %%rsi\n\t"
        // On Windows, args arrive in RCX (ctx) and RDX (code).
        "mov %%rcx, %%rdi\n\t"   // normalise: ctx â†’ RDI
        "mov %%rdx, %%rsi\n\t"   // code â†’ RSI
#endif
        // ---- Set up pinned executor registers ----------------------------
        "mov %%rdi, %%r13\n\t"              // R13 = ctx
        "movq " CTX_STR_(CTX_ASM_FASTMEM_BASE) "(%%r13), %%r12\n\t"  // R12 = ctx->fastmem_base
        // Stash host_code (RSI) in R14 before we clobber RSI with guest ESI.
        "mov %%rsi, %%r14\n\t"

        // ---- Save host FPU/SSE state, load guest FPU/SSE state ----------
        // The x87 state is switched once per run() (Executor::FpuScope);
        // per dispatch only what the run loop's C++ code uses: MXCSR and
        // XMM0-7 (the guest can only name XMM0-7).
#ifdef _WIN32
        // XMM6/7 are callee-saved on Windows: keep the host's (32 bytes
        // keep RSP = 0 mod 16 inside the trace).
        "sub $32, %%rsp\n\t"
        "movups %%xmm6, (%%rsp)\n\t"
        "movups %%xmm7, 16(%%rsp)\n\t"
#endif
        "ldmxcsr " CTX_STR_(CTX_ASM_GUEST_MXCSR) "(%%r13)\n\t"
        "movups " CTX_STR_(CTX_ASM_GUEST_XMM0) "(%%r13), %%xmm0\n\t"
        "movups " CTX_STR_(CTX_ASM_GUEST_XMM1) "(%%r13), %%xmm1\n\t"
        "movups " CTX_STR_(CTX_ASM_GUEST_XMM2) "(%%r13), %%xmm2\n\t"
        "movups " CTX_STR_(CTX_ASM_GUEST_XMM3) "(%%r13), %%xmm3\n\t"
        "movups " CTX_STR_(CTX_ASM_GUEST_XMM4) "(%%r13), %%xmm4\n\t"
        "movups " CTX_STR_(CTX_ASM_GUEST_XMM5) "(%%r13), %%xmm5\n\t"
        "movups " CTX_STR_(CTX_ASM_GUEST_XMM6) "(%%r13), %%xmm6\n\t"
        "movups " CTX_STR_(CTX_ASM_GUEST_XMM7) "(%%r13), %%xmm7\n\t"

        // ---- Load guest GP registers into host registers -----------------
        // (ESP intentionally skipped — stays in ctx->gp[4])
        "movl " CTX_STR_(CTX_ASM_GP_EAX) "(%%r13), %%eax\n\t"
        "movl " CTX_STR_(CTX_ASM_GP_ECX) "(%%r13), %%ecx\n\t"
        "movl " CTX_STR_(CTX_ASM_GP_EDX) "(%%r13), %%edx\n\t"
        "movl " CTX_STR_(CTX_ASM_GP_EBX) "(%%r13), %%ebx\n\t"
        "movl " CTX_STR_(CTX_ASM_GP_EBP) "(%%r13), %%ebp\n\t"
        "movl " CTX_STR_(CTX_ASM_GP_ESI) "(%%r13), %%esi\n\t"
        "movl " CTX_STR_(CTX_ASM_GP_EDI) "(%%r13), %%edi\n\t"

        // Restore guest EFLAGS into host RFLAGS.
        // R14 still holds host_code, so use the stack.
        "push %%r14\n\t"                      // save host_code
        "movl " CTX_STR_(CTX_ASM_EFLAGS) "(%%r13), %%r14d\n\t"  // R14D = ctx->eflags
        "push %%r14\n\t"
        "popfq\n\t"                            // load guest EFLAGS
        "pop %%r14\n\t"                        // restore host_code

        // ---- Dispatch into trace -----------------------------------------
        // The trace ends with RET, which returns here.
        "call *%%r14\n\t"

        // ---- Save guest EFLAGS from host RFLAGS -------------------------
        "pushfq\n\t"
        "pop %%r14\n\t"                        // R14 = guest EFLAGS
        "movl %%r14d, " CTX_STR_(CTX_ASM_EFLAGS) "(%%r13)\n\t"  // ctx->eflags
        "cld\n\t"                              // the C++ ABI requires DF = 0

        // ---- Save guest GP registers back --------------------------------
        "movl %%eax, " CTX_STR_(CTX_ASM_GP_EAX) "(%%r13)\n\t"
        "movl %%ecx, " CTX_STR_(CTX_ASM_GP_ECX) "(%%r13)\n\t"
        "movl %%edx, " CTX_STR_(CTX_ASM_GP_EDX) "(%%r13)\n\t"
        "movl %%ebx, " CTX_STR_(CTX_ASM_GP_EBX) "(%%r13)\n\t"
        "movl %%ebp, " CTX_STR_(CTX_ASM_GP_EBP) "(%%r13)\n\t"
        "movl %%esi, " CTX_STR_(CTX_ASM_GP_ESI) "(%%r13)\n\t"
        "movl %%edi, " CTX_STR_(CTX_ASM_GP_EDI) "(%%r13)\n\t"

        // ---- Save guest FPU/SSE state, restore host FPU/SSE state -------
        "movups %%xmm0, " CTX_STR_(CTX_ASM_GUEST_XMM0) "(%%r13)\n\t"
        "movups %%xmm1, " CTX_STR_(CTX_ASM_GUEST_XMM1) "(%%r13)\n\t"
        "movups %%xmm2, " CTX_STR_(CTX_ASM_GUEST_XMM2) "(%%r13)\n\t"
        "movups %%xmm3, " CTX_STR_(CTX_ASM_GUEST_XMM3) "(%%r13)\n\t"
        "movups %%xmm4, " CTX_STR_(CTX_ASM_GUEST_XMM4) "(%%r13)\n\t"
        "movups %%xmm5, " CTX_STR_(CTX_ASM_GUEST_XMM5) "(%%r13)\n\t"
        "movups %%xmm6, " CTX_STR_(CTX_ASM_GUEST_XMM6) "(%%r13)\n\t"
        "movups %%xmm7, " CTX_STR_(CTX_ASM_GUEST_XMM7) "(%%r13)\n\t"
        "stmxcsr " CTX_STR_(CTX_ASM_GUEST_MXCSR) "(%%r13)\n\t"
        "ldmxcsr " CTX_STR_(CTX_ASM_HOST_MXCSR) "(%%r13)\n\t"
#ifdef _WIN32
        "movups (%%rsp), %%xmm6\n\t"
        "movups 16(%%rsp), %%xmm7\n\t"
        "add $32, %%rsp\n\t"
#endif

        // ---- Epilog: restore host registers ------------------------------
#ifdef _WIN32
        "pop %%rsi\n\t"
        "pop %%rdi\n\t"
#endif
        "pop %%r15\n\t"
        "pop %%r14\n\t"
        "pop %%r13\n\t"
        "pop %%r12\n\t"
        "pop %%rbp\n\t"
        "pop %%rbx\n\t"
        "ret\n\t"
        ::: // no C-level inputs/outputs; all state is through memory (ctx)
    );
}
#endif // GCC/Clang — MSVC uses dispatch_trace.asm

// ---------------------------------------------------------------------------
// Executor
// ---------------------------------------------------------------------------

// Fastmem window layout: guest RAM at PA 0, plus for an Xbox the RAM mirror
// at 0x0C000000 (two 64 MB aliases of the first 64 MB) with zero-filled
// memory between the end of RAM and the mirror.  Returns the range count.
static int fastmem_layout(uint32_t ram_size, bool xbox, bool unpaged_aliases,
                          platform::WindowRange (&out)[platform::MAX_WINDOW_RANGES]) {
    constexpr uint32_t MIRROR_BASE = 0x0C000000u;
    constexpr uint32_t MIRROR_SIZE = 0x04000000u;  // 64 MB
    int n = 0;
    out[n++] = { 0, ram_size, 0, true };
    if (xbox && ram_size >= MIRROR_SIZE && ram_size <= MIRROR_BASE) {
        if (ram_size < MIRROR_BASE)
            out[n++] = { ram_size, MIRROR_BASE - ram_size, 0, false };
        out[n++] = { MIRROR_BASE,               MIRROR_SIZE, 0, true };
        out[n++] = { MIRROR_BASE + MIRROR_SIZE, MIRROR_SIZE, 0, true };
    }
    if (unpaged_aliases) {  // contiguous and write-combined views of RAM
        out[n++] = { CONTIGUOUS_MEMORY_BASE, ram_size, 0, true };
        out[n++] = { WRITE_COMBINED_BASE,    ram_size, 0, true };
    }
    return n;
}

bool Executor::init(MmioMap* mmio) {
    if (ram_size == 0 || ram_size > MAX_GUEST_RAM_SIZE || ram_size % RAM_SIZE_GRANULE) {
        xlog::print(xlog::Level::error, "[mem] invalid RAM size 0x%X (multiple of 64 KB, at most 256 MB)\n",
                    ram_size);
        return false;
    }
    if (live_) destroy();  // re-initialisation releases the old state first
    live_ = true;
    if (memory_mode == MemoryMode::fastmem) {
        platform::WindowRange ranges[platform::MAX_WINDOW_RANGES];
        int count = fastmem_layout(ram_size, xbox, unpaged_aliases, ranges);
        fastmem_window = platform::alloc_window(ram_size, ranges, count);
        if (!fastmem_window.base) {
            // Without the 4 GB window, fastmem accesses to MMIO would reach
            // host memory outside it.  Resolve every access through
            // handlers instead.
            xlog::print(xlog::Level::warning, "[mem] no fastmem window: using memory handlers\n");
            memory_mode = MemoryMode::handlers;
        }
    }
    if (fastmem_window.base)
        ram = static_cast<uint8_t*>(fastmem_window.base);
    else
        ram = static_cast<uint8_t*>(platform::alloc_ram(ram_size + RAM_TAIL_SLACK));
    if (!ram) return false;
    memset(ram, 0, ram_size); // zero-fill (matches Xbox kernel boot)
    page_traces_.assign(ram_size / GUEST_PAGE_SIZE, {});
    builder.hooks = &hooks_;

    // The NV2A register range (0xFD000000-0xFDFFFFFF) stays unmapped in the
    // fastmem window so every access reaches the device model through the
    // fault handler.  Committing it as plain memory made register writes
    // bypass the device; on Windows that commit never took effect anyway
    // (placeholder ranges can only be replaced through VirtualAlloc2).
    nv2a_committed_ = false;

    if (!cc.init()) return false;

    // Pre-generate shared MMIO slow-path helpers into the helper page.
    generate_shared_stubs(cc.helper_page, HELPER_PAGE_BYTES, stubs);
    ibtc_.resize(GuestContext::IBTC_SIZE);
    ibtc_clear();

    ctx = GuestContext{};
    ctx.ibtc          = ibtc_.data();
    ctx.indirect_exit = stubs.indirect_exit;
    ctx.fastmem_base = (uint64_t)(uintptr_t)ram;
    ctx.mmio         = mmio;
    ctx.ram_size     = ram_size;
    ctx.mem_handlers = memory_mode == MemoryMode::handlers;
    ctx.xbox_aliases = xbox;
    ctx.unpaged_aliases = unpaged_aliases;
    ctx.link_back_edges = !xbox;  // the Xbox spin heuristics need loops to exit
    ctx.soft_tlb     = &tlb;
    ctx.cr0          = 0x00000011;  // PE=1, ET=1 (protected mode, no paging)
    ctx.eflags       = 0x00000002;  // reserved bit always set
    ctx.virtual_if   = true;
    ctx.halted       = false;
    tlb.flush();

    // Initialize guest FPU state to clean defaults.
    static constexpr uint16_t FPU_CW_INIT  = 0x037F; // all exceptions masked, double precision, round-nearest
    static constexpr uint32_t SSE_MXCSR_INIT = 0x1F80; // all exceptions masked, round-nearest
    memcpy(ctx.guest_fpu + 0, &FPU_CW_INIT, 2);
    memcpy(ctx.guest_fpu + 24, &SSE_MXCSR_INIT, 4);

    // Route host faults from JIT code (MMIO, SMC, #DE, #UD) to this executor.
    if (!fault::attach(*this))
        xlog::print(xlog::Level::error, "[fault] could not install the host fault handler\n");

    return true;
}

void Executor::destroy() {
    if (!live_) return;
    live_ = false;
    fault::detach(*this);

    cc.destroy();
    if (fastmem_window.base)
        platform::free_window(fastmem_window);
    else if (ram)
        platform::free_ram(ram, ram_size + RAM_TAIL_SLACK);
    ram = nullptr;
}

void Executor::load_guest(uint32_t pa, const void* src, size_t size) {
    assert(pa + size <= ram_size);
    // If loading into a write-protected code page, temporarily unprotect.
    uint32_t page_start = pa & GUEST_PAGE_MASK;
    uint32_t page_end   = (pa + (uint32_t)size + GUEST_PAGE_SIZE - 1) & GUEST_PAGE_MASK;
    for (uint32_t p = page_start; p < page_end; p += GUEST_PAGE_SIZE) {
        if (is_code_page(p))
            code_page_written(p);
    }
    memcpy(ram + pa, src, size);
}

// ---------------------------------------------------------------------------
// SMC page protection — mark code pages read-only, invalidate on write.
// ---------------------------------------------------------------------------

// Call fn(host_page) for every host mapping of RAM page `page`: the RAM
// view itself and any alias views in the fastmem window.
template <class Fn>
static void for_each_view(const Executor& exec, uint32_t page, Fn fn) {
    const platform::AliasedWindow& w = exec.fastmem_window;
    if (!w.base) { fn(exec.ram + page); return; }
    for (int i = 0; i < w.range_count; ++i) {
        const platform::WindowRange& r = w.ranges[i];
        if (r.view && page >= r.backing_offset && page - r.backing_offset < r.length)
            fn(static_cast<uint8_t*>(w.base) + r.offset + (page - r.backing_offset));
    }
}

uint32_t Executor::ram_pa_of_window_offset(uint64_t offset) const {
    const platform::AliasedWindow& w = fastmem_window;
    if (!w.base) return offset < ram_size ? uint32_t(offset) : ~0u;
    for (int i = 0; i < w.range_count; ++i) {
        const platform::WindowRange& r = w.ranges[i];
        if (r.view && offset >= r.offset && offset - r.offset < r.length)
            return uint32_t(r.backing_offset + (offset - r.offset));
    }
    return ~0u;
}

void Executor::protect_code_page(uint32_t pa) {
    uint32_t page = pa & GUEST_PAGE_MASK;
    if (is_code_page(page)) return; // already protected
    set_code_page(page);
    for_each_view(*this, page, [](uint8_t* p) {
        platform::protect_pages(p, GUEST_PAGE_SIZE, /*writable=*/false);
    });
}

void Executor::invalidate_code_page(uint32_t pa) {
    uint32_t page = pa & GUEST_PAGE_MASK;
    if (!is_code_page(page)) return;
    clear_code_page(page);
    // Make the page writable again, in every view.
    for_each_view(*this, page, [](uint8_t* p) {
        platform::protect_pages(p, GUEST_PAGE_SIZE, /*writable=*/true);
    });
    // Invalidate the traces with code on this physical page, whatever
    // virtual address they run at, and every jump into them.
    std::vector<uint32_t> gone;
    if ((page >> 12) < page_traces_.size()) {
        auto& list = page_traces_[page >> 12];
        for (Trace* t : list) {
            if (!t->valid) continue;
            // Its own outbound links too: the trace may still be running
            // (a store into its own page) and must not jump on.
            for (int j = 0; j < t->num_links; ++j) {
                auto& lk = t->links[j];
                if (lk.linked) {
                    int32_t zero = 0;
                    memcpy(lk.jmp_rel32, &zero, 4);
                    lk.linked = false;
                }
            }
            t->valid = false;
            gone.push_back(t->guest_eip);
        }
        list.clear();
    }
    if (!gone.empty()) {
        unlink_targets(gone);
        ibtc_clear();
    }
}

namespace {
thread_local const Executor* tl_cpu_executor = nullptr;  // the Executor this thread runs
}

bool Executor::on_cpu_thread() const { return tl_cpu_executor == this; }

void Executor::code_page_written(uint32_t pa) {
    const uint32_t page = pa & GUEST_PAGE_MASK;
    if (on_cpu_thread() || running_.load(std::memory_order_acquire) == 0) {
        invalidate_code_page(page);
        return;
    }
    std::lock_guard<std::mutex> lock(pending_mutex_);
    if (!is_code_page(page)) return;
    for_each_view(*this, page, [](uint8_t* p) {
        platform::protect_pages(p, GUEST_PAGE_SIZE, /*writable=*/true);
    });
    pending_pages_.push_back(page);
    pending_code_writes_.store(true, std::memory_order_release);
}

bool Executor::process_pending_code_writes() {
    std::vector<uint32_t> pages;
    {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        pages.swap(pending_pages_);
        pending_code_writes_.store(false, std::memory_order_relaxed);
    }
    for (uint32_t page : pages) invalidate_code_page(page);
    if (!translation_reset_requested_) return false;
    translation_reset_requested_ = false;
    xlog::print(xlog::Level::warning, "[exec] thunk slab full, dropping all translations\n");
    reset_translations();
    return true;
}

void Executor::register_trace_code(Trace* t, uint32_t code_pa) {
    t->code_pa = code_pa;
    auto add = [&](uint32_t pa) {
        if (pa >= ram_size || (pa >> 12) >= page_traces_.size()) return;
        page_traces_[pa >> 12].push_back(t);
        protect_code_page(pa);
    };
    add(code_pa);
    // The last instruction may continue on the next page.
    if ((code_pa & 0xFFF) + t->guest_len > GUEST_PAGE_SIZE) {
        const uint32_t next_va = (t->guest_eip | 0xFFF) + 1;
        const uint32_t next_pa = paging_enabled() ? translate_va(next_va, false)
                                                  : (code_pa | 0xFFF) + 1;
        if (next_pa != ~0u) add(next_pa);
    }
}

// An entry matches only an EIP whose low bits equal its index; these never do.
void Executor::ibtc_clear() {
    for (uint32_t i = 0; i < ibtc_.size(); ++i)
        ibtc_[i] = { (i + 1) & (GuestContext::IBTC_SIZE - 1) ? i + 1 : GuestContext::IBTC_SIZE, 0, nullptr };
}

void Executor::add_hook(uint32_t eip) {
    hooks_.insert(eip);
    reset_translations();  // code may already continue into it
}

bool Executor::remove_hook(uint32_t eip) {
    if (!hooks_.erase(eip)) return false;
    reset_translations();
    return true;
}

void Executor::reset_translations() {
    ibtc_clear();
    tcache.clear();
    cc.reset();
    arena.reset();
    for (auto& list : page_traces_) list.clear();
}

void Executor::unlink_all() {
    ibtc_clear();
    for (size_t i = 0; i < arena.used; ++i) {
        Trace& t = arena.pool[i];
        for (int j = 0; j < t.num_links; ++j) {
            auto& lk = t.links[j];
            if (lk.linked) {
                int32_t zero = 0;
                memcpy(lk.jmp_rel32, &zero, 4);
                lk.linked = false;
            }
        }
    }
}

void Executor::unlink_virtual_page(uint32_t va) {
    const uint32_t l1 = (va >> 12) & TraceCache::L1_MASK;
    auto* pt = tcache.page_map[l1];
    if (!pt) return;
    std::vector<uint32_t> eips;
    for (Trace* t : pt->slots)
        if (t && t->valid && (t->guest_eip >> 12) == (va >> 12)) eips.push_back(t->guest_eip);
    if (!eips.empty()) {
        unlink_targets(eips);
        ibtc_clear();
    }
}

bool Executor::mapping_current(const Trace* t) const {
    if (!paging_enabled()) return true;
    const uint32_t vpn = t->guest_eip >> 12;
    const auto& te = tlb.read_tlb[vpn & SoftTlb::MASK];
    return te.tag == vpn && te.pa_page == (t->code_pa & GUEST_PAGE_MASK);
}

void Executor::exit_after_current_insn(Trace* t, const uint8_t* rip) {
    if (!t->insn_map || rip < t->host_code) return;
    const uint32_t off = uint32_t(rip - t->host_code);
    uint32_t i = 0;  // index of the first instruction starting after rip
    while (i < t->num_insns && (t->insn_map[i] & 0xFFFF) <= off) ++i;
    if (i == 0 || i >= t->num_insns) return;  // the trace ends after this one anyway
    const uint32_t next_eip = t->guest_eip + (t->insn_map[i] >> 16);
    uint8_t* next_host = t->host_code + (t->insn_map[i] & 0xFFFF);

    // Stub: MOV dword [R13 + next_eip], imm32; JMP exception_exit
    // (which saves the guest registers and returns to the run loop).
    uint8_t* stub = cc.alloc_thunk(16);
    if (!stub) return;
    Emitter s(stub, 16);
    x64::mov_imm32(s, x64::mem(x64::R13, CTX_NEXT_EIP), next_eip);
    s.emit8(0xE9);
    Emitter::patch_rel32(s.reserve_rel32(), stubs.exception_exit);
    // The rest of the trace is dead: overwrite the next instruction.
    next_host[0] = 0xE9;
    Emitter::patch_rel32(next_host + 1, stub);
}

// ---------------------------------------------------------------------------
// Block linking helpers.
// ---------------------------------------------------------------------------

// Try to patch each unlinked exit of `t` to its target trace if present
// in the trace cache (and still mapped at that address).  Backward edges are
// only linked through budget-checked slots, so loops still return to the
// run loop for interrupts and device ticks.
void Executor::try_link_trace(Trace* t) {
    for (int i = 0; i < t->num_links; ++i) {
        auto& lk = t->links[i];
        if (lk.linked) continue;

        // Backward edges (loops) may only be linked through a budget-checked
        // slot, which still returns to the run loop after ctx.link_budget
        // iterations (interrupts, ticks, exit requests).
        if (lk.target_eip <= t->guest_eip && !lk.budgeted) continue;

        Trace* target = tcache.lookup(lk.target_eip);
        if (!target || !target->valid || !mapping_current(target)) continue;
        if (is_hooked(lk.target_eip)) continue;

        // Patch the JMP rel32 to jump directly to the target's host_code.
        Emitter::patch_rel32(lk.jmp_rel32, target->host_code);
        lk.linked = true;
    }
}

// Before invalidating a trace, unlink every trace that has a JMP patched
// into this trace's host_code.  We scan all traces in the arena — this is
// rare (only on SMC) so the O(N) scan is acceptable.
void Executor::unlink_targets(const std::vector<uint32_t>& eips) {
    for (size_t i = 0; i < arena.used; ++i) {
        Trace& src = arena.pool[i];
        if (!src.valid) continue;
        for (int j = 0; j < src.num_links; ++j) {
            auto& lk = src.links[j];
            if (!lk.linked) continue;
            for (uint32_t eip : eips) {
                if (lk.target_eip != eip) continue;
                // Reset JMP rel32 to 0: fall through to the exit stub.
                int32_t zero = 0;
                memcpy(lk.jmp_rel32, &zero, 4);
                lk.linked = false;
                break;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// I/O port dispatch
// ---------------------------------------------------------------------------

bool Executor::register_io_range(uint16_t first, uint32_t count, IoReadFn read,
                                 IoWriteFn write, void* user) {
    io_ports.push_back({ first, count, read, write, user });
    return true;
}

bool Executor::unregister_io(uint16_t first) {
    for (size_t i = 0; i < io_ports.size(); ++i) {
        if (io_ports[i].first == first) {
            io_ports.erase(io_ports.begin() + i);
            return true;
        }
    }
    return false;
}

void Executor::flush_translations() {
    for (uint32_t page = 0; page < ram_size; page += GUEST_PAGE_SIZE)
        if (is_code_page(page)) invalidate_code_page(page);
    tlb.flush();
    reset_translations();
}

uint32_t Executor::io_read(uint16_t port, unsigned size) {
    for (const IoPortEntry& e : io_ports) {
        if (uint32_t(port - e.first) < e.count && e.read)
            return e.read(port, size, e.user);
    }
    xlog::print(xlog::Level::warning, "[io] unhandled read  port=%04X size=%u\n", port, size);
    return 0xFFFFFFFFu;
}

void Executor::io_write(uint16_t port, uint32_t val, unsigned size) {
    for (const IoPortEntry& e : io_ports) {
        if (uint32_t(port - e.first) < e.count && e.write) {
            e.write(port, val, size, e.user);
            return;
        }
    }
    xlog::print(xlog::Level::warning, "[io] unhandled write port=%04X val=%08X size=%u\n",
            port, val, size);
}

// ---------------------------------------------------------------------------
// Interrupt / exception delivery through the IDT.
//
// Reads the gate descriptor from the guest IDT, pushes an interrupt frame
// (EFLAGS, CS, EIP, and optionally an error code) onto the guest stack,
// clears IF for interrupt gates, and sets ctx.eip to the handler.
//
// Gate descriptor layout (32-bit protected mode, 8 bytes):
//   [0..1]  offset bits 0-15
//   [2..3]  segment selector
//   [4]     reserved (0)
//   [5]     type & attributes: P(1) DPL(2) 0(1) gate_type(4)
//           gate_type: 0xE = 32-bit interrupt gate (clears IF)
//                      0xF = 32-bit trap gate (leaves IF unchanged)
//   [6..7]  offset bits 16-31
// ---------------------------------------------------------------------------

void Executor::deliver_interrupt(uint8_t vector, uint32_t return_eip,
                                  bool has_error, uint32_t error_code) {
    uint32_t idt_offset = (uint32_t)vector * 8;
    if (idt_offset + 7 > ctx.idtr_limit) {
        xlog::print(xlog::Level::error, "[exec] IDT vector %u exceeds limit (%u) at EIP=0x%08X\n",
                vector, ctx.idtr_limit, return_eip);
        ctx.halted = true;
        return;
    }

    uint32_t desc_addr = ctx.idtr_base + idt_offset;
    uint32_t desc_pa = desc_addr;
    if (paging_enabled()) {
        desc_pa = translate_va(desc_addr, false);
        if (desc_pa == ~0u) {
            // Diagnostic: dump PDE for the failing VA.
            uint32_t pdi = (desc_addr >> 22) & 0x3FF;
            uint32_t pde_pa = (ctx.cr3 & 0xFFFFF000u) + pdi * 4;
            uint32_t pde = 0;
            if (in_ram(pde_pa, 4))
                memcpy(&pde, ram + pde_pa, 4);
            xlog::print(xlog::Level::error, "[exec] IDT descriptor VA %08X page fault (vector=%u CR2=%08X CR3=%08X PDE[%03X]=%08X)\n",
                    desc_addr, vector, ctx.cr2, ctx.cr3, pdi, pde);
            ctx.halted = true;
            return;
        }
    }
    if (!in_ram(desc_pa, 8)) {
        xlog::print(xlog::Level::error, "[exec] IDT descriptor PA %08X out of range\n", desc_pa);
        ctx.halted = true;
        return;
    }

    // Parse gate descriptor.
    uint16_t offset_lo, selector, offset_hi;
    uint8_t  type_attr;
    memcpy(&offset_lo, ram + desc_pa + 0, 2);
    memcpy(&selector,  ram + desc_pa + 2, 2);
    memcpy(&type_attr, ram + desc_pa + 5, 1);
    memcpy(&offset_hi, ram + desc_pa + 6, 2);

    if (!(type_attr & 0x80)) {
        xlog::print(xlog::Level::error, "[exec] IDT vector %u not present (type_attr=0x%02X desc_pa=0x%08X return_eip=0x%08X current_eip=0x%08X)\n",
                vector, type_attr, desc_pa, return_eip, ctx.eip);
        // Dump 8 bytes of the IDT entry
        uint8_t idt_bytes[8];
        memcpy(idt_bytes, ram + desc_pa, 8);
        xlog::print(xlog::Level::error, "[exec] IDT[%u] bytes: %02X %02X %02X %02X %02X %02X %02X %02X\n",
                vector, idt_bytes[0], idt_bytes[1], idt_bytes[2], idt_bytes[3],
                idt_bytes[4], idt_bytes[5], idt_bytes[6], idt_bytes[7]);
        ctx.halted = true;
        return;
    }

    uint32_t handler = ((uint32_t)offset_hi << 16) | offset_lo;

    // Push interrupt frame: EFLAGS, CS, EIP (and optionally error code).
    // Merge virtual_if into the saved EFLAGS so IRETD can restore it.
    uint32_t saved_eflags = (ctx.eflags & ~0x200u)
                          | (ctx.virtual_if ? 0x200u : 0u)
                          | 0x02u;  // bit 1 always set
    uint32_t esp = ctx.gp[GP_ESP];

    // Stack bounds check: if ESP is too low to push the interrupt frame
    // (12-16 bytes), halt to prevent infinite fault loops.
    // When paging is enabled, ESP is a VA — only check for near-zero wrap.
    uint32_t frame_size = has_error ? 16 : 12;
    if (esp < frame_size || (!paging_enabled() && esp > ram_size)) {
        xlog::print(xlog::Level::error, "[exec] stack overflow delivering vector %u (ESP=0x%08X)\n",
                vector, esp);
        ctx.halted = true;
        return;
    }

    auto push32 = [&](uint32_t val) {
        esp -= 4;
        uint32_t pa = esp;
        if (paging_enabled()) {
            pa = translate_va(esp, true);
            if (pa == ~0u) return; // page fault during push
        }
        if (pa < ram_size) memcpy(ram + pa, &val, 4);
    };

    push32(saved_eflags);
    push32((uint32_t)selector);
    push32(return_eip);

    if (has_error) {
        push32(error_code);
    }

    ctx.gp[GP_ESP] = esp;

    // Clear IF for interrupt gates (type nibble == 0xE); trap gates (0xF) leave IF.
    if ((type_attr & 0x0F) == 0x0E) {
        ctx.virtual_if = false;
    }

    ctx.eip = handler;
}

// ---------------------------------------------------------------------------
// VA â†’ PA page-table walk (32-bit non-PAE, 4 KB pages).
//
// Page directory: 1024 Ã— 4-byte entries at PA = CR3 & ~0xFFF.
//   PDE[31:12] = page table PA base
//   PDE[7]     = PS (page size): 1 = 4 MB page (direct map), 0 = 4 KB page table
//   PDE[0]     = P (present)
//
// Page table (if PS=0): 1024 Ã— 4-byte entries.
//   PTE[31:12] = physical page base
//   PTE[1]     = R/W (0 = read-only)
//   PTE[0]     = P (present)
//
// Returns PA on success, ~0u on fault.
// On fault: sets CR2 = faulting VA.  The caller should deliver #PF (vector 14)
// with an appropriate error code.
// ---------------------------------------------------------------------------

uint32_t Executor::translate_va(uint32_t va, bool is_write) {
    // Software TLB lookup.
    uint32_t vpn = va >> 12;
    uint32_t tlb_idx = vpn & SoftTlb::MASK;
    auto& te = is_write ? tlb.write_tlb[tlb_idx] : tlb.read_tlb[tlb_idx];
    if (te.tag == vpn)
        return te.pa_page | (va & 0xFFF);

    uint32_t pdir_pa = alias_pa(ctx, ctx.cr3 & GUEST_PAGE_MASK);
    uint32_t pdi     = (va >> 22) & 0x3FF;
    uint32_t pti     = (va >> 12) & 0x3FF;

    // Read PDE
    uint32_t pde_pa = pdir_pa + pdi * 4;
    if (!in_ram(pde_pa, 4)) goto fault_np;
    uint32_t pde;
    memcpy(&pde, ram + pde_pa, 4);

    if (!(pde & PTE_PRESENT)) goto fault_np;

    // 4 MB page (PS=1)?
    if (pde & PDE_PS) {
        uint32_t pa = alias_pa(ctx, (pde & PDE_4MB_BASE) | (va & PDE_4MB_OFF));
        if (is_write && !(pde & PTE_RW)) goto fault_prot;
        if (!(pde & PTE_ACCESSED) || (is_write && !(pde & PTE_DIRTY))) {
            pde |= PTE_ACCESSED;
            if (is_write) pde |= PTE_DIRTY;
            memcpy(ram + pde_pa, &pde, 4);
        }
        // TLB fill (also populate read TLB on write hits for future reads).
        te.tag = vpn;  te.pa_page = pa & GUEST_PAGE_MASK;
        if (is_write) { tlb.read_tlb[tlb_idx].tag = vpn; tlb.read_tlb[tlb_idx].pa_page = pa & GUEST_PAGE_MASK; }
        return pa;
    }

    // 4 KB page table
    {
        uint32_t pt_pa = alias_pa(ctx, (pde & GUEST_PAGE_MASK)) + pti * 4;
        if (!in_ram(pt_pa, 4)) goto fault_np;
        uint32_t pte;
        memcpy(&pte, ram + pt_pa, 4);

        if (!(pte & PTE_PRESENT)) goto fault_np;
        if (is_write && !(pte & PTE_RW)) goto fault_prot;

        uint32_t pa = alias_pa(ctx, (pte & GUEST_PAGE_MASK) | (va & 0xFFF));

        bool need_pde_update = !(pde & PTE_ACCESSED);
        bool need_pte_update = !(pte & PTE_ACCESSED) || (is_write && !(pte & PTE_DIRTY));
        if (need_pde_update) {
            pde |= PTE_ACCESSED;
            memcpy(ram + pde_pa, &pde, 4);
        }
        if (need_pte_update) {
            pte |= PTE_ACCESSED;
            if (is_write) pte |= PTE_DIRTY;
            memcpy(ram + pt_pa, &pte, 4);
        }

        // TLB fill.
        te.tag = vpn;  te.pa_page = pa & GUEST_PAGE_MASK;
        if (is_write) { tlb.read_tlb[tlb_idx].tag = vpn; tlb.read_tlb[tlb_idx].pa_page = pa & GUEST_PAGE_MASK; }
        return pa;
    }

fault_prot:
    ctx.cr2 = va;
    ctx.pf_error_code = 1u | (is_write ? 2u : 0u);  // P=1 (present), W/R, U/S=0
    return ~0u;

fault_np:
    ctx.cr2 = va;
    ctx.pf_error_code = (is_write ? 2u : 0u);  // P=0 (not present), W/R, U/S=0
    return ~0u;
}

// ---------------------------------------------------------------------------
// Block memory read: copy 'size' bytes from guest VA to host buffer.
// Handles paging translation and page boundary crossings.
// Returns false if any page translation faults.
// ---------------------------------------------------------------------------

bool Executor::read_guest_block(uint32_t va, uint32_t size, void* buf) {
    auto* dst = static_cast<uint8_t*>(buf);
    while (size > 0) {
        uint32_t pa;
        if (paging_enabled()) {
            pa = translate_va(va, /*is_write=*/false);
            if (pa == ~0u) return false;
        } else {
            pa = unpaged_alias(ctx, va);
        }
        if (pa >= ram_size) return false;

        uint32_t page_remain = GUEST_PAGE_SIZE - (pa & (GUEST_PAGE_SIZE - 1));
        uint32_t chunk = (size < page_remain) ? size : page_remain;
        memcpy(dst, ram + pa, chunk);
        dst  += chunk;
        va   += chunk;
        size -= chunk;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Block memory write: copy 'size' bytes from host buffer to guest VA.
// Handles paging translation and page boundary crossings.
// Returns false if any page translation faults.
// ---------------------------------------------------------------------------

bool Executor::write_guest_block(uint32_t va, uint32_t size, const void* buf) {
    auto* src = static_cast<const uint8_t*>(buf);
    while (size > 0) {
        uint32_t pa;
        if (paging_enabled()) {
            pa = translate_va(va, /*is_write=*/true);
            if (pa == ~0u) return false;
        } else {
            pa = unpaged_alias(ctx, va);
        }
        if (pa >= ram_size) return false;

        uint32_t page_remain = GUEST_PAGE_SIZE - (pa & (GUEST_PAGE_SIZE - 1));
        uint32_t chunk = (size < page_remain) ? size : page_remain;
        memcpy(ram + pa, src, chunk);
        src  += chunk;
        va   += chunk;
        size -= chunk;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Real-mode boot stub interpreter.
//
// The x86 reset vector (0xFFFFFFF0) executes in 16-bit real mode.  The Xbox
// BIOS prologue is a small sequence: JMP, LGDT, LIDT, MOV CR0 (PE=1), far JMP
// to 32-bit protected mode.  Rather than implementing a full 16-bit decoder,
// we interpret just enough instructions to reach the far JMP, then switch to
// the JIT for 32-bit protected mode execution.
//
// Supports: JMP rel8, LGDT/LIDT, MOV EAX,CR0, OR AL,imm8, MOV CR0,EAX,
//           JMP ptr16:32, NOP, CLI, CLD.
// ---------------------------------------------------------------------------
bool Executor::interpret_real_mode_boot() {
    // Real mode after reset: CS base = 0xFFFF0000, flat physical addressing.
    uint32_t cs_base = 0xFFFF0000u;
    uint32_t eip = 0xFFF0u;  // CS:IP = F000:FFF0 â†’ PA 0xFFFFFFF0

    auto fetch_byte = [&](uint32_t pa) -> uint8_t {
        if (pa < ram_size) return ram[pa];
        if (ctx.mmio) return (uint8_t)ctx.mmio->read(pa, 1);
        return 0xCC;
    };
    auto fetch_word = [&](uint32_t pa) -> uint16_t {
        uint8_t lo = fetch_byte(pa), hi = fetch_byte(pa + 1);
        return (uint16_t)((hi << 8) | lo);
    };
    auto fetch_dword = [&](uint32_t pa) -> uint32_t {
        uint16_t lo = fetch_word(pa), hi = fetch_word(pa + 2);
        return ((uint32_t)hi << 16) | lo;
    };

    for (int step = 0; step < 100; ++step) {
        uint32_t pa = cs_base + eip;
        uint8_t b0 = fetch_byte(pa);

        // Check for prefixes.
        bool has_66 = false;
        bool has_seg = false;
        uint32_t seg_base = cs_base;
        int prefix_len = 0;

        while (b0 == 0x66 || b0 == 0x2E || b0 == 0x90 || b0 == 0xFC || b0 == 0xFA) {
            if (b0 == 0x66) has_66 = true;
            else if (b0 == 0x2E) { has_seg = true; seg_base = cs_base; }
            else if (b0 == 0x90) { eip++; pa = cs_base + eip; b0 = fetch_byte(pa); continue; } // NOP
            else if (b0 == 0xFC) { /* CLD — ignored, DF already 0 */ }
            else if (b0 == 0xFA) { ctx.virtual_if = false; } // CLI
            prefix_len++;
            b0 = fetch_byte(pa + prefix_len);
        }
        pa += prefix_len;
        eip += prefix_len;

        // JMP rel8
        if (b0 == 0xEB) {
            int8_t rel = (int8_t)fetch_byte(pa + 1);
            eip += 2 + rel;
            continue;
        }

        // 0F group (LGDT, LIDT, MOV CR)
        if (b0 == 0x0F) {
            uint8_t b1 = fetch_byte(pa + 1);

            // LGDT/LIDT: 0F 01 /2 or 0F 01 /3, mod=00, rm=6 â†’ [disp16]
            if (b1 == 0x01) {
                uint8_t modrm = fetch_byte(pa + 2);
                uint8_t reg = (modrm >> 3) & 7;
                // mod=00, rm=6 â†’ [disp16] in 16-bit addressing
                uint16_t disp = fetch_word(pa + 3);
                uint32_t desc_pa = (has_seg ? seg_base : cs_base) + disp;

                // Load 6-byte pseudo-descriptor: 2-byte limit, 4-byte base
                // (with 66 prefix, base is 32-bit; without, only 24-bit)
                uint16_t limit = fetch_word(desc_pa);
                uint32_t base;
                if (has_66)
                    base = fetch_dword(desc_pa + 2);
                else
                    base = fetch_word(desc_pa + 2) | ((uint32_t)fetch_byte(desc_pa + 4) << 16);

                if (reg == 2) { // LGDT
                    ctx.gdtr_base = base;
                    ctx.gdtr_limit = limit;
                } else if (reg == 3) { // LIDT
                    ctx.idtr_base = base;
                    ctx.idtr_limit = limit;
                }
                eip += 5; // 0F 01 modrm disp16
                continue;
            }

            // MOV r32, CR0: 0F 20 C0 (ModRM = 11 000 000 â†’ CR0 â†’ EAX)
            if (b1 == 0x20) {
                uint8_t modrm = fetch_byte(pa + 2);
                uint8_t rm = modrm & 7;
                ctx.gp[rm] = ctx.cr0;
                eip += 3;
                continue;
            }

            // MOV CR0, r32: 0F 22 C0
            if (b1 == 0x22) {
                uint8_t modrm = fetch_byte(pa + 2);
                uint8_t rm = modrm & 7;
                ctx.cr0 = ctx.gp[rm];
                eip += 3;
                // If PE is now set, next instruction should be a far JMP.
                continue;
            }
            // Unknown 0F instruction in boot stub.
            xlog::print(xlog::Level::info, "[boot16] unhandled 0F %02X at PA %08X\n", b1, pa);
            return false;
        }

        // OR AL, imm8
        if (b0 == 0x0C) {
            uint8_t imm = fetch_byte(pa + 1);
            ctx.gp[GP_EAX] = (ctx.gp[GP_EAX] & ~0xFF) | ((ctx.gp[GP_EAX] & 0xFF) | imm);
            eip += 2;
            continue;
        }

        // Far JMP: EA offset selector (16-bit: offset16 sel16; with 66: offset32 sel16)
        if (b0 == 0xEA) {
            uint32_t target;
            uint16_t sel;
            if (has_66) {
                target = fetch_dword(pa + 1);
                sel = fetch_word(pa + 5);
            } else {
                target = fetch_word(pa + 1);
                sel = fetch_word(pa + 3);
            }
            // Switch to protected mode: set EIP, we're done with real mode.
            ctx.eip = target;
            ctx.cr0 |= 1; // ensure PE=1
            xlog::print(xlog::Level::info, "[boot16] Far JMP to %04X:%08X - entering protected mode\n", sel, target);
            return true;
        }

        // XOR EAX, EAX (33 C0) — might appear in some boot stubs
        if (b0 == 0x33) {
            uint8_t modrm = fetch_byte(pa + 1);
            if (modrm == 0xC0) {
                ctx.gp[GP_EAX] = 0;
                eip += 2;
                continue;
            }
        }

        xlog::print(xlog::Level::info, "[boot16] unhandled opcode %02X at PA %08X (eip=%04X)\n",
                b0, pa, eip);
        return false;
    }

    xlog::print(xlog::Level::info, "[boot16] exceeded step limit\n");
    return false;
}

// ---------------------------------------------------------------------------
// Run loop
// ---------------------------------------------------------------------------

void Executor::log_guest_state(xlog::Level level, const char* what) {
    if (!xlog::enabled(level)) return;
    const GuestContext& c = ctx;
    xlog::print(level, "[exec] %s at EIP=%08X\n", what, c.eip);
    xlog::print(level, "[exec]   EAX=%08X ECX=%08X EDX=%08X EBX=%08X\n",
                c.gp[GP_EAX], c.gp[GP_ECX], c.gp[GP_EDX], c.gp[GP_EBX]);
    xlog::print(level, "[exec]   ESP=%08X EBP=%08X ESI=%08X EDI=%08X EFLAGS=%08X\n",
                c.gp[GP_ESP], c.gp[GP_EBP], c.gp[GP_ESI], c.gp[GP_EDI], c.eflags);
    xlog::print(level, "[exec]   CR0=%08X CR3=%08X IDTR=%08X/%04X\n",
                c.cr0, c.cr3, c.idtr_base, c.idtr_limit);
    auto phys = [&](uint32_t va) { return paging_enabled() ? translate_va(va, false) : va; };
    const uint32_t code = phys(c.eip);
    if (code != ~0u && in_ram(code, 16)) {
        xlog::print(level, "[exec]   code:");
        for (int i = 0; i < 16; ++i) xlog::print(level, " %02X", ram[code + i]);
        xlog::print(level, "\n");
    }
    const uint32_t stack = phys(c.gp[GP_ESP]);
    if (stack != ~0u && in_ram(stack, 32)) {
        xlog::print(level, "[exec]   stack:");
        for (int i = 0; i < 8; ++i) {
            uint32_t v;
            memcpy(&v, ram + stack + i * 4, 4);
            xlog::print(level, " %08X", v);
        }
        xlog::print(level, "\n");
    }
    xlog::print(level, "[exec]   recent traces (oldest first):\n");
    for (size_t i = 0; i < history_.size(); ++i) {
        const HistoryEntry& h = history_[(history_pos_ + i) % history_.size()];
        if (h.eip == 0 && h.esp == 0) continue;
        xlog::print(level, "[exec]     EIP=%08X ESP=%08X EBP=%08X\n", h.eip, h.esp, h.ebp);
    }
}

// Which memory accesses the instructions in [code, code + len) make
// (explicit or implicit operands; LEA and NOP-style operands do not count).
// The spin heuristics only fast-forward loops that do not store (a loop that
// stores is doing work), and set a counter register only in loops that do
// not touch memory at all (a loop that reads, like strlen, exits on what it
// reads).  Undecodable code counts as both.
struct MemoryUse { bool reads = false, writes = false; };
static MemoryUse code_memory_use(const uint8_t* code, uint32_t len) {
    ZydisDecoder dec;
    ZydisDecoderInit(&dec, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    MemoryUse use;
    for (uint32_t off = 0; off < len;) {
        ZydisDecodedInstruction insn;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec, code + off, len - off, &insn, ops)))
            return { true, true };
        for (int i = 0; i < insn.operand_count; ++i) {
            if (ops[i].type != ZYDIS_OPERAND_TYPE_MEMORY || ops[i].mem.type != ZYDIS_MEMOP_TYPE_MEM)
                continue;
            if (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_READ)  use.reads = true;
            if (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) use.writes = true;
        }
        off += insn.length;
    }
    return use;
}

// The guest's x87/SSE state is loaded for the whole outermost run(): the
// host state is saved, the guest image loaded and the host MXCSR restored
// (dispatch_trace switches MXCSR and XMM0-7 per trace).  On the way out the
// guest's x87 part goes back into its image (MXCSR and XMM0-7 are already
// there) and the host state is restored.  Between traces the run loop and
// device callbacks therefore see the guest's x87 registers: compiled x86-64
// code does not use x87 (no long double here).
struct FpuScope {
    Executor& x;
    bool outer;
    explicit FpuScope(Executor& e) : x(e), outer(e.fpu_depth_++ == 0) {
        if (!outer) return;
        fx_save(x.ctx.host_fpu);
        fx_restore(x.ctx.guest_fpu);
        uint32_t host_mxcsr;
        std::memcpy(&host_mxcsr, x.ctx.host_fpu + 24, 4);
        set_mxcsr(host_mxcsr);
    }
    ~FpuScope() {
        --x.fpu_depth_;
        if (!outer) return;
        alignas(16) uint8_t now[512];
        fx_save(now);
        std::memcpy(x.ctx.guest_fpu, now, 24);              // FCW..FDS
        std::memcpy(x.ctx.guest_fpu + 32, now + 32, 128);    // ST0-ST7
        fx_restore(x.ctx.host_fpu);
    }
    static void fx_save(uint8_t* p) {
#if defined(_MSC_VER)
        _fxsave(p);   // the 32-bit image layout, like the guest's
#else
        __asm__ volatile("fxsave %0" : "=m"(*reinterpret_cast<uint8_t(*)[512]>(p)));
#endif
    }
    static void fx_restore(const uint8_t* p) {
#if defined(_MSC_VER)
        _fxrstor(p);
#else
        __asm__ volatile("fxrstor %0" : : "m"(*reinterpret_cast<const uint8_t(*)[512]>(p)));
#endif
    }
    static void set_mxcsr(uint32_t v) {
#if defined(_MSC_VER)
        _mm_setcsr(v);
#else
        __asm__ volatile("ldmxcsr %0" : : "m"(v));
#endif
    }
};

// Marks the calling thread as this executor's CPU thread for run().
struct CpuThreadScope {
    Executor& x;
    const Executor* outer;
    explicit CpuThreadScope(Executor& e) : x(e), outer(tl_cpu_executor) {
        tl_cpu_executor = &e;
        e.running_.fetch_add(1, std::memory_order_acq_rel);
    }
    ~CpuThreadScope() {
        x.running_.fetch_sub(1, std::memory_order_acq_rel);
        tl_cpu_executor = outer;
    }
};

RunExit Executor::run(uint32_t entry_eip, uint64_t max_steps) {
    CpuThreadScope cpu_thread(*this);
    FpuScope fpu(*this);
    ctx.eip    = entry_eip;
    ctx.halted = false;

    uint64_t steps = 0;
    Trace* prev_trace = nullptr;

    // Spin-loop detection: if the same trace is executed many times in a row,
    // scan for CMP immediate and fast-forward the counter register.
    uint32_t spin_eip    = 0;
    uint32_t spin_count  = 0;
    uint32_t stale_eip   = 0;   // tracks repeated spin triggers at same addr
    uint32_t stale_count = 0;
    static constexpr uint32_t SPIN_THRESHOLD = 16;

    RunExit result = RunExit::halted;
    bool yield_pending = false;  // set by the HLE spin heuristics below
    while (!ctx.halted) {
        if (yield_pending) {
            result = RunExit::yielded;
            break;
        }
        if (max_steps && steps >= max_steps) {
            result = RunExit::step_limit;
            break;
        }
        // Code pages written by other threads, or a full thunk slab.
        if (pending_code_writes_.load(std::memory_order_acquire) && process_pending_code_writes())
            prev_trace = nullptr;
        if (exit_requested_.exchange(false, std::memory_order_relaxed)) {
            result = RunExit::exit_requested;
            break;
        }
        // Deliver pending hardware IRQs at trace boundaries.
        bool has_irq = irq_check ? irq_check(irq_user) : (pending_irq != 0);
        if (has_irq && ctx.virtual_if) {
            uint8_t vector;
            if (irq_ack) {
                vector = irq_ack(irq_user);
            } else {
                // Legacy: simple bitmap, vectors 0x20+.
                unsigned irq = 0;
                uint32_t bits = pending_irq;
                while (!(bits & 1)) { bits >>= 1; ++irq; }
                pending_irq &= ~(1u << irq);
                vector = uint8_t(0x20 + irq);
            }

            deliver_interrupt(vector, ctx.eip);
            prev_trace = nullptr; // chain broken by interrupt
        }

        uint32_t eip = ctx.eip;

        if (eip == stop_at_eip) {
            result = RunExit::exit_requested;
            break;
        }
        if (is_hooked(eip)) {
            if (hook_bypass_ == eip) {
                hook_bypass_ = ~0u;  // trampoline: run the guest code this once
            } else if (on_hook) {
                prev_trace = nullptr;
                on_hook(*this, eip, hook_user);
                ++steps;
                continue;
            }
        }

        record_history(eip);

        // Xbox HLE: EIP outside guest RAM and below the flash/device range
        // (0xF0000000+) is a bad jump.
        if (xbox && hle_handler && unpaged_alias(ctx, eip) >= ram_size && eip < 0xF0000000u) {
            log_guest_state(xlog::Level::error, "bad jump outside guest RAM");
            ctx.halted = true;
            break;
        }

        // When paging is enabled, translate EIP (VA) to PA for code fetch.
        // The trace cache keys on the guest VA (ctx.eip).
        uint32_t code_pa = unpaged_alias(ctx, eip);
        if (paging_enabled()) {
            code_pa = translate_va(eip, /*is_write=*/false);
            if (code_pa == ~0u) {
                // #PF on instruction fetch: deliver page fault (vector 14).
                // Error code: P and W/R bits set by translate_va, plus
                // bit 4 (instruction fetch).
                deliver_interrupt(14, eip, /*has_error=*/true,
                                  ctx.pf_error_code | 0x10u);
                prev_trace = nullptr;
                ++steps;  // count toward budget to prevent infinite PF loops
                continue;
            }
        }

        // Lookup trace in cache.  The cache is keyed by virtual address;
        // after a page-table change the code there may be different.
        Trace* t = tcache.lookup(eip);

        if (t && !t->valid) t = nullptr;
        if (t && t->code_pa != code_pa) {
            t->valid = false;
            unlink_targets({ eip });
            ibtc_clear();
            t = nullptr;
        }

        // Build if missing.
        if (!t) {
            // Prepare code bytes for the trace builder.
            const uint8_t* code_ptr = nullptr;
            uint32_t code_len = 0;
            uint8_t rom_buf[4096];  // temp buffer for non-RAM code fetch

            if (code_pa < ram_size) {
                // Code is in RAM — read directly.
                code_ptr = ram + code_pa;
                if (!paging_enabled()) {
                    code_len = ram_size - code_pa;
                } else {
                    uint32_t page_remain = 0x1000 - (code_pa & 0xFFF);
                    if (page_remain >= 15) {
                        code_len = page_remain;
                    } else {
                        memcpy(rom_buf, ram + code_pa, page_remain);
                        uint32_t next_va = (eip | 0xFFF) + 1;
                        uint32_t next_pa = translate_va(next_va, false);
                        if (next_pa != ~0u && next_pa < ram_size) {
                            uint32_t extra = 15 - page_remain;
                            memcpy(rom_buf + page_remain, ram + next_pa, extra);
                            code_ptr = rom_buf;
                            code_len = page_remain + extra;
                        } else {
                            code_len = page_remain;
                        }
                    }
                }
            } else if (ctx.mmio) {
                // Code is in MMIO space (e.g. flash ROM) — fetch via MMIO
                // reads into a temp buffer (one page max).
                uint32_t page_off = code_pa & 0xFFF;
                uint32_t fetch_len = 4096 - page_off;
                for (uint32_t i = 0; i < fetch_len; i += 4) {
                    uint32_t pa = code_pa + i;
                    uint32_t remain = fetch_len - i;
                    unsigned sz = (remain >= 4) ? 4 : remain;
                    uint32_t val = ctx.mmio->read(pa, sz);
                    memcpy(rom_buf + i, &val, sz);
                }
                code_ptr = rom_buf;
                code_len = fetch_len;
            }

            t = builder.build(eip, code_ptr, code_len, ram,
                              cc, arena, &ctx);
            if (!t) {
                // Code cache or arena full — flush and retry once.
                static int flush_count = 0;
                flush_count++;
                if (flush_count <= 3)
                    xlog::print(xlog::Level::warning, "[exec] code cache full, flushing (#%d) at EIP=%08X\n", flush_count, eip);
                reset_translations();
                prev_trace = nullptr;
                // Retry build after flush
                t = builder.build(eip, code_ptr, code_len, ram,
                                  cc, arena, &ctx);
                if (!t) {
                    static int build_fail_count = 0;
                    if (build_fail_count < 3) {
                        build_fail_count++;
                        xlog::print(xlog::Level::error, "[exec] build failed at EIP=%08X (PA=%08X) bytes:", eip, code_pa);
                        for (uint32_t i = 0; i < 16 && code_pa + i < ram_size; i++)
                            xlog::print(xlog::Level::debug, " %02X", ram[code_pa + i]);
                        xlog::print(xlog::Level::debug, "\n");
                    }
                    break;
                }
            }
            tcache.insert(t);
            // Track (and write-protect) its code pages for SMC detection.
            register_trace_code(t, code_pa);
        }

        // Indirect branch cache: dynamic exits to this EIP may now jump here
        // directly (the mapping was just checked).
        if (ctx.link_back_edges && !is_hooked(eip)) {
            GuestContext::IbtcEntry& ent = ibtc_[eip & (GuestContext::IBTC_SIZE - 1)];
            ent.eip  = eip;
            ent.host = t->host_code;
        }

        // Block linking: eagerly link this trace's exits to existing targets,
        // and try to link the previous trace's exits to this trace.
        try_link_trace(t);
        if (prev_trace && prev_trace->valid)
            try_link_trace(prev_trace);

        // Execute the trace.
        // Linked loop iterations allowed in this dispatch: bounded by the
        // step limit and the next device tick, so both stay on schedule.
        uint32_t budget = 0;
        if (ctx.link_back_edges && stop_at_eip == ~0u) {
            uint64_t b = LINK_BUDGET;
            if (max_steps) b = std::min<uint64_t>(b, max_steps - steps - 1);
            if (tick_period) b = std::min<uint64_t>(b, tick_period - 1 - std::min(tick_counter, tick_period - 1));
            budget = uint32_t(b);
        }
        ctx.link_budget = budget;
        ctx.eip         = eip;
        ctx.stop_reason = StopReason::none;
        dispatch_trace(&ctx, t->host_code);

        // Advance EIP to what the trace exit stub wrote.
        ctx.eip = ctx.next_eip;
        ++steps;
        // Each linked loop iteration counts as a dispatched trace.
        const uint32_t linked_iterations = budget - ctx.link_budget;
        steps        += linked_iterations;
        tick_counter += linked_iterations;

        // Periodic EIP sample to detect stalls (debug logging only)
        if ((steps & 0xFFFFF) == 0 && xlog::enabled(xlog::Level::debug)) {  // every ~1M steps
            static int eip_sample_count = 0;
            if (eip_sample_count < 5) {
                ++eip_sample_count;
                uint32_t sample_pa = ctx.eip;
                if (paging_enabled()) sample_pa = translate_va(ctx.eip, false);
                xlog::print(xlog::Level::debug, "[diag] EIP sample at step %llu: 0x%08X bytes:",
                        (unsigned long long)steps, ctx.eip);
                if (sample_pa != ~0u && in_ram(sample_pa, 16)) {
                    for (int i = 0; i < 16; ++i)
                        xlog::print(xlog::Level::debug, " %02X", ram[sample_pa + i]);
                }
                xlog::print(xlog::Level::debug, "\n");
            }
        }
        prev_trace = t;

        // Spin-loop detection: if the trace loops back to itself many times,
        // it's a busy-wait or memclear loop. Break out by scanning the trace
        // for the CMP immediate and setting the register to that value.
        // These heuristics rewrite guest state and are tuned for Xbox code;
        // a generic CPU (xbox == false) runs every loop as written.
        if (!xbox) {
            // no spin heuristics
        } else if (ctx.eip == eip) {
            if (spin_eip == eip) {
                ++spin_count;
                if (spin_count >= SPIN_THRESHOLD) {
                    // Heuristic: scan the code at EIP for loop-exit patterns
                    // and fast-forward the counter register to exit the loop.
                    // Two-pass scan: CMP patterns first (multi-byte, safe),
                    // then DEC/INC single-byte patterns only at offset 0.
                    bool handled = false;
                    // Only look inside the loop body: the trace that just
                    // jumped back to its own start.  Patterns past its end
                    // belong to the code after the loop.
                    const uint32_t body_end = t->guest_len < 28 ? t->guest_len : 28;
                    // Loops that store are real work (array fills, copies):
                    // never fast-forward those.  Setting a counter register
                    // only ends a pure delay loop: one that reads memory
                    // (strlen, polling) exits on what it reads.
                    const MemoryUse use = in_ram(code_pa, t->guest_len)
                                              ? code_memory_use(ram + code_pa, t->guest_len)
                                              : MemoryUse{ true, true };
                    const bool stores = use.writes;
                    const bool counter_only = !use.reads && !use.writes;
                    if (!stores && in_ram(code_pa, 32)) {
                        // Pass 1: look for CMP r32, imm or DEC [mem] patterns
                        for (uint32_t off = 0; off < body_end && !handled; ++off) {
                            uint8_t b = ram[code_pa + off];
                            // CMP EAX, imm32 (opcode 3D)
                            if (b == 0x3D && off + 5 <= body_end && counter_only) {
                                uint32_t imm;
                                memcpy(&imm, ram + code_pa + off + 1, 4);
                                ctx.gp[GP_EAX] = imm;
                                handled = true;
                            }
                            // 81 F8..FF = CMP r32, imm32 (/7 = CMP in ModR/M)
                            else if (b == 0x81 && off + 6 <= body_end && counter_only) {
                                uint8_t modrm = ram[code_pa + off + 1];
                                if ((modrm & 0xF8) == 0xF8) { // /7 reg-direct
                                    uint32_t imm;
                                    memcpy(&imm, ram + code_pa + off + 2, 4);
                                    unsigned reg = modrm & 7;
                                    ctx.gp[reg] = imm;
                                    handled = true;
                                }
                            }
                            // 83 F8..FF = CMP r32, imm8
                            else if (b == 0x83 && off + 3 <= body_end && counter_only) {
                                uint8_t modrm = ram[code_pa + off + 1];
                                if ((modrm & 0xF8) == 0xF8) {
                                    uint32_t imm = (uint32_t)(int32_t)(int8_t)ram[code_pa + off + 2];
                                    unsigned reg = modrm & 7;
                                    ctx.gp[reg] = imm;
                                    handled = true;
                                }
                                // 83 E8..EF = SUB r32, imm8 (countdown loop)
                                else if ((modrm & 0xF8) == 0xE8) {
                                    unsigned reg = modrm & 7;
                                    if (ctx.gp[reg] > SPIN_THRESHOLD * 2) break;
                                    // Don't fast-forward loops that contain memory
                                    // stores (0x88=MOV r/m8,r8  0x89=MOV r/m32,r32).
                                    // Those are data-copy loops (memcpy/memmove), not
                                    // spin-waits.
                                    bool has_store = false;
                                    for (uint32_t s = 0; s < off; ++s) {
                                        uint8_t sb = ram[code_pa + s];
                                        if (sb == 0x88 || sb == 0x89) {
                                            has_store = true; break;
                                        }
                                    }
                                    if (has_store) break;
                                    ctx.gp[reg] = 1; // after SUB 1: 0→ZF=1, JNZ falls through
                                    handled = true;
                                }
                            }
                            // FF /1 = DEC [EBP+disp8]  (FF 4D xx)
                            else if (b == 0xFF && off + 3 <= body_end && ram[code_pa + off + 1] == 0x4D) {
                                int8_t disp = (int8_t)ram[code_pa + off + 2];
                                uint32_t addr = ctx.gp[GP_EBP] + (int32_t)disp;
                                if (in_ram(addr, 4)) {
                                    uint32_t one = 1;
                                    memcpy(ram + addr, &one, 4);
                                }
                                handled = true;
                            }
                        }
                        // Pass 2: DEC r32 at offset 0 = pure delay loop (no
                        // memory accesses at all)
                        if (!handled && counter_only) {
                            uint8_t b0 = ram[code_pa];
                            if (b0 >= 0x48 && b0 <= 0x4F) {
                                unsigned reg = b0 - 0x48;
                                ctx.gp[reg] = 1;
                                handled = true;
                            }
                        }
                        // Pass 3: MOV reg,[ESP+disp8]; DEC reg; MOV [ESP+disp8],reg; JNZ
                        // OR:    MOV reg,[ESP]; DEC reg; MOV [ESP],reg; JNZ
                        // This is a countdown delay loop. Fast-forward by
                        // zeroing the counter register so DEC sets ZF=0 and
                        // JNZ falls through.
                        if (!handled && in_ram(code_pa, 12)) {
                            uint8_t b0 = ram[code_pa];
                            // 8B 44 24 dd = MOV EAX,[ESP+disp8]  (or other reg)
                            if (b0 == 0x8B) {
                                uint8_t modrm = ram[code_pa + 1];
                                // mod=01, r/m=100 (SIB follows), with disp8
                                if ((modrm & 0xC7) == 0x44) {
                                    uint8_t sib = ram[code_pa + 2];
                                    if (sib == 0x24) { // SIB = base=ESP, no index
                                        uint8_t disp = ram[code_pa + 3];
                                        unsigned reg = (modrm >> 3) & 7;
                                        // Check DEC reg follows at offset 4
                                        uint8_t b4 = ram[code_pa + 4];
                                        if (b4 >= 0x48 && b4 <= 0x4F &&
                                            (unsigned)(b4 - 0x48) == reg) {
                                            // Set reg to 1 so after DEC: 1→0, ZF=1, JNZ falls through
                                            if (ctx.gp[reg] > SPIN_THRESHOLD * 2) break;
                                            ctx.gp[reg] = 1;
                                            // Also write 1 to the stack counter so the stored
                                            // value matches (in case code re-reads it)
                                            uint32_t sp = ctx.gp[GP_ESP];
                                            uint32_t addr = sp + disp;
                                            uint32_t one = 1;
                                            write_guest_block(addr, 4, &one);
                                            handled = true;
                                        }
                                    }
                                }
                                // mod=00, r/m=100 (SIB follows), no displacement
                                // 8B 04 24 = MOV reg,[ESP]
                                else if ((modrm & 0xC7) == 0x04) {
                                    uint8_t sib = ram[code_pa + 2];
                                    if (sib == 0x24) { // SIB = base=ESP, no index
                                        unsigned reg = (modrm >> 3) & 7;
                                        // Check DEC reg follows at offset 3
                                        uint8_t b3 = ram[code_pa + 3];
                                        if (b3 >= 0x48 && b3 <= 0x4F &&
                                            (unsigned)(b3 - 0x48) == reg) {
                                            ctx.gp[reg] = 1;
                                            // Write 1 to [ESP] via paging
                                            uint32_t sp = ctx.gp[GP_ESP];
                                            uint32_t one = 1;
                                            bool ok = write_guest_block(sp, 4, &one);
                                            static int diag_p3 = 0;
                                            if (diag_p3 < 3) {
                                                diag_p3++;
                                                xlog::print(xlog::Level::debug, "[diag] Pass3-nodisp: EIP=0x%08X reg=%u sp=0x%08X write_ok=%d\n",
                                                        eip, reg, sp, ok ? 1 : 0);
                                            }
                                            handled = true;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (!handled) {
                        // Unrecognized loop pattern.
                        // In HLE/XBE mode (hle_handler set), yield to run_step
                        // so the cooperative scheduler can advance time.
                        // In BIOS/LLE mode (no hle_handler), do NOT halt —
                        // the loop is legitimate code (RC4, decompression, etc.)
                        // and there's no scheduler to resume it.
                        // Exception: loops containing memory stores are real work
                        // (push buffer writing, memcpy, etc.) — don't yield.
                        if (hle_handler) {
                            bool has_store = false;
                            if (in_ram(code_pa, 32)) {
                                for (uint32_t s = 0; s < body_end; ++s) {
                                    uint8_t sb = ram[code_pa + s];
                                    if (sb == 0x88 || sb == 0x89 || sb == 0xA2 || sb == 0xA3 ||
                                        sb == 0xC6 || sb == 0xC7 || sb == 0xAA || sb == 0xAB) {
                                        has_store = true; break;
                                    }
                                }
                            }
                            if (!has_store) {
                                static int nospin_diag = 0;
                                if (nospin_diag < 5) {
                                    nospin_diag++;
                                    xlog::print(xlog::Level::debug, "[diag] Spin yield (no-store) at EIP=0x%08X steps=%llu\n", eip, (unsigned long long)steps);
                                }
                                yield_pending = true;
                            }
                        }
                        // else: let the loop continue naturally
                    }
                    // Track "stale" spins: if the same address keeps triggering
                    // spin detection, yield to let HW devices advance.
                    // Only in HLE mode — BIOS loops are legitimate.
                    if (hle_handler) {
                        if (stale_eip == eip) {
                            ++stale_count;
                            if (stale_count >= 64) {
                                static int stale_diag = 0;
                                if (stale_diag < 3) {
                                    stale_diag++;
                                    xlog::print(xlog::Level::debug, "[diag] Stale spin at EIP=0x%08X (count=%u)\n", eip, stale_count);
                                }
                                yield_pending = true;
                                stale_count = 0;
                            }
                        } else {
                            stale_eip = eip;
                            stale_count = 1;
                        }
                    }
                    spin_count = 0;
                }
            } else {
                spin_eip = eip;
                spin_count = 1;
            }
        } else {
            spin_count = 0;

            // Slow-spin detection: track backward-edge targets across CALL
            // boundaries.  Loops containing function calls reset spin_count
            // on forward edges but the backward-edge target repeats.
            // After enough repetitions, fire tick so interrupts can preempt.
            // NOTE: Disabled for now — the high-frequency tick firing adds
            // overhead to legitimate long init loops (PGRAPH channel setup).
            // VBlank IRQs fire naturally through tick_period mechanism.
            #if 0
            if (ctx.eip < eip && hle_handler) {
                static uint32_t slow_target = 0;
                static uint32_t slow_count = 0;
                if (ctx.eip == slow_target) {
                    if (++slow_count >= 64) {
                        // Fire ticks to let VBlank/timer IRQs preempt the spin
                        if (tick_fn) {
                            for (int t = 0; t < 100; ++t)
                                tick_fn(tick_user);
                        }
                        slow_count = 0;
                    }
                } else {
                    slow_target = ctx.eip;
                    slow_count = 1;
                }
            }
            #endif

            // Multi-trace cycle detection: catch 2-4 trace ping-pong loops
            // that the single-trace detector misses (e.g. BST cycles in kernel).
            // When detected, fire extra device ticks so timer IRQs can preempt
            // the stuck code via the normal interrupt delivery mechanism.
            {
                uint32_t& prev_eip2    = cycle_prev_eip_;
                uint32_t& cycle2_count = cycle_count_;
                if (ctx.eip == prev_eip2 && ctx.eip != eip) {
                    if (++cycle2_count >= 100) {
                        cycle2_count = 0;
                        // Fire device ticks to advance time while CPU is stuck.
                        // Use burst mode (no VBLANK) to avoid re-asserting IRQs
                        // that the guest is actively trying to clear.
                        if (TickFn burst = tick_fn_burst ? tick_fn_burst : tick_fn) {
                            for (int t = 0; t < 100; ++t)
                                burst(tick_user);
                        }
                    }
                } else {
                    cycle2_count = 0;
                }
                prev_eip2 = eip;
            }
        }

        // Periodic device tick (e.g. PIT timer).
        if (tick_period && ++tick_counter >= tick_period) {
            tick_counter = 0;
            tick_fn(tick_user);
        }

        // Privileged instruction stop: decode and handle in the run loop.
        if (ctx.stop_reason == StopReason::privileged) {
            prev_trace = nullptr; // chain broken
            handle_privileged();
            ++steps;  // count privileged ops toward budget

            // HLT: spin-tick until an external interrupt arrives.
            // On real x86, HLT suspends the CPU until the next interrupt.
            // Advance EIP past the HLT opcode (1 byte) so execution resumes
            // at the following instruction after the ISR returns via IRET.
            if (ctx.halted) {
                ctx.eip += 1;  // HLT is always 1 byte (0xF4)
                ctx.halted = false;
                // Fast-forward ticks (not individual steps) until an IRQ fires.
                // This keeps the host GUI responsive by limiting spin duration.
                // Budget: allow up to 1024 ticks (≈1 frame worth of device time).
                uint32_t hlt_ticks = 0;
                constexpr uint32_t HLT_MAX_TICKS = 1024;
                // Only a deliverable interrupt ends HLT: with IF clear a
                // pending maskable IRQ does not wake the CPU (only NMI/reset
                // would), so execution must not fall through past the HLT.
                auto irq_wakes = [&] {
                    if (!ctx.virtual_if) return false;
                    return irq_check ? irq_check(irq_user) : pending_irq != 0;
                };
                while (!irq_wakes()) {
                    // Without a device tick nothing can raise an IRQ, and with
                    // IF clear nothing can be delivered: stay halted.
                    if (!ctx.virtual_if || !tick_fn || hlt_ticks >= HLT_MAX_TICKS) {
                        ctx.halted = true;
                        break;
                    }
                    tick_fn(tick_user);
                    hlt_ticks++;
                }
                // Don't charge halted time to step budget — the CPU isn't
                // executing real instructions, and we want the main loop to
                // deliver the pending IRQ on the very next iteration.
            }
            continue;
        }

        // Page fault during JIT memory access: deliver #PF (vector 14).
        // translate_va_jit already set CR2 to the faulting VA.
        if (ctx.stop_reason == StopReason::page_fault) {
            prev_trace = nullptr; // chain broken
            ++steps;  // count PFs toward budget
            // Page faults are normal guest behaviour (demand paging); only
            // trace them at debug level.
            static int pf_log_count = 0;
            if (xlog::enabled(xlog::Level::debug) && pf_log_count < 50) {
                ++pf_log_count;
                char what[96];
                snprintf(what, sizeof what, "#PF: CR2=%08X err=%02X", ctx.cr2, ctx.pf_error_code);
                log_guest_state(xlog::Level::debug, what);
            }
            // Use error code computed by translate_va_jit (P, W/R, U/S bits).
            deliver_interrupt(14, ctx.eip, /*has_error=*/true, ctx.pf_error_code);
            continue;
        }

        // Divide-by-zero (#DE, vector 0): VEH caught host EXCEPTION_INT_DIVIDE_BY_ZERO.
        if (ctx.stop_reason == StopReason::divide_error) {
            prev_trace = nullptr;
            deliver_interrupt(0, ctx.eip);
            ++steps;
            continue;
        }

        // Invalid opcode (#UD, vector 6): trace builder couldn't translate.
        if (ctx.stop_reason == StopReason::invalid_opcode) {
            prev_trace = nullptr;
            // Xbox HLE without an IDT: nothing can handle it; halt.
            if (hle_handler && ctx.idtr_limit == 0) {
                log_guest_state(xlog::Level::error, "#UD with no IDT (HLE)");
                ctx.halted = true;
                break;
            }
            deliver_interrupt(6, ctx.eip);
            continue;
        }

        // Xbox HLE threads and the test harness return to 0xFFFFFFFF when
        // they are done.  (On other machines that is an ordinary address.)
        if (xbox && ctx.eip == 0xFFFF'FFFFu) {
            log_guest_state(xlog::Level::debug, "returned to 0xFFFFFFFF");
            ctx.halted = true;
            break;
        }
    }
    // Diagnostic: report steps completed on exit
    {
        static int run_exit_count = 0;
        if (run_exit_count < 20) {
            ++run_exit_count;
            xlog::print(xlog::Level::debug, "[diag] run() exit #%d: steps=%llu/%llu halted=%d EIP=0x%08X\n",
                    run_exit_count, (unsigned long long)steps, (unsigned long long)max_steps,
                    ctx.halted ? 1 : 0, ctx.eip);
        }
    }
    // Anything else that left the loop (halt, #UD, an untranslatable trace)
    // means the guest cannot continue.
    return result;
}
