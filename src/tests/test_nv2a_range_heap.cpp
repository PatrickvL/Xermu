// test_nv2a_range_heap: first-fit ranges of a memory block (gpu/nv2a_range_heap.hpp):
// aligned offsets, no overlap, and freed ranges merge back into one.
#include <cstdio>
#include "gpu/nv2a_range_heap.hpp"

using systems::xbox::Nv2aRangeHeap;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

int main() {
    Nv2aRangeHeap h;
    h.init(1024);
    const uint64_t a = h.alloc(100, 1), b = h.alloc(100, 256), c = h.alloc(300, 64);
    check(a == 0 && b == 256 && c == 384, "first fit at the alignment");
    check(h.alloc(100, 16) == 112, "the gap before an aligned range is reused");
    check(h.alloc(1024, 1) == Nv2aRangeHeap::NONE, "no room");
    check(h.used == 600, "bytes used");
    h.free(b, 100);
    h.free(a, 100);
    h.free(112, 100);
    h.free(c, 300);
    check(h.used == 0 && h.free_ranges.size() == 1 && h.free_ranges.begin()->second == 1024, "frees merge into one range");
    check(h.alloc(1024, 1024) == 0, "the whole block again");
    if (failures) return 1;
    std::printf("test_nv2a_range_heap: ok\n");
    return 0;
}
