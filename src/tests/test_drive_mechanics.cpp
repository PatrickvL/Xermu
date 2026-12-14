// test_drive_mechanics.cpp — the drives' read timing (src/chip/storage/ata/drive_mechanics.hpp):
// the hard disk's model gives the times it gave inside ide.hpp, and the DVD
// drive's model has the properties its sources give (2x-5x CAV, the average
// access time it is built on, sequential reads and buffer hits without
// positioning).
#include "chip/storage/ata/drive_mechanics.hpp"

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <initializer_list>

using namespace chip;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

// The hard disk's read time as ide.hpp computed it before the model moved
// to drive_mechanics.hpp (the same arithmetic, its own cache and heads).
struct OldHdd {
    uint32_t head = 0, next = 0xFFFFFFFFu;
    ExtentCache<64> cache{2 * 1024 * 1024 / 512};
    uint64_t read(uint32_t lba, uint32_t count, uint32_t capacity) {
        if (cache.hit(lba, count)) return 0;
        cache.insert(lba, count);
        double ms = 0;
        if (lba != next) {
            if (lba != head && capacity) {
                const double d = double(lba > head ? lba - head : head - lba) / double(capacity);
                ms += 1.2 + 33.4 * d + 2.2 * d * d;
            }
            ms += 30000.0 / 5400.0;
        }
        ms += double(count) * 512u * 8.0 / 366e6 * 1000.0;
        head = lba + count;
        next = lba + count;
        return uint64_t(ms * double(716'000) / 1000.0 + 0.5);
    }
};

uint32_t g_rng = 12345;
uint32_t rnd() { g_rng = g_rng * 1103515245u + 12345u; return g_rng >> 8; }

void test_hdd_unchanged() {
    printf("hdd: the same times as before the move\n");
    HddMechanics m;
    m.tick_hz = 716'000;
    OldHdd o;
    const uint32_t cap = 16383u * 16u * 63u;
    for (int i = 0; i < 20000; ++i) {
        const uint32_t lba = (i % 3) ? rnd() % cap : (o.next == 0xFFFFFFFFu ? 0 : o.next);
        const uint32_t count = 1 + rnd() % 256;
        if (i % 7 == 0) { m.wrote(lba, count); o.cache.insert(lba, count); continue; }
        CHECK(m.read_ticks(lba, count, cap) == o.read(lba, count, cap));
    }
    for (uint32_t n : {0u, 1u, 15u, 255u})
        CHECK(m.media_ticks(n) == uint64_t(double(n) * 512u * 8.0 / 366e6 * double(716'000)));
}

void test_dvd_rates() {
    printf("dvd: 2x at the inner edge, 5x at the outer\n");
    const double x1 = DvdMechanics::SECTORS_PER_SECOND_1X;
    const double inner = DvdMechanics::rate(DvdMechanics::R_MIN_M) / x1;
    const double outer = DvdMechanics::rate(DvdMechanics::R_MAX_M) / x1;
    CHECK(std::fabs(outer - 5.0) < 1e-9);
    CHECK(inner > 2.0 && inner < 2.1);
    DvdMechanics d;
    d.tick_hz = 716'000;
    // Layer 0 ends within the data zone; layer 1 starts at the same radius
    // and runs back inwards.
    const uint32_t l0_end = DvdMechanics::PSN_LAYER0_END - DvdMechanics::PSN_DATA_START - DvdMechanics::GAME_PARTITION_SECTOR;
    const auto a = d.place(l0_end), b = d.place(l0_end + 1), c = d.place(l0_end + 100000);
    CHECK(a.layer == 0 && b.layer == 1 && c.layer == 1);
    CHECK(std::fabs(a.radius - b.radius) < 1e-4);
    CHECK(a.radius < DvdMechanics::R_MAX_M && c.radius < b.radius);
}

void test_dvd_access() {
    printf("dvd: random reads average about the access time it is built on\n");
    DvdMechanics d;
    d.tick_hz = 716'000;
    d.xbox_disc = false;   // the whole data zone, layer 0
    const uint32_t span = DvdMechanics::PSN_LAYER0_END - DvdMechanics::PSN_DATA_START;
    uint64_t now = 0;
    double sum_ms = 0;
    const int N = 20000;
    for (int i = 0; i < N; ++i) {
        // Random sectors of layer 0, as an average access time is measured.
        const uint32_t lba = (uint32_t)((uint64_t(rnd()) << 8 ^ rnd()) % span);
        now += 716'000;                       // idle in between: no read-ahead reaches it
        const uint64_t done = d.read(lba, 1, now);
        sum_ms += double(done - now) * 1000.0 / 716'000;
    }
    const double avg = sum_ms / N - DvdMechanics::COMMAND_MS - d.media_ms(span / 2, 1);
    printf("  average %.1f ms (ACCESS_MS %.1f)\n", avg, DvdMechanics::ACCESS_MS);
    CHECK(std::fabs(avg - DvdMechanics::ACCESS_MS) < 2.0);
}

void test_dvd_sequential() {
    printf("dvd: a sequential read streams, a buffered one is at once\n");
    DvdMechanics d;
    d.tick_hz = 716'000;
    const uint64_t t0 = 716'000;
    const uint64_t first = d.read(1000, 32, t0);
    CHECK(first > t0 + d.ms_ticks(DvdMechanics::SEEK_MIN_MS));
    // Straight after: only the media time of the next sectors.
    const uint64_t second = d.read(1032, 32, first);
    const double media = d.media_ms(1032, 32);
    CHECK(second - first <= d.ms_ticks(media + DvdMechanics::COMMAND_MS) + 2);
    // Long after: the read-ahead has it, only the command's time.
    const uint64_t later = second + 716'000;
    CHECK(d.read(1064, 32, later) == later + d.ms_ticks(DvdMechanics::COMMAND_MS));
    // Sectors read already: in the buffer.
    const uint64_t again = later + 716'000;
    CHECK(d.read(1000, 16, again) == again + d.ms_ticks(DvdMechanics::COMMAND_MS));
    // A read the drive is busy for: after the one before.
    DvdMechanics e;
    e.tick_hz = 716'000;
    const uint64_t r1 = e.read(5000, 8, t0);
    const uint64_t r2 = e.read(900000, 8, t0);
    CHECK(r2 > r1);
    // A new disc spins up first.
    DvdMechanics f;
    f.tick_hz = 716'000;
    f.disc_changed(true);
    CHECK(f.read(5000, 8, t0) >= t0 + f.ms_ticks(DvdMechanics::SPIN_UP_MS));
}

}  // namespace

int main() {
    test_hdd_unchanged();
    test_dvd_rates();
    test_dvd_access();
    test_dvd_sequential();
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
