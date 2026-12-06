// SPDX-License-Identifier: GPL-2.0-or-later
//
// Minimal memory manager: a physical page bitmap, the kernel's own page
// tables and a first-fit pool.
//
// Address space (as the original kernel lays it out where titles can see):
//   0x00010000 ...           title image and allocations, 4 KB pages
//   0x80000000 + PA          RAM, 4 KB pages, mapped while allocated (contiguous memory)
//   0xC0000000               the page tables (self-map)
//   0xD0000000-0xEFFFFFFF    system memory: kernel stacks, MmAllocateSystemMemory (4 KB pages)
//   0xF0000000 + PA          all of RAM again, write-through (the write-combined view)
//   0xFD000000-0xFFFFFFFF    devices and flash, identity mapped, uncached
#include "kernel.h"

namespace {

constexpr ULONG MAX_RAM = 128u << 20;
constexpr ULONG MAX_PAGES = MAX_RAM / XK_PAGE_SIZE;
constexpr ULONG PTE_PRESENT = 0x001, PTE_WRITE = 0x002, PTE_USER = 0x004, PTE_PWT = 0x008, PTE_PCD = 0x010,
                PTE_LARGE = 0x080,
                PTE_NOACCESS = 0x200;   // software bit: a committed page made PAGE_NOACCESS (not present, PFN kept)
constexpr ULONG POOL_INITIAL = 256u << 10;   // the first region, allocated at boot
constexpr ULONG POOL_GROW = 64u << 10;       // later regions: at least this much
constexpr ULONG POOL_MAX_REGIONS = 128;

ULONG g_ram_size = 64u << 20;
ULONG g_pages;
ULONG g_bitmap[MAX_PAGES / 32];      // set = in use
ULONG g_persist[MAX_PAGES / 32];     // set = kept by a quick reboot (MmPersistContiguousMemory)
// Set = still the bare instance-memory reservation of xk_mm_init.  A page
// leaves it when it becomes an allocation (or is freed): MmClaimGpuInstanceMemory
// may only release pages that are still reserved, or it would free memory
// drivers and titles have allocated since boot.
ULONG g_instance_reserved[MAX_PAGES / 32];
// In pages of their own (xk_mm_init), not in the image, which has to end
// by physical 0x60000: Halo asks for contiguous memory from 0x61000 up
// (and failed when the kernel's image covered that), and crashes at about
// 100M instructions when the image covers the page at 0x60000 as well
// (measured with an image one page larger; why is not known).
USHORT* g_run;                       // allocation length in pages, at its first page
USHORT* g_protect;                   // contiguous memory: the page protection titles set, 0 = PAGE_READWRITE
ULONG g_page_dir_pa;

// The page tables of the contiguous window (0x80000000 + PA), one PTE per
// physical page, in consecutive physical pages.  A page is mapped there
// while it is in use and unmapped when freed, as on a console (Xbox kernel
// test suite: MmIsAddressValid is FALSE for freed contiguous memory).  0
// until xk_mm_init builds them.
ULONG g_contig_pt_pa;

void invlpg(ULONG va) { __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory"); }

// Every page from g_free_top up is in use (xk_alloc_pages searches below it):
// freeing a page above raises it, an allocation ending at it lowers it.
ULONG g_free_top = MAX_PAGES;

// Free pages below g_pages, kept by set_used once xk_free_page_count has
// counted them (g_free_count_valid; xk_mm_init's new g_pages recounts).
ULONG g_free_count;
bool g_free_count_valid;

bool page_used(ULONG pfn) { return g_bitmap[pfn >> 5] & (1u << (pfn & 31)); }
void set_used(ULONG pfn, bool used) {
    if (g_free_count_valid && pfn < g_pages && page_used(pfn) != used) {
        if (used) --g_free_count;
        else ++g_free_count;
    }
    if (used) g_bitmap[pfn >> 5] |= 1u << (pfn & 31);
    else {
        g_bitmap[pfn >> 5] &= ~(1u << (pfn & 31));
        if (pfn >= g_free_top) g_free_top = pfn + 1;
    }
    if (g_contig_pt_pa) {
        ULONG& pte = xk_pa_ptr<ULONG>(g_contig_pt_pa)[pfn];
        if (used) {
            pte = (pfn << 12) | PTE_PRESENT | PTE_WRITE;
        } else {
            pte = 0;
            invlpg(XK_CONTIGUOUS_VA + (pfn << 12));
        }
    }
}
void set_persist(ULONG pfn, bool persist) {
    if (persist) g_persist[pfn >> 5] |= 1u << (pfn & 31);
    else g_persist[pfn >> 5] &= ~(1u << (pfn & 31));
}
bool persisted(ULONG pfn) { return g_persist[pfn >> 5] & (1u << (pfn & 31)); }
void set_instance_reserved(ULONG pfn, bool reserved) {
    if (reserved) g_instance_reserved[pfn >> 5] |= 1u << (pfn & 31);
    else g_instance_reserved[pfn >> 5] &= ~(1u << (pfn & 31));
}
bool instance_reserved(ULONG pfn) { return g_instance_reserved[pfn >> 5] & (1u << (pfn & 31)); }

// System memory VA: a bitmap of the range's pages (set = taken), in pages of
// its own.  Each allocation has an unmapped guard page below it whose PTE
// records the allocation's size.
constexpr ULONG SYSTEM_VA = 0xD0000000u, SYSTEM_PAGES = 0x20000000u / 4096;
constexpr ULONG PTE_SYSTEM_GUARD = 0x400;   // software bit: a guard page; the PTE's top 20 bits hold the size in pages
constexpr ULONG PTE_SYSTEM_IO = 0x800;      // software bit: a page MmMapIoSpace mapped (not owned by the mapping)
ULONG* g_system_bitmap;
ULONG g_system_next;                 // where the next search starts
bool system_used(ULONG i) { return g_system_bitmap[i >> 5] & (1u << (i & 31)); }
void set_system_used(ULONG i, bool used) {
    if (used) g_system_bitmap[i >> 5] |= 1u << (i & 31);
    else g_system_bitmap[i >> 5] &= ~(1u << (i & 31));
}
void reserve(ULONG pa, ULONG size) {
    for (ULONG p = pa / XK_PAGE_SIZE; p < (pa + size + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE && p < g_pages; ++p)
        set_used(p, true);
}

// The NV2A instance memory: reserved, and tracked as still reserved until it
// is allocated (see g_instance_reserved).
void reserve_instance(ULONG pa, ULONG size) {
    reserve(pa, size);
    for (ULONG p = pa / XK_PAGE_SIZE; p < (pa + size + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE && p < g_pages; ++p)
        set_instance_reserved(p, true);
}

ULONG* page_dir() { return xk_pa_ptr<ULONG>(g_page_dir_pa); }

// Whether the page at physical address pa is mapped in the contiguous window.
bool contiguous_mapped(ULONG pa) { return pa < g_ram_size && page_used(pa / XK_PAGE_SIZE); }

// The page table for a VA, created if needed.  0 if out of memory.
ULONG* page_table(ULONG va) {
    ULONG& pde = page_dir()[va >> 22];
    if (!(pde & PTE_PRESENT)) {
        ULONG pa = xk_alloc_pages(1, 0, 0xFFFFFFFF, 1);
        if (!pa) return nullptr;
        memset(xk_pa_ptr<void>(pa), 0, XK_PAGE_SIZE);
        pde = pa | PTE_PRESENT | PTE_WRITE | PTE_USER;
    }
    return xk_pa_ptr<ULONG>(pde & ~0xFFFu);
}


// Pool: regions of contiguous pages, each a first-fit list of blocks with a
// header.  It starts with one region and takes more pages when an
// allocation does not fit, rather than holding memory titles may need.
struct PoolBlock {
    ULONG size;   // bytes including this header; low bit set = free
    ULONG tag;
};
struct PoolRegion {
    UCHAR* base;
    ULONG size;
};
PoolRegion g_pool[POOL_MAX_REGIONS];
ULONG g_pool_regions;
ULONG g_pool_bytes;

bool pool_add_region(ULONG bytes) {
    if (g_pool_regions == POOL_MAX_REGIONS) return false;
    bytes = (bytes + XK_PAGE_SIZE - 1) & ~(XK_PAGE_SIZE - 1);
    ULONG pa = xk_alloc_pages(bytes / XK_PAGE_SIZE, 0, 0xFFFFFFFF, 1);
    if (!pa) return false;
    UCHAR* base = xk_pa_ptr<UCHAR>(pa);
    reinterpret_cast<PoolBlock*>(base)->size = bytes | 1;
    g_pool[g_pool_regions++] = {base, bytes};
    g_pool_bytes += bytes;
    return true;
}

// Size of the image we are running (from our own PE header).
ULONG kernel_image_size() {
    auto* base = reinterpret_cast<const UCHAR*>(XK_KERNEL_BASE);
    ULONG pe = *reinterpret_cast<const ULONG*>(base + 0x3C);
    return *reinterpret_cast<const ULONG*>(base + pe + 4 + 20 + 56);   // OptionalHeader.SizeOfImage
}

}  // namespace

ULONG xk_ram_size() { return g_ram_size; }
bool xk_contiguous_mapped(ULONG pa) { return contiguous_mapped(pa); }

void xk_mm_init(const XkBootInfo* bi) {
    if (bi && (bi->ram_size == (64u << 20) || bi->ram_size == (128u << 20))) g_ram_size = bi->ram_size;
    g_pages = g_ram_size / XK_PAGE_SIZE;
    g_free_count_valid = false;

    // In use: the first 64 KB (real mode area, the 2BL's page directory),
    // the kernel image, the boot information and the XBE it points to.
    reserve(0, 0x10000);
    reserve(XK_KERNEL_BASE - XK_CONTIGUOUS_VA, kernel_image_size());
    // The self-test's sections (.xkt_*) go back unless it runs.
    if (!(bi && (bi->flags & XK_BOOT_SELFTEST))) {
        auto* base = reinterpret_cast<const UCHAR*>(XK_KERNEL_BASE);
        const ULONG pe = *reinterpret_cast<const ULONG*>(base + 0x3C);
        const ULONG count = *reinterpret_cast<const USHORT*>(base + pe + 6);
        const UCHAR* sec = base + pe + 24 + *reinterpret_cast<const USHORT*>(base + pe + 20);
        for (ULONG i = 0; i < count; ++i, sec += 40) {
            if (memcmp(sec, ".xkt_", 5) != 0) continue;
            const ULONG va = *reinterpret_cast<const ULONG*>(sec + 12), size = *reinterpret_cast<const ULONG*>(sec + 8);
            const ULONG first = (XK_KERNEL_BASE - XK_CONTIGUOUS_VA + va) / XK_PAGE_SIZE;
            const ULONG last = (XK_KERNEL_BASE - XK_CONTIGUOUS_VA + va + size + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE;
            for (ULONG p = first; p < last; ++p) set_used(p, false);
        }
    }
    // Halo takes all of [0x61000, 0x19A6000) at fixed addresses, then wants
    // one more page below 16 MB: the kernel has to leave pages free below
    // 0x61000 (the retail kernel does).
    ULONG low_free = 0;
    for (ULONG p = 0x10000 / XK_PAGE_SIZE; p < 0x61000 / XK_PAGE_SIZE; ++p) low_free += !page_used(p);
    if (low_free < 4) xk_printf("[mm] warning: only %u pages free below physical 0x61000\n", low_free);
    // The NV2A instance memory and the page above it, at the top of the
    // first 64 MB (MmClaimGpuInstanceMemory); with 128 MB its second copy
    // at the top of RAM too, as on a development kit.
    reserve_instance(0x03FE0000, 0x20000);
    if (g_ram_size > (64u << 20)) reserve_instance(g_ram_size - 0x20000, 0x20000);
    if (bi) {
        ULONG bi_pa = (ULONG)bi - XK_CONTIGUOUS_VA;
        reserve(bi_pa, sizeof(XkBootInfo));
        if (bi->xbe_pa && bi->xbe_size) reserve(bi->xbe_pa, bi->xbe_size);
    }
    // After a quick reboot: the memory the last image persisted, where it was.
    const XkKeptRange* kept;
    const ULONG kept_count = xk_kept_ranges(&kept);
    for (ULONG i = 0; i < kept_count; ++i)
        if (kept[i].pa < g_ram_size && kept[i].pages <= (g_ram_size - kept[i].pa) / XK_PAGE_SIZE)
            reserve(kept[i].pa, kept[i].pages * XK_PAGE_SIZE);

    // The per-page tables, top down from the highest free pages (the
    // allocator records runs in one of them, so it cannot place them).
    {
        const ULONG bytes = 2 * g_pages * sizeof(USHORT);
        const ULONG count = (bytes + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE;
        ULONG start = g_pages - count;
        for (;; --start) {
            ULONG n = 0;
            while (n < count && !page_used(start + n)) ++n;
            if (n == count) break;
            if (!start) xk_panic("no memory for the page tables");
        }
        for (ULONG i = 0; i < count; ++i) set_used(start + i, true);
        auto* tables = xk_pa_ptr<USHORT>(start * XK_PAGE_SIZE);
        memset(tables, 0, count * XK_PAGE_SIZE);
        g_run = tables;
        g_protect = tables + g_pages;
        g_run[start] = (USHORT)count;
    }
    // The kept ranges stay allocations of their own (each can be freed) and
    // stay persisted.
    for (ULONG i = 0; i < kept_count; ++i) {
        const ULONG pfn = kept[i].pa / XK_PAGE_SIZE;
        if (kept[i].pa >= g_ram_size || kept[i].pages > g_pages - pfn || !kept[i].pages) continue;
        g_run[pfn] = (USHORT)kept[i].pages;
        for (ULONG p = 0; p < kept[i].pages; ++p) {
            set_persist(pfn + p, true);
            // A range kept across the reboot is an allocation of its own
            // (the title frees it with MmFreeContiguousMemory), not the bare
            // instance reservation: MmClaimGpuInstanceMemory must leave it.
            set_instance_reserved(pfn + p, false);
        }
    }

    // Our page directory: RAM at 0x80000000 (the pages in use), devices
    // identity mapped.  The contiguous window's page tables are allocated
    // first, then every page in use (those tables too) is entered.
    g_page_dir_pa = xk_alloc_pages(1, 0, 0xFFFFFFFF, 1);
    if (!g_page_dir_pa) xk_panic("no memory for the page directory");
    ULONG* pd = page_dir();
    memset(pd, 0, XK_PAGE_SIZE);
    const ULONG contig_pt_pages = g_pages / 1024;
    const ULONG contig_pt_pa = xk_alloc_pages(contig_pt_pages, 0, 0xFFFFFFFF, 1);
    if (!contig_pt_pa) xk_panic("no memory for the contiguous page tables");
    ULONG* contig_pt = xk_pa_ptr<ULONG>(contig_pt_pa);
    for (ULONG p = 0; p < g_pages; ++p) contig_pt[p] = page_used(p) ? (p << 12) | PTE_PRESENT | PTE_WRITE : 0;
    g_contig_pt_pa = contig_pt_pa;
    for (ULONG i = 0; i < contig_pt_pages; ++i)
        pd[(XK_CONTIGUOUS_VA >> 22) + i] = (contig_pt_pa + i * XK_PAGE_SIZE) | PTE_PRESENT | PTE_WRITE;
    // The write-combined view: titles (D3D, DirectSound) turn contiguous
    // addresses into 0xF0000000 | PA for the CPU's writes the GPU and APU
    // read.  On the console this window is the NV2A's frame buffer aperture
    // (BAR1 at physical 0xF0000000, write-combined by an MTRR), which shows
    // RAM; here it maps RAM itself, write-through so that the devices see
    // every write.
    for (ULONG pa = 0; pa < g_ram_size; pa += 0x400000)
        pd[(XK_WRITE_COMBINED_VA + pa) >> 22] = pa | PTE_PRESENT | PTE_WRITE | PTE_LARGE | PTE_PWT;
    for (ULONG va = 0xFD000000u; va != 0; va += 0x400000)
        pd[va >> 22] = va | PTE_PRESENT | PTE_WRITE | PTE_LARGE | PTE_PCD | PTE_PWT;
    pd[0xC0000000u >> 22] = g_page_dir_pa | PTE_PRESENT | PTE_WRITE;   // self-map

    // Large pages on, then switch.  The kernel runs at 0x80010000 and its
    // stack is in its image, both mapped the same in the old and new tables.
    __asm__ volatile(
        "movl %%cr4, %%eax\n\t"
        "orl $0x10, %%eax\n\t"     // PSE
        "movl %%eax, %%cr4\n\t"
        "movl %0, %%cr3"
        :
        : "r"(g_page_dir_pa)
        : "eax", "memory");

    if (!pool_add_region(POOL_INITIAL)) xk_panic("no memory for the pool");
    const ULONG bitmap_pa = xk_alloc_pages(SYSTEM_PAGES / 8 / XK_PAGE_SIZE, 0, 0xFFFFFFFF, 1);
    if (!bitmap_pa) xk_panic("no memory for the system memory map");
    g_system_bitmap = xk_pa_ptr<ULONG>(bitmap_pa);
    memset(g_system_bitmap, 0, SYSTEM_PAGES / 8);

    ULONG free_pages = 0;
    for (ULONG p = 0; p < g_pages; ++p) free_pages += !page_used(p);
    xk_printf("[mm] %u MB RAM, %u pages free, page directory at %08x, pool %u KB\n", g_ram_size >> 20, free_pages,
              g_page_dir_pa, POOL_INITIAL >> 10);
}

// The lowest page of the used run that page `pfn` (in use) belongs to.
static ULONG used_run_bottom(ULONG pfn) {
    while (pfn) {
        if ((pfn & 31) == 0 && g_bitmap[(pfn >> 5) - 1] == 0xFFFFFFFFu) pfn -= 32;
        else if (page_used(pfn - 1)) --pfn;
        else break;
    }
    return pfn;
}

// Highest free run first, as the original kernel hands out contiguous memory.
ULONG xk_alloc_pages(ULONG count, ULONG lowest_pa, ULONG highest_pa, ULONG align_pages) {
    if (!count || count > 0xFFFF) return 0;
    if (!align_pages) align_pages = 1;
    ULONG lo = lowest_pa / XK_PAGE_SIZE;
    ULONG hi = highest_pa >= g_ram_size ? g_pages : (highest_pa + 1) / XK_PAGE_SIZE;   // exclusive
    if (hi < count) return 0;
    ULONG flags = xk_save_flags_cli();
    // The same choice as trying every aligned start from the top down, without
    // the quadratic cost: no window fits above g_free_top, and a window that
    // holds a used page moves to the first start below that page's used run
    // (fully used bitmap words are skipped 32 pages at a time).
    const ULONG top = hi < g_free_top ? hi : g_free_top;
    if (top >= count) {
        ULONG start = (top - count) / align_pages * align_pages;
        while (start >= lo) {
            ULONG n = count;   // the highest used page in the window, from the top
            while (n) {        // free bitmap words 32 pages at a time
                if (n >= 32 && ((start + n) & 31) == 0 && g_bitmap[(start + n - 32) >> 5] == 0) n -= 32;
                else if (!page_used(start + n - 1)) --n;
                else break;
            }
            if (!n) {
                for (ULONG i = 0; i < count; ++i) {
                    set_used(start + i, true);
                    set_instance_reserved(start + i, false);   // now an allocation, not the reservation
                }
                g_run[start] = (USHORT)count;
                if (start + count == g_free_top) g_free_top = used_run_bottom(start);
                xk_restore_flags(flags);
                return start * XK_PAGE_SIZE;
            }
            const ULONG bottom = used_run_bottom(start + n - 1);   // the window must end at or below it
            if (bottom < count) break;
            const ULONG next = (bottom - count) / align_pages * align_pages;
            if (next >= start) break;   // cannot happen; guards the loop
            start = next;
        }
    }
    xk_restore_flags(flags);
    return 0;
}

void xk_release_reserved_pages(ULONG pa, ULONG size) {
    ULONG flags = xk_save_flags_cli();
    for (ULONG p = pa / XK_PAGE_SIZE; p < (pa + size) / XK_PAGE_SIZE && p < g_pages; ++p) {
        // Release only what is still the boot reservation.  A page that was
        // allocated since (the launch data page freed and reused, a driver's
        // contiguous memory) belongs to that allocation and stays.
        if (!instance_reserved(p)) continue;
        set_used(p, false);
        set_persist(p, false);
        set_instance_reserved(p, false);
        g_run[p] = 0;
        g_protect[p] = 0;
    }
    xk_restore_flags(flags);
}

ULONG xk_free_pages(ULONG pa) {
    ULONG pfn = pa / XK_PAGE_SIZE;
    if (pfn >= g_pages) return 0;
    ULONG flags = xk_save_flags_cli();
    const ULONG pages = g_run[pfn];
    for (ULONG i = 0; i < pages; ++i) {
        set_used(pfn + i, false);
        set_persist(pfn + i, false);
        set_instance_reserved(pfn + i, false);
        g_protect[pfn + i] = 0;
    }
    g_run[pfn] = 0;
    xk_restore_flags(flags);
    return pages;
}

// Selftest (selftest.cpp): a page that became an allocation since boot — the
// launch data page, freed and reused, or a driver's contiguous memory — is
// not released by MmClaimGpuInstanceMemory (which may only hand back the
// bare reservation).  Called after the claims in test_gpu_instance_memory,
// with the 16 KB above the 11 released pages still kept: claim 4 KB less and
// the page marked allocated must stay.
bool xk_selftest_claim_keeps_allocations() {
    constexpr ULONG page = 0x03FEB000;
    const ULONG pfn = page / XK_PAGE_SIZE;
    const ULONG copies = xk_ram_size() > (64u << 20) ? 2 : 1;
    set_instance_reserved(pfn, false);   // as the kept-range loop marks such a page at boot
    set_used(pfn, true);
    const ULONG before = xk_free_page_count();
    MmClaimGpuInstanceMemory(0x4000, nullptr);
    // The second instance copy (128 MB) still has its bare reservation page.
    return page_used(pfn) && !instance_reserved(pfn) && xk_free_page_count() == before + copies - 1;
}

// Committed user pages (virtual memory and XBE image), for MmQueryStatistics.
static ULONG g_user_pages_committed;
ULONG xk_user_pages_committed() { return g_user_pages_committed; }

bool xk_map_user_range(ULONG va, ULONG size) {
    ULONG end = (va + size + XK_PAGE_SIZE - 1) & ~(XK_PAGE_SIZE - 1);
    for (ULONG v = va & ~(XK_PAGE_SIZE - 1); v < end; v += XK_PAGE_SIZE) {
        ULONG* pt = page_table(v);
        if (!pt) return false;
        ULONG& pte = pt[(v >> 12) & 0x3FF];
        if (pte & (PTE_PRESENT | PTE_NOACCESS)) continue;   // committed already
        ULONG pa = xk_alloc_pages(1, 0, 0xFFFFFFFF, 1);
        if (!pa) return false;
        memset(xk_pa_ptr<void>(pa), 0, XK_PAGE_SIZE);
        pte = pa | PTE_PRESENT | PTE_WRITE | PTE_USER;
        invlpg(v);
        ++g_user_pages_committed;
    }
    return true;
}

void xk_unmap_user_range(ULONG va, ULONG size) {
    ULONG end = (va + size + XK_PAGE_SIZE - 1) & ~(XK_PAGE_SIZE - 1);
    for (ULONG v = va & ~(XK_PAGE_SIZE - 1); v < end; v += XK_PAGE_SIZE) {
        ULONG pde = page_dir()[v >> 22];
        if (!(pde & PTE_PRESENT) || (pde & PTE_LARGE)) continue;
        ULONG& pte = xk_pa_ptr<ULONG>(pde & ~0xFFFu)[(v >> 12) & 0x3FF];
        if (!(pte & (PTE_PRESENT | PTE_NOACCESS))) continue;
        ULONG pfn = pte >> 12;
        pte = 0;
        invlpg(v);
        --g_user_pages_committed;
        if (pfn < g_pages) {
            set_used(pfn, false);
            set_persist(pfn, false);
            g_run[pfn] = 0;
        }
    }
}

// The PTE bits of a system page with protection `protect` (a valid system
// protection, see xk_valid_system_protect): PAGE_READONLY clears the write
// bit (CR0.WP makes ring 0 honour it), PAGE_NOCACHE / PAGE_WRITECOMBINE set
// PCD / PWT.
static ULONG system_pte_bits(ULONG protect) {
    return PTE_PRESENT | ((protect & 0x04) ? PTE_WRITE : 0) | ((protect & 0x200) ? PTE_PCD : 0) |
           ((protect & 0x400) ? PTE_PWT : 0);
}

// System memory: `pages` pages at a VA in 0xD0000000-0xEFFFFFFF, with an
// unmapped guard page below, mapped with page protection `protect`: fresh
// zeroed pages (not physically contiguous), or with `map_pa` != ~0 the
// physical pages from map_pa up (MmMapIoSpace), or with `page_vas` the
// pages under those VAs (scatter/gather I/O); mapped pages carry
// PTE_SYSTEM_IO so that freeing the VA leaves them alone.  Returns the VA, 0
// when out of memory or address space.
extern "C" ULONG_PTR XBOXAPI MmGetPhysicalAddress(PVOID base_address);
static ULONG system_pages(ULONG pages, ULONG protect, ULONG map_pa, const PVOID* page_vas = nullptr) {
    if (!pages || pages >= SYSTEM_PAGES || pages > 0xFFFFF) return 0;
    const ULONG total = pages + 1;
    ULONG flags = xk_save_flags_cli();
    ULONG start = ~0u;
    for (ULONG tries = 0, i = g_system_next; tries < 2 && start == ~0u;) {
        if (i + total > SYSTEM_PAGES) {   // wrap once
            i = 0;
            ++tries;
            continue;
        }
        ULONG n = 0;
        while (n < total && !system_used(i + n)) ++n;
        if (n == total) start = i;
        else i += n + 1;
        if (tries == 1 && i >= g_system_next) break;
    }
    if (start == ~0u) {
        xk_restore_flags(flags);
        return 0;
    }
    for (ULONG n = 0; n < total; ++n) set_system_used(start + n, true);
    g_system_next = start + total;
    const ULONG guard = SYSTEM_VA + start * XK_PAGE_SIZE;
    if (page_vas) map_pa = 0;
    const ULONG bits = system_pte_bits(protect) | (map_pa != ~0u ? PTE_SYSTEM_IO : 0);
    bool ok = true;
    ULONG mapped = 0;
    for (; mapped < pages; ++mapped) {
        const ULONG va = guard + (mapped + 1) * XK_PAGE_SIZE;
        ULONG* pt = page_table(va);
        ULONG pa = !pt                  ? 0
                   : page_vas           ? MmGetPhysicalAddress(page_vas[mapped]) & ~(XK_PAGE_SIZE - 1)
                   : map_pa != ~0u      ? map_pa + mapped * XK_PAGE_SIZE
                                        : xk_alloc_pages(1, 0, 0xFFFFFFFF, 1);
        if (!pt || (map_pa == ~0u && !pa) || (page_vas && !MmGetPhysicalAddress(page_vas[mapped]))) {
            ok = false;
            break;
        }
        if (map_pa == ~0u) memset(xk_pa_ptr<void>(pa), 0, XK_PAGE_SIZE);
        pt[(va >> 12) & 0x3FF] = pa | bits;
    }
    ULONG* gpt = ok ? page_table(guard) : nullptr;
    if (!gpt) {   // undo
        for (ULONG k = 0; k < mapped; ++k) {
            const ULONG va = guard + (k + 1) * XK_PAGE_SIZE;
            ULONG& pte = page_table(va)[(va >> 12) & 0x3FF];
            const ULONG pfn = pte >> 12;
            pte = 0;
            invlpg(va);
            if (map_pa == ~0u) {
                set_used(pfn, false);
                g_run[pfn] = 0;
            }
        }
        for (ULONG n = 0; n < total; ++n) set_system_used(start + n, false);
        xk_restore_flags(flags);
        return 0;
    }
    gpt[(guard >> 12) & 0x3FF] = (pages << 12) | PTE_SYSTEM_GUARD;
    xk_restore_flags(flags);
    return guard + XK_PAGE_SIZE;
}

ULONG xk_alloc_system_pages(ULONG pages, ULONG protect) { return system_pages(pages, protect, ~0u); }
ULONG xk_map_system_pages(ULONG pa, ULONG pages, ULONG protect) { return system_pages(pages, protect, pa); }
ULONG xk_map_system_page_list(const PVOID* page_vas, ULONG pages) { return system_pages(pages, 0x04, 0, page_vas); }

bool xk_is_system_va(ULONG va) { return va >= SYSTEM_VA && va - SYSTEM_VA < SYSTEM_PAGES * XK_PAGE_SIZE; }

// A system page's protection from its PTE (0 when not mapped).
ULONG xk_system_page_protect(ULONG va) {
    const ULONG pde = page_dir()[va >> 22];
    if (!(pde & PTE_PRESENT)) return 0;
    const ULONG pte = xk_pa_ptr<ULONG>(pde & ~0xFFFu)[(va >> 12) & 0x3FF];
    if (!(pte & PTE_PRESENT)) return 0;
    return ((pte & PTE_WRITE) ? 0x04 : 0x02) |   // PAGE_READWRITE / PAGE_READONLY
           ((pte & PTE_PCD) ? 0x200 : (pte & PTE_PWT) ? 0x400 : 0);   // | PAGE_NOCACHE / PAGE_WRITECOMBINE
}

// Sets the protection of the mapped system pages in [va, va + size).
void xk_set_system_protect(ULONG va, ULONG size, ULONG protect) {
    const ULONG bits = system_pte_bits(protect);
    const ULONG end = va + size;
    ULONG flags = xk_save_flags_cli();
    for (ULONG v = va & ~(XK_PAGE_SIZE - 1); v < end && xk_is_system_va(v); v += XK_PAGE_SIZE) {
        const ULONG pde = page_dir()[v >> 22];
        if (!(pde & PTE_PRESENT)) continue;
        ULONG& pte = xk_pa_ptr<ULONG>(pde & ~0xFFFu)[(v >> 12) & 0x3FF];
        if (!(pte & PTE_PRESENT)) continue;
        pte = (pte & ~(PTE_WRITE | PTE_PCD | PTE_PWT)) | bits;
        invlpg(v);
    }
    xk_restore_flags(flags);
}

// The size in bytes of the system allocation starting at `va` (its guard
// page below holds the page count), 0 when `va` does not start one.
ULONG xk_system_allocation_size(ULONG va) {
    if (!xk_is_system_va(va) || (va & (XK_PAGE_SIZE - 1)) || va == SYSTEM_VA) return 0;
    const ULONG guard = va - XK_PAGE_SIZE;
    const ULONG pde = page_dir()[guard >> 22];
    if (!(pde & PTE_PRESENT)) return 0;
    const ULONG gpte = xk_pa_ptr<ULONG>(pde & ~0xFFFu)[(guard >> 12) & 0x3FF];
    return (gpte & (PTE_PRESENT | PTE_SYSTEM_GUARD)) == PTE_SYSTEM_GUARD ? (gpte >> 12) * XK_PAGE_SIZE : 0;
}

// Frees an allocation of xk_alloc_system_pages by its VA; returns its pages
// (0 for an address that is not the start of one).
ULONG xk_free_system_pages(ULONG va) {
    if (!xk_is_system_va(va) || (va & (XK_PAGE_SIZE - 1)) || va == SYSTEM_VA) return 0;
    const ULONG guard = va - XK_PAGE_SIZE;
    ULONG flags = xk_save_flags_cli();
    ULONG pde = page_dir()[guard >> 22];
    ULONG* gpte = (pde & PTE_PRESENT) ? &xk_pa_ptr<ULONG>(pde & ~0xFFFu)[(guard >> 12) & 0x3FF] : nullptr;
    if (!gpte || (*gpte & (PTE_PRESENT | PTE_SYSTEM_GUARD)) != PTE_SYSTEM_GUARD) {
        xk_restore_flags(flags);
        return 0;
    }
    const ULONG pages = *gpte >> 12;
    *gpte = 0;
    for (ULONG k = 0; k < pages; ++k) {
        const ULONG v = va + k * XK_PAGE_SIZE;
        ULONG& pte = xk_pa_ptr<ULONG>(page_dir()[v >> 22] & ~0xFFFu)[(v >> 12) & 0x3FF];
        const ULONG pfn = pte >> 12;
        const bool owned = !(pte & PTE_SYSTEM_IO);
        pte = 0;
        invlpg(v);
        if (owned && pfn < g_pages) {
            set_used(pfn, false);
            set_persist(pfn, false);
            g_run[pfn] = 0;
        }
    }
    const ULONG first = (guard - SYSTEM_VA) / XK_PAGE_SIZE;
    for (ULONG n = 0; n <= pages; ++n) set_system_used(first + n, false);
    xk_restore_flags(flags);
    return pages;
}

bool xk_user_page_present(ULONG va) {
    ULONG pde = page_dir()[va >> 22];
    if (!(pde & PTE_PRESENT)) return false;
    if (pde & PTE_LARGE) return true;
    return xk_pa_ptr<ULONG>(pde & ~0xFFFu)[(va >> 12) & 0x3FF] & (PTE_PRESENT | PTE_NOACCESS);   // committed
}

// Page protection of committed user pages, enforced in their PTEs (CR0.WP
// makes ring 0, where titles run, honour read-only pages): PAGE_NOACCESS
// takes the page out of the map (the PFN stays, marked PTE_NOACCESS); the
// read-only protections (PAGE_READONLY, PAGE_EXECUTE, PAGE_EXECUTE_READ)
// clear the write bit; PAGE_NOCACHE and PAGE_WRITECOMBINE set PCD and PWT.
// PAGE_GUARD is not enforced (the page stays as its base protection says).
void xk_protect_user_range(ULONG va, ULONG size, ULONG protect) {
    constexpr ULONG NOACCESS = 0x01, READWRITE = 0x04, WRITECOPY = 0x08, EXECUTE_READWRITE = 0x40,
                    EXECUTE_WRITECOPY = 0x80, NOCACHE = 0x200, WRITECOMBINE = 0x400;
    const ULONG base = protect & 0xFF;
    const bool writable = base == READWRITE || base == WRITECOPY || base == EXECUTE_READWRITE || base == EXECUTE_WRITECOPY;
    ULONG end = (va + size + XK_PAGE_SIZE - 1) & ~(XK_PAGE_SIZE - 1);
    for (ULONG v = va & ~(XK_PAGE_SIZE - 1); v < end; v += XK_PAGE_SIZE) {
        ULONG pde = page_dir()[v >> 22];
        if (!(pde & PTE_PRESENT) || (pde & PTE_LARGE)) continue;
        ULONG& pte = xk_pa_ptr<ULONG>(pde & ~0xFFFu)[(v >> 12) & 0x3FF];
        if (!(pte & (PTE_PRESENT | PTE_NOACCESS))) continue;   // not committed
        ULONG n = (pte & ~0xFFFu) | PTE_USER;
        if (base == NOACCESS) {
            n |= PTE_NOACCESS;
        } else {
            n |= PTE_PRESENT;
            if (writable) n |= PTE_WRITE;
            if (protect & NOCACHE) n |= PTE_PCD;
            if (protect & WRITECOMBINE) n |= PTE_PWT;
        }
        pte = n;
        invlpg(v);
    }
}

ULONG xk_contiguous_allocation_size(ULONG pa) {
    ULONG pfn = pa / XK_PAGE_SIZE;
    return pfn < g_pages ? (ULONG)g_run[pfn] * XK_PAGE_SIZE : 0;
}

void xk_persist_pages(ULONG pa, ULONG size, bool persist) {
    ULONG flags = xk_save_flags_cli();
    for (ULONG p = pa / XK_PAGE_SIZE; p < (pa + size + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE && p < g_pages; ++p)
        set_persist(p, persist);
    xk_restore_flags(flags);
}

ULONG xk_allocation_start(ULONG pa) {
    ULONG pfn = pa / XK_PAGE_SIZE;
    if (pfn >= g_pages || !page_used(pfn)) return ~0u;
    for (ULONG p = pfn + 1; p-- > 0;)
        if (g_run[p]) return p + g_run[p] > pfn ? p * XK_PAGE_SIZE : ~0u;
    return ~0u;
}

// The persisted pages still in use, as runs that start anew where an
// allocation starts (so each can still be freed on its own after the
// reboot).  Runs past `max` are dropped, with a line.
ULONG xk_collect_persisted(XkKeptRange* out, ULONG max) {
    ULONG n = 0, dropped = 0;
    bool open = false;
    for (ULONG p = 0; p < g_pages; ++p) {
        if (!persisted(p) || !page_used(p)) {
            open = false;
            continue;
        }
        if (open && !g_run[p]) {
            ++out[n - 1].pages;
            continue;
        }
        open = n < max;
        if (open) out[n++] = {p * XK_PAGE_SIZE, 1};
        else ++dropped;
    }
    if (dropped) xk_printf("[mm] quick reboot: %u persisted pages not kept (too many ranges)\n", dropped);
    return n;
}

ULONG xk_free_page_count() {
    ULONG flags = xk_save_flags_cli();
    if (!g_free_count_valid) {
        ULONG n = 0;
        for (ULONG p = 0; p < g_pages; ++p) n += !page_used(p);
        g_free_count = n;
        g_free_count_valid = true;
    }
    const ULONG n = g_free_count;
    xk_restore_flags(flags);
    return n;
}

namespace {

void* pool_alloc_in(PoolRegion& r, ULONG need, ULONG tag) {
    for (ULONG off = 0; off < r.size;) {
        auto* b = reinterpret_cast<PoolBlock*>(r.base + off);
        ULONG bsize = b->size & ~1u;
        if ((b->size & 1) && bsize >= need) {
            if (bsize - need >= 32) {
                reinterpret_cast<PoolBlock*>(r.base + off + need)->size = (bsize - need) | 1;
                bsize = need;
            }
            b->size = bsize;
            b->tag = tag;
            return b + 1;
        }
        off += bsize;
    }
    return nullptr;
}

}  // namespace

void* xk_pool_alloc(ULONG size, ULONG tag) {
    if (size > 0x7FFF0000u) return nullptr;
    ULONG need = (size + sizeof(PoolBlock) + 15) & ~15u;
    ULONG flags = xk_save_flags_cli();
    void* p = nullptr;
    for (ULONG i = 0; i < g_pool_regions && !p; ++i) p = pool_alloc_in(g_pool[i], need, tag);
    if (!p && pool_add_region(need > POOL_GROW ? need : POOL_GROW))
        p = pool_alloc_in(g_pool[g_pool_regions - 1], need, tag);
    xk_restore_flags(flags);
    return p;
}

void xk_pool_free(void* p) {
    if (!p) return;
    ULONG flags = xk_save_flags_cli();
    auto* b = static_cast<PoolBlock*>(p) - 1;
    for (ULONG i = 0; i < g_pool_regions; ++i) {
        PoolRegion& r = g_pool[i];
        if ((UCHAR*)b < r.base || (UCHAR*)b >= r.base + r.size) continue;
        b->size |= 1;
        // Merge with the following free blocks.
        for (;;) {
            ULONG next = (ULONG)((UCHAR*)b - r.base) + (b->size & ~1u);
            if (next >= r.size) break;
            auto* n = reinterpret_cast<PoolBlock*>(r.base + next);
            if (!(n->size & 1)) break;
            b->size += n->size & ~1u;
        }
        break;
    }
    xk_restore_flags(flags);
}

// ---- Exports ------------------------------------------------------------------

// The protection of system memory (contiguous memory and the system PTE
// ranges): PAGE_READONLY or PAGE_READWRITE, with at most one of
// PAGE_NOCACHE and PAGE_WRITECOMBINE.  Anything else is refused, as by
// nboxkrnl's MiConvertPageToSystemPtePermissions (upstream b624049).
bool xk_valid_system_protect(ULONG protect) {
    constexpr ULONG READONLY = 0x02, READWRITE = 0x04, NOCACHE = 0x200, WRITECOMBINE = 0x400;
    if (protect & ~(NOCACHE | WRITECOMBINE | READWRITE | READONLY)) return false;
    const ULONG access = protect & (READONLY | READWRITE), cache = protect & (NOCACHE | WRITECOMBINE);
    return (access == READONLY || access == READWRITE) && cache != (NOCACHE | WRITECOMBINE);
}

// Contiguous memory is one 4 MB-page linear map of RAM, so the protection
// is recorded per page for MmQueryAddressProtect, not put in the page
// tables: the pages stay read/write and cached (caching means nothing to
// an emulated GPU; no title is known to rely on read-only contiguous memory).
void xk_set_contiguous_protect(ULONG pa, ULONG size, ULONG protect) {
    const USHORT value = protect == 0x04 ? 0 : (USHORT)protect;
    ULONG flags = xk_save_flags_cli();
    for (ULONG p = pa / XK_PAGE_SIZE; p < (pa + size + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE && p < g_pages; ++p)
        g_protect[p] = value;
    xk_restore_flags(flags);
}

ULONG xk_contiguous_protect(ULONG pa) {
    const ULONG pfn = pa / XK_PAGE_SIZE;
    return pfn < g_pages && g_protect[pfn] ? g_protect[pfn] : 0x04;   // PAGE_READWRITE
}

extern "C" PVOID XBOXAPI MmAllocateContiguousMemoryEx(SIZE_T bytes, ULONG_PTR lowest, ULONG_PTR highest,
                                                       ULONG_PTR alignment, ULONG protect) {
    if (!bytes || !xk_valid_system_protect(protect)) return nullptr;
    ULONG pages = (bytes + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE;
    ULONG align = alignment > XK_PAGE_SIZE ? alignment / XK_PAGE_SIZE : 1;
    ULONG pa = xk_alloc_pages(pages, lowest, highest, align);
    if (pa) xk_set_contiguous_protect(pa, pages * XK_PAGE_SIZE, protect);
    return pa ? xk_pa_ptr<void>(pa) : nullptr;
}
XK_EXPORT(MmAllocateContiguousMemoryEx);

extern "C" PVOID XBOXAPI MmAllocateContiguousMemory(SIZE_T bytes) {
    return MmAllocateContiguousMemoryEx(bytes, 0, 0xFFFFFFFF, 0, 0x04 /* PAGE_READWRITE */);
}
XK_EXPORT(MmAllocateContiguousMemory);

extern "C" VOID XBOXAPI MmFreeContiguousMemory(PVOID base_address) {
    const ULONG_PTR base = reinterpret_cast<ULONG_PTR>(base_address);
    if (base >= XK_CONTIGUOUS_VA && base < XK_CONTIGUOUS_VA + g_ram_size) xk_free_pages(base - XK_CONTIGUOUS_VA);
}
XK_EXPORT(MmFreeContiguousMemory);

extern "C" ULONG_PTR XBOXAPI MmGetPhysicalAddress(PVOID base_address) {
    const ULONG_PTR va = reinterpret_cast<ULONG_PTR>(base_address);
    if (va >= XK_CONTIGUOUS_VA && va < XK_CONTIGUOUS_VA + g_ram_size) return va - XK_CONTIGUOUS_VA;
    ULONG pde = page_dir()[va >> 22];
    if (!(pde & PTE_PRESENT)) return 0;
    if (pde & PTE_LARGE) return (pde & 0xFFC00000u) | (va & 0x3FFFFF);
    ULONG pte = xk_pa_ptr<ULONG>(pde & ~0xFFFu)[(va >> 12) & 0x3FF];
    return (pte & PTE_PRESENT) ? (pte & ~0xFFFu) | (va & 0xFFF) : 0;
}
XK_EXPORT(MmGetPhysicalAddress);

// Devices are identity mapped and RAM is at 0x80000000.  The NV2A aperture
// at physical 0xF0000000 shows RAM, and this kernel maps RAM's
// write-combined view at those same addresses (nboxkrnl d5c9121 likewise
// returns the address itself for the aperture and the device range).
extern "C" PVOID XBOXAPI MmMapIoSpace(ULONG_PTR pa, SIZE_T bytes, ULONG protect) {
    if (!bytes) return nullptr;
    const ULONG last = pa + (bytes - 1);
    if (last < pa) return nullptr;
    if (pa >= 0xFD000000u) return reinterpret_cast<PVOID>(pa);
    if (pa >= XK_WRITE_COMBINED_VA && last < XK_WRITE_COMBINED_VA + g_ram_size) return reinterpret_cast<PVOID>(pa);
    if (last < g_ram_size) {   // RAM: a new mapping in system PTEs, as on a console (Xbox kernel test suite)
        const ULONG first = pa & ~(XK_PAGE_SIZE - 1);
        const ULONG va = xk_map_system_pages(first, (last - first) / XK_PAGE_SIZE + 1,
                                             xk_valid_system_protect(protect) ? protect : 0x04);
        return va ? reinterpret_cast<PVOID>(va + (pa - first)) : nullptr;
    }
    return nullptr;
}
XK_EXPORT(MmMapIoSpace);

// Removes a RAM mapping of MmMapIoSpace; device addresses (returned as they
// are) have nothing to unmap.
extern "C" VOID XBOXAPI MmUnmapIoSpace(PVOID base_address, SIZE_T) {
    const ULONG va = reinterpret_cast<ULONG_PTR>(base_address) & ~(XK_PAGE_SIZE - 1);
    if (xk_is_system_va(va)) xk_free_system_pages(va);
}
XK_EXPORT(MmUnmapIoSpace);

extern "C" PVOID XBOXAPI ExAllocatePoolWithTag(SIZE_T bytes, ULONG tag) {
    return xk_pool_alloc(bytes, tag);
}
XK_EXPORT(ExAllocatePoolWithTag);

extern "C" PVOID XBOXAPI ExAllocatePool(SIZE_T bytes) { return ExAllocatePoolWithTag(bytes, 0x656E6F4E /* "None" */); }
XK_EXPORT(ExAllocatePool);

extern "C" VOID XBOXAPI ExFreePool(PVOID p) { xk_pool_free(p); }
XK_EXPORT(ExFreePool);

extern "C" ULONG XBOXAPI ExQueryPoolBlockSize(PVOID p) {
    return p ? (reinterpret_cast<PoolBlock*>(p) - 1)->size - sizeof(PoolBlock) : 0;
}
XK_EXPORT(ExQueryPoolBlockSize);
