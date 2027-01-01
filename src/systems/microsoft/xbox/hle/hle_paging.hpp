#pragma once
// HLE page tables for titles that keep their own (paging stays off).
//
// The HLE maps guest memory itself and titles never see page tables, except
// one that reads CR3 and edits entries through the 0xF0000000 view of RAM, as
// Fable's pager does: it installs a page table for a window it reserved, maps
// the page directory and that table into the window, and maps its pages
// through them, flushing with INVLPG or a CR3 reload.  The first CR3 read
// makes a page directory holding what the Xbox kernel's does for RAM (4 MiB
// pages mapping it at 0x80000000; the HLE has that view already).  What the
// title writes for the paged user range (Executor::map_user_page) is applied
// at each flush: present PTEs and 4 MiB PDEs map their pages, cleared ones
// unmap.  Entries are compared with the ones applied last, so a flush costs
// a scan of the title's tables and the changed entries.  Between flushes the
// CPU walks the tables on a TLB miss, and Fable counts on it (it reads PTEs
// through its window before a flush): an access to an unmapped page of the
// range first looks at the tables (Executor::user_pa); a page still missing
// goes to the title's page-fault handler if it put one in the IDT the HLE
// shows it (idt, title_fault), else it floats.  Other ranges
// (Hitman 2's copies of the RAM view at 0x08000000 and 0x88000000) are not
// applied.
//
// Adapted from xbased's native/kernel/paging.c and nc_kernel_page_fault
// (native/kernel/kernel.c), GPL-3.0-or-later.
#include "cpu/executor.hpp"
#include "cpu/log.hpp"
#include <cstdint>
#include <cstring>
#include <memory>

namespace xbe {

struct HlePaging {
    static constexpr uint32_t PRESENT = 0x001u, LARGE = 0x080u, LARGE_PAGE = 0x400000u;
    static constexpr uint32_t FIRST = USER_PAGED_BASE >> 22;                       // PDEs applied
    static constexpr uint32_t END = (USER_PAGED_BASE + USER_PAGED_SIZE) >> 22;      // (the last is partial)

    Executor* exec = nullptr;
    // A page of RAM for the page directory (0: none).
    uint32_t (*alloc_page)(void* user) = nullptr;
    void* alloc_user = nullptr;
    uint32_t pd_pa = 0;                                 // 0: no directory yet
    uint32_t pd_applied[1024] = {};
    std::unique_ptr<uint32_t[]> pt_applied[1024];       // per applied PDE: its PTEs applied
    bool warned_outside = false;

    void attach(Executor& e) {
        exec = &e;
        e.hle_paging = [](void* u, Executor::HlePagingOp op, uint32_t va) {
            HlePaging& p = *static_cast<HlePaging*>(u);
            if (op == Executor::CR3_READ) p.cr3();
            else if (op == Executor::CR3_LOAD) p.flush();
            else if (op == Executor::SIDT) p.idt();
            else { p.sync_va(va); return p.title_fault(va); }
            return false;
        };
        e.hle_paging_user = this;
    }

    // The HLE's IDT, made on the first SIDT, which loads it into the IDTR:
    // every gate a ring-0 interrupt gate to `kernel_gate` (the HLE kernel's;
    // Executor::hle_takes).  A title
    // that puts its own handler in gate 14 (Fable's demand paging) takes a
    // #PF for a missing page of the paged user range there, as on the Xbox
    // (Executor::hle_paging); one that passes the fault on reaches
    // `kernel_gate`.
    uint32_t kernel_gate = 0;
    uint32_t idt_pa = 0;                                // 0: none yet
    void idt() {
        if (idt_pa || !alloc_page) return;
        const uint32_t pa = alloc_page(alloc_user);
        if (!pa) return;
        idt_pa = pa;
        for (uint32_t v = 0; v < 256; ++v) {
            const uint32_t lo = (0x08u << 16) | (kernel_gate & 0xFFFFu), hi = (kernel_gate & 0xFFFF0000u) | 0x8E00u;
            memcpy(exec->phys + pa + 8 * v, &lo, 4);
            memcpy(exec->phys + pa + 8 * v + 4, &hi, 4);
        }
        exec->hle_idt_base = CONTIGUOUS_MEMORY_BASE + pa;   // a kernel address, as the console's
        exec->hle_idt_gate = kernel_gate;
        xlog::print(xlog::Level::info, "[hle] paging: the title reads the IDT; at %08X\n", pa);
    }
    // A missing page at `va` goes to the title's own page-fault handler.
    bool title_fault(uint32_t va) const {
        if (!idt_pa || va - USER_PAGED_BASE >= USER_PAGED_SIZE || exec->user_page_mapped(va)) return false;
        const uint32_t lo = rd(idt_pa + 8 * 14), hi = rd(idt_pa + 8 * 14 + 4);
        return (hi & 0x8000u) && ((hi & 0xFFFF0000u) | (lo & 0xFFFFu)) != kernel_gate;
    }

    uint32_t rd(uint32_t pa) const {
        uint32_t v = 0;
        if (pa < exec->ram_size && 4 <= exec->ram_size - pa) memcpy(&v, exec->phys + pa, 4);
        return v;
    }

    // CR3 for the title: the directory, made on the first read.
    void cr3() {
        if (pd_pa || !alloc_page) return;
        const uint32_t pa = alloc_page(alloc_user);
        if (!pa) { xlog::print(xlog::Level::warning, "[hle] paging: no page for the page directory\n"); return; }
        pd_pa = pa;
        memset(exec->phys + pa, 0, 0x1000);
        // present, writable, accessed, dirty, 4 MiB, global
        for (uint32_t i = 0; i < exec->ram_size / LARGE_PAGE && i < 256; ++i) {
            const uint32_t pde = (i * LARGE_PAGE) | 0x1E3u;
            memcpy(exec->phys + pa + 4 * (0x200 + i), &pde, 4);
            pd_applied[0x200 + i] = pde;
        }
        exec->ctx.cr3 = pa;
        xlog::print(xlog::Level::info, "[hle] paging: the title reads CR3; page directory at %08X\n", pa);
    }

    void map(uint32_t va, uint32_t pa) {
        if (va - USER_PAGED_BASE >= USER_PAGED_SIZE) return;
        if (pa >= exec->ram_size) { unmap(va); return; }   // device memory: not reachable here
        exec->host_unmap_user(va, 0x1000);
        exec->map_user_page(va, pa);
        exec->host_map_user(va, pa, 0x1000);   // the fast path where the host maps 4 KB views
    }
    void unmap(uint32_t va) {
        if (va - USER_PAGED_BASE >= USER_PAGED_SIZE) return;
        exec->host_unmap_user(va, 0x1000);
        exec->unmap_user_page(va);
    }
    // Apply PTE `k` of PDE `i` if it changed.
    void sync_pte(uint32_t i, uint32_t k, uint32_t pte) {
        uint32_t& was = pt_applied[i][k];
        if (pte == was) return;
        const uint32_t va = (i << 22) | (k << 12);
        if (pte & PRESENT) map(va, pte & ~0xFFFu);
        else if (was & PRESENT) unmap(va);
        was = pte;
    }
    // Apply PDE `i` and its table to the user range.
    void sync_pde(uint32_t i) {
        const uint32_t pde = rd(pd_pa + 4 * i);
        if (i < FIRST || i >= END) {
            if ((pde & PRESENT) && pde != pd_applied[i] && !warned_outside) {
                warned_outside = true;
                xlog::print(xlog::Level::warning, "[hle] paging: PDE %03X (%08X) is outside the paged user range: "
                            "not applied\n", i, pde);
            }
            pd_applied[i] = pde;
            return;
        }
        if (pde != pd_applied[i] && pt_applied[i]) {   // another table (or none): drop the old one's pages
            for (uint32_t k = 0; k < 1024; ++k)
                if (pt_applied[i][k] & PRESENT) unmap((i << 22) | (k << 12));
            pt_applied[i].reset();
        }
        pd_applied[i] = pde;
        if (!(pde & PRESENT)) return;
        if (!pt_applied[i]) pt_applied[i] = std::make_unique<uint32_t[]>(1024);
        for (uint32_t k = 0; k < 1024; ++k)
            sync_pte(i, k, (pde & LARGE) ? ((pde & 0xFFC00000u) + (k << 12)) | PRESENT
                                         : rd((pde & ~0xFFFu) + 4 * k));
    }
    // A CR3 load: every entry.
    void flush() {
        if (!pd_pa) return;
        for (uint32_t i = 0; i < 1024; ++i) sync_pde(i);
    }
    // INVLPG, or an access to an unmapped page: the page's entry (its whole
    // table if the PDE changed).
    void sync_va(uint32_t va) {
        if (!pd_pa) return;
        const uint32_t i = va >> 22;
        const uint32_t pde = rd(pd_pa + 4 * i);
        if (pde != pd_applied[i] || i < FIRST || i >= END) { sync_pde(i); return; }
        if (!(pde & PRESENT) || (pde & LARGE)) return;
        const uint32_t k = (va >> 12) & 0x3FFu;
        sync_pte(i, k, rd((pde & ~0xFFFu) + 4 * k));
    }
};

// Save states (doc/design/save-states.md): the directory and the tables as
// applied (a present flag per PDE, then its 1024 PTEs).  The pages they map
// are the executor's paged user range, saved with it.
template<class Ar> void state(Ar& ar, HlePaging& p) {
    ar(p.pd_pa, p.pd_applied, p.idt_pa, p.warned_outside);
    for (auto& t : p.pt_applied) {
        bool has = t != nullptr;
        uint32_t ptes[1024] = {};
        if constexpr (!Ar::loading)
            if (has) std::memcpy(ptes, t.get(), sizeof ptes);
        ar.local(has);
        if (has) ar.local(ptes);
        if (!ar.stores()) continue;
        if (!has) t.reset();
        else {
            if (!t) t = std::make_unique<uint32_t[]>(1024);
            std::memcpy(t.get(), ptes, sizeof ptes);
        }
    }
}

}  // namespace xbe
