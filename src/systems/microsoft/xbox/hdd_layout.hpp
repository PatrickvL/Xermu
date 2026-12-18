#pragma once
// hdd_layout.hpp — the retail hard disk's partitions (bytes): fixed
// offsets, no partition table on the disk.  1: data (E:), 2: system (C:),
// 3-5: the caches (X:, Y:, Z:); 0: the whole 8 GB disk.
#include "vfs/file.hpp"

#include <cstdint>
#include <cstring>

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

// Partition `n` of the disk image `disk`: from the partition table a
// generated disk starts with ("****PARTINFO****", 32-byte entries from
// byte 48: name, flags, first LBA, sectors), else the retail layout.
// {0, 0} when it is not inside the image.
inline HddPartition disk_partition(const vfs::File& disk, int n) {
    HddPartition g = retail_hdd_partition(n);
    uint8_t s[512];
    if (n >= 1 && n <= 5 && disk.read_exact(0, s, sizeof s) && memcmp(s, "****PARTINFO****", 16) == 0) {
        uint32_t lba, sectors;
        memcpy(&lba, s + 48 + (n - 1) * 32 + 20, 4);
        memcpy(&sectors, s + 48 + (n - 1) * 32 + 24, 4);
        g = {uint64_t(lba) * 512, uint64_t(sectors) * 512};
    }
    return g.start + g.length <= disk.size() ? g : HddPartition{0, 0};
}

} // namespace systems::xbox
