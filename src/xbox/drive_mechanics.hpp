#pragma once
// ---------------------------------------------------------------------------
// drive_mechanics.hpp — positioning and media time of the Xbox drives' reads
// (accurate IDE timing), one model per drive, used by the IDE device model
// (ide.hpp).  Times are device ticks (DEVICE_TICKS_PER_SECOND).
//
// Each figure says where it comes from; "estimate" marks the ones that no
// Xbox source gives.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <cstring>

namespace xbox {

// The extents a drive read or wrote last, up to `max_sectors` in at most
// N extents; the oldest goes first.
template <uint32_t N>
struct ExtentCache {
    struct Extent { uint32_t lba, count; };
    uint32_t max_sectors = 0;
    Extent   ext[N] = {};
    uint32_t n = 0, sectors = 0;

    explicit ExtentCache(uint32_t max) : max_sectors(max) {}
    bool hit(uint32_t lba, uint32_t count) const {
        for (uint32_t i = 0; i < n; ++i)
            if (lba >= ext[i].lba && uint64_t(lba) + count <= uint64_t(ext[i].lba) + ext[i].count) return true;
        return false;
    }
    void insert(uint32_t lba, uint32_t count) {
        if (count > max_sectors) { lba += count - max_sectors; count = max_sectors; }
        while (n && (n == N || sectors + count > max_sectors)) {   // drop the oldest
            sectors -= ext[0].count;
            memmove(ext, ext + 1, (n - 1) * sizeof ext[0]);
            --n;
        }
        ext[n++] = { lba, count };
        sectors += count;
    }
    void clear() { n = sectors = 0; }
};

// ---- The hard disk (an approximation) ----
// From the Seagate ST310014ACE product manual (Rev. D), a drive the Xbox
// shipped with:
//   - seek: track-to-track 1.2 ms, average 12.7 ms, full stroke 36.8 ms
//     (reads, typical).  The distance is taken as the LBA distance over
//     the capacity; the curve t(d) = 1.2 + 33.4 d + 2.2 d^2 ms passes
//     through the full stroke at d = 1 and averages 12.7 ms over random
//     seeks (E[d] = 1/3, E[d^2] = 1/6).  The real curve between those
//     points is not published: an approximation.
//   - rotational latency: the average, half a revolution at 5,400 rpm
//     (5.56 ms); the platter's angle is not modelled.
//   - media: 366 Mbit/s, the manual's maximum internal rate (outer
//     zones) for every sector.
//   - a read that starts where the previous one ended continues without
//     positioning (read look-ahead, enabled by default).
//   - the drive's 2 MB cache buffer: a read whose sectors all lie in one
//     of the extents read or written last (up to 2 MB, 64 extents) is
//     served from it, with no mechanical time.  How the drive segments
//     and replaces its cache is not published: an approximation.
// Writes go to the drive's write cache (enabled by default) and take no
// mechanical time; the cache is never full here.  Not modelled: command
// overhead, zones, other drive models (Western Digital WD80EB: no datasheet
// found).
struct HddMechanics {
    static constexpr uint32_t SECTOR_SIZE = 512;
    static constexpr uint64_t TICKS_PER_SECOND = 716'000;
    static constexpr double   MEDIA_BITS_PER_SECOND = 366e6;

    uint32_t head_lba = 0;              // where the heads are
    uint32_t next_lba = 0xFFFFFFFFu;    // where a sequential read continues
    ExtentCache<64> cache{2 * 1024 * 1024 / SECTOR_SIZE};

    // Positioning and media time of a read of `count` sectors at `lba` on a
    // disk of `capacity` sectors; moves the heads.
    uint64_t read_ticks(uint32_t lba, uint32_t count, uint32_t capacity) {
        if (cache.hit(lba, count)) return 0;
        cache.insert(lba, count);
        double ms = 0;
        if (lba != next_lba) {
            if (lba != head_lba && capacity) {
                const double d = double(lba > head_lba ? lba - head_lba : head_lba - lba) / double(capacity);
                ms += 1.2 + 33.4 * d + 2.2 * d * d;
            }
            ms += 30000.0 / 5400.0;                              // half a revolution
        }
        ms += double(count) * SECTOR_SIZE * 8.0 / MEDIA_BITS_PER_SECOND * 1000.0;
        head_lba = lba + count;
        next_lba = lba + count;
        return uint64_t(ms * double(TICKS_PER_SECOND) / 1000.0 + 0.5);
    }
    // Media time of `count` sectors alone (no rounding to the tick).
    static uint64_t media_ticks(uint32_t count) {
        return uint64_t(double(count) * SECTOR_SIZE * 8.0 / MEDIA_BITS_PER_SECOND * double(TICKS_PER_SECOND));
    }
    // A write: into the drive's cache.
    void wrote(uint32_t lba, uint32_t count) { cache.insert(lba, count); }
};

}  // namespace xbox
