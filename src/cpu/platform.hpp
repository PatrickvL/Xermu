#pragma once
#include <cstddef>
#include "log.hpp"
#include <cstdint>
#include <cstdio>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#else
#  include <sys/mman.h>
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

inline void free_ram(void* p, size_t size) {
#ifdef _WIN32
    (void)size;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, size);
#endif
}

// ---------------------------------------------------------------------------
// Aliased RAM window for fastmem: allocates a contiguous virtual address
// range of `window_size` bytes, backed by a shared memory object of
// `backing_size` bytes.  The backing memory can then be mapped at multiple
// offsets within the window using `map_alias`.
//
// This is used to make the Xbox RAM mirror (0x0C000000) a zero-cost alias
// of main RAM (0x00000000) within the fastmem window, so both ranges
// resolve via the fast `OP [R12+R14]` path without MMIO dispatch.
//
// Layout of the Xbox fastmem window (320 MB = 0x14000000):
//   [0x00000000, 0x08000000)  128 MB  main RAM (backing section)
//   [0x08000000, 0x0C000000)   64 MB  gap (committed, zero-fill)
//   [0x0C000000, 0x10000000)   64 MB  mirror alias → backing[0, 64 MB)
//   [0x10000000, 0x14000000)   64 MB  mirror alias → backing[0, 64 MB)
// ---------------------------------------------------------------------------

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

struct Win10MemApis {
    PFN_VirtualAlloc2  pVirtualAlloc2  = nullptr;
    PFN_MapViewOfFile3 pMapViewOfFile3 = nullptr;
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
        available = pVirtualAlloc2 && pMapViewOfFile3;
    }
};

inline Win10MemApis& win10_mem_apis() {
    static Win10MemApis apis;
    apis.resolve();
    return apis;
}
#endif // _WIN32

struct AliasedWindow {
    void*    base         = nullptr;  // start of the virtual address range
    size_t   window_size  = 0;
    size_t   backing_size = 0;
#ifdef _WIN32
    HANDLE   section      = nullptr;
#else
    int      memfd        = -1;
#endif
};

#ifdef _WIN32
// ---------------------------------------------------------------------------
// Fallback for Windows without VirtualAlloc2/MapViewOfFile3 (before 10 1803).
//
// Builds the same layout as the placeholder path with APIs that exist on
// every Windows version: find a free range of `window_size` bytes by
// reserving and releasing it, then map the views and allocations at fixed
// addresses inside it with MapViewOfFileEx / VirtualAlloc.  Another thread
// may claim part of the range between the release and the fixed mappings,
// so the whole sequence is undone and retried a few times.
//
// The resulting pieces are the same as on the placeholder path (three
// views, a private gap allocation, and for the 4 GB window a reserved
// tail), so free_fastmem_window / free_4gb_window release both alike.
// ---------------------------------------------------------------------------
inline bool map_window_legacy(AliasedWindow& w, size_t window_size, size_t backing_size) {
    constexpr size_t MIRROR_BASE = 0x0C000000u;
    constexpr size_t MIRROR_WRAP = 0x04000000u;  // 64 MB
    constexpr size_t USED_END    = MIRROR_BASE + 2 * MIRROR_WRAP;
    constexpr int    ATTEMPTS    = 8;

    LARGE_INTEGER section_sz;
    section_sz.QuadPart = (LONGLONG)backing_size;
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                        section_sz.HighPart, section_sz.LowPart, nullptr);
    if (!section) return false;

    for (int attempt = 0; attempt < ATTEMPTS; ++attempt) {
        void* probe = VirtualAlloc(nullptr, window_size, MEM_RESERVE, PAGE_NOACCESS);
        if (!probe) break;  // no free range of this size at all
        VirtualFree(probe, 0, MEM_RELEASE);
        auto base8 = static_cast<uint8_t*>(probe);

        void* ram  = MapViewOfFileEx(section, FILE_MAP_WRITE, 0, 0, backing_size, base8);
        void* gap  = ram ? VirtualAlloc(base8 + backing_size, MIRROR_BASE - backing_size,
                                        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) : nullptr;
        void* mir1 = gap ? MapViewOfFileEx(section, FILE_MAP_WRITE, 0, 0, MIRROR_WRAP,
                                           base8 + MIRROR_BASE) : nullptr;
        void* mir2 = mir1 ? MapViewOfFileEx(section, FILE_MAP_WRITE, 0, 0, MIRROR_WRAP,
                                            base8 + MIRROR_BASE + MIRROR_WRAP) : nullptr;
        void* tail = base8;  // no tail for the 320 MB window
        if (mir2 && window_size > USED_END)
            tail = VirtualAlloc(base8 + USED_END, window_size - USED_END,
                                MEM_RESERVE, PAGE_NOACCESS);

        if (mir2 && tail) {
            w.base    = base8;
            w.section = section;
            return true;
        }

        // Lost a race for part of the range: undo and try another range.
        if (mir2) UnmapViewOfFile(mir2);
        if (mir1) UnmapViewOfFile(mir1);
        if (gap)  VirtualFree(gap, 0, MEM_RELEASE);
        if (ram)  UnmapViewOfFile(ram);
    }
    CloseHandle(section);
    return false;
}
#endif // _WIN32

// Native path: placeholders on Windows, memfd/shm + MAP_FIXED elsewhere.
// Use alloc_fastmem_window(), which adds the Windows fallback.
inline AliasedWindow alloc_fastmem_window_native(size_t window_size, size_t backing_size) {
    AliasedWindow w;
    w.window_size  = window_size;
    w.backing_size = backing_size;

    // Mirror constants (Xbox-specific).
    constexpr size_t MIRROR_BASE = 0x0C000000u;
    constexpr size_t MIRROR_WRAP = 0x04000000u;  // 64 MB
    const     size_t GAP_BASE    = backing_size;  // 0x08000000
    const     size_t GAP_SIZE    = MIRROR_BASE - backing_size;  // 64 MB

#ifdef _WIN32
    // --- Windows: VirtualAlloc2 placeholder + MapViewOfFile3 aliasing ---
    auto& apis = win10_mem_apis();
    if (!apis.available) return w;  // Windows before 10 1803

    // 1) Create a pagefile-backed section of `backing_size`.
    LARGE_INTEGER section_sz;
    section_sz.QuadPart = (LONGLONG)backing_size;
    w.section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                   PAGE_READWRITE, section_sz.HighPart,
                                   section_sz.LowPart, nullptr);
    if (!w.section) return w;

    // 2) Reserve a placeholder of `window_size`.
    w.base = apis.pVirtualAlloc2(nullptr, nullptr, window_size,
                                 MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                 PAGE_NOACCESS, nullptr, 0);
    if (!w.base) {
        CloseHandle(w.section);
        w.section = nullptr;
        return w;
    }

    auto fail = [&]() {
        // Best-effort cleanup.
        VirtualFree(w.base, 0, MEM_RELEASE);
        CloseHandle(w.section);
        w.base = nullptr;
        w.section = nullptr;
    };

    auto base8 = static_cast<uint8_t*>(w.base);

    // 3) Split placeholder into 4 chunks:
    //    [0, backing_size) [backing_size, MIRROR_BASE) [MIRROR_BASE, MIRROR_BASE+MIRROR_WRAP) [MIRROR_BASE+MIRROR_WRAP, window_size)

    // Split: [0, backing_size) | rest
    if (!VirtualFree(w.base, backing_size,
                     MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) { fail(); return w; }

    // Split: [backing_size, MIRROR_BASE) | [MIRROR_BASE, window_size)
    if (!VirtualFree(base8 + GAP_BASE, GAP_SIZE,
                     MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) { fail(); return w; }

    // Split: [MIRROR_BASE, MIRROR_BASE+64M) | [MIRROR_BASE+64M, window_size)
    if (!VirtualFree(base8 + MIRROR_BASE, MIRROR_WRAP,
                     MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) { fail(); return w; }

    // 4) Map main RAM at [0, backing_size).
    void* v0 = apis.pMapViewOfFile3(w.section, nullptr,
                                    base8, 0, backing_size,
                                    MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
                                    nullptr, 0);
    if (!v0) { fail(); return w; }

    // 5) Commit the gap [backing_size, MIRROR_BASE) as private zero-fill.
    void* vg = apis.pVirtualAlloc2(nullptr, base8 + GAP_BASE, GAP_SIZE,
                                   MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE,
                                   nullptr, 0);
    if (!vg) { fail(); return w; }

    // 6) Map mirror #1 at [MIRROR_BASE, MIRROR_BASE+64M) → backing[0, 64M).
    void* v1 = apis.pMapViewOfFile3(w.section, nullptr,
                                    base8 + MIRROR_BASE, 0, MIRROR_WRAP,
                                    MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
                                    nullptr, 0);
    if (!v1) { fail(); return w; }

    // 7) Map mirror #2 at [MIRROR_BASE+64M, window_size) → backing[0, 64M).
    void* v2 = apis.pMapViewOfFile3(w.section, nullptr,
                                    base8 + MIRROR_BASE + MIRROR_WRAP,
                                    0, MIRROR_WRAP,
                                    MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
                                    nullptr, 0);
    if (!v2) { fail(); return w; }

#else
    // --- Unix: memfd/shm_open + mmap MAP_FIXED aliasing ---

#  ifdef __linux__
    w.memfd = (int)syscall(SYS_memfd_create, "fastmem", 0);
#  else
    // macOS / BSD: use shm_open with a unique name, then unlink.
    char name[64];
    snprintf(name, sizeof(name), "/fastmem_%d", (int)getpid());
    w.memfd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (w.memfd >= 0) shm_unlink(name);
#  endif
    if (w.memfd < 0) return w;
    if (ftruncate(w.memfd, (off_t)backing_size) < 0) {
        close(w.memfd);
        w.memfd = -1;
        return w;
    }

    // 1) Reserve the full window as private anonymous.
    w.base = mmap(nullptr, window_size, PROT_NONE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (w.base == MAP_FAILED) {
        close(w.memfd);
        w.base = nullptr;
        w.memfd = -1;
        return w;
    }

    auto base8 = static_cast<uint8_t*>(w.base);
    auto fail = [&]() {
        munmap(w.base, window_size);
        close(w.memfd);
        w.base = nullptr;
        w.memfd = -1;
    };

    // 2) Map main RAM at offset 0.
    if (mmap(base8, backing_size, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_FIXED, w.memfd, 0) == MAP_FAILED) {
        fail(); return w;
    }

    // 3) Gap [backing_size, MIRROR_BASE) — make accessible private zero-fill.
    if (mmap(base8 + GAP_BASE, GAP_SIZE, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
        fail(); return w;
    }

    // 4) Mirror #1 at [MIRROR_BASE, MIRROR_BASE+64M) → backing[0, 64M).
    if (mmap(base8 + MIRROR_BASE, MIRROR_WRAP, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_FIXED, w.memfd, 0) == MAP_FAILED) {
        fail(); return w;
    }

    // 5) Mirror #2 at [MIRROR_BASE+64M, window_size) → backing[0, 64M).
    if (mmap(base8 + MIRROR_BASE + MIRROR_WRAP, MIRROR_WRAP, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_FIXED, w.memfd, 0) == MAP_FAILED) {
        fail(); return w;
    }
#endif
    return w;
}

inline void free_fastmem_window(AliasedWindow& w) {
    if (!w.base) return;
#ifdef _WIN32
    auto base8 = static_cast<uint8_t*>(w.base);
    constexpr size_t MIRROR_BASE = 0x0C000000u;
    constexpr size_t MIRROR_WRAP = 0x04000000u;
    // Unmap all views (order doesn't matter).
    UnmapViewOfFile(base8);                                // main RAM
    UnmapViewOfFile(base8 + MIRROR_BASE);                  // mirror 1
    UnmapViewOfFile(base8 + MIRROR_BASE + MIRROR_WRAP);    // mirror 2
    // Free the gap (committed private pages).
    VirtualFree(base8 + w.backing_size, 0, MEM_RELEASE);
    // The placeholder regions are now released by the unmap/free calls.
    if (w.section) CloseHandle(w.section);
    w.section = nullptr;
#else
    munmap(w.base, w.window_size);
    if (w.memfd >= 0) close(w.memfd);
    w.memfd = -1;
#endif
    w.base = nullptr;
}

// ---------------------------------------------------------------------------
// 4 GB fastmem window: reserves the full 32-bit guest PA space.
// RAM and mirrors are section-mapped (same as the 320 MB version).
// The remaining ~3.7 GB stays as MEM_RESERVE / PAGE_NOACCESS.
// Accesses to uncommitted pages trigger VEH for MMIO dispatch.
//
// Layout:
//   [0x00000000, 0x08000000)  128 MB  main RAM       (section-mapped)
//   [0x08000000, 0x0C000000)   64 MB  gap             (committed zero-fill)
//   [0x0C000000, 0x10000000)   64 MB  mirror alias #1 (section-mapped)
//   [0x10000000, 0x14000000)   64 MB  mirror alias #2 (section-mapped)
//   [0x14000000, 0x100000000) ~3.7 GB unmapped        (placeholder/NOACCESS)
// ---------------------------------------------------------------------------
inline AliasedWindow alloc_4gb_window_native(size_t backing_size) {
    constexpr size_t WINDOW_4GB    = 0x100000000ULL;
    constexpr size_t MIRROR_BASE   = 0x0C000000u;
    constexpr size_t MIRROR_WRAP   = 0x04000000u;  // 64 MB
    const     size_t GAP_BASE      = backing_size;  // 0x08000000
    const     size_t GAP_SIZE      = MIRROR_BASE - backing_size;
    [[maybe_unused]] constexpr size_t USED_END = 0x14000000u;  // end of mirror region

    AliasedWindow w;
    w.window_size  = WINDOW_4GB;
    w.backing_size = backing_size;

#ifdef _WIN32
    auto& apis = win10_mem_apis();
    if (!apis.available) return w;  // Windows before 10 1803

    // 1) Create section for RAM backing.
    LARGE_INTEGER section_sz;
    section_sz.QuadPart = (LONGLONG)backing_size;
    w.section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                   PAGE_READWRITE, section_sz.HighPart,
                                   section_sz.LowPart, nullptr);
    if (!w.section) {
        xlog::print(xlog::Level::warning, "[mem] 4GB: CreateFileMapping failed: %lu\n", GetLastError());
        return w;
    }

    // 2) Reserve 4 GB placeholder.
    w.base = apis.pVirtualAlloc2(nullptr, nullptr, WINDOW_4GB,
                                 MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                 PAGE_NOACCESS, nullptr, 0);
    if (!w.base) {
        DWORD err = GetLastError();
        xlog::print(xlog::Level::warning, "[mem] 4GB placeholder VirtualAlloc2 failed: err=%lu\n", err);
        // Probe largest free region to diagnose fragmentation
        size_t largest_free = 0;
        uintptr_t addr = 0;
        MEMORY_BASIC_INFORMATION mbi;
        while (VirtualQuery((void*)addr, &mbi, sizeof(mbi))) {
            if (mbi.State == MEM_FREE && mbi.RegionSize > largest_free)
                largest_free = mbi.RegionSize;
            uintptr_t next = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
            if (next <= addr) break;  // overflow
            addr = next;
        }
        xlog::print(xlog::Level::info, "[mem] largest free VA region: %zu MB (need 4096 MB)\n",
                largest_free / (1024*1024));
        CloseHandle(w.section);
        w.section = nullptr;
        return w;
    }

    auto base8 = static_cast<uint8_t*>(w.base);

    auto fail = [&](const char* step) {
        xlog::print(xlog::Level::warning, "[mem] 4GB: failed at step '%s', err=%lu\n", step, GetLastError());
        VirtualFree(w.base, 0, MEM_RELEASE);
        CloseHandle(w.section);
        w.base = nullptr;
        w.section = nullptr;
    };

    // 3) Split off [0, backing_size) from the placeholder.
    if (!VirtualFree(w.base, backing_size,
                     MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) { fail("split[0,RAM)"); return w; }

    // 4) Split [backing_size, MIRROR_BASE) from the remaining placeholder.
    if (!VirtualFree(base8 + GAP_BASE, GAP_SIZE,
                     MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) { fail("split[RAM,MIRROR)"); return w; }

    // 5) Split [MIRROR_BASE, MIRROR_BASE+64M) from the remaining placeholder.
    if (!VirtualFree(base8 + MIRROR_BASE, MIRROR_WRAP,
                     MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) { fail("split[MIRROR,+64M)"); return w; }

    // 6) Split [MIRROR_BASE+64M, USED_END) from the remaining placeholder.
    if (!VirtualFree(base8 + MIRROR_BASE + MIRROR_WRAP, MIRROR_WRAP,
                     MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) { fail("split[MIRROR+64M,END)"); return w; }

    // Now we have 5 regions:
    //   [0, backing_size) = free → map RAM
    //   [backing_size, MIRROR_BASE) = free → commit gap
    //   [MIRROR_BASE, MIRROR_BASE+64M) = free → map mirror 1
    //   [MIRROR_BASE+64M, USED_END) = free → map mirror 2
    //   [USED_END, 4GB) = placeholder → stays PAGE_NOACCESS

    // 7) Map RAM at [0, backing_size).
    void* v0 = apis.pMapViewOfFile3(w.section, nullptr,
                                    base8, 0, backing_size,
                                    MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
                                    nullptr, 0);
    if (!v0) { fail("MapView RAM"); return w; }

    // 8) Commit gap [backing_size, MIRROR_BASE).
    void* vg = apis.pVirtualAlloc2(nullptr, base8 + GAP_BASE, GAP_SIZE,
                                   MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE,
                                   nullptr, 0);
    if (!vg) { fail("commit gap"); return w; }

    // 9) Map mirror #1 at [MIRROR_BASE, MIRROR_BASE+64M).
    void* v1 = apis.pMapViewOfFile3(w.section, nullptr,
                                    base8 + MIRROR_BASE, 0, MIRROR_WRAP,
                                    MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
                                    nullptr, 0);
    if (!v1) { fail("MapView mirror1"); return w; }

    // 10) Map mirror #2 at [MIRROR_BASE+64M, USED_END).
    void* v2 = apis.pMapViewOfFile3(w.section, nullptr,
                                    base8 + MIRROR_BASE + MIRROR_WRAP,
                                    0, MIRROR_WRAP,
                                    MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE,
                                    nullptr, 0);
    if (!v2) { fail("MapView mirror2"); return w; }

    // [USED_END, 4GB) stays as placeholder → PAGE_NOACCESS
    // MMIO pages will be committed on demand via commit_mmio_page().

#else
    // --- Unix: memfd/shm_open + mmap ---
#  ifdef __linux__
    w.memfd = (int)syscall(SYS_memfd_create, "fastmem4g", 0);
#  else
    char name[64];
    snprintf(name, sizeof(name), "/fastmem4g_%d", (int)getpid());
    w.memfd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (w.memfd >= 0) shm_unlink(name);
#  endif
    if (w.memfd < 0) return w;
    if (ftruncate(w.memfd, (off_t)backing_size) < 0) {
        close(w.memfd); w.memfd = -1; return w;
    }

    w.base = mmap(nullptr, WINDOW_4GB, PROT_NONE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (w.base == MAP_FAILED) {
        close(w.memfd); w.base = nullptr; w.memfd = -1; return w;
    }
    auto base8 = static_cast<uint8_t*>(w.base);
    auto fail = [&]() {
        munmap(w.base, WINDOW_4GB);
        close(w.memfd);
        w.base = nullptr; w.memfd = -1;
    };

    if (mmap(base8, backing_size, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_FIXED, w.memfd, 0) == MAP_FAILED) { fail(); return w; }
    if (mmap(base8 + GAP_BASE, GAP_SIZE, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) { fail(); return w; }
    if (mmap(base8 + MIRROR_BASE, MIRROR_WRAP, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_FIXED, w.memfd, 0) == MAP_FAILED) { fail(); return w; }
    if (mmap(base8 + MIRROR_BASE + MIRROR_WRAP, MIRROR_WRAP, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_FIXED, w.memfd, 0) == MAP_FAILED) { fail(); return w; }
    // [USED_END, 4GB) stays as PROT_NONE (unmapped)
#endif
    return w;
}

inline void free_4gb_window(AliasedWindow& w) {
    if (!w.base) return;
#ifdef _WIN32
    constexpr size_t MIRROR_BASE = 0x0C000000u;
    constexpr size_t MIRROR_WRAP = 0x04000000u;
    constexpr size_t USED_END    = 0x14000000u;
    auto base8 = static_cast<uint8_t*>(w.base);
    UnmapViewOfFile(base8);                             // RAM
    UnmapViewOfFile(base8 + MIRROR_BASE);               // mirror 1
    UnmapViewOfFile(base8 + MIRROR_BASE + MIRROR_WRAP); // mirror 2
    VirtualFree(base8 + w.backing_size, 0, MEM_RELEASE);   // gap
    VirtualFree(base8 + USED_END, 0, MEM_RELEASE);         // remaining 3.7 GB
    if (w.section) CloseHandle(w.section);
    w.section = nullptr;
#else
    munmap(w.base, w.window_size);
    if (w.memfd >= 0) close(w.memfd);
    w.memfd = -1;
#endif
    w.base = nullptr;
}

// ---------------------------------------------------------------------------
// Public entry points.  On Windows, fall back to the fixed-address mapping
// when the placeholder APIs are missing (before 10 1803) or refuse the
// request (e.g. Wine implements VirtualAlloc2 without placeholders).
// Return an AliasedWindow with base == nullptr on failure.
// ---------------------------------------------------------------------------

// Xbox fastmem window with RAM + mirror aliases.
// `backing_size` = GUEST_RAM_SIZE (128 MB), `window_size` = FASTMEM_WINDOW_SIZE (320 MB).
inline AliasedWindow alloc_fastmem_window(size_t window_size, size_t backing_size) {
    AliasedWindow w = alloc_fastmem_window_native(window_size, backing_size);
#ifdef _WIN32
    if (!w.base && map_window_legacy(w, window_size, backing_size))
        xlog::print(xlog::Level::info, "[mem] fastmem window mapped at fixed addresses (no placeholder support)\n");
#endif
    return w;
}

// 4 GB window covering the whole 32-bit guest physical address space.
inline AliasedWindow alloc_4gb_window(size_t backing_size) {
    AliasedWindow w = alloc_4gb_window_native(backing_size);
#ifdef _WIN32
    if (!w.base && map_window_legacy(w, 0x100000000ULL, backing_size))
        xlog::print(xlog::Level::info, "[mem] 4GB window mapped at fixed addresses (no placeholder support)\n");
#endif
    return w;
}

} // namespace platform
