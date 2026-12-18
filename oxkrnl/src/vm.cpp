// SPDX-License-Identifier: GPL-2.0-or-later
//
// Virtual memory for titles: reserved regions (VADs) in the user range,
// committed page by page with fresh zeroed pages; the XBE image is one
// region too.  NtAllocate/Free/QueryVirtualMemory and the Mm queries.
#include "ke.h"
#include "vad_tree.hpp"

namespace {

constexpr ULONG MEM_COMMIT = 0x1000, MEM_RESERVE = 0x2000, MEM_DECOMMIT = 0x4000, MEM_RELEASE = 0x8000,
                MEM_FREE = 0x10000, MEM_PRIVATE = 0x20000, MEM_IMAGE = 0x1000000, MEM_TOP_DOWN = 0x100000,
                MEM_NOZERO = 0x800000;
constexpr ULONG PAGE_NOACCESS = 0x01, PAGE_READWRITE = 0x04;
constexpr ULONG USER_LOW = 0x00010000, USER_HIGH = 0x7FFF0000;   // exclusive
constexpr ULONG GRANULARITY = 0x10000;

// The VADs are nboxkrnl's AVL tree (vad_tree.cpp), which tiles the user
// range with Free and Reserved VADs; a region here is a Reserved VAD.
using Vad = VAD_NODE;
ULONG g_image_base, g_image_size;   // the XBE image's region (MEM_IMAGE)

ULONG round_up(ULONG v, ULONG a) { return (v + a - 1) & ~(a - 1); }

// DISPATCH_LEVEL: the tree is dispatcher-level state here.
bool tree_ready() {
    return MiVadRoot || InsertVADNode(USER_LOW, USER_HIGH - USER_LOW, Free, PAGE_NOACCESS);
}

ULONG vad_end(const Vad* v) { return v->m_Start + v->m_Vad.m_Size; }
ULONG vad_type(const Vad* v) {
    return g_image_size && v->m_Start == g_image_base ? MEM_IMAGE : MEM_PRIVATE;
}

// The region holding va, or null.
Vad* find(ULONG va) {
    if (!tree_ready() || va < USER_LOW || va >= USER_HIGH) return nullptr;
    Vad* v = GetVADNode(va);
    return v && v->m_Vad.m_Type == Reserved && va - v->m_Start < v->m_Vad.m_Size ? v : nullptr;
}

bool range_free(ULONG base, ULONG size) {
    if (!tree_ready() || base < USER_LOW || base + size > USER_HIGH || base + size < base) return false;
    BOOLEAN overflow = FALSE;
    return !CheckConflictingVAD(base, size, &overflow) && !overflow;
}

Vad* insert(ULONG base, ULONG size, ULONG protect) {
    if (!range_free(base, size) || !ConstructVAD(base, size, protect)) return nullptr;
    return find(base);
}

void erase(Vad* v) {
    DestructVAD(v->m_Start, v->m_Vad.m_Size);
}

// The lowest (or with top_down the highest) 64 KB-aligned free range.
ULONG find_free(ULONG size, bool top_down) {
    if (!tree_ready() || !size) return 0;
    if (top_down) {
        Vad* v = MiVadRoot;
        while (v->m_Right) v = v->m_Right;
        for (; v; v = v == MiFirstVad ? nullptr : GetPrevVAD(v)) {
            if (v->m_Vad.m_Type != Free || v->m_Vad.m_Size < size) continue;
            ULONG b = (vad_end(v) - size) & ~(GRANULARITY - 1);
            if (b >= v->m_Start && b >= USER_LOW) return b;
        }
        return 0;
    }
    for (Vad* v = MiFirstVad; v; v = GetNextVAD(v)) {
        if (v->m_Vad.m_Type != Free) continue;
        ULONG b = round_up(v->m_Start, GRANULARITY);
        if (b >= v->m_Start && b + size > b && b + size <= vad_end(v)) return b;
    }
    return 0;
}

}  // namespace

// The XBE image's region (xbe.cpp maps it).
bool xk_vm_reserve_image(ULONG base, ULONG size) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    bool ok = insert(base, round_up(size, XK_PAGE_SIZE), PAGE_READWRITE) != nullptr;
    if (ok) {
        g_image_base = base;
        g_image_size = round_up(size, XK_PAGE_SIZE);
    }
    xk_lower_irql(old);
    return ok;
}

// ---- Exports ------------------------------------------------------------------

extern "C" NTSTATUS XBOXAPI NtAllocateVirtualMemory(PVOID* base_address, ULONG_PTR zero_bits, PSIZE_T region_size,
                                                    ULONG type, ULONG protect) {
    if (!(type & (MEM_COMMIT | MEM_RESERVE)) || (type & ~(MEM_COMMIT | MEM_RESERVE | MEM_TOP_DOWN | MEM_NOZERO)) ||
        !*region_size || zero_bits > 21)
        return X_STATUS_INVALID_PARAMETER;
    const ULONG_PTR requested = reinterpret_cast<ULONG_PTR>(*base_address);
    ULONG base = requested;
    ULONG size = *region_size;
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    NTSTATUS status = X_STATUS_SUCCESS;
    Vad* v = base ? find(base) : nullptr;
    Vad* inserted = nullptr;   // a region this call reserved
    // A commit without a base reserves the region too (as NT does).
    if (!base) type |= MEM_RESERVE;
    if (type & MEM_RESERVE || !v) {
        if (!(type & MEM_RESERVE)) {
            status = X_STATUS_CONFLICTING_ADDRESSES;   // commit in nothing reserved
        } else {
            ULONG start = base & ~(GRANULARITY - 1);
            ULONG end = round_up(base + size, XK_PAGE_SIZE);
            size = end - start;
            if (base) {
                if (start < USER_LOW || end > USER_HIGH || !range_free(start, size)) status = X_STATUS_CONFLICTING_ADDRESSES;
            } else {
                size = round_up(*region_size, XK_PAGE_SIZE);
                start = find_free(size, type & MEM_TOP_DOWN);
                if (!start) status = X_STATUS_NO_MEMORY;
            }
            if (XK_NT_SUCCESS(status) && !(v = insert(start, size, protect))) status = X_STATUS_NO_MEMORY;
            if (XK_NT_SUCCESS(status)) {
                base = start;
                if (!requested) size = round_up(*region_size, XK_PAGE_SIZE);
                inserted = v;
            }
        }
    } else {
        ULONG start = base & ~(XK_PAGE_SIZE - 1);
        size = round_up(base + size, XK_PAGE_SIZE) - start;
        base = start;
        if (base + size > vad_end(v)) status = X_STATUS_CONFLICTING_ADDRESSES;
    }
    if (XK_NT_SUCCESS(status) && (type & MEM_COMMIT)) {
        // Commit all of it or nothing: count the pages first, so that a
        // request larger than the free memory (titles probe with those)
        // fails without taking the pages others need.
        ULONG missing = 0;
        for (ULONG p = base; p < base + size; p += XK_PAGE_SIZE)
            if (!xk_user_page_present(p)) ++missing;
        if (missing > xk_free_page_count() || !xk_map_user_range(base, size)) status = X_STATUS_NO_MEMORY;
        else xk_protect_user_range(base, size, protect);
        if (!XK_NT_SUCCESS(status) && inserted) {
            xk_unmap_user_range(base, size);
            erase(inserted);
        }
    }
    xk_lower_irql(old);
    if (XK_NT_SUCCESS(status)) {
        *base_address = reinterpret_cast<PVOID>(base);
        *region_size = size;
    }
    return status;
}
XK_EXPORT(NtAllocateVirtualMemory);

// As nboxkrnl's (ergo720, from console tests): unlike NT, MEM_RELEASE takes
// a nonzero size and a base inside the region, and frees just that range
// (the rest stays reserved); a size of 0 releases the whole region and then
// needs its base.  The range must lie in one region.  Releasing decommits
// too.  Returns the page-aligned base and size.
extern "C" NTSTATUS XBOXAPI NtFreeVirtualMemory(PVOID* base_address, PSIZE_T region_size, ULONG type) {
    const ULONG base = reinterpret_cast<ULONG_PTR>(*base_address);
    const ULONG bytes = *region_size;
    if ((type & ~(MEM_DECOMMIT | MEM_RELEASE)) || (type != MEM_DECOMMIT && type != MEM_RELEASE))
        return X_STATUS_INVALID_PARAMETER;
    if (base >= USER_HIGH || USER_HIGH - 1 - base < bytes) return X_STATUS_INVALID_PARAMETER;
    ULONG start = base & ~(XK_PAGE_SIZE - 1);
    ULONG size = bytes ? round_up(base + bytes, XK_PAGE_SIZE) - start : 0;
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    NTSTATUS status = X_STATUS_SUCCESS;
    BOOLEAN overflow = FALSE;
    Vad* v = tree_ready() ? CheckConflictingVAD(start, size, &overflow) : nullptr;
    if (!v) {
        status = 0xC00000A0;   // STATUS_MEMORY_NOT_ALLOCATED
    } else if (overflow) {
        status = 0xC000001A;   // STATUS_UNABLE_TO_FREE_VM
    } else if (type == MEM_RELEASE && !size && start != v->m_Start) {
        status = 0xC000009F;   // STATUS_FREE_VM_NOT_AT_BASE
    } else {
        if (!size && start == v->m_Start) size = v->m_Vad.m_Size;   // the whole region
        if (size) xk_unmap_user_range(start, size);
        if (type == MEM_RELEASE) {
            if (start == g_image_base && size == g_image_size) g_image_size = 0;
            DestructVAD(start, size);
        }
        *base_address = reinterpret_cast<PVOID>(start);
        *region_size = size;
    }
    xk_lower_irql(old);
    return status;
}
XK_EXPORT(NtFreeVirtualMemory);

struct MEMORY_BASIC_INFORMATION {
    ULONG BaseAddress, AllocationBase, AllocationProtect, RegionSize, State, Protect, Type;
};

extern "C" NTSTATUS XBOXAPI NtQueryVirtualMemory(PVOID base_address, MEMORY_BASIC_INFORMATION* info) {
    const ULONG_PTR address = reinterpret_cast<ULONG_PTR>(base_address);
    if (address >= USER_HIGH) return X_STATUS_INVALID_PARAMETER;
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    ULONG page = address & ~(XK_PAGE_SIZE - 1);
    Vad* v = find(address);
    if (!v) {
        // A free range: up to the next region (the end of its Free VAD).
        ULONG end = USER_HIGH;
        if (page >= USER_LOW && tree_ready()) {
            Vad* f = GetVADNode(page);
            if (f && vad_end(f) < end) end = vad_end(f);
        }
        *info = {page, 0, 0, end - page, MEM_FREE, PAGE_NOACCESS, 0};
    } else {
        bool committed = xk_user_page_present(page);
        ULONG end = page;
        while (end < vad_end(v) && xk_user_page_present(end) == committed) end += XK_PAGE_SIZE;
        *info = {page, v->m_Start, v->m_Vad.m_Protect, end - page, committed ? MEM_COMMIT : MEM_RESERVE,
                 committed ? v->m_Vad.m_Protect : 0, vad_type(v)};
    }
    xk_lower_irql(old);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtQueryVirtualMemory);

extern "C" ULONG XBOXAPI MmQueryAllocationSize(PVOID base_address) {
    const ULONG_PTR base = reinterpret_cast<ULONG_PTR>(base_address);
    if (base >= XK_CONTIGUOUS_VA && base < XK_CONTIGUOUS_VA + xk_ram_size())
        return xk_contiguous_allocation_size(base - XK_CONTIGUOUS_VA);
    if (xk_is_system_va(base)) return xk_system_allocation_size(base);
    Vad* v = find(base);
    return v ? v->m_Vad.m_Size : 0;
}
XK_EXPORT(MmQueryAllocationSize);

extern "C" ULONG XBOXAPI MmQueryAddressProtect(PVOID address) {
    const ULONG_PTR va = reinterpret_cast<ULONG_PTR>(address);
    if (va >= XK_CONTIGUOUS_VA && va < XK_CONTIGUOUS_VA + xk_ram_size())
        return xk_contiguous_mapped(va - XK_CONTIGUOUS_VA) ? xk_contiguous_protect(va - XK_CONTIGUOUS_VA) : 0;
    if (va >= 0xFD000000u) return PAGE_READWRITE | 0x200;   // PAGE_NOCACHE
    if (xk_is_system_va(va)) return xk_system_page_protect(va);
    Vad* v = find(va);
    return v && xk_user_page_present(va & ~(XK_PAGE_SIZE - 1)) ? v->m_Vad.m_Protect : 0;
}
XK_EXPORT(MmQueryAddressProtect);

// MmSetAddressProtect is for system memory (contiguous memory, as
// XPhysicalProtect and D3D use it): an invalid protection or a zero size
// changes nothing, as in nboxkrnl (upstream b624049).  Contiguous memory's
// protection is recorded (see xk_set_contiguous_protect), its pages stay
// read/write; system memory's goes into its PTEs.  A user
// address, which the original does not take, updates its VAD's record.
extern "C" VOID XBOXAPI MmSetAddressProtect(PVOID base_address, ULONG bytes, ULONG protect) {
    const ULONG_PTR base = reinterpret_cast<ULONG_PTR>(base_address);
    if (base >= XK_CONTIGUOUS_VA && base < XK_CONTIGUOUS_VA + xk_ram_size()) {
        if (bytes && xk_valid_system_protect(protect)) xk_set_contiguous_protect(base - XK_CONTIGUOUS_VA, bytes, protect);
    } else if (xk_is_system_va(base)) {
        if (bytes && xk_valid_system_protect(protect)) xk_set_system_protect(base, bytes, protect);
    } else if (Vad* v = find(base)) {
        v->m_Vad.m_Protect = protect;
    }
}
XK_EXPORT(MmSetAddressProtect);

extern "C" NTSTATUS XBOXAPI NtProtectVirtualMemory(PVOID* base_address, PSIZE_T size, ULONG protect,
                                                   PULONG old_protect) {
    // The pages of one region, committed ones only; the protection goes into
    // their PTEs (xk_protect_user_range) and the region keeps the latest one.
    const ULONG_PTR base = reinterpret_cast<ULONG_PTR>(*base_address);
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    Vad* v = find(base);
    NTSTATUS status = X_STATUS_SUCCESS;
    const ULONG start = base & ~(XK_PAGE_SIZE - 1);
    const ULONG end = round_up(base + (*size ? *size : 1), XK_PAGE_SIZE);
    if (!v) {
        status = X_STATUS_CONFLICTING_ADDRESSES;
    } else if (end > vad_end(v)) {
        status = X_STATUS_CONFLICTING_ADDRESSES;
    } else {
        if (old_protect) *old_protect = v->m_Vad.m_Protect;
        v->m_Vad.m_Protect = protect;
        xk_protect_user_range(start, end - start, protect);
        *base_address = reinterpret_cast<PVOID>(start);
        *size = end - start;
    }
    xk_lower_irql(old);
    return status;
}
XK_EXPORT(NtProtectVirtualMemory);

// The NV2A's instance memory: the 64 KB at physical 0x03FE0000, 64 KB below
// the top of the first 64 MB (reserved at boot, with its copy at the top of
// a 128 MB RAM).  The caller keeps the top `bytes` of it (rounded up to
// pages; MAXULONG keeps it all) and the rest goes back to the allocator.
// Returns where the instance memory ends, as the original kernel does: the
// top of RAM less the padding (the 64 KB between its end and the top).  The
// NV2A addresses PRAMIN from the RAM top down, so D3D finds its objects at
// PRAMIN offsets padding to padding + bytes: the kept top part (with 128 MB
// the copy at the top of RAM).
extern "C" PVOID XBOXAPI MmClaimGpuInstanceMemory(SIZE_T bytes, PSIZE_T padding) {
    constexpr ULONG INSTANCE_BASE = 0x03FE0000, INSTANCE_SIZE = 0x10000, PADDING = 0x10000;
    static ULONG kept = INSTANCE_SIZE;
    if (padding) *padding = PADDING;
    if (bytes != 0xFFFFFFFFu) {
        bytes = round_up(bytes, XK_PAGE_SIZE);
        KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
        if (bytes < kept) {   // release what is no longer kept, below the part that stays
            const ULONG from = INSTANCE_SIZE - kept, size = kept - bytes;
            xk_release_reserved_pages(INSTANCE_BASE + from, size);
            if (xk_ram_size() > (64u << 20))
                xk_release_reserved_pages(xk_ram_size() - INSTANCE_SIZE - PADDING + from, size);
            kept = bytes;
        }
        xk_lower_irql(old);
    }
    return reinterpret_cast<PVOID>(xk_pa_to_va(xk_ram_size() - PADDING));
}
XK_EXPORT(MmClaimGpuInstanceMemory);

extern "C" BOOLEAN XBOXAPI MmIsAddressValid(PVOID address) {
    const ULONG_PTR va = reinterpret_cast<ULONG_PTR>(address);
    if (va >= XK_CONTIGUOUS_VA && va < XK_CONTIGUOUS_VA + xk_ram_size()) return xk_contiguous_mapped(va - XK_CONTIGUOUS_VA);
    if (va >= 0xFD000000u) return va < 0xFFF00000u;   // devices and flash; not the top megabyte (kernel test suite)
    return xk_user_page_present(va & ~(XK_PAGE_SIZE - 1));
}
XK_EXPORT(MmIsAddressValid);

// System memory (kernel stacks, drivers): zeroed pages in the system range
// 0xD0000000-0xEFFFFFFF, where a console returns them (Xbox kernel test
// suite), each allocation above an unmapped guard page.  The protection
// must be one a system page can have (PAGE_READWRITE | PAGE_READONLY,
// PAGE_EXECUTE or both cache modifiers fail, as on a console in the suite);
// PAGE_NOCACHE / PAGE_WRITECOMBINE set PCD / PWT, PAGE_READONLY clears the write bit.
extern "C" PVOID XBOXAPI MmAllocateSystemMemory(ULONG bytes, ULONG protect) {
    if (!xk_valid_system_protect(protect)) return nullptr;
    return reinterpret_cast<PVOID>(xk_alloc_system_pages(round_up(bytes ? bytes : 1, XK_PAGE_SIZE) / XK_PAGE_SIZE,
                                                         protect));
}
XK_EXPORT(MmAllocateSystemMemory);

// Returns the number of pages freed.
extern "C" ULONG XBOXAPI MmFreeSystemMemory(PVOID base_address, ULONG /*bytes*/) {
    return xk_free_system_pages(reinterpret_cast<ULONG_PTR>(base_address));
}
XK_EXPORT(MmFreeSystemMemory);

// Kernel stacks: system memory returned by its top (the stack grows down
// from it, towards the guard page); MmDeleteKernelStack frees it by its limit.
extern "C" PVOID XBOXAPI MmCreateKernelStack(ULONG bytes, BOOLEAN /*debugger_thread*/) {
    bytes = round_up(bytes ? bytes : 0x3000, XK_PAGE_SIZE);
    auto* base = static_cast<UCHAR*>(MmAllocateSystemMemory(bytes, PAGE_READWRITE));
    return base ? base + bytes : nullptr;
}
XK_EXPORT(MmCreateKernelStack);

extern "C" VOID XBOXAPI MmDeleteKernelStack(PVOID /*stack_base*/, PVOID stack_limit) {
    MmFreeSystemMemory(stack_limit, 0);
}
XK_EXPORT(MmDeleteKernelStack);

// Paged pages move when contiguous memory claims them; a locked one (for
// DMA, as XAPI's USB and the title's drivers lock buffers) stays.
extern "C" VOID XBOXAPI MmLockUnlockBufferPages(PVOID base_address, SIZE_T bytes, BOOLEAN unlock) {
    xk_lock_buffer_pages(reinterpret_cast<ULONG>(base_address), bytes, unlock != 0);
}
XK_EXPORT(MmLockUnlockBufferPages);

extern "C" VOID XBOXAPI MmLockUnlockPhysicalPage(ULONG_PTR pa, BOOLEAN unlock) { xk_lock_physical_page(pa, unlock != 0); }
XK_EXPORT(MmLockUnlockPhysicalPage);

struct MM_STATISTICS {
    ULONG Length, TotalPhysicalPages, AvailablePages, VirtualMemoryBytesCommitted, VirtualMemoryBytesReserved,
        CachePagesCommitted, PoolPagesCommitted, StackPagesCommitted, ImagePagesCommitted;
};

extern "C" NTSTATUS XBOXAPI MmQueryStatistics(MM_STATISTICS* s) {
    if (!s || s->Length != sizeof(MM_STATISTICS)) return X_STATUS_INVALID_PARAMETER;
    ULONG length = s->Length;
    memset(s, 0, sizeof *s);
    s->Length = length;
    s->TotalPhysicalPages = xk_ram_size() / XK_PAGE_SIZE;
    s->AvailablePages = xk_free_page_count();
    s->VirtualMemoryBytesCommitted = xk_user_pages_committed() * XK_PAGE_SIZE;
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    if (tree_ready())
        for (Vad* v = MiFirstVad; v; v = GetNextVAD(v))
            if (v->m_Vad.m_Type == Reserved) s->VirtualMemoryBytesReserved += v->m_Vad.m_Size;
    xk_lower_irql(old);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(MmQueryStatistics);
