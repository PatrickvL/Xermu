#pragma once
// ---------------------------------------------------------------------------
// drive_mechanics.hpp — positioning and media time of the Xbox drives' reads
// (accurate IDE timing), one model per drive, used by the IDE device model
// (ata_device.hpp) and by the HLE kernel's file I/O, so that both kernels see the
// same drive.  Times are the machine's ticks, tick_hz a second (set by
// the machine).
//
// Each figure says where it comes from; "estimate" marks the ones that no
// Xbox source gives.
// ---------------------------------------------------------------------------
#include <cmath>
#include <cstdint>
#include <cstring>

namespace chip {
inline namespace storage {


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
    static constexpr double   MEDIA_BITS_PER_SECOND = 366e6;
    uint64_t tick_hz = 0;               // the machine's ticks a second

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
        return uint64_t(ms * double(tick_hz) / 1000.0 + 0.5);
    }
    // Media time of `count` sectors alone (no rounding to the tick).
    uint64_t media_ticks(uint32_t count) const {
        return uint64_t(double(count) * SECTOR_SIZE * 8.0 / MEDIA_BITS_PER_SECOND * double(tick_hz));
    }
    // A write: into the drive's cache.
    void wrote(uint32_t lba, uint32_t count) { cache.insert(lba, count); }
};

// ---- The DVD drive (an approximation) ----
// Sourced:
//   - Constant angular velocity, 2x at the innermost tracks to 5x at the
//     outermost (Tom's Hardware, "Everything There Is To Know About the
//     Xbox", 2001: "a 5x CAV, which reduces the speed to 2x for data on the
//     most inner tracks"; AnandTech's and vgmuseum's Xbox pages agree).
//   - The DVD format (ECMA-267): 1x is 11.08 Mbit/s of user data, 676.27
//     sectors of 2048 bytes per second; the data zone lies between radius
//     24 mm and 58 mm; track pitch 0.74 um; scanning velocity 3.84 m/s on
//     a dual-layer disc.  With the rotation rate fixed so that 58 mm reads
//     at 5x, 24 mm reads at 2.07x, as the 2x-5x above says.
//   - The Xbox game disc: dual layer, layer 0's data ends at PSN 0x2033AF
//     (xboxdevwiki, "Xbox Game Disc"); layer 1 runs back inwards (opposite
//     track path); the game partition starts 0x18300000 bytes (sector
//     198144) into the disc (DUMP_GAME_OFFSET in ata_device.hpp).
// Estimates (no datasheet of an Xbox drive is published: Thomson TGM-600,
// Philips VAD6011/6035, Samsung SDG-605, Hitachi-LG GDR-8050L):
//   - ACCESS_MS, the average random access, and BUFFER_SECTORS, the
//     drive's buffer: the Samsung SD-616 PC drive's manual ("Access time
//     (typical): 115ms", "Data buffer capacity: 512KB").  xboxdevwiki says
//     the Xbox firmware makes an SD-616T/F behave as an Xbox drive.
//   - The seek curve: t(d) = SEEK_MIN_MS + k sqrt(d) over the radial
//     distance d (a fraction of the data zone's width); k so that random
//     reads of single sectors on layer 0 (any sector equally likely) take
//     ACCESS_MS on average, half a revolution of rotational latency
//     included.  The shape is a guess (sled seeks grow less than
//     linearly); SEEK_MIN_MS too.
//   - LAYER_JUMP_MS, the focus jump between the layers; COMMAND_MS, the
//     drive's time per command; SPIN_UP_MS, from rest to reading.
//   - Read-ahead: after a read the drive goes on reading into its buffer,
//     at the media rate, up to BUFFER_SECTORS past the read's end; a read
//     that the read-ahead reaches costs only what it has not read yet.  A
//     read of sectors still in the buffer (the extents read last, up to
//     BUFFER_SECTORS) costs no media time.
// Not modelled: idle spin-down, read errors and retries, the radius at
// which a non-Xbox disc's data ends.
struct DvdMechanics {
    static constexpr double SECTORS_PER_SECOND_1X = 11.08e6 / 8.0 / 2048.0;   // ECMA-267
    static constexpr double R_MIN_M = 0.024, R_MAX_M = 0.058;                  // ECMA-267
    static constexpr double TRACK_PITCH_M = 0.74e-6;                           // ECMA-267
    static constexpr double SCAN_VELOCITY_M_S = 3.84;                          // ECMA-267, dual layer
    static constexpr double OUTER_SPEED_X = 5.0;                               // 2x-5x CAV (sourced above)
    static constexpr uint32_t PSN_DATA_START = 0x30000;                        // ECMA-267 data zone
    static constexpr uint32_t PSN_LAYER0_END = 0x2033AF;                       // xboxdevwiki
    static constexpr uint32_t GAME_PARTITION_SECTOR = 0x18300000 / 2048;       // 198144
    // Estimates (see above).
    static constexpr double ACCESS_MS = 115.0;
    static constexpr uint32_t BUFFER_SECTORS = 512 * 1024 / 2048;
    static constexpr double SEEK_MIN_MS = 2.0;
    static constexpr double LAYER_JUMP_MS = 20.0;
    static constexpr double COMMAND_MS = 0.5;
    static constexpr double SPIN_UP_MS = 1500.0;

    // Derived.
    static constexpr double SECTOR_LENGTH_M = SCAN_VELOCITY_M_S / SECTORS_PER_SECOND_1X;
    static constexpr double OMEGA = OUTER_SPEED_X * SCAN_VELOCITY_M_S / R_MAX_M;   // rad/s
    static constexpr double PI = 3.14159265358979323846;
    static constexpr double REV_MS = 2.0 * PI / OMEGA * 1000.0;
    // k of the seek curve: the mean of sqrt(d) between random layer-0
    // sectors, on a grid of sector positions.
    static double seek_k_ms() {
        static const double k = mean_seek_k_ms();
        return k;
    }
    // A plain function, not a lambda: a lambda is implicitly constexpr, and
    // GCC then evaluated these 262 144 square roots at compile time in every
    // translation unit (seconds each).
    static double mean_seek_k_ms() {
        constexpr int N = 512;
        const double n0 = double(PSN_LAYER0_END - PSN_DATA_START + 1);
        double r[N];
        for (int i = 0; i < N; ++i) {
            const double area = (i + 0.5) / N * n0 * SECTOR_LENGTH_M * TRACK_PITCH_M;
            r[i] = std::sqrt(R_MIN_M * R_MIN_M + area / PI);
        }
        double sum = 0;
        for (int i = 0; i < N; ++i)
            for (int j = 0; j < N; ++j) sum += std::sqrt(std::fabs(r[i] - r[j]) / (R_MAX_M - R_MIN_M));
        return (ACCESS_MS - REV_MS / 2.0 - SEEK_MIN_MS) / (sum / (double(N) * N));
    }

    bool     xbox_disc = true;          // the device's LBA 0 is the game partition
    bool     spinning = true;           // the disc turns (a title starts with it turning)
    uint32_t head_lba = 0;              // where the pickup is (device LBA)
    uint64_t busy_until = 0;            // the drive works on a read until then
    // Read-ahead: from ahead_lba on, the drive reads into its buffer from
    // ahead_at, up to ahead_lba + BUFFER_SECTORS.
    uint32_t ahead_lba = 0xFFFFFFFFu;
    uint64_t ahead_at = 0;
    ExtentCache<64> buffer{BUFFER_SECTORS};

    uint64_t tick_hz = 0;               // the machine's ticks a second
    uint64_t ms_ticks(double ms) const { return uint64_t(ms * double(tick_hz) / 1000.0 + 0.5); }

    // Where a device LBA lies: its layer and radius.
    struct Place { int layer; double radius; };
    Place place(uint32_t lba) const {
        const uint64_t base = xbox_disc ? GAME_PARTITION_SECTOR : 0;
        const uint64_t n = base + lba;                                  // sectors into the data zone
        const uint64_t n0 = uint64_t(PSN_LAYER0_END) - PSN_DATA_START + 1;
        int layer = 0;
        uint64_t along = n;                                             // sectors from the inner edge
        if (n >= n0) { layer = 1; along = n - n0 < n0 ? n0 - 1 - (n - n0) : 0; }
        const double area = double(along) * SECTOR_LENGTH_M * TRACK_PITCH_M;
        double r = std::sqrt(R_MIN_M * R_MIN_M + area / PI);
        if (r > R_MAX_M) r = R_MAX_M;
        return { layer, r };
    }
    // Media rate at a radius, sectors per second (CAV).
    static double rate(double radius) { return OMEGA * radius / SECTOR_LENGTH_M; }

    // Media time of `count` sectors from `lba` (the rate of the first one).
    double media_ms(uint32_t lba, uint32_t count) const {
        return double(count) / rate(place(lba).radius) * 1000.0;
    }

    // The device time at which a read of `count` sectors at `lba`, issued
    // at `now`, has its data in the drive's buffer.  Moves the pickup.
    uint64_t read(uint32_t lba, uint32_t count, uint64_t now) {
        const uint64_t start = now > busy_until ? now : busy_until;
        uint64_t done;
        if (buffer.hit(lba, count)) {
            done = start + ms_ticks(COMMAND_MS);
        } else if (ahead_lba != 0xFFFFFFFFu && lba >= ahead_lba && uint64_t(lba) - ahead_lba < BUFFER_SECTORS) {
            // The read-ahead gets there: the sectors are in when it has read
            // up to the read's end (or already are).
            const uint64_t streamed = ahead_at + ms_ticks(media_ms(ahead_lba, lba + count - ahead_lba));
            done = (streamed > start ? streamed : start) + ms_ticks(COMMAND_MS);
        } else {
            double ms = COMMAND_MS;
            if (!spinning) { ms += SPIN_UP_MS; spinning = true; }
            const Place from = place(head_lba), to = place(lba);
            const double d = std::fabs(to.radius - from.radius) / (R_MAX_M - R_MIN_M);
            ms += SEEK_MIN_MS + seek_k_ms() * std::sqrt(d);
            if (from.layer != to.layer) ms += LAYER_JUMP_MS;
            ms += REV_MS / 2.0;                                         // rotational latency, the average
            ms += media_ms(lba, count);
            done = start + ms_ticks(ms);
        }
        buffer.insert(lba, count);
        head_lba = lba + count;
        ahead_lba = lba + count;
        ahead_at = done;
        busy_until = done;
        return done;
    }
    // A new disc (or the tray closed): it spins up before the first read.
    void disc_changed(bool xbox) {
        xbox_disc = xbox;
        spinning = false;
        head_lba = 0;
        ahead_lba = 0xFFFFFFFFu;
        buffer.clear();
    }
};

// Save states: where the heads are, what the drive is doing and what its
// buffer holds (the clock and the sizes are the machine's).
template<class Ar, uint32_t N> void state(Ar& ar, ExtentCache<N>& c) {
    for (auto& e : c.ext) ar(e.lba, e.count);
    ar(c.n, c.sectors);
    ar.check(c.n <= N, "a drive cache with more extents than it holds");
}
template<class Ar> void state(Ar& ar, HddMechanics& m) { ar(m.head_lba, m.next_lba, m.cache); }
template<class Ar> void state(Ar& ar, DvdMechanics& m) {
    ar(m.xbox_disc, m.spinning, m.head_lba, m.busy_until, m.ahead_lba, m.ahead_at, m.buffer);
}

} // namespace storage
} // namespace chip
