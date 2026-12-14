// Backing memory for xkernel_title_disk's image (xkernel_boot.hpp): a
// zero-filled block of about 2.8 GiB of which titles write a few MB.
//
// Elsewhere calloc maps zero pages lazily and charges nothing for untouched
// ones.  On Windows calloc commits the whole block (HeapAlloc of a large
// size commits; VirtualQuery shows one MEM_COMMIT region), which counts
// against the commit charge even though the pages stay untouched.  There
// the block is only reserved, and a vectored exception handler commits a
// 64 KiB chunk (fresh commits read as zero) when the disk code first
// touches it.

#include <cstddef>
#include <cstdint>
#include <cstdlib>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <atomic>
#  include <mutex>
#endif

namespace systems::inline microsoft::xbox {

#ifdef _WIN32

namespace {

constexpr int kSlots = 8;                  // live disk images at once
constexpr uintptr_t kChunk = 64 * 1024;
std::atomic<uintptr_t> g_base[kSlots];
std::atomic<uintptr_t> g_end[kSlots];
std::mutex g_mutex;                         // registration only
PVOID g_veh = nullptr;

LONG CALLBACK commit_on_touch(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || rec->NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t a = (uintptr_t)rec->ExceptionInformation[1];
    for (int i = 0; i < kSlots; ++i) {
        const uintptr_t b = g_base[i].load(std::memory_order_acquire);
        const uintptr_t e = g_end[i].load(std::memory_order_acquire);
        if (!b || a < b || a >= e) continue;
        uintptr_t lo = b + ((a - b) & ~(kChunk - 1));
        size_t n = (size_t)((e - lo) < kChunk ? (e - lo) : kChunk);
        // Committing a committed page again is harmless (two threads may race here).
        if (VirtualAlloc((void*)lo, n, MEM_COMMIT, PAGE_READWRITE))
            return EXCEPTION_CONTINUE_EXECUTION;
        return EXCEPTION_CONTINUE_SEARCH;   // out of commit: fail as before
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

uint8_t* xkernel_disk_alloc(size_t bytes) {
    std::lock_guard<std::mutex> lock(g_mutex);
    int slot = -1;
    for (int i = 0; i < kSlots && slot < 0; ++i)
        if (!g_base[i].load()) slot = i;
    if (slot < 0) return static_cast<uint8_t*>(std::calloc(bytes, 1));   // committed, still correct
    if (!g_veh) g_veh = AddVectoredExceptionHandler(1 /*first*/, commit_on_touch);
    if (!g_veh) return static_cast<uint8_t*>(std::calloc(bytes, 1));
    void* p = VirtualAlloc(nullptr, bytes, MEM_RESERVE, PAGE_NOACCESS);
    if (!p) return nullptr;
    g_end[slot].store((uintptr_t)p + bytes, std::memory_order_release);
    g_base[slot].store((uintptr_t)p, std::memory_order_release);
    return static_cast<uint8_t*>(p);
}

void xkernel_disk_free(uint8_t* p, size_t) {
    if (!p) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (int i = 0; i < kSlots; ++i)
        if (g_base[i].load() == (uintptr_t)p) {
            g_base[i].store(0, std::memory_order_release);
            g_end[i].store(0, std::memory_order_release);
            VirtualFree(p, 0, MEM_RELEASE);
            return;
        }
    std::free(p);   // a calloc fallback
}

#else

uint8_t* xkernel_disk_alloc(size_t bytes) { return static_cast<uint8_t*>(std::calloc(bytes, 1)); }
void xkernel_disk_free(uint8_t* p, size_t) { std::free(p); }

#endif

} // namespace systems::xbox
