#include <cstdio>
// ---------------------------------------------------------------------------
// jit_helpers.cpp — C-linkage helper functions called from JIT-compiled code.
//
// These are slow-path helpers invoked when the JIT needs to perform operations
// that can't be done inline:
//   - MMIO dispatch (read/write/write_imm)
//   - VA→PA page-table walk
//   - Guest memory read/write (paging + MMIO aware)
//   - PUSH/POP/CALL helpers for ESP (not in a host register)
//   - PUSHFD/POPFD, PUSHAD/POPAD, ENTER, XLATB
//   - String instructions (MOVS/STOS/LODS/CMPS/SCAS)
//   - IRETD
//
// All functions use extern "C" linkage so JIT code can CALL them directly.
// GP registers are saved to GuestContext before each call.
// ---------------------------------------------------------------------------

#include "trace_builder.hpp"
#include "cycle_cost.hpp"
#include "executor.hpp"
#include "cpu_stats.hpp"
#include <algorithm>
#include <cstring>
#if defined(_MSC_VER) && defined(_M_X64)
#include <immintrin.h>
#endif

// The RAM a patched site's access of `size` bytes reaches, ~0u for MMIO.
// RAM at its address, except in the paged remap (the HLE's XBE image),
// whose addresses are not its RAM; there, in the page-mapped regions and in
// RAM's unpaged views (contiguous, write-combined), through the address's
// RAM when the access stays on one page, as the window would (a site
// patched for one of those may reach the others later).  Across pages, or
// without RAM: the MMIO callbacks.
static inline uint32_t dispatch_ram(const GuestContext* ctx, uint32_t a, uint32_t size) {
    if (a < ctx->ram_size && a - ctx->remap_va >= ctx->remap_size) return a;
    if (!ctx->unpaged_aliases || (unpaged_pages_apart(*ctx, a) && (a & (GUEST_PAGE_SIZE - 1)) + size > GUEST_PAGE_SIZE))
        return ~0u;
    const uint32_t pa = unpaged_alias(*ctx, a);
    return pa < ctx->ram_size && size <= ctx->ram_size - pa ? pa : ~0u;
}
// A store to RAM there: the traces of a code page it lands on go, as the
// page-mapped regions' callbacks do.
static inline void dispatch_store(GuestContext* ctx, uint32_t ram, uint32_t val, uint32_t size) {
    if (ctx->owner && ctx->owner->is_code_page(ram)) ctx->owner->code_page_written(ram & ~(GUEST_PAGE_SIZE - 1));
    memcpy(reinterpret_cast<uint8_t*>(ctx->phys_base) + ram, &val, size);
}

extern "C" {

void mmio_dispatch_read(GuestContext* ctx, uint32_t pa,
                        uint32_t dst, uint32_t size_bytes) {
    const uint32_t dst_gp_idx = dst & 7u;
    uint32_t val;
    if (const uint32_t ram = dispatch_ram(ctx, pa, size_bytes); ram != ~0u) {
        // Direct RAM access (site was patched on prior MMIO fault for this EIP,
        // but this execution's PA happens to land in RAM).
        val = 0;
        memcpy(&val, reinterpret_cast<uint8_t*>(ctx->phys_base) + ram, size_bytes);
    } else if (ctx->mmio) {
        val = ctx->mmio->read(pa, size_bytes);
    } else {
        val = MmioMap::BUS_FLOAT;
    }
    if (dst & (MMIO_READ_ZERO_EXTEND | MMIO_READ_SIGN_EXTEND)) {
        // MOVZX / MOVSX: extend the byte or word to the destination width.
        uint32_t ext;
        if (dst & MMIO_READ_SIGN_EXTEND)
            ext = size_bytes == 1 ? (uint32_t)(int32_t)(int8_t)val
                                  : (uint32_t)(int32_t)(int16_t)val;
        else
            ext = size_bytes == 1 ? (val & 0xFFu) : (val & 0xFFFFu);
        if (dst & MMIO_READ_DST16)
            ctx->gp[dst_gp_idx] = (ctx->gp[dst_gp_idx] & 0xFFFF0000u) | (ext & 0xFFFFu);
        else
            ctx->gp[dst_gp_idx] = ext;
        return;
    }
    // Merge into the destination register, preserving upper bytes for sub-32-bit
    // reads (e.g. MOV AL,[mem] must not clobber AH or bits 16-31).
    if (size_bytes == 1)
        ctx->gp[dst_gp_idx] = (ctx->gp[dst_gp_idx] & 0xFFFFFF00u) | (val & 0xFFu);
    else if (size_bytes == 2)
        ctx->gp[dst_gp_idx] = (ctx->gp[dst_gp_idx] & 0xFFFF0000u) | (val & 0xFFFFu);
    else
        ctx->gp[dst_gp_idx] = val;
}

void mmio_dispatch_write(GuestContext* ctx, uint32_t pa,
                         uint32_t src_gp_idx, uint32_t size_bytes) {
    if (const uint32_t ram = dispatch_ram(ctx, pa, size_bytes); ram != ~0u) {
        dispatch_store(ctx, ram, ctx->gp[src_gp_idx], size_bytes);
    } else if (ctx->mmio) {
        ctx->mmio->write(pa, ctx->gp[src_gp_idx], size_bytes);
    }
}

void mmio_dispatch_write_imm(GuestContext* ctx, uint32_t pa,
                             uint32_t value, uint32_t size_bytes) {
    if (const uint32_t ram = dispatch_ram(ctx, pa, size_bytes); ram != ~0u) {
        dispatch_store(ctx, ram, value, size_bytes);
    } else if (ctx->mmio) {
        ctx->mmio->write(pa, value, size_bytes);
    }
}

// ---------------------------------------------------------------------------
// MemoryMode::handlers access resolution
// ---------------------------------------------------------------------------

// Move `size` bytes between MMIO and a buffer in naturally sized pieces
// (the MMIO callbacks take 1, 2 or 4 bytes).
static void mmio_copy_in(GuestContext* ctx, uint32_t pa, uint8_t* dst, uint32_t size) {
    for (uint32_t off = 0; off < size; ) {
        uint32_t n = (size - off >= 4) ? 4 : (size - off >= 2) ? 2 : 1;
        uint32_t v = ctx->mmio ? ctx->mmio->read(pa + off, n) : MmioMap::BUS_FLOAT;
        memcpy(dst + off, &v, n);
        off += n;
    }
}

static void mmio_copy_out(GuestContext* ctx, uint32_t pa, const uint8_t* src, uint32_t size) {
    if (!ctx->mmio) return;
    for (uint32_t off = 0; off < size; ) {
        uint32_t n = (size - off >= 4) ? 4 : (size - off >= 2) ? 2 : 1;
        uint32_t v = 0;
        memcpy(&v, src + off, n);
        ctx->mmio->write(pa + off, v, n);
        off += n;
    }
}

// Guest physical memory <-> buffer, RAM or MMIO.
static void phys_copy_in(GuestContext* ctx, uint32_t pa, uint8_t* dst, uint32_t size) {
    pa = unpaged_alias(*ctx, pa);
    if (in_ram(*ctx, pa, size))
        memcpy(dst, reinterpret_cast<uint8_t*>(ctx->phys_base) + pa, size);
    else
        mmio_copy_in(ctx, pa, dst, size);
}

static void phys_copy_out(GuestContext* ctx, uint32_t pa, const uint8_t* src, uint32_t size) {
    pa = unpaged_alias(*ctx, pa);
    if (in_ram(*ctx, pa, size))
        memcpy(reinterpret_cast<uint8_t*>(ctx->phys_base) + pa, src, size);
    else
        mmio_copy_out(ctx, pa, src, size);
}

uint64_t mem_resolve(GuestContext* ctx, uint32_t pa, uint32_t access) {
    uint32_t size = access & MEM_ACCESS_SIZE_MASK;
    // An access running from one page of the paged user range (or the
    // system region) into the next: the pages need not be adjacent in RAM,
    // so it goes through the range's MMIO callbacks (byte by byte) at its
    // virtual address.
    const bool split = in_page_mapped(*ctx, pa) && (pa & (GUEST_PAGE_SIZE - 1)) + size > GUEST_PAGE_SIZE;
    if (!split) {
        const uint32_t va = pa;
        pa = unpaged_alias(*ctx, pa);
        // A missing page of the HLE's paged user range: the title's page
        // tables may map it now, or its page-fault handler takes it:
        // [R12 + va] then faults (unmapped in the window) and the host
        // fault handler raises the #PF there (Executor::hle_paging).
        if (pa == va && va - USER_PAGED_BASE < USER_PAGED_SIZE && ctx->owner && ctx->owner->hle_paging) {
            if (ctx->owner->hle_paging(ctx->owner->hle_paging_user, Executor::PAGE, va)) return va;
            pa = unpaged_alias(*ctx, va);
        }
        if (pa < ctx->ram_size && size <= ctx->ram_size - pa) {
            // RAM: [R12 + pa], but the window holds the remapped XBE image
            // where its RAM is (Executor::set_identity_remap): RAM there
            // (paged user or contiguous memory on it) through the physical view.
            if (pa < ctx->remap_va + ctx->remap_size && pa + size > ctx->remap_va)
                return ctx->phys_base - ctx->fastmem_base + pa;
            return pa;
        }
    }

    if (size > GuestContext::BOUNCE_MAX) size = GuestContext::BOUNCE_MAX;
    ctx->bounce_split   = false;
    ctx->bounce_pa      = pa;
    ctx->bounce_size    = size;
    ctx->bounce_pending = (access & MEM_ACCESS_WRITE) != 0;
    uint8_t* const buf  = ctx->bounce_for(pa);
    if (access & MEM_ACCESS_READ)
        mmio_copy_in(ctx, pa, buf, size);
    // [R12 + R14] must land on the bounce buffer: R14 is the 64-bit
    // (wrapping) distance from fastmem_base.
    return (uint64_t)(uintptr_t)buf - ctx->fastmem_base;
}

uint64_t mem_resolve_mmio(GuestContext* ctx, uint32_t pa, uint32_t access) {
    // What the fastmem window backs (executor.cpp, fastmem_layout): RAM and
    // its unpaged views, and with the RAM aliases up to the end of the RAM mirror
    // (0x0C000000 + 2 x 64 MB, zero-filled memory before it).  That stays
    // the direct access, as without the resolve.
    const uint32_t size = access & MEM_ACCESS_SIZE_MASK;
    uint32_t end = ctx->ram_size;
    if (ctx->ram_aliases && ctx->ram_size >= 0x04000000u && ctx->ram_size <= 0x0C000000u) end = 0x10000000u;
    const uint32_t a = unpaged_alias(*ctx, pa);
    if (a < end && size <= end - a && !in_page_mapped(*ctx, pa)) return pa;
    return mem_resolve(ctx, pa, access);
}

void mem_commit(GuestContext* ctx) {
    if (!ctx->bounce_pending) return;
    ctx->bounce_pending = false;
    if (ctx->bounce_split) {
        ctx->bounce_split = false;
        const uint32_t first = ctx->bounce_split_at;
        const uint8_t* buf = ctx->bounce + ctx->bounce_off;
        phys_copy_out(ctx, ctx->bounce_pa,  buf,         first);
        phys_copy_out(ctx, ctx->bounce_pa2, buf + first, ctx->bounce_size - first);
        return;
    }
    mmio_copy_out(ctx, ctx->bounce_pa, ctx->bounce + ctx->bounce_off, ctx->bounce_size);
}

uint64_t mem_access_split(GuestContext* ctx, uint32_t va, uint32_t access) {
    const bool write = (access & MEM_ACCESS_WRITE) != 0;
    uint32_t size = access & MEM_ACCESS_SIZE_MASK;
    if (size > GuestContext::BOUNCE_MAX) size = GuestContext::BOUNCE_MAX;
    const uint32_t first = GUEST_PAGE_SIZE - (va & (GUEST_PAGE_SIZE - 1));
    if (ctx->stats) ctx->stats->add(CpuStats::SPLIT_ACCESS);

    uint32_t pa1 = translate_va_jit(ctx, va, write);
    if (ctx->stop_reason != StopReason::none) return 0;
    uint32_t pa2 = translate_va_jit(ctx, va + first, write);
    if (ctx->stop_reason != StopReason::none) return 0;

    if (pa2 == pa1 + first) {
        // Physically contiguous: an ordinary access to [pa1, pa1 + size).
        return ctx->mem_handlers ? mem_resolve(ctx, pa1, access) : pa1;
    }
    ctx->bounce_split    = true;
    ctx->bounce_pa       = pa1;
    ctx->bounce_pa2      = pa2;
    ctx->bounce_split_at = first;
    ctx->bounce_size     = size;
    ctx->bounce_pending  = write;
    uint8_t* const buf   = ctx->bounce_for(va);
    if (access & MEM_ACCESS_READ) {
        phys_copy_in(ctx, pa1, buf,         first);
        phys_copy_in(ctx, pa2, buf + first, size - first);
    }
    return (uint64_t)(uintptr_t)buf - ctx->fastmem_base;
}

// VA→PA page-table walk called from JIT code when paging is enabled.
// Returns PA on success, ~0u on fault (CR2 set to faulting VA).
uint32_t translate_va_jit(GuestContext* ctx, uint32_t va, uint32_t is_write) {
    auto* ram = reinterpret_cast<uint8_t*>(ctx->phys_base);
    uint32_t ram_size = ctx->ram_size;
    uint32_t cr3 = ctx->cr3;
    SoftTlb* tlb = ctx->soft_tlb;

    // Software TLB lookup.
    {
        const uint32_t tlb_idx = (va >> 12) & tlb->mask;
        uint32_t pa;
        if (SoftTlb::lookup(is_write ? tlb->write_tlb[tlb_idx] : tlb->read_tlb[tlb_idx], va, pa)) return pa;
    }
    if (ctx->stats) ctx->stats->add(CpuStats::TLB_MISS);

    uint32_t pdir_pa = alias_pa(*ctx, cr3 & GUEST_PAGE_MASK);
    uint32_t pdi     = (va >> 22) & 0x3FF;
    uint32_t pti     = (va >> 12) & 0x3FF;

    // Read PDE
    uint32_t pde_pa = pdir_pa + pdi * 4;
    if (pde_pa + 4 > ram_size) goto fault_np;
    uint32_t pde;
    memcpy(&pde, ram + pde_pa, 4);
    if (!(pde & PTE_PRESENT)) goto fault_np;

    // 4 MB page (PS=1)?
    if (pde & PDE_PS) {
        uint32_t pa = alias_pa(*ctx, (pde & PDE_4MB_BASE) | (va & PDE_4MB_OFF));
        if (is_write && !(pde & PTE_RW)) goto fault_prot;
        if (!(pde & PTE_ACCESSED) || (is_write && !(pde & PTE_DIRTY))) {
            pde |= PTE_ACCESSED;
            if (is_write) pde |= PTE_DIRTY;
            memcpy(ram + pde_pa, &pde, 4);
        }
        tlb->fill(va, pa, is_write);   // a write walk fills the read TLB too
        return pa;
    }

    // 4 KB page table
    {
        uint32_t pt_pa = alias_pa(*ctx, pde & GUEST_PAGE_MASK) + pti * 4;
        if (pt_pa + 4 > ram_size) goto fault_np;
        uint32_t pte;
        memcpy(&pte, ram + pt_pa, 4);
        if (!(pte & PTE_PRESENT)) goto fault_np;
        if (is_write && !(pte & PTE_RW)) goto fault_prot;
        uint32_t pa = alias_pa(*ctx, (pte & GUEST_PAGE_MASK) | (va & 0xFFF));
        bool need_pde_update = !(pde & PTE_ACCESSED);
        bool need_pte_update = !(pte & PTE_ACCESSED) || (is_write && !(pte & PTE_DIRTY));
        if (need_pde_update) { pde |= PTE_ACCESSED; memcpy(ram + pde_pa, &pde, 4); }
        if (need_pte_update) {
            pte |= PTE_ACCESSED;
            if (is_write) pte |= PTE_DIRTY;
            memcpy(ram + pt_pa, &pte, 4);
        }
        tlb->fill(va, pa, is_write);
        return pa;
    }

fault_prot:
    // Page present but protection violation (e.g. write to read-only page).
    if (ctx->stats) ctx->stats->add(CpuStats::TLB_WALK_FAULT);
    ctx->cr2 = va;
    ctx->pf_error_code = 1u | (is_write ? 2u : 0u);  // P=1, W/R, U/S=0
    ctx->stop_reason = StopReason::page_fault;
    return ~0u;

fault_np:
    // Page not present — deliver #PF to guest kernel.
    if (ctx->stats) ctx->stats->add(CpuStats::TLB_WALK_FAULT);
    ctx->cr2 = va;
    ctx->pf_error_code = (is_write ? 2u : 0u);  // P=0, W/R, U/S=0
    ctx->stop_reason = StopReason::page_fault;
    return ~0u;
}

// ---------------------------------------------------------------------------
// Guest memory from C helpers.
//
// Accesses are split at page boundaries and go to RAM or MMIO per piece; all
// pages are translated before anything is written, so a faulting access
// changes nothing.  A #PF sets CR2, the error code and
// StopReason::page_fault and returns false: the helper then leaves the guest
// registers unchanged (REP string instructions keep the iterations already
// done), and the JIT code that called it leaves the trace at the
// instruction (emit_helper_fault_check), which the run loop restarts after
// delivering #PF.
// ---------------------------------------------------------------------------

// Paging off: a missing page of the HLE's paged user range that the title's
// own page-fault handler takes (Executor::hle_paging) faults here as the
// JIT's direct accesses do (mem_resolve), instead of floating.
static bool hle_user_fault(GuestContext* ctx, uint32_t va, bool write) {
    if (va - USER_PAGED_BASE >= USER_PAGED_SIZE || !ctx->owner || !ctx->owner->hle_paging ||
        unpaged_alias(*ctx, va) != va || !ctx->owner->hle_paging(ctx->owner->hle_paging_user, Executor::PAGE, va))
        return false;
    ctx->cr2 = va;
    ctx->pf_error_code = write ? 2u : 0u;   // not present, W/R, supervisor
    ctx->stop_reason = StopReason::page_fault;
    return true;
}

static bool guest_rw(GuestContext* ctx, uint32_t va, void* buf, uint32_t size, bool write) {
    const bool paging = (ctx->cr0 & 0x80000000u) != 0;
    const uint32_t first = std::min<uint32_t>(size, GUEST_PAGE_SIZE - (va & (GUEST_PAGE_SIZE - 1)));
    uint32_t pa1 = va, pa2 = va + first;
    if (paging) {
        pa1 = translate_va_jit(ctx, va, write);
        if (ctx->stop_reason != StopReason::none) return false;
        if (first < size) {
            pa2 = translate_va_jit(ctx, va + first, write);
            if (ctx->stop_reason != StopReason::none) return false;
        }
    } else if (hle_user_fault(ctx, va, write) || (first < size && hle_user_fault(ctx, va + first, write))) {
        return false;
    }
    auto* p = static_cast<uint8_t*>(buf);
    if (write) {
        phys_copy_out(ctx, pa1, p, first);
        if (first < size) phys_copy_out(ctx, pa2, p + first, size - first);
    } else {
        phys_copy_in(ctx, pa1, p, first);
        if (first < size) phys_copy_in(ctx, pa2, p + first, size - first);
    }
    return true;
}

static bool guest_read(GuestContext* ctx, uint32_t va, uint32_t& value, uint32_t size = 4) {
    value = 0;
    return guest_rw(ctx, va, &value, size, false);
}
static bool guest_write(GuestContext* ctx, uint32_t va, uint32_t value, uint32_t size = 4) {
    return guest_rw(ctx, va, &value, size, true);
}

void pushfd_helper(GuestContext* ctx, uint32_t eflags_val) {
    // The guest's IF and TF are virtual (the host runs with IF = 1, TF = 0).
    eflags_val = (eflags_val & ~0x300u) | (ctx->virtual_if ? 0x200u : 0u) | (ctx->guest_tf ? 0x100u : 0u);
    eflags_val = (eflags_val & ~GUEST_VFLAGS) | ctx->guest_vflags;
    const uint32_t esp = ctx->gp[GP_ESP] - 4;
    if (guest_write(ctx, esp, eflags_val)) ctx->gp[GP_ESP] = esp;
}

// PUSHFW (66 9C): the low word of EFLAGS, ESP - 2.
void pushfw_helper(GuestContext* ctx, uint32_t eflags_val) {
    eflags_val = (eflags_val & ~0x300u) | (ctx->virtual_if ? 0x200u : 0u) | (ctx->guest_tf ? 0x100u : 0u);
    eflags_val = (eflags_val & ~GUEST_VFLAGS) | ctx->guest_vflags;
    const uint32_t esp = ctx->gp[GP_ESP] - 2;
    if (guest_write(ctx, esp, eflags_val & 0xFFFFu, 2)) ctx->gp[GP_ESP] = esp;
}

static uint32_t popf_common(GuestContext* ctx, uint32_t v);

uint32_t popfd_helper(GuestContext* ctx) {
    uint32_t v;
    if (!guest_read(ctx, ctx->gp[GP_ESP], v)) return 0;
    ctx->gp[GP_ESP] += 4;
    return popf_common(ctx, v);
}

// POPFW (66 9D): the low word from the stack, ESP + 2; the high word of
// EFLAGS stays as it is (cur_eflags).
uint32_t popfw_helper(GuestContext* ctx, uint32_t cur_eflags) {
    uint32_t v;
    if (!guest_read(ctx, ctx->gp[GP_ESP], v, 2)) return cur_eflags;
    ctx->gp[GP_ESP] += 2;
    return popf_common(ctx, (cur_eflags & 0xFFFF0000u) | v);
}

static uint32_t popf_common(GuestContext* ctx, uint32_t v) {
    const bool was_if = ctx->virtual_if;
    ctx->virtual_if = (v & 0x200u) != 0;  // the guest's IF is virtual
    // IF 0 -> 1 with an IRQ waiting: POPF has no interrupt shadow, so it is
    // taken before the next instruction.  The JIT code ends the trace there
    // (the run loop delivers interrupts between traces).
    if (!was_if && ctx->virtual_if && ctx->owner && ctx->owner->irq_waiting()) ctx->irq_window = 1;
    // TF set: the trace ends here too; the run loop single-steps from the
    // next instruction on (#DB after it, as the POPF's trap comes then).
    const bool was_tf = ctx->guest_tf != 0;
    ctx->guest_tf = (v & 0x100u) != 0;
    // (Only CPL 0 changes IOPL.)
    const uint32_t keep = (ctx->cs_sel & 3) ? 0x3000u : 0u;
    ctx->guest_vflags = (ctx->guest_vflags & keep) | (v & GUEST_VFLAGS & ~keep);
    if (!was_tf && ctx->guest_tf) {
        ctx->irq_window = 1;
        ctx->owner->boundary_flags_ |= Executor::BOUNDARY_TF;
    }
    // The value goes into host RFLAGS: no TF (host single-step) or AC
    // (host alignment checks).
    return v & ~(0x100u | 0x40000u);
}

// ---------------------------------------------------------------------------
// Guest memory read/write (32-bit).
// ---------------------------------------------------------------------------

uint32_t read_guest_mem32(GuestContext* ctx, uint32_t addr) {
    uint32_t v;
    guest_read(ctx, addr, v);
    return v;
}

void write_guest_mem32(GuestContext* ctx, uint32_t addr, uint32_t val) {
    guest_write(ctx, addr, val);
}

// ---------------------------------------------------------------------------
// CLI / STI in the trace.
//
// As a privileged stop, CLI/STI end the trace; the run loop sets IF and
// starts the next trace.  That boundary changes nothing else when no device
// tick fires there, no I/O cost waits to be charged, and (STI) no interrupt
// waits to be delivered: then this sets IF here and charges what the stop
// cost, so steps, ticks and cycles come out the same.  arg: bit 31 STI, the
// rest the trace's cycles up to and including the instruction (cycle time),
// which the stop would have charged.  Returns 0 for the stop path (nothing
// changed).  An STI that finds an interrupt waiting takes the stop: the run
// loop then runs the next instruction alone (the interrupt shadow) and takes
// the interrupt after it.  Without one waiting, the next instruction is in
// this trace (TraceBuilder), so no interrupt can come in before it.
uint32_t if_inline_helper(GuestContext* ctx, uint32_t arg) {
    const bool sti = (arg >> 31) != 0;
    const uint32_t cyc = arg & 0x7FFFFFFFu;
    Executor* ex = ctx->owner;
    bool ok = ctx->inline_if_ok && !ex->io_steps_ &&
              ctx->cycles_left - int64_t(cyc) >= 0;   // no device tick at the boundary
    if (ok && sti) ok = !ex->irq_waiting();
    if (!ok) {
        if (ctx->stats) ctx->stats->add(CpuStats::INLINE_IF_STOP);
        return 0;
    }
    ctx->cycles_left -= cyc;
    ctx->virtual_if = sti;
    if (ctx->stats) ctx->stats->add(CpuStats::INLINE_IF);
    return 1;
}

// ---------------------------------------------------------------------------
// Before a guest FXSAVE / FNSAVE / FNSTENV: clear the host FPU's last
// instruction and operand pointers (FIP, FCS, FDP, FDS).  The JIT runs the
// guest's x87 instructions natively, so those hold host addresses (JIT code,
// fastmem), which the guest's save would write into guest RAM: run-to-run
// noise, and host addresses disclosed to the guest.  NOT FAITHFUL: hardware
// stores the last x87 instruction's and operand's guest pointers; the guest
// image gets zeros (doc/design/cpu-jit.md, known deviations).  FOP (the opcode) is
// the guest's own and stays.  FXRSTOR loads the pointers from the image;
// SSE code between here and the guest's save leaves them alone.
void fpu_pointers_clear_helper(GuestContext* /*ctx*/) {
#if defined(__x86_64__) || defined(_M_X64)
    alignas(16) uint8_t img[512];
#if defined(_MSC_VER)
    _fxsave(img);
    std::memset(img + 8, 0, 16);   // FIP, FCS, FDP, FDS (and the reserved words)
    _fxrstor(img);
#else
    __asm__ volatile("fxsave %0" : "=m"(*reinterpret_cast<uint8_t(*)[512]>(img)));
    std::memset(img + 8, 0, 16);   // FIP, FCS, FDP, FDS (and the reserved words)
    __asm__ volatile("fxrstor %0" : : "m"(*reinterpret_cast<const uint8_t(*)[512]>(img)));
#endif
#endif
}

// ---------------------------------------------------------------------------
// PUSH ESP / POP ESP helpers.
// ---------------------------------------------------------------------------

void push_esp_helper(GuestContext* ctx) {
    const uint32_t old_esp = ctx->gp[GP_ESP];
    if (guest_write(ctx, old_esp - 4, old_esp)) ctx->gp[GP_ESP] = old_esp - 4;
}

void pop_esp_helper(GuestContext* ctx) {
    uint32_t val;
    if (guest_read(ctx, ctx->gp[GP_ESP], val)) ctx->gp[GP_ESP] = val;
}

// ---------------------------------------------------------------------------
// 16-bit PUSH / POP (operand-size prefix): ESP moves by 2.
// ---------------------------------------------------------------------------

void push16_helper(GuestContext* ctx, uint32_t value) {
    const uint32_t esp = ctx->gp[GP_ESP] - 2;
    if (guest_write(ctx, esp, value & 0xFFFFu, 2)) ctx->gp[GP_ESP] = esp;
}

void push16_reg_helper(GuestContext* ctx, uint32_t reg) {
    push16_helper(ctx, ctx->gp[reg]);  // PUSH SP pushes the old SP
}

void pop16_reg_helper(GuestContext* ctx, uint32_t reg) {
    uint32_t val;
    if (!guest_read(ctx, ctx->gp[GP_ESP], val, 2)) return;
    ctx->gp[GP_ESP] += 2;  // POP SP: the popped word replaces the new SP
    ctx->gp[reg] = (ctx->gp[reg] & 0xFFFF0000u) | val;
}

// ---------------------------------------------------------------------------
// PUSHAD / POPAD helpers; `size` 2: PUSHA / POPA (66 60 / 66 61), the
// registers' low words.
// ---------------------------------------------------------------------------

void pushad_helper(GuestContext* ctx, uint32_t size) {
    // EAX ECX EDX EBX (original) ESP EBP ESI EDI, at decreasing addresses.
    uint8_t frame[32];
    for (int i = 0; i < 8; ++i) std::memcpy(frame + (7 - i) * size, &ctx->gp[i], size);
    const uint32_t esp = ctx->gp[GP_ESP] - 8 * size;
    if (guest_rw(ctx, esp, frame, 8 * size, true)) ctx->gp[GP_ESP] = esp;
}

void popad_helper(GuestContext* ctx, uint32_t size) {
    uint8_t frame[32];
    if (!guest_rw(ctx, ctx->gp[GP_ESP], frame, 8 * size, false)) return;
    for (int i = 0; i < 8; ++i)      // the saved ESP is skipped; POPA keeps the upper words
        if (i != GP_ESP) std::memcpy(&ctx->gp[i], frame + (7 - i) * size, size);
    ctx->gp[GP_ESP] += 8 * size;
}

// ---------------------------------------------------------------------------
// ENTER helper.
// ---------------------------------------------------------------------------

void enter_helper(GuestContext* ctx, uint32_t alloc_size, uint32_t nesting, uint32_t size) {
    // `size`: the operand size, 2 (66h) or 4; a 16-bit ENTER sets BP alone.
    nesting &= 0x1F;
    uint32_t esp = ctx->gp[GP_ESP] - size;
    uint32_t ebp = ctx->gp[GP_EBP];
    if (!guest_write(ctx, esp, ebp, size)) return;               // PUSH (E)BP
    const uint32_t frame_ptr = esp;
    if (nesting > 0) {
        for (uint32_t i = 1; i < nesting; ++i) {                 // outer frame pointers
            ebp -= size;
            esp -= size;
            uint32_t v;
            if (!guest_read(ctx, ebp, v, size) || !guest_write(ctx, esp, v, size)) return;
        }
        esp -= size;
        if (!guest_write(ctx, esp, frame_ptr, size)) return;
    }
    const uint32_t keep = size == 2 ? 0xFFFF0000u : 0u;
    ctx->gp[GP_EBP] = (ctx->gp[GP_EBP] & keep) | (frame_ptr & ~keep);
    ctx->gp[GP_ESP] = esp - alloc_size;
}

// ---------------------------------------------------------------------------
// XLATB helper: AL = byte at [EBX + zero_extend(AL)], merged into ctx.
// ---------------------------------------------------------------------------

// RDTSC inside a trace: EDX:EAX = the guest's time-stamp counter, the
// machine's (Executor::read_tsc, e.g. the Xbox device clock) as when the
// run loop handled it as a privileged instruction.  Titles read it in their
// timing loops (QueryPerformanceCounter), so it no longer ends the trace.
void rdtsc_helper(GuestContext* ctx, uint32_t pre) {
    const uint64_t tsc = ctx->owner->read_tsc_in_trace(pre);
    ctx->gp[GP_EAX] = (uint32_t)tsc;
    ctx->gp[GP_EDX] = (uint32_t)(tsc >> 32);
}

void xlatb_helper(GuestContext* ctx) {
    uint32_t v;
    if (guest_read(ctx, ctx->gp[GP_EBX] + (ctx->gp[GP_EAX] & 0xFF), v, 1))
        ctx->gp[GP_EAX] = (ctx->gp[GP_EAX] & 0xFFFFFF00u) | v;
}

// ---------------------------------------------------------------------------
// IRETD / RETF helpers: pop EIP, CS (and EFLAGS) from the guest stack.
// ---------------------------------------------------------------------------

void iret_helper(GuestContext* ctx) {
    uint32_t frame[5];  // EIP, CS, EFLAGS (+ ESP, SS to an outer level)
    if (!guest_rw(ctx, ctx->gp[GP_ESP], frame, 12, false)) return;
    const unsigned cpl = ctx->cs_sel & 3u;
    // A return to CPL 3 (Xbox Linux's user mode) also pops ESP and SS;
    // ring-0 returns keep the CS they had (the frame's is not loaded).
    if ((frame[1] & 3) > (ctx->cs_sel & 3u)) {
        if (!guest_rw(ctx, ctx->gp[GP_ESP] + 12, frame + 3, 8, false)) return;
        // The new CS and SS must be usable at the new level, else IRET
        // faults (Linux turns that into a signal).
        if (const uint32_t f = ctx->owner->iret_outer_check(uint16_t(frame[1]), uint16_t(frame[4]))) {
            ctx->fault_code  = f;
            ctx->stop_reason = StopReason::protection;
            return;
        }
        ctx->cs_sel    = (uint16_t)frame[1];
        ctx->owner->inline_if_cpl0_ = false;
        ctx->ss_sel    = (uint16_t)frame[4];
        ctx->gp[GP_ESP] = frame[3];
    } else {
        ctx->gp[GP_ESP] += 12;
    }
    ctx->next_eip   = frame[0];
    // Keep only safe flags (no VM, IOPL, VIF, VIP, RF); bit 1 is always set.
    // and no TF/AC, which would act on the host (single-step, alignment).
    ctx->eflags     = (frame[2] & 0x003F7FD5u & ~(0x100u | 0x40000u)) | 0x02u;
    ctx->virtual_if = (frame[2] & 0x200u) != 0;
    ctx->guest_tf   = (frame[2] & 0x100u) != 0;
    if (ctx->guest_tf) ctx->owner->boundary_flags_ |= Executor::BOUNDARY_TF;
    const uint32_t keep = cpl ? 0x3000u : 0u;   // only CPL 0 changes IOPL
    ctx->guest_vflags = (ctx->guest_vflags & keep) | (frame[2] & GUEST_VFLAGS & ~keep);
}

void retf_helper(GuestContext* ctx, uint32_t extra_pop) {
    uint32_t frame[2];  // EIP, CS
    if (!guest_rw(ctx, ctx->gp[GP_ESP], frame, 8, false)) return;
    // A selector that names no usable code segment: #GP / #NP, as on the
    // hardware, instead of loading it (a stray RETF in corrupt code).
    if (const uint32_t f = ctx->owner->far_cs_check(uint16_t(frame[1]), true)) {
        ctx->fault_code  = f;
        ctx->stop_reason = StopReason::protection;
        return;
    }
    ctx->gp[GP_ESP] += 8 + extra_pop;  // RETF imm16
    ctx->next_eip    = frame[0];
    ctx->cs_sel      = (uint16_t)frame[1];
}

// ---------------------------------------------------------------------------
// String instruction helpers (MOVS/STOS/LODS/CMPS/SCAS).
// ---------------------------------------------------------------------------

static uint32_t compute_sub_flags(uint32_t a, uint32_t b, uint32_t elem_size) {
    uint32_t mask = (elem_size == 1) ? 0xFFu
                  : (elem_size == 2) ? 0xFFFFu
                  :                    0xFFFFFFFFu;
    a &= mask; b &= mask;
    uint32_t result = (a - b) & mask;
    uint32_t flags = 0;
    if (a < b)                    flags |= (1u << 0);  // CF
    { uint8_t p = (uint8_t)result;
      p ^= p >> 4; p ^= p >> 2; p ^= p >> 1;
      if (!(p & 1))              flags |= (1u << 2); } // PF
    if ((a ^ b ^ result) & 0x10) flags |= (1u << 4);  // AF
    if (result == 0)             flags |= (1u << 6);  // ZF
    uint32_t sb = (elem_size == 1) ? 7 : (elem_size == 2) ? 15 : 31;
    if ((result >> sb) & 1)      flags |= (1u << 7);  // SF
    uint32_t sa = (a >> sb) & 1, sbb = (b >> sb) & 1, sr = (result >> sb) & 1;
    if (sa != sbb && sa != sr)   flags |= (1u << 11); // OF
    return flags;
}

static constexpr uint32_t ARITH_FLAGS_MASK = 0x8D5u; // CF|PF|AF|ZF|SF|OF

// Each element is a separate access; on a #PF the iterations done so far
// stay done (ESI/EDI/ECX updated), as on hardware, and the restarted
// instruction continues from there.
// REP MOVS/STOS fast path (DF = 0): as many whole elements as fit before
// the next page boundary of each operand (or all of them without paging),
// when both ranges are RAM.  Returns the number of elements done; 0 sends
// the next element down the general path (MMIO, an element across a page
// boundary, a #PF).  *overlap: the destination starts inside the source
// range, so the elements must be copied one by one in order (the copy
// then repeats a pattern, as decompressors use it).
static uint32_t fast_run(GuestContext* ctx, uint32_t src, uint32_t dst, bool has_src,
                         uint32_t count, uint32_t size, uint8_t** src_p, uint8_t** dst_p,
                         bool* overlap = nullptr) {
    const bool paging = (ctx->cr0 & 0x80000000u) != 0;
    uint64_t bytes = uint64_t(count) * size;
    uint32_t dpa = dst, spa = src;
    // A run stays within one page of each operand where pages map apart:
    // with paging, and with the RAM aliases (whose overlay maps one range
    // elsewhere).
    if (paging || ctx->unpaged_aliases) {
        bytes = std::min<uint64_t>(bytes, GUEST_PAGE_SIZE - (dst & (GUEST_PAGE_SIZE - 1)));
        if (has_src) bytes = std::min<uint64_t>(bytes, GUEST_PAGE_SIZE - (src & (GUEST_PAGE_SIZE - 1)));
    }
    // size is 1, 2 or 4: a shift, not a 64-bit division (this runs for
    // every REP MOVS/STOS run).
    const uint32_t n = uint32_t(bytes >> (size >> 1));
    if (n == 0) return 0;
    if (paging) {
        if (has_src) {
            spa = translate_va_jit(ctx, src, 0);
            if (ctx->stop_reason != StopReason::none) { ctx->stop_reason = StopReason::none; return 0; }
        }
        dpa = translate_va_jit(ctx, dst, 1);
        if (ctx->stop_reason != StopReason::none) { ctx->stop_reason = StopReason::none; return 0; }
    }
    // The RAM aliases (MCPX: the contiguous view at 0x80000000) are RAM,
    // as phys_copy_in/out treat them.
    dpa = unpaged_alias(*ctx, dpa);
    if (has_src) spa = unpaged_alias(*ctx, spa);
    const uint32_t len = n * size;
    if (!in_ram(*ctx, dpa, len) || (has_src && !in_ram(*ctx, spa, len))) return 0;
    if (has_src && spa < dpa && dpa < spa + len) {          // element order matters
        if (!overlap) return 0;
        *overlap = true;
    }
    // Pending GPU work that may read the destination runs first
    // (Executor::gpu_flush_wanted).
    if (ctx->owner) ctx->owner->gpu_flush_before_store(dpa, len);
    auto* ram = reinterpret_cast<uint8_t*>(ctx->phys_base);
    *dst_p = ram + dpa;
    if (has_src) *src_p = ram + spa;
    return n;
}

// Cycle time: a REP string instruction charges each element it ran
// (cycle_cost.hpp), on every way out of its helper.
struct RepCycles {
    GuestContext* ctx;
    const uint32_t& ecx;
    uint32_t start, per_elem;
    RepCycles(GuestContext* c, uint32_t rep_mode, uint32_t per)
        : ctx(c), ecx(c->gp[GP_ECX]), start(c->gp[GP_ECX]), per_elem(rep_mode && c->cycle_time ? per : 0) {}
    ~RepCycles() {
        if (!per_elem) return;
        ctx->cycles_left -= int64_t(start - ecx) * per_elem;
        if (ctx->owner) ctx->owner->clamp_cycles_left();   // within the link checks' reach
    }
};

uint32_t string_movs_helper(GuestContext* ctx, uint32_t eflags,
                            uint32_t elem_size, uint32_t rep_mode) {
    const RepCycles charge(ctx, rep_mode, p6_cost::REP_MOVS_STOS);
    const int dir = (eflags & 0x400u) ? -(int)elem_size : (int)elem_size;
    uint32_t& esi = ctx->gp[GP_ESI];
    uint32_t& edi = ctx->gp[GP_EDI];
    uint32_t& ecx = ctx->gp[GP_ECX];
    auto one = [&] {
        uint32_t v;
        if (!guest_read(ctx, esi, v, elem_size) || !guest_write(ctx, edi, v, elem_size)) return false;
        esi += dir; edi += dir;
        return true;
    };
    if (rep_mode == 0) { one(); return eflags; }
    while (ecx > 0) {
        uint8_t *s = nullptr, *d = nullptr;
        bool overlap = false;
        const uint32_t n = dir > 0 ? fast_run(ctx, esi, edi, true, ecx, elem_size, &s, &d, &overlap) : 0;
        if (n) {
            // May fault into SMC handling.
            if (!overlap) {
                std::memmove(d, s, size_t(n) * elem_size);
            } else {
                // In order, each element read whole before it is written.
                for (uint32_t i = 0; i < n; ++i) {
                    uint32_t v = 0;
                    std::memcpy(&v, s + size_t(i) * elem_size, elem_size);
                    std::memcpy(d + size_t(i) * elem_size, &v, elem_size);
                }
            }
            esi += n * elem_size; edi += n * elem_size; ecx -= n;
            continue;
        }
        if (!one()) break;
        --ecx;
    }
    return eflags;
}

uint32_t string_stos_helper(GuestContext* ctx, uint32_t eflags,
                            uint32_t elem_size, uint32_t rep_mode) {
    const RepCycles charge(ctx, rep_mode, p6_cost::REP_MOVS_STOS);
    const int dir = (eflags & 0x400u) ? -(int)elem_size : (int)elem_size;
    const uint32_t eax = ctx->gp[GP_EAX];
    uint32_t& edi = ctx->gp[GP_EDI];
    uint32_t& ecx = ctx->gp[GP_ECX];
    auto one = [&] {
        if (!guest_write(ctx, edi, eax, elem_size)) return false;
        edi += dir;
        return true;
    };
    if (rep_mode == 0) { one(); return eflags; }
    while (ecx > 0) {
        uint8_t* d = nullptr;
        const uint32_t n = dir > 0 ? fast_run(ctx, 0, edi, false, ecx, elem_size, nullptr, &d) : 0;
        if (n) {
            if (elem_size == 1) {
                std::memset(d, int(eax & 0xFF), n);
            } else if (elem_size == 2) {
                const uint16_t v = uint16_t(eax);
                for (uint32_t i = 0; i < n; ++i) std::memcpy(d + 2 * i, &v, 2);
            } else {
                for (uint32_t i = 0; i < n; ++i) std::memcpy(d + 4 * i, &eax, 4);
            }
            edi += n * elem_size; ecx -= n;
            continue;
        }
        if (!one()) break;
        --ecx;
    }
    return eflags;
}

uint32_t string_lods_helper(GuestContext* ctx, uint32_t eflags,
                            uint32_t elem_size, uint32_t rep_mode) {
    const RepCycles charge(ctx, rep_mode, p6_cost::REP_LODS);
    const int dir = (eflags & 0x400u) ? -(int)elem_size : (int)elem_size;
    uint32_t& eax = ctx->gp[GP_EAX];
    uint32_t& esi = ctx->gp[GP_ESI];
    uint32_t& ecx = ctx->gp[GP_ECX];
    auto one = [&] {
        uint32_t v;
        if (!guest_read(ctx, esi, v, elem_size)) return false;
        switch (elem_size) {
        case 1: eax = (eax & 0xFFFFFF00u) | v; break;
        case 2: eax = (eax & 0xFFFF0000u) | v; break;
        default: eax = v; break;
        }
        esi += dir;
        return true;
    };
    if (rep_mode == 0) one();
    else while (ecx > 0 && one()) --ecx;
    return eflags;
}

uint32_t string_cmps_helper(GuestContext* ctx, uint32_t eflags,
                            uint32_t elem_size, uint32_t rep_mode) {
    const RepCycles charge(ctx, rep_mode, p6_cost::REP_CMPS);
    const int dir = (eflags & 0x400u) ? -(int)elem_size : (int)elem_size;
    uint32_t& esi = ctx->gp[GP_ESI];
    uint32_t& edi = ctx->gp[GP_EDI];
    uint32_t& ecx = ctx->gp[GP_ECX];
    uint32_t rf = eflags;
    auto one = [&] {
        uint32_t a, b;
        if (!guest_read(ctx, esi, a, elem_size) || !guest_read(ctx, edi, b, elem_size)) return false;
        rf = (rf & ~ARITH_FLAGS_MASK) | compute_sub_flags(a, b, elem_size);
        esi += dir; edi += dir;
        return true;
    };
    if (rep_mode == 0) {
        one();
    } else {
        while (ecx > 0 && one()) {
            --ecx;
            if (rep_mode == 1 && !(rf & (1u << 6))) break;  // REPE: stop if ZF = 0
            if (rep_mode == 2 &&  (rf & (1u << 6))) break;  // REPNE: stop if ZF = 1
        }
    }
    return rf;
}

uint32_t string_scas_helper(GuestContext* ctx, uint32_t eflags,
                            uint32_t elem_size, uint32_t rep_mode) {
    const RepCycles charge(ctx, rep_mode, p6_cost::REP_SCAS);
    const int dir = (eflags & 0x400u) ? -(int)elem_size : (int)elem_size;
    const uint32_t eax = ctx->gp[GP_EAX];
    uint32_t& edi = ctx->gp[GP_EDI];
    uint32_t& ecx = ctx->gp[GP_ECX];
    uint32_t rf = eflags;
    const uint32_t mask = elem_size == 1 ? 0xFFu : elem_size == 2 ? 0xFFFFu : 0xFFFFFFFFu;
    auto one = [&] {
        uint32_t d;
        if (!guest_read(ctx, edi, d, elem_size)) return false;
        rf = (rf & ~ARITH_FLAGS_MASK) | compute_sub_flags(eax & mask, d, elem_size);
        edi += dir;
        return true;
    };
    if (rep_mode == 0) {
        one();
    } else {
        while (ecx > 0 && one()) {
            --ecx;
            if (rep_mode == 1 && !(rf & (1u << 6))) break;  // REPE: stop if ZF = 0
            if (rep_mode == 2 &&  (rf & (1u << 6))) break;  // REPNE: stop if ZF = 1
        }
    }
    return rf;
}

} // extern "C"
