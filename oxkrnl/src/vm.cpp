// SPDX-License-Identifier: GPL-2.0-or-later
//
// Virtual memory for titles: reserved regions (VADs) in the user range,
// committed page by page with fresh zeroed pages; the XBE image is one
// region too.  NtAllocate/Free/QueryVirtualMemory and the Mm queries.
#include "ke.h"

namespace {

constexpr ULONG MEM_COMMIT = 0x1000, MEM_RESERVE = 0x2000, MEM_DECOMMIT = 0x4000, MEM_RELEASE = 0x8000,
                MEM_FREE = 0x10000, MEM_PRIVATE = 0x20000, MEM_IMAGE = 0x1000000, MEM_TOP_DOWN = 0x100000,
                MEM_NOZERO = 0x800000;
constexpr ULONG PAGE_NOACCESS = 0x01, PAGE_READWRITE = 0x04;
constexpr ULONG USER_LOW = 0x00010000, USER_HIGH = 0x7FFF0000;   // exclusive
constexpr ULONG GRANULARITY = 0x10000;

struct Vad {
    ULONG base, size, protect, type;
};
constexpr ULONG MAX_VADS = 1024;
Vad g_vads[MAX_VADS];   // sorted by base
ULONG g_vad_count;

ULONG round_up(ULONG v, ULONG a) { return (v + a - 1) & ~(a - 1); }

Vad* find(ULONG va) {
    for (ULONG i = 0; i < g_vad_count; ++i)
        if (va >= g_vads[i].base && va - g_vads[i].base < g_vads[i].size) return &g_vads[i];
    return nullptr;
}

bool range_free(ULONG base, ULONG size) {
    for (ULONG i = 0; i < g_vad_count; ++i)
        if (base < g_vads[i].base + g_vads[i].size && g_vads[i].base < base + size) return false;
    return true;
}

Vad* insert(ULONG base, ULONG size, ULONG protect, ULONG type) {
    if (g_vad_count == MAX_VADS) return nullptr;
    ULONG i = 0;
    while (i < g_vad_count && g_vads[i].base < base) ++i;
    memmove(&g_vads[i + 1], &g_vads[i], (g_vad_count - i) * sizeof(Vad));
    g_vads[i] = {base, size, protect, type};
    ++g_vad_count;
    return &g_vads[i];
}

void erase(Vad* v) {
    ULONG i = (ULONG)(v - g_vads);
    memmove(&g_vads[i], &g_vads[i + 1], (g_vad_count - i - 1) * sizeof(Vad));
    --g_vad_count;
}

ULONG find_free(ULONG size, bool top_down) {
    if (top_down) {
        for (ULONG b = (USER_HIGH - size) & ~(GRANULARITY - 1); b >= USER_LOW; b -= GRANULARITY)
            if (range_free(b, size)) return b;
        return 0;
    }
    for (ULONG b = USER_LOW; b + size <= USER_HIGH && b + size > b; b += GRANULARITY)
        if (range_free(b, size)) return b;
    return 0;
}

}  // namespace

// The XBE image's region (xbe.cpp maps it).
bool xk_vm_reserve_image(ULONG base, ULONG size) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    bool ok = range_free(base, round_up(size, XK_PAGE_SIZE)) &&
              insert(base, round_up(size, XK_PAGE_SIZE), PAGE_READWRITE, MEM_IMAGE);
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
            if (XK_NT_SUCCESS(status) && !(v = insert(start, size, protect, MEM_PRIVATE))) status = X_STATUS_NO_MEMORY;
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
        if (base + size > v->base + v->size) status = X_STATUS_CONFLICTING_ADDRESSES;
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

extern "C" NTSTATUS XBOXAPI NtFreeVirtualMemory(PVOID* base_address, PSIZE_T region_size, ULONG type) {
    if (type != MEM_DECOMMIT && type != MEM_RELEASE) return X_STATUS_INVALID_PARAMETER;
    const ULONG_PTR base = reinterpret_cast<ULONG_PTR>(*base_address);
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    Vad* v = find(base);
    NTSTATUS status = X_STATUS_SUCCESS;
    if (!v) {
        status = 0xC000009F;   // STATUS_FREE_VM_NOT_AT_BASE / not a region
    } else if (type == MEM_RELEASE) {
        if (base != v->base || (*region_size && *region_size != v->size)) {
            status = 0xC000009F;
        } else {
            xk_unmap_user_range(v->base, v->size);
            *region_size = v->size;
            erase(v);
        }
    } else {
        ULONG start = base & ~(XK_PAGE_SIZE - 1);
        ULONG size = *region_size ? round_up(base + *region_size, XK_PAGE_SIZE) - start
                                  : v->base + v->size - start;
        xk_unmap_user_range(start, size);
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
        // A free range: up to the next region.
        ULONG end = USER_HIGH;
        for (ULONG i = 0; i < g_vad_count; ++i)
            if (g_vads[i].base > page) {
                end = g_vads[i].base;
                break;
            }
        *info = {page, 0, 0, end - page, MEM_FREE, PAGE_NOACCESS, 0};
    } else {
        bool committed = xk_user_page_present(page);
        ULONG end = page;
        while (end < v->base + v->size && xk_user_page_present(end) == committed) end += XK_PAGE_SIZE;
        *info = {page, v->base, v->protect, end - page, committed ? MEM_COMMIT : MEM_RESERVE,
                 committed ? v->protect : 0, v->type};
    }
    xk_lower_irql(old);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtQueryVirtualMemory);

extern "C" ULONG XBOXAPI MmQueryAllocationSize(PVOID base_address) {
    const ULONG_PTR base = reinterpret_cast<ULONG_PTR>(base_address);
    if (base >= XK_CONTIGUOUS_VA && base < XK_CONTIGUOUS_VA + xk_ram_size())
        return xk_contiguous_allocation_size(base - XK_CONTIGUOUS_VA);
    Vad* v = find(base);
    return v ? v->size : 0;
}
XK_EXPORT(MmQueryAllocationSize);

extern "C" ULONG XBOXAPI MmQueryAddressProtect(PVOID address) {
    const ULONG_PTR va = reinterpret_cast<ULONG_PTR>(address);
    if (va >= XK_CONTIGUOUS_VA && va < XK_CONTIGUOUS_VA + xk_ram_size()) return xk_contiguous_protect(va - XK_CONTIGUOUS_VA);
    if (va >= 0xFD000000u) return PAGE_READWRITE | 0x200;   // PAGE_NOCACHE
    Vad* v = find(va);
    return v && xk_user_page_present(va & ~(XK_PAGE_SIZE - 1)) ? v->protect : 0;
}
XK_EXPORT(MmQueryAddressProtect);

// MmSetAddressProtect is for system memory (contiguous memory, as
// XPhysicalProtect and D3D use it): an invalid protection or a zero size
// changes nothing, as in nboxkrnl (upstream b624049).  Protection is
// recorded (see xk_set_contiguous_protect); pages stay read/write.  A user
// address, which the original does not take, updates its VAD's record.
extern "C" VOID XBOXAPI MmSetAddressProtect(PVOID base_address, ULONG bytes, ULONG protect) {
    const ULONG_PTR base = reinterpret_cast<ULONG_PTR>(base_address);
    if (base >= XK_CONTIGUOUS_VA && base < XK_CONTIGUOUS_VA + xk_ram_size()) {
        if (bytes && xk_valid_system_protect(protect)) xk_set_contiguous_protect(base - XK_CONTIGUOUS_VA, bytes, protect);
    } else if (Vad* v = find(base)) {
        v->protect = protect;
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
    } else if (end > v->base + v->size) {
        status = X_STATUS_CONFLICTING_ADDRESSES;
    } else {
        if (old_protect) *old_protect = v->protect;
        v->protect = protect;
        xk_protect_user_range(start, end - start, protect);
        *base_address = reinterpret_cast<PVOID>(start);
        *size = end - start;
    }
    xk_lower_irql(old);
    return status;
}
XK_EXPORT(NtProtectVirtualMemory);

// Contiguous memory that survives a quick reboot: nothing to do until
// relaunching keeps memory.  (nboxkrnl, upstream 98b7adf, marks the PTEs
// persistent; nothing reads the mark there either yet.)
extern "C" VOID XBOXAPI MmPersistContiguousMemory(PVOID, ULONG, BOOLEAN) {}
XK_EXPORT(MmPersistContiguousMemory);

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
    if (va >= XK_CONTIGUOUS_VA && va < XK_CONTIGUOUS_VA + xk_ram_size()) return 1;
    if (va >= 0xFD000000u) return 1;
    return xk_user_page_present(va & ~(XK_PAGE_SIZE - 1));
}
XK_EXPORT(MmIsAddressValid);

// System memory (kernel stacks, drivers): page-granular contiguous memory.
extern "C" PVOID XBOXAPI MmAllocateSystemMemory(ULONG bytes, ULONG /*protect*/) {
    ULONG pa = xk_alloc_pages(round_up(bytes, XK_PAGE_SIZE) / XK_PAGE_SIZE, 0, 0xFFFFFFFF, 1);
    if (!pa) return nullptr;
    memset(xk_pa_ptr<void>(pa), 0, round_up(bytes, XK_PAGE_SIZE));
    return xk_pa_ptr<void>(pa);
}
XK_EXPORT(MmAllocateSystemMemory);

extern "C" ULONG XBOXAPI MmFreeSystemMemory(PVOID base_address, ULONG /*bytes*/) {
    const ULONG_PTR base = reinterpret_cast<ULONG_PTR>(base_address);
    if (base >= XK_CONTIGUOUS_VA) xk_free_pages(base - XK_CONTIGUOUS_VA);
    return 0;
}
XK_EXPORT(MmFreeSystemMemory);

// Kernel stacks: zeroed contiguous pages, returned by their top (the stack
// grows down from it); MmDeleteKernelStack frees them by their limit.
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

// Pages never move or get paged out here (contiguous memory stays where it
// was allocated, nothing is swapped), so locking them for DMA, as XAPI's
// USB and the title's drivers do, has nothing to do (as in nboxkrnl).
extern "C" VOID XBOXAPI MmLockUnlockBufferPages(PVOID, SIZE_T, BOOLEAN) {}
XK_EXPORT(MmLockUnlockBufferPages);

extern "C" VOID XBOXAPI MmLockUnlockPhysicalPage(ULONG_PTR, BOOLEAN) {}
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
    for (ULONG i = 0; i < g_vad_count; ++i) s->VirtualMemoryBytesReserved += g_vads[i].size;
    return X_STATUS_SUCCESS;
}
XK_EXPORT(MmQueryStatistics);
