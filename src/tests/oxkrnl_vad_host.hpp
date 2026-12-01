// oxkrnl_vad_host.hpp — what oxkrnl/src/vad_tree.cpp needs from the kernel,
// for building it on the host (test_oxkrnl_vad_tree.cpp).  The pool counts
// its live blocks and can fail a chosen allocation.
#pragma once

#include <cstdint>
#include <cstdlib>

typedef uint32_t ULONG;
typedef unsigned char BOOLEAN;
typedef void VOID;
typedef void* PVOID;
#define TRUE 1
#define FALSE 0

inline int g_vad_alloc_fail_in = -1;   // fail the Nth allocation from now (-1 = never)
inline long g_vad_live = 0;

inline PVOID ExAllocatePoolWithTag(ULONG bytes, ULONG) {
    if (g_vad_alloc_fail_in == 0) {
        g_vad_alloc_fail_in = -1;
        return nullptr;
    }
    if (g_vad_alloc_fail_in > 0) --g_vad_alloc_fail_in;
    ++g_vad_live;
    return std::malloc(bytes);
}

inline VOID ExFreePool(PVOID p) {
    --g_vad_live;
    std::free(p);
}
