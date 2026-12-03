// test_drive_mechanics.cpp — the drives' read timing (src/xbox/drive_mechanics.hpp):
// the hard disk's model gives the times it gave inside ide.hpp.
#include "xbox/drive_mechanics.hpp"

#include <cstdio>
#include <cstdint>
#include <initializer_list>

using namespace xbox;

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
    OldHdd o;
    const uint32_t cap = 16383u * 16u * 63u;
    for (int i = 0; i < 20000; ++i) {
        const uint32_t lba = (i % 3) ? rnd() % cap : (o.next == 0xFFFFFFFFu ? 0 : o.next);
        const uint32_t count = 1 + rnd() % 256;
        if (i % 7 == 0) { m.wrote(lba, count); o.cache.insert(lba, count); continue; }
        CHECK(m.read_ticks(lba, count, cap) == o.read(lba, count, cap));
    }
    for (uint32_t n : {0u, 1u, 15u, 255u})
        CHECK(HddMechanics::media_ticks(n) == uint64_t(double(n) * 512u * 8.0 / 366e6 * double(716'000)));
}

}  // namespace

int main() {
    test_hdd_unchanged();
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
