// SPDX-License-Identifier: GPL-2.0-or-later
//
// Memory manager: a page frame database with colour free lists (the stock
// kernel's scheme, doc/design/memory-manager.md), the kernel's own page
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

constexpr ULONG PTE_PRESENT = 0x001, PTE_WRITE = 0x002, PTE_USER = 0x004, PTE_PWT = 0x008, PTE_PCD = 0x010,
                PTE_LARGE = 0x080,
                PTE_NOACCESS = 0x200;   // software bit: a committed page made PAGE_NOACCESS (not present, PFN kept)
constexpr ULONG POOL_INITIAL = 256u << 10;   // the first region, allocated at boot
constexpr ULONG POOL_GROW = 64u << 10;       // later regions: at least this much
constexpr ULONG POOL_MAX_REGIONS = 128;

ULONG g_ram_size = 64u << 20;
ULONG g_pages;
ULONG g_page_dir_pa;

// The page frame database (doc/design/memory-manager.md, in this kernel's
// own form): one entry per physical page, in pages of its own at the top of
// RAM (xk_mm_init).  Free pages are linked into 32 lists, one per colour
// (page & 31); a page in use is
//   RUN:   contiguous memory, or the kernel's own pages (its image, boot
//          reservations, pool regions, these tables): never moves;
//   PAGED: one page mapped at one virtual address by its PTE (virtual
//          memory, the XBE image, system memory and kernel stacks);
//   TABLE: a page table, for one page directory entry.
// PAGED and TABLE pages with no locks move when contiguous memory claims
// them (relocate).
enum : UCHAR { PF_FREE, PF_RUN, PF_PAGED, PF_TABLE };
enum : UCHAR {
    PFF_PERSIST = 1,    // kept by a quick reboot (MmPersistContiguousMemory)
    // Still the bare instance-memory reservation of xk_mm_init.  A page
    // leaves it when it becomes an allocation (or is freed):
    // MmClaimGpuInstanceMemory may only release pages that are still
    // reserved, or it would free memory drivers and titles have allocated
    // since boot.
    PFF_INSTANCE = 2,
};
constexpr USHORT NIL = 0xFFFF;
struct Pfn {
    // FREE: next and previous page in its list (NIL at the ends).  RUN: the
    // run's length at its first page (0 elsewhere) and the page protection
    // titles set (0 = PAGE_READWRITE).  PAGED: the virtual page number
    // (low 16 bits, high 4 bits).  TABLE: the page directory index.
    USHORT a, b;
    USHORT locks;       // PAGED, TABLE: lock count, in steps of 2 (MmLockUnlockBufferPages)
    UCHAR state, flags;
};
Pfn* g_pfn;
USHORT g_head[32], g_tail[32];
ULONG g_cursor;          // the colour the next page is taken from first
ULONG g_free_count;

// The page tables of the contiguous window (0x80000000 + PA), one PTE per
// physical page, in consecutive physical pages.  A page is mapped there
// while it is in use and unmapped when freed, as on a console (Xbox kernel
// test suite: MmIsAddressValid is FALSE for freed contiguous memory).  0
// until xk_mm_init builds them.
ULONG g_contig_pt_pa;

void invlpg(ULONG va) { __asm__ volatile("invlpg (%0)" ::"r"(va) : "memory"); }

bool page_used(ULONG pfn) { return g_pfn[pfn].state != PF_FREE; }
void contig_map(ULONG pfn, bool used) {
    if (!g_contig_pt_pa) return;
    ULONG& pte = xk_pa_ptr<ULONG>(g_contig_pt_pa)[pfn];
    if (used) {
        pte = (pfn << 12) | PTE_PRESENT | PTE_WRITE;
    } else {
        pte = 0;
        invlpg(XK_CONTIGUOUS_VA + (pfn << 12));
    }
}

void list_unlink(ULONG pfn) {
    Pfn& e = g_pfn[pfn];
    const ULONG c = pfn & 31;
    if (e.b == NIL) g_head[c] = e.a; else g_pfn[e.b].a = e.a;
    if (e.a == NIL) g_tail[c] = e.b; else g_pfn[e.a].b = e.b;
    --g_free_count;
}
// Gives page `pfn` back: to the head of its list (reused next) or the tail.
void free_page(ULONG pfn, bool at_head) {
    const ULONG flags = xk_save_flags_cli();
    contig_map(pfn, false);
    Pfn& e = g_pfn[pfn];
    const ULONG c = pfn & 31;
    e = {NIL, NIL, 0, PF_FREE, 0};
    if (g_head[c] == NIL) {
        g_head[c] = g_tail[c] = (USHORT)pfn;
    } else if (at_head) {
        e.a = g_head[c];
        g_pfn[g_head[c]].b = (USHORT)pfn;
        g_head[c] = (USHORT)pfn;
    } else {
        e.b = g_tail[c];
        g_pfn[g_tail[c]].a = (USHORT)pfn;
        g_tail[c] = (USHORT)pfn;
    }
    ++g_free_count;
    xk_restore_flags(flags);
}
// Takes one page: the head of the first non-empty list from the colour
// cursor on; the cursor moves past it.  Mapped in the contiguous window,
// state `state` with fields a and b.  ~0 when none is free.
ULONG take_page(UCHAR state, USHORT a, USHORT b) {
    const ULONG flags = xk_save_flags_cli();
    if (!g_free_count) {
        xk_restore_flags(flags);
        return ~0u;
    }
    ULONG c = g_cursor;
    while (g_head[c & 31] == NIL) ++c;
    c &= 31;
    const ULONG pfn = g_head[c];
    list_unlink(pfn);
    g_cursor = (c + 1) & 31;
    g_pfn[pfn] = {a, b, 0, state, 0};
    contig_map(pfn, true);
    xk_restore_flags(flags);
    return pfn;
}
// A page for the PTE of virtual address `va`, zeroed; 0 when none is free.
ULONG take_mapped_page(ULONG va) {
    const ULONG pfn = take_page(PF_PAGED, (USHORT)(va >> 12), (USHORT)(va >> 28));
    if (pfn == ~0u) return 0;
    memset(xk_pa_ptr<void>(pfn << 12), 0, XK_PAGE_SIZE);
    return pfn << 12;
}
void set_run(ULONG pfn, ULONG count) {
    for (ULONG i = 0; i < count; ++i) {
        g_pfn[pfn + i] = {0, 0, 0, PF_RUN, 0};
        contig_map(pfn + i, true);
    }
    g_pfn[pfn].a = (USHORT)count;
}
bool persisted(ULONG pfn) { return g_pfn[pfn].flags & PFF_PERSIST; }
void set_persist(ULONG pfn, bool persist) {
    if (persist) g_pfn[pfn].flags |= PFF_PERSIST;
    else g_pfn[pfn].flags &= (UCHAR)~PFF_PERSIST;
}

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

ULONG* page_dir() { return xk_pa_ptr<ULONG>(g_page_dir_pa); }

// Whether the page at physical address pa is mapped in the contiguous window.
bool contiguous_mapped(ULONG pa) { return pa < g_ram_size && page_used(pa / XK_PAGE_SIZE); }

// The page table for a VA, created if needed.  0 if out of memory.
ULONG* page_table(ULONG va) {
    ULONG& pde = page_dir()[va >> 22];
    if (!(pde & PTE_PRESENT)) {
        const ULONG pfn = take_page(PF_TABLE, (USHORT)(va >> 22), 0);
        if (pfn == ~0u) return nullptr;
        memset(xk_pa_ptr<void>(pfn << 12), 0, XK_PAGE_SIZE);
        pde = (pfn << 12) | PTE_PRESENT | PTE_WRITE | PTE_USER;
    }
    return xk_pa_ptr<ULONG>(pde & ~0xFFFu);
}
// The PTE mapping virtual address `va` (its page table exists).
ULONG& pte_of(ULONG va) { return xk_pa_ptr<ULONG>(page_dir()[va >> 22] & ~0xFFFu)[(va >> 12) & 0x3FF]; }

// Whether contiguous memory may take page `pfn`: free, or a PAGED or TABLE
// page with no locks.
bool acceptable(ULONG pfn) {
    const Pfn& e = g_pfn[pfn];
    return e.state == PF_FREE || (!e.locks && (e.state == PF_PAGED || e.state == PF_TABLE));
}
// Moves PAGED or TABLE page `pfn` to a free page, taken with the cursor at
// its colour; whoever maps it keeps the virtual address.  A PAGED page is
// copied and remapped in one block that writes no memory but the copy and
// the PTE, so the page may be the running thread's stack.
void relocate(ULONG pfn) {
    const Pfn e = g_pfn[pfn];
    g_cursor = pfn & 31;
    const ULONG to = take_page(e.state, e.a, e.b);
    g_pfn[to] = e;
    if (e.state == PF_TABLE) {
        memcpy(xk_pa_ptr<void>(to << 12), xk_pa_ptr<void>(pfn << 12), XK_PAGE_SIZE);
        ULONG& pde = page_dir()[e.a];
        pde = (pde & 0xFFFu) | (to << 12);
        __asm__ volatile("movl %%cr3, %%eax\n\tmovl %%eax, %%cr3" ::: "eax", "memory");
    } else {
        const ULONG va = ((ULONG)e.b << 28) | ((ULONG)e.a << 12);
        ULONG* pte = &pte_of(va);
        const ULONG value = (*pte & 0xFFFu) | (to << 12);
        ULONG src = xk_pa_to_va(pfn << 12), dst = xk_pa_to_va(to << 12), n = XK_PAGE_SIZE / 4;
        __asm__ volatile("cld\n\trep movsl\n\tmovl %3, (%4)\n\tinvlpg (%5)"
                         : "+S"(src), "+D"(dst), "+c"(n)
                         : "r"(value), "r"(pte), "r"(va)
                         : "memory");
    }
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

    // Never free: the first 64 KB (real mode area, the 2BL's page
    // directory), the kernel image, the NV2A instance memory and the page
    // above it at the top of the first 64 MB (MmClaimGpuInstanceMemory; with
    // 128 MB its second copy at the top of RAM too, as on a development
    // kit), the boot information and the XBE it points to, and after a quick
    // reboot the memory the last image persisted, where it was; the
    // loader's pre-entry code, which the title runs (a trainer keeps hooks
    // there).
    struct Range {
        ULONG pa, size;
        bool has(ULONG pfn) const { return pfn * XK_PAGE_SIZE + XK_PAGE_SIZE > pa && pfn * XK_PAGE_SIZE < pa + size; }
    };
    Range fixed[7], holes[8];
    ULONG n_fixed = 0, n_holes = 0;
    fixed[n_fixed++] = {0, 0x10000};
    fixed[n_fixed++] = {XK_KERNEL_BASE - XK_CONTIGUOUS_VA, kernel_image_size()};
    const Range instance[2] = {{0x03FE0000, 0x20000}, {g_ram_size - 0x20000, g_ram_size > (64u << 20) ? 0x20000u : 0u}};
    fixed[n_fixed++] = instance[0];
    fixed[n_fixed++] = instance[1];
    if (bi) {
        fixed[n_fixed++] = {(ULONG)bi - XK_CONTIGUOUS_VA, sizeof(XkBootInfo)};
        if (bi->xbe_pa && bi->xbe_size) fixed[n_fixed++] = {bi->xbe_pa, bi->xbe_size};
        if (xk_pre_entry_size(bi)) fixed[n_fixed++] = {bi->pre_entry_pa, xk_pre_entry_size(bi)};
    }
    // The self-test's sections (.xkt_*) go back unless it runs.
    if (!(bi && (bi->flags & XK_BOOT_SELFTEST))) {
        auto* base = reinterpret_cast<const UCHAR*>(XK_KERNEL_BASE);
        const ULONG pe = *reinterpret_cast<const ULONG*>(base + 0x3C);
        const ULONG count = *reinterpret_cast<const USHORT*>(base + pe + 6);
        const UCHAR* sec = base + pe + 24 + *reinterpret_cast<const USHORT*>(base + pe + 20);
        for (ULONG i = 0; i < count && n_holes < 8; ++i, sec += 40) {
            if (memcmp(sec, ".xkt_", 5) != 0) continue;
            const ULONG va = *reinterpret_cast<const ULONG*>(sec + 12), size = *reinterpret_cast<const ULONG*>(sec + 8);
            // Whole pages only (the pages it shares with other sections stay).
            const ULONG first = (XK_KERNEL_BASE - XK_CONTIGUOUS_VA + va + XK_PAGE_SIZE - 1) & ~(XK_PAGE_SIZE - 1);
            const ULONG end = (XK_KERNEL_BASE - XK_CONTIGUOUS_VA + va + size) & ~(XK_PAGE_SIZE - 1);
            if (end > first) holes[n_holes++] = {first, end - first};
        }
    }
    const XkKeptRange* kept;
    const ULONG kept_count = xk_kept_ranges(&kept);
    auto kept_ok = [&](ULONG i) {
        return kept[i].pa < g_ram_size && kept[i].pages && kept[i].pages <= (g_ram_size - kept[i].pa) / XK_PAGE_SIZE;
    };
    auto reserved = [&](ULONG pfn) {
        for (ULONG i = 0; i < n_holes; ++i)
            if (holes[i].has(pfn)) return false;
        for (ULONG i = 0; i < n_fixed; ++i)
            if (fixed[i].has(pfn)) return true;
        for (ULONG i = 0; i < kept_count; ++i)
            if (kept_ok(i) && Range{kept[i].pa, kept[i].pages * XK_PAGE_SIZE}.has(pfn)) return true;
        return false;
    };

    // The page frame database, in the highest pages not reserved.
    const ULONG db_pages = (g_pages * sizeof(Pfn) + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE;
    ULONG db = g_pages - db_pages;
    for (;; --db) {
        ULONG n = 0;
        while (n < db_pages && !reserved(db + n)) ++n;
        if (n == db_pages) break;
        if (!db) xk_panic("no memory for the page frame database");
    }
    g_pfn = xk_pa_ptr<Pfn>(db * XK_PAGE_SIZE);
    // The free lists: every other page in ascending order, each at the tail
    // of its list.
    for (ULONG c = 0; c < 32; ++c) g_head[c] = g_tail[c] = NIL;
    g_free_count = 0;
    g_cursor = 0;
    for (ULONG p = 0; p < g_pages; ++p) {
        if (reserved(p) || p - db < db_pages) g_pfn[p] = {0, 0, 0, PF_RUN, 0};
        else free_page(p, false);
    }
    g_pfn[db].a = (USHORT)db_pages;
    for (const Range& r : instance)
        for (ULONG p = 0; p < g_pages; ++p)
            if (r.has(p) && g_pfn[p].state == PF_RUN) g_pfn[p].flags |= PFF_INSTANCE;
    // The kept ranges stay allocations of their own (each can be freed) and
    // stay persisted.  Not the bare instance reservation either:
    // MmClaimGpuInstanceMemory must leave them (the title frees them with
    // MmFreeContiguousMemory).
    for (ULONG i = 0; i < kept_count; ++i) {
        if (!kept_ok(i)) continue;
        const ULONG pfn = kept[i].pa / XK_PAGE_SIZE;
        g_pfn[pfn].a = (USHORT)kept[i].pages;
        for (ULONG p = 0; p < kept[i].pages; ++p) g_pfn[pfn + p].flags = PFF_PERSIST;
    }
    // Halo takes all of [0x61000, 0x19A6000) at fixed addresses, then wants
    // one more page below 16 MB: the kernel has to leave pages free below
    // 0x61000 (the retail kernel does).
    ULONG low_free = 0;
    for (ULONG p = 0x10000 / XK_PAGE_SIZE; p < 0x61000 / XK_PAGE_SIZE; ++p) low_free += !page_used(p);
    if (low_free < 4) xk_printf("[mm] warning: only %u pages free below physical 0x61000\n", low_free);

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

    const ULONG free_pages = g_free_count;
    xk_printf("[mm] %u MB RAM, %u pages free, page frame database at %08x (%u pages), page directory at %08x, "
              "pool %u KB\n", g_ram_size >> 20, free_pages, (ULONG)g_pfn - XK_CONTIGUOUS_VA,
              (g_pages * (ULONG)sizeof(Pfn) + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE, g_page_dir_pa, POOL_INITIAL >> 10);
}

// Contiguous memory: a top-down search for a window of acceptable pages, as
// the stock kernel searches.  Below an exclusive top the window starts at
// the aligned page under the top, less the count rounded up to the
// alignment (measured on the retail kernel under LLE: 3 pages aligned to 4
// under a top of 4k+3 start at 4k-4, not 4k).  A page that is not
// acceptable becomes the next top, so each page is looked at once.  The
// window's free pages leave their lists first, then its paged pages move
// out.
ULONG xk_alloc_pages(ULONG count, ULONG lowest_pa, ULONG highest_pa, ULONG align_pages) {
    if (!count || count > 0xFFFF) return 0;
    if (!align_pages) align_pages = 1;
    // The page holding highest_pa is acceptable; a lowest above it is taken
    // down to it (the retail kernel, kernel test suite).
    const ULONG hi = highest_pa >= g_ram_size ? g_pages : highest_pa / XK_PAGE_SIZE + 1;   // exclusive
    const ULONG lo = lowest_pa / XK_PAGE_SIZE < hi ? lowest_pa / XK_PAGE_SIZE : hi - 1;
    if (hi < count) return 0;
    ULONG flags = xk_save_flags_cli();
    ULONG found = ~0u;
    if (count <= g_free_count) {
        const ULONG span = (count + align_pages - 1) / align_pages * align_pages;
        ULONG top = hi;   // exclusive
        for (;;) {
            const ULONG aligned = top / align_pages * align_pages;
            if (aligned < span || aligned - span < lo) break;
            const ULONG start = aligned - span;
            ULONG n = count;   // from the top
            while (n && acceptable(start + n - 1)) --n;
            if (!n) {
                found = start;
                break;
            }
            top = start + n - 1;   // the page that is not acceptable
        }
    }
    if (found != ~0u) {
        for (ULONG i = 0; i < count; ++i)
            if (g_pfn[found + i].state == PF_FREE) {
                list_unlink(found + i);
                g_pfn[found + i].state = PF_RUN;
            }
        for (ULONG i = 0; i < count; ++i)
            if (g_pfn[found + i].state != PF_RUN) relocate(found + i);
        set_run(found, count);
    }
    xk_restore_flags(flags);
    return found == ~0u ? 0 : found * XK_PAGE_SIZE;
}

void xk_release_reserved_pages(ULONG pa, ULONG size) {
    ULONG flags = xk_save_flags_cli();
    for (ULONG p = pa / XK_PAGE_SIZE; p < (pa + size) / XK_PAGE_SIZE && p < g_pages; ++p) {
        // Release only what is still the boot reservation.  A page that was
        // allocated since (the launch data page freed and reused, a driver's
        // contiguous memory) belongs to that allocation and stays.
        if (g_pfn[p].state == PF_RUN && (g_pfn[p].flags & PFF_INSTANCE)) free_page(p, true);
    }
    xk_restore_flags(flags);
}

ULONG xk_free_pages(ULONG pa) {
    ULONG pfn = pa / XK_PAGE_SIZE;
    if (pfn >= g_pages || g_pfn[pfn].state != PF_RUN) return 0;
    ULONG flags = xk_save_flags_cli();
    const ULONG pages = g_pfn[pfn].a;
    for (ULONG i = 0; i < pages; ++i) free_page(pfn + i, false);
    xk_restore_flags(flags);
    return pages;
}

// Locks: MmLockUnlockBufferPages and MmLockUnlockPhysicalPage add or take 2
// per page; a locked page does not move.  Contiguous memory and large pages
// have none.
static void lock_page(ULONG pfn, bool unlock) {
    if (pfn >= g_pages) return;
    Pfn& e = g_pfn[pfn];
    if (e.state == PF_PAGED || e.state == PF_TABLE) e.locks = (USHORT)(e.locks + (unlock ? -2 : 2));
}
void xk_lock_buffer_pages(ULONG va, ULONG size, bool unlock) {
    if (!size || (va >= XK_CONTIGUOUS_VA && va < XK_CONTIGUOUS_VA + 0x10000000u)) return;
    ULONG flags = xk_save_flags_cli();
    const ULONG last = (va + size - 1) & ~(XK_PAGE_SIZE - 1);
    for (ULONG v = va & ~(XK_PAGE_SIZE - 1);; v += XK_PAGE_SIZE) {
        const ULONG pde = page_dir()[v >> 22];
        if ((pde & PTE_PRESENT) && !(pde & PTE_LARGE)) lock_page(pte_of(v) >> 12, unlock);
        if (v == last) break;
    }
    xk_restore_flags(flags);
}
void xk_lock_physical_page(ULONG pa, bool unlock) {
    ULONG flags = xk_save_flags_cli();
    lock_page(pa / XK_PAGE_SIZE, unlock);
    xk_restore_flags(flags);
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
    if (g_pfn[pfn].state == PF_FREE) list_unlink(pfn);   // as the kept-range loop marks such a page at boot
    set_run(pfn, 1);
    const ULONG before = xk_free_page_count();
    MmClaimGpuInstanceMemory(0x4000, nullptr);
    // The second instance copy (128 MB) still has its bare reservation page.
    return page_used(pfn) && !(g_pfn[pfn].flags & PFF_INSTANCE) && xk_free_page_count() == before + copies - 1;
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
        const ULONG pa = take_mapped_page(v);
        if (!pa) return false;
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
        if (pfn < g_pages) free_page(pfn, true);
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
                                        : take_mapped_page(va);
        if (!pt || (map_pa == ~0u && !pa) || (page_vas && !MmGetPhysicalAddress(page_vas[mapped]))) {
            ok = false;
            break;
        }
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
            if (map_pa == ~0u) free_page(pfn, true);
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
        if (owned && pfn < g_pages) free_page(pfn, true);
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
    return pfn < g_pages && g_pfn[pfn].state == PF_RUN ? (ULONG)g_pfn[pfn].a * XK_PAGE_SIZE : 0;
}

void xk_persist_pages(ULONG pa, ULONG size, bool persist) {
    ULONG flags = xk_save_flags_cli();
    for (ULONG p = pa / XK_PAGE_SIZE; p < (pa + size + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE && p < g_pages; ++p)
        set_persist(p, persist);
    xk_restore_flags(flags);
}

ULONG xk_allocation_start(ULONG pa) {
    ULONG pfn = pa / XK_PAGE_SIZE;
    for (ULONG p = pfn + 1; p-- > 0 && pfn < g_pages && g_pfn[p].state == PF_RUN;)
        if (g_pfn[p].a) return p + g_pfn[p].a > pfn ? p * XK_PAGE_SIZE : ~0u;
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
        if (open && g_pfn[p].state == PF_RUN && !g_pfn[p].a) {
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

ULONG xk_free_page_count() { return g_free_count; }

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

// The retail kernel's pool (kernel test suite, ExQueryPoolBlockSize): blocks of
// 32-byte steps with an 8-byte header up to 0xFD8 bytes, whole pages above. A
// larger request takes its own pages, which go back on free, so it fails when
// no free pages are left (kernel test suite, RtlUpcaseUnicodeString). Its
// address is page aligned; a small block's never is.
constexpr ULONG POOL_SMALL_MAX = 0xFD8;

void* xk_pool_alloc(ULONG size, ULONG tag) {
    if (size > 0x7FFF0000u) return nullptr;
    if (size > POOL_SMALL_MAX) {
        const ULONG pa = xk_alloc_pages((size + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE, 0, 0xFFFFFFFF, 1);
        return pa ? xk_pa_ptr<void>(pa) : nullptr;
    }
    const ULONG need = (size + sizeof(PoolBlock) + 31) & ~31u;
    ULONG flags = xk_save_flags_cli();
    void* p = nullptr;
    for (ULONG i = 0; i < g_pool_regions && !p; ++i) p = pool_alloc_in(g_pool[i], need, tag);
    if (!p && pool_add_region(POOL_GROW)) p = pool_alloc_in(g_pool[g_pool_regions - 1], need, tag);
    xk_restore_flags(flags);
    return p;
}

static bool pool_pages(const void* p) { return !(reinterpret_cast<ULONG_PTR>(p) & (XK_PAGE_SIZE - 1)); }

void xk_pool_free(void* p) {
    if (!p) return;
    if (pool_pages(p)) {
        xk_free_pages(reinterpret_cast<ULONG_PTR>(p) - XK_CONTIGUOUS_VA);
        return;
    }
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
        if (g_pfn[p].state == PF_RUN) g_pfn[p].b = value;
    xk_restore_flags(flags);
}

ULONG xk_contiguous_protect(ULONG pa) {
    const ULONG pfn = pa / XK_PAGE_SIZE;
    return pfn < g_pages && g_pfn[pfn].state == PF_RUN && g_pfn[pfn].b ? g_pfn[pfn].b : 0x04;   // PAGE_READWRITE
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
    if (!p) return 0;
    if (pool_pages(p)) return xk_contiguous_allocation_size(reinterpret_cast<ULONG_PTR>(p) - XK_CONTIGUOUS_VA);
    return ((reinterpret_cast<PoolBlock*>(p) - 1)->size & ~1u) - sizeof(PoolBlock);
}
XK_EXPORT(ExQueryPoolBlockSize);
