#pragma once
// ---------------------------------------------------------------------------
// nv2a_range_heap.hpp — first-fit ranges of one memory block (the Vulkan
// renderer's device memory blocks, nv2a_vk_blocks.hpp).  Free ranges are kept
// by offset and merged with their neighbours when freed.  Vulkan-free
// (test_nv2a_range_heap).
// ---------------------------------------------------------------------------

#include <cstdint>
#include <iterator>
#include <map>

namespace systems::inline microsoft::xbox {

struct Nv2aRangeHeap {
    static constexpr uint64_t NONE = ~uint64_t(0);
    std::map<uint64_t, uint64_t> free_ranges;   // offset -> bytes
    uint64_t used = 0;                          // bytes allocated

    void init(uint64_t bytes) {
        free_ranges.clear();
        if (bytes) free_ranges[0] = bytes;
        used = 0;
    }
    // The offset of `bytes` aligned to `align` (a power of two), else NONE.
    uint64_t alloc(uint64_t bytes, uint64_t align) {
        for (auto it = free_ranges.begin(); it != free_ranges.end(); ++it) {
            const uint64_t at = (it->first + align - 1) & ~(align - 1), end = it->first + it->second;
            if (at + bytes > end) continue;
            const uint64_t head = at - it->first;
            if (head) it->second = head;
            else free_ranges.erase(it);
            if (end > at + bytes) free_ranges[at + bytes] = end - at - bytes;
            used += bytes;
            return at;
        }
        return NONE;
    }
    void free(uint64_t at, uint64_t bytes) {
        used -= bytes;
        auto next = free_ranges.lower_bound(at);
        if (next != free_ranges.end() && at + bytes == next->first) {
            bytes += next->second;
            next = free_ranges.erase(next);
        }
        if (next != free_ranges.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second == at) { prev->second += bytes; return; }
        }
        free_ranges[at] = bytes;
    }
};

} // namespace systems::xbox
