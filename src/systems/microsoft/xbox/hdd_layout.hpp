#pragma once
// hdd_layout.hpp — the retail hard disk's partitions (bytes): fixed
// offsets, no partition table on the disk.  1: data (E:), 2: system (C:),
// 3-5: the caches (X:, Y:, Z:); 0: the whole 8 GB disk.
#include <cstdint>

namespace systems::inline microsoft::xbox {

struct HddPartition { uint64_t start, length; };

constexpr HddPartition retail_hdd_partition(int n) {
    switch (n) {
    case 1: return { 0xABE80000ull, 0x131E00000ull };
    case 2: return { 0x8CA80000ull, 0x1F400000ull };
    case 3: return { 0x00080000ull, 0x2EE00000ull };
    case 4: return { 0x2EE80000ull, 0x2EE00000ull };
    case 5: return { 0x5DC80000ull, 0x2EE00000ull };
    default: return { 0, 0x1DD156000ull };
    }
}

} // namespace systems::xbox
