#pragma once
#include <cstddef>
#include "log.hpp"
#include <cstdint>
#include <cstdio>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX  // keep std::min/std::max usable
#  endif
#  include <windows.h>
#else
#  include <sys/mman.h>
#  ifndef MAP_NORESERVE  // FreeBSD 14 dropped it; PROT_NONE reservations commit nothing anyway
#    define MAP_NORESERVE 0
#  endif
#  include <sys/stat.h>
#  include <fcntl.h>
#  include <unistd.h>
#  ifdef __linux__
#    include <linux/memfd.h>
#    include <sys/syscall.h>
#  endif
#endif

namespace platform {

// Allocate RWX memory for the code cache slab.
inline void* alloc_exec(size_t size) {
#ifdef _WIN32
    return VirtualAlloc(nullptr, size,
                        MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
#else
    void* p = mmap(nullptr, size,
                   PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? nullptr : p;
#endif
}

inline void free_exec(void* p, size_t size) {
#ifdef _WIN32
    (void)size;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, size);
#endif
}

// Allocate plain RW memory for guest RAM.
inline void* alloc_ram(size_t size) {
#ifdef _WIN32
    return VirtualAlloc(nullptr, size,
                        MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    void* p = mmap(nullptr, size,
                   PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? nullptr : p;
#endif
}

// Make [p, p + size) read-only or read-write.
inline void protect_pages(void* p, size_t size, bool writable) {
#ifdef _WIN32
    DWORD old_prot;
    VirtualProtect(p, size, writable ? PAGE_READWRITE : PAGE_READONLY, &old_prot);
#else
    mprotect(p, size, writable ? (PROT_READ | PROT_WRITE) : PROT_READ);
#endif
}

// No access at all (a page the GPU still writes: Executor::guard_gpu_writes).
inline void protect_pages_none(void* p, size_t size) {
#ifdef _WIN32
    DWORD old_prot;
    VirtualProtect(p, size, PAGE_NOACCESS, &old_prot);
#else
    mprotect(p, size, PROT_NONE);
#endif
}

inline void free_ram(void* p, size_t size) {
#ifdef _WIN32
    (void)size;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, size);
#endif
}

// ---------------------------------------------------------------------------
// Fastmem window: 4 GB of host address space covering the whole 32-bit guest
// physical address space.  Guest RAM is a shared memory object (the
// "backing"); a WindowRange maps part of it at some window offset (several
// ranges give zero-cost aliases such as the Xbox RAM mirrors), or provides
// zero-filled private memory.  Everything else stays inaccessible, so
// accesses there fault into the fault handler (MMIO).
//
// Three implementations build the same layout:
//   Windows 10 1803+  placeholders (VirtualAlloc2 + MapViewOfFile3)
//   older Windows     fixed-address MapViewOfFileEx/VirtualAlloc in a range
//                     found by reserve-and-release (also used when the
//                     placeholder calls fail, e.g. under Wine)
//   POSIX             memfd/shm + mmap(MAP_FIXED) (FreeBSD: shm_open(SHM_ANON))
// ---------------------------------------------------------------------------

static constexpr uint64_t WINDOW_SIZE = 0x100000000ULL;  // 4 GB
static constexpr int      MAX_WINDOW_RANGES = 12;

struct WindowRange {
    uint64_t offset;          // within the window; 64 KB aligned
    uint64_t length;          // multiple of 64 KB
    uint64_t backing_offset;  // view: where in the backing object it starts
    bool     view;            // true: view of the backing; false: zero-filled
};

struct AliasedWindow {
    void*       base         = nullptr;  // guest PA 0
    size_t      backing_size = 0;
    WindowRange ranges[MAX_WINDOW_RANGES] = {};  // sorted by offset
    int         range_count  = 0;
#ifdef _WIN32
    HANDLE      section      = nullptr;
    bool        placeholders = false;    // built from placeholders (window_map works)
    size_t      view_granule = 0;        // window_map's unit there (detail::probe_view_granule)
#else
    int         memfd        = -1;
#endif
};

#ifdef _WIN32
// Runtime-resolved Windows 10 1803+ APIs for placeholder-based aliasing.
// We load these via GetProcAddress so we link against plain kernel32.lib
// and gracefully fall back on older Windows versions.
#ifndef MEM_RESERVE_PLACEHOLDER
#  define MEM_RESERVE_PLACEHOLDER  0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#  define MEM_REPLACE_PLACEHOLDER  0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#  define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

using PFN_VirtualAlloc2 = PVOID (WINAPI*)(
    HANDLE, PVOID, SIZE_T, ULONG, ULONG,
    void*, ULONG);
using PFN_MapViewOfFile3 = PVOID (WINAPI*)(
    HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG,
    void*, ULONG);
using PFN_UnmapViewOfFile2 = BOOL (WINAPI*)(HANDLE, PVOID, ULONG);

struct Win10MemApis {
    PFN_VirtualAlloc2  pVirtualAlloc2  = nullptr;
    PFN_MapViewOfFile3 pMapViewOfFile3 = nullptr;
    PFN_UnmapViewOfFile2 pUnmapViewOfFile2 = nullptr;
    bool resolved = false;
    bool available = false;

    void resolve() {
        if (resolved) return;
        resolved = true;
        HMODULE k = GetModuleHandleW(L"kernelbase.dll");
        if (!k) k = GetModuleHandleW(L"kernel32.dll");
        if (!k) return;
        pVirtualAlloc2  = (PFN_VirtualAlloc2) GetProcAddress(k, "VirtualAlloc2");
        pMapViewOfFile3 = (PFN_MapViewOfFile3)GetProcAddress(k, "MapViewOfFile3");
        pUnmapViewOfFile2 = (PFN_UnmapViewOfFile2)GetProcAddress(k, "UnmapViewOfFile2");
        available = pVirtualAlloc2 && pMapViewOfFile3;
    }
};

inline Win10MemApis& win10_mem_apis() {
    static Win10MemApis apis;
    apis.resolve();
    return apis;
}
#endif // _WIN32

#ifdef _WIN32
namespace detail {

// The inaccessible pieces between (and after) the ranges are separate
// allocations on Windows (placeholders or reservations); call fn(offset,
// length) for each one up to `end`.
template <class Fn>
void for_each_gap(const AliasedWindow& w, int ranges, uint64_t end, Fn fn) {
    uint64_t cursor = 0;
    for (int i = 0; i < ranges; ++i) {
        if (w.ranges[i].offset > cursor) fn(cursor, w.ranges[i].offset - cursor);
        cursor = w.ranges[i].offset + w.ranges[i].length;
    }
    if (end > cursor) fn(cursor, end - cursor);
}

// Release the first `done` ranges and every gap below `end` (the rest of
// the window, if any, is one piece starting at `end` that the caller owns).
inline void release_pieces(AliasedWindow& w, int done, uint64_t end) {
    auto base8 = static_cast<uint8_t*>(w.base);
    for (int i = 0; i < done; ++i) {
        const WindowRange& r = w.ranges[i];
        if (r.view) UnmapViewOfFile(base8 + r.offset);
        else        VirtualFree(base8 + r.offset, 0, MEM_RELEASE);
    }
    for_each_gap(w, done, end, [&](uint64_t off, uint64_t) {
        VirtualFree(base8 + off, 0, MEM_RELEASE);
    });
}

// Release every allocation inside a window that belongs entirely to us
// (placeholder path): views are unmapped, placeholders and private memory
// freed.  Not for the fixed-address path, where foreign allocations may sit
// inside the range we probed.
inline void release_owned_window(void* base) {
    auto p   = static_cast<uint8_t*>(base);
    auto end = p + WINDOW_SIZE;
    while (p < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(p, &mbi, sizeof mbi)) break;
        if (mbi.State != MEM_FREE) {
            BOOL freed = mbi.Type == MEM_MAPPED
                ? UnmapViewOfFile(mbi.AllocationBase)
                : VirtualFree(mbi.AllocationBase, 0, MEM_RELEASE);
            if (freed) continue;  // re-query: the range is free now
        }
        p = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
    }
}

// Placeholder path: split the 4 GB placeholder at every range boundary,
// always cutting from the start of the remaining piece, and replace the
// range pieces with views or committed memory.
inline bool build_with_placeholders(AliasedWindow& w) {
    auto& apis = win10_mem_apis();
    if (!apis.available) return false;
    w.base = apis.pVirtualAlloc2(nullptr, nullptr, WINDOW_SIZE,
                                 MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                 PAGE_NOACCESS, nullptr, 0);
    if (!w.base) {
        xlog::print(xlog::Level::warning, "[mem] placeholder reservation failed: err=%lu\n",
                    GetLastError());
        return false;
    }
    auto base8 = static_cast<uint8_t*>(w.base);
    uint64_t cursor = 0;  // start of the remaining placeholder
    for (int i = 0; i < w.range_count; ++i) {
        const WindowRange& r = w.ranges[i];
        bool ok = true;
        if (r.offset > cursor)  // cut off the gap: stays a placeholder
            ok = VirtualFree(base8 + cursor, r.offset - cursor,
                             MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        if (ok && r.offset + r.length < WINDOW_SIZE)  // cut off the range
            ok = VirtualFree(base8 + r.offset, r.length,
                             MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        if (ok) {
            void* p = r.view
                ? apis.pMapViewOfFile3(w.section, nullptr, base8 + r.offset,
                                       r.backing_offset, r.length,
                                       MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)
                : apis.pVirtualAlloc2(nullptr, base8 + r.offset, r.length,
                                      MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER,
                                      PAGE_READWRITE, nullptr, 0);
            ok = p != nullptr;
        }
        if (!ok) {
            xlog::print(xlog::Level::warning, "[mem] placeholder mapping of range %d failed: err=%lu\n",
                        i, GetLastError());
            release_owned_window(w.base);
            w.base = nullptr;
            return false;
        }
        cursor = r.offset + r.length;
    }
    return true;
}

// The smallest view window_map can make over `section` in place of a
// placeholder: the host page if a view of one page, at an address and a
// section offset that are page aligned but not 64 KB aligned, maps,
// protects, unmaps keeping its placeholder and maps again; else 64 KB (the
// view offset granularity), which every placeholder host allows.  Windows
// 10 1803+ does; Wine maps only 64 KB-aligned views.
inline size_t probe_view_granule(HANDLE section) {
    constexpr size_t BIG = 0x10000;
    auto& apis = win10_mem_apis();
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const size_t page = si.dwPageSize;
    if (page >= BIG) return BIG;
    auto base = static_cast<uint8_t*>(apis.pVirtualAlloc2(nullptr, nullptr, 2 * BIG,
                                                          MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                                          PAGE_NOACCESS, nullptr, 0));
    if (!base) return BIG;
    uint8_t* const at = base + page;
    bool ok = VirtualFree(at, page, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != 0;
    bool mapped = false;
    for (int pass = 0; pass < 2 && ok; ++pass) {
        mapped = apis.pMapViewOfFile3(section, nullptr, at, page, page, MEM_REPLACE_PLACEHOLDER,
                                      PAGE_READWRITE, nullptr, 0) != nullptr;
        DWORD old;
        ok = mapped && VirtualProtect(at, page, PAGE_READONLY, &old) != 0 &&
             VirtualProtect(at, page, PAGE_READWRITE, &old) != 0;
        if (mapped && pass == 0) {
            ok = ok && apis.pUnmapViewOfFile2(GetCurrentProcess(), at, MEM_PRESERVE_PLACEHOLDER) != 0;
            mapped = !ok;
        }
    }
    // What is left: placeholders before and after `at`, and at `at` a view
    // or a placeholder (or, if the split failed, one placeholder).
    if (mapped) apis.pUnmapViewOfFile2(GetCurrentProcess(), at, 0);
    else VirtualFree(at, 0, MEM_RELEASE);
    VirtualFree(base, 0, MEM_RELEASE);
    VirtualFree(at + page, 0, MEM_RELEASE);
    return ok ? page : BIG;
}

// Fixed-address path for Windows without (working) placeholders.
inline bool build_at_fixed_addresses(AliasedWindow& w) {
    constexpr int ATTEMPTS = 8;
    for (int attempt = 0; attempt < ATTEMPTS; ++attempt) {
        void* probe = VirtualAlloc(nullptr, WINDOW_SIZE, MEM_RESERVE, PAGE_NOACCESS);
        if (!probe) return false;  // no free 4 GB range at all
        VirtualFree(probe, 0, MEM_RELEASE);
        w.base = probe;
        auto base8 = static_cast<uint8_t*>(probe);

        int done = 0;
        uint64_t cursor = 0;
        bool ok = true;
        for (; done < w.range_count && ok; ++done) {
            const WindowRange& r = w.ranges[done];
            if (r.offset > cursor)
                ok = VirtualAlloc(base8 + cursor, r.offset - cursor,
                                  MEM_RESERVE, PAGE_NOACCESS) != nullptr;
            if (!ok) break;
            void* p = r.view
                ? MapViewOfFileEx(w.section, FILE_MAP_WRITE,
                                  (DWORD)(r.backing_offset >> 32), (DWORD)r.backing_offset,
                                  r.length, base8 + r.offset)
                : VirtualAlloc(base8 + r.offset, r.length,
                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!p) {
                // The gap before this range is ours; release it with the rest.
                if (r.offset > cursor) VirtualFree(base8 + cursor, 0, MEM_RELEASE);
                ok = false;
                break;
            }
            cursor = r.offset + r.length;
        }
        if (ok && cursor < WINDOW_SIZE)
            ok = VirtualAlloc(base8 + cursor, WINDOW_SIZE - cursor,
                              MEM_RESERVE, PAGE_NOACCESS) != nullptr;
        if (ok) return true;

        // Lost a race for part of the range: undo and try another one.
        release_pieces(w, done, cursor);
        w.base = nullptr;
    }
    return false;
}

} // namespace detail
#endif // _WIN32

// Build a 4 GB window over a new backing object of `backing_size` bytes.
// `ranges` must be sorted by offset and non-overlapping.  Returns a window
// with base == nullptr on failure.
inline AliasedWindow alloc_window(size_t backing_size, const WindowRange* ranges, int count) {
    AliasedWindow w;
    w.backing_size = backing_size;
    if (count > MAX_WINDOW_RANGES) return w;
    for (int i = 0; i < count; ++i) w.ranges[i] = ranges[i];
    w.range_count = count;

#ifdef _WIN32
    LARGE_INTEGER section_sz;
    section_sz.QuadPart = (LONGLONG)backing_size;
    w.section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                   section_sz.HighPart, section_sz.LowPart, nullptr);
    if (!w.section) return w;
    if (detail::build_with_placeholders(w)) {
        w.placeholders = true;
        w.view_granule = detail::probe_view_granule(w.section);
    } else {
        if (detail::build_at_fixed_addresses(w))
            xlog::print(xlog::Level::info, "[mem] fastmem window mapped at fixed addresses (no placeholder support)\n");
    }
    if (!w.base) {
        CloseHandle(w.section);
        w.section = nullptr;
    }
#else
#  ifdef __linux__
    w.memfd = (int)syscall(SYS_memfd_create, "xermu-ram", 0);
#  elif defined(__FreeBSD__)
    // An anonymous shared memory object (memfd_create() is a wrapper of the
    // same since FreeBSD 13): no name to race on or unlink.
    w.memfd = shm_open(SHM_ANON, O_RDWR, 0600);
#  else
    char name[64];
    snprintf(name, sizeof(name), "/xermu_ram_%d", (int)getpid());
    w.memfd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (w.memfd >= 0) shm_unlink(name);
#  endif
    if (w.memfd < 0) return w;
    if (ftruncate(w.memfd, (off_t)backing_size) < 0) {
        close(w.memfd);
        w.memfd = -1;
        return w;
    }
    void* base = mmap(nullptr, WINDOW_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        close(w.memfd);
        w.memfd = -1;
        return w;
    }
    auto base8 = static_cast<uint8_t*>(base);
    for (int i = 0; i < count; ++i) {
        const WindowRange& r = ranges[i];
        void* p = r.view
            ? mmap(base8 + r.offset, r.length, PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_FIXED, w.memfd, (off_t)r.backing_offset)
            : mmap(base8 + r.offset, r.length, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (p == MAP_FAILED) {
            munmap(base, WINDOW_SIZE);
            close(w.memfd);
            w.memfd = -1;
            return w;
        }
    }
    w.base = base;
#endif
    if (w.base)
        xlog::print(xlog::Level::info, "[mem] 4GB window allocated at %p\n", w.base);
    return w;
}

// A second host view of a window's whole backing object (offset == backing
// offset), outside the window; nullptr on failure.  Release with
// unmap_backing().
inline void* map_backing(const AliasedWindow& w) {
    if (!w.base) return nullptr;
#ifdef _WIN32
    return MapViewOfFile(w.section, FILE_MAP_ALL_ACCESS, 0, 0, w.backing_size);
#else
    void* p = mmap(nullptr, w.backing_size, PROT_READ | PROT_WRITE, MAP_SHARED, w.memfd, 0);
    return p == MAP_FAILED ? nullptr : p;
#endif
}

inline void unmap_backing(void* p, size_t size) {
    if (!p) return;
#ifdef _WIN32
    (void)size;
    UnmapViewOfFile(p);
#else
    munmap(p, size);
#endif
}

// Granularity of window_map / window_unmap for `w`, 0 if they are not
// available: the host page size, on POSIX hosts and on Windows with
// placeholders where a page-sized view works (a view replacing a
// placeholder needs only page alignment, address and section offset alike,
// on Windows 10 1803+); 64 KB on a placeholder host that maps only 64 KB
// aligned views (Wine).
inline size_t window_map_granule(const AliasedWindow& w) {
    if (!w.base) return 0;
#ifdef _WIN32
    auto& apis = win10_mem_apis();
    return w.placeholders && apis.pUnmapViewOfFile2 ? w.view_granule : 0u;
#else
    const long page = sysconf(_SC_PAGESIZE);
    return w.memfd >= 0 && page > 0 ? (size_t)page : 0u;
#endif
}

// Access a window_map mapping allows.
enum class WindowProt { none, read, read_write };

namespace detail {
#ifdef _WIN32
inline DWORD window_prot_win(WindowProt p) {
    return p == WindowProt::read_write ? PAGE_READWRITE : p == WindowProt::read ? PAGE_READONLY : PAGE_NOACCESS;
}
#else
inline int window_prot_posix(WindowProt p) {
    return p == WindowProt::read_write ? PROT_READ | PROT_WRITE : p == WindowProt::read ? PROT_READ : PROT_NONE;
}
#endif
}

// Host page mapping of guest RAM into the window, for callers that keep
// their own page tables (guest address -> RAM offset) and want fast-path
// access to what they map.
//
// window_map: map [backing_offset, + length) of the RAM backing at window
// offset `offset`, with access `prot`.  Both offsets and the length must
// be multiples of window_map_granule(w) (0: not available on this host /
// window).  The target range must be a gap of the window (inaccessible:
// not part of its RAM layout, or unmapped by window_unmap).  False on any
// failure (granule, alignment, the host's mapping limits such as
// vm.max_map_count): nothing is mapped then, the range stays inaccessible,
// and the caller keeps its slow path for it.
// window_protect: change the access of (part of) such a mapping.
// window_unmap: make (part of) such a mapping inaccessible again.  Any
// granule-aligned range, on every host: Windows unmaps a view only whole,
// so window_map makes one view per granule there, and window_protect and
// window_unmap go view by view.
inline bool window_map(AliasedWindow& w, uint64_t offset, uint64_t backing_offset, size_t length,
                       WindowProt prot = WindowProt::read_write) {
    const size_t g = window_map_granule(w);
    if (!g || !length || (offset | backing_offset | length) % g || offset + length > WINDOW_SIZE) return false;
    auto base8 = static_cast<uint8_t*>(w.base);
#ifdef _WIN32
    auto& apis = win10_mem_apis();
    // Per granule: cut it out of its placeholder, then replace it with a
    // view.  A granule that is a whole placeholder already (what
    // window_unmap left) has nothing to cut: the split's result is not
    // checked, the view's is.  The view is mapped read-write and then
    // lowered to `prot`: a view mapped read-only can never be made writable
    // (VirtualProtect fails), and window_protect must be able to.  On a
    // failure the views made so far go again.
    const DWORD want = detail::window_prot_win(prot);
    for (size_t o = 0; o < length; o += g) {
        VirtualFree(base8 + offset + o, g, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        bool ok = apis.pMapViewOfFile3(w.section, nullptr, base8 + offset + o, backing_offset + o, g,
                                       MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) != nullptr;
        DWORD old;
        if (ok && want != PAGE_READWRITE && !VirtualProtect(base8 + offset + o, g, want, &old)) {
            apis.pUnmapViewOfFile2(GetCurrentProcess(), base8 + offset + o, MEM_PRESERVE_PLACEHOLDER);
            ok = false;
        }
        if (!ok) {
            for (size_t u = 0; u < o; u += g)
                apis.pUnmapViewOfFile2(GetCurrentProcess(), base8 + offset + u, MEM_PRESERVE_PLACEHOLDER);
            return false;
        }
    }
    return true;
#else
    return mmap(base8 + offset, length, detail::window_prot_posix(prot), MAP_SHARED | MAP_FIXED, w.memfd,
                (off_t)backing_offset) != MAP_FAILED;
#endif
}
inline bool window_protect(AliasedWindow& w, uint64_t offset, size_t length, WindowProt prot) {
    const size_t g = window_map_granule(w);
    if (!g || (offset | length) % g || offset + length > WINDOW_SIZE) return false;
    auto base8 = static_cast<uint8_t*>(w.base);
#ifdef _WIN32
    // VirtualProtect stays within one view: one call per view.
    bool ok = true;
    for (size_t o = 0; o < length; o += g) {
        DWORD old;
        ok &= VirtualProtect(base8 + offset + o, g, detail::window_prot_win(prot), &old) != 0;
    }
    return ok;
#else
    return mprotect(base8 + offset, length, detail::window_prot_posix(prot)) == 0;
#endif
}
inline bool window_unmap(AliasedWindow& w, uint64_t offset, size_t length) {
    const size_t g = window_map_granule(w);
    if (!g || (offset | length) % g || offset + length > WINDOW_SIZE) return false;
    auto base8 = static_cast<uint8_t*>(w.base);
#ifdef _WIN32
    bool ok = true;
    for (size_t o = 0; o < length; o += g)
        ok &= win10_mem_apis().pUnmapViewOfFile2(GetCurrentProcess(), base8 + offset + o, MEM_PRESERVE_PLACEHOLDER) != 0;
    return ok;
#else
    return mmap(base8 + offset, length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED;
#endif
}

// An empty 4 GB window (all of it a gap) over the same backing object as
// `pa`, for window_map: guest pages mapped at guest virtual addresses
// (paged fastmem).  Freed with free_window.  base == nullptr on failure, or
// where window_map is not available for `pa`.
inline AliasedWindow create_vwindow(const AliasedWindow& pa) {
    AliasedWindow w;
    if (!window_map_granule(pa)) return w;
    w.backing_size = pa.backing_size;
#ifdef _WIN32
    auto& apis = win10_mem_apis();
    if (!DuplicateHandle(GetCurrentProcess(), pa.section, GetCurrentProcess(), &w.section, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
        return w;
    w.base = apis.pVirtualAlloc2(nullptr, nullptr, WINDOW_SIZE, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                 PAGE_NOACCESS, nullptr, 0);
    w.placeholders = w.base != nullptr;
    w.view_granule = pa.view_granule;
    if (!w.base) {
        CloseHandle(w.section);
        w.section = nullptr;
    }
#else
    w.memfd = dup(pa.memfd);
    if (w.memfd < 0) return w;
    void* base = mmap(nullptr, WINDOW_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) {
        close(w.memfd);
        w.memfd = -1;
        return w;
    }
    w.base = base;
#endif
    return w;
}

// Unmap everything window_map put into a window made by create_vwindow, in
// one call (POSIX).  False where the caller has to unmap view by view
// (Windows: window_unmap of each).
inline bool window_unmap_all(AliasedWindow& w) {
#ifdef _WIN32
    (void)w;
    return false;
#else
    if (!w.base) return false;
    return mmap(w.base, WINDOW_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) !=
           MAP_FAILED;
#endif
}

inline void free_window(AliasedWindow& w) {
    if (!w.base) return;
#ifdef _WIN32
    if (w.placeholders) detail::release_owned_window(w.base);   // also what window_map added
    else detail::release_pieces(w, w.range_count, WINDOW_SIZE);
    if (w.section) CloseHandle(w.section);
    w.section = nullptr;
#else
    munmap(w.base, WINDOW_SIZE);
    if (w.memfd >= 0) close(w.memfd);
    w.memfd = -1;
#endif
    w.base = nullptr;
}

} // namespace platform
