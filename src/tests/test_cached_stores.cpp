// test_cached_stores.cpp — the CPU's cached stores into a device that ignores
// writes (cached_stores.hpp): kept for write-back ranges with caching on,
// read back over the device's bytes, lost on INVD/WBINVD; the MTRR memory type.
#include "cpu/cached_stores.hpp"

#include <cstdio>

using namespace cpu_cache;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

int main() {
    GuestContext c{};
    c.cr0 = 1;                                   // protected mode, caching on, paging off
    c.mtrr_def_type = (1u << 11) | MT_UC;        // MTRRs on, default UC
    c.mtrr_physbase[0] = 0xFFF00000u | MT_WB;    // the top 1 MiB write-back
    c.mtrr_physmask[0] = 0xFFFFFFFFFFF00000ull | (1u << 11);
    CHECK(mtrr_memory_type(c, 0xFFFFD52C) == MT_WB);
    CHECK(mtrr_memory_type(c, 0x00400000) == MT_UC);
    c.mtrr_physbase[1] = 0xFFFF0000u | MT_WT;    // WT wins an overlap with WB, UC wins all
    c.mtrr_physmask[1] = 0xFFFFFFFFFFFF0000ull | (1u << 11);
    CHECK(mtrr_memory_type(c, 0xFFFFD52C) == MT_WT);
    c.mtrr_physbase[1] = 0xFFFF0000u | MT_UC;
    CHECK(mtrr_memory_type(c, 0xFFFFD52C) == MT_UC);
    c.mtrr_physmask[1] = 0;
    c.mtrr_def_type = MT_WB;                     // MTRRs off: UC
    CHECK(mtrr_memory_type(c, 0xFFFFD52C) == MT_UC);
    c.mtrr_def_type = (3u << 10) | MT_UC;        // fixed ranges below 1 MiB
    c.mtrr_fix64k = uint64_t(MT_WB) << 8;        // 0x10000-0x1FFFF
    c.mtrr_fix4k[7] = uint64_t(MT_WP) << 56;     // 0xFF000-0xFFFFF
    CHECK(mtrr_memory_type(c, 0x18000) == MT_WB && mtrr_memory_type(c, 0x8000) == MT_UC);
    CHECK(mtrr_memory_type(c, 0xFF800) == MT_WP);

    // A store into the write-back range stays in the cache; the device keeps its bytes.
    int fills = 0;
    auto fill = [&](uint32_t, uint8_t* line) { ++fills; for (int i = 0; i < 32; ++i) line[i] = 0xAA; };
    CachedStores s;
    CHECK(s.write(c, 0xFFFFD52C, 0x11223344, 4, fill) && fills == 1);
    CHECK(s.read(c, 0xFFFFD52C, 4, 0xAAAAAAAA) == 0x11223344);
    CHECK(s.read(c, 0xFFFFD52A, 4, 0xAAAAAAAA) == 0x3344AAAA);   // the rest of the line: the device's
    CHECK(s.read(c, 0xFFFFD540, 4, 0x55555555) == 0x55555555);   // another line: the device
    CHECK(s.write(c, 0xFFFFD53E, 0xBBCC, 2, fill) && fills == 1 && s.read(c, 0xFFFFD53E, 2, 0) == 0xBBCC);
    CHECK(s.write(c, 0xFFFFD53F, 0xDDEE, 2, fill) && fills == 2); // straddles into the next line
    CHECK(s.read(c, 0xFFFFD53E, 4, 0xAAAAAAAA) == 0xAADDEECC);
    // Not kept: caching off, paging on, a range that is not write-back.
    c.cr0 |= 1u << 30;
    CHECK(!s.write(c, 0xFFFFD600, 1, 4, fill));
    c.cr0 = 0x80000001u;
    CHECK(!s.write(c, 0xFFFFD600, 1, 4, fill));
    c.cr0 = 1;
    CHECK(!s.write(c, 0x00400000, 1, 4, fill));
    // INVD/WBINVD: the stores are lost.
    ++c.cache_flushes;
    CHECK(s.read(c, 0xFFFFD52C, 4, 0xAAAAAAAA) == 0xAAAAAAAA && s.lines.empty());
    // Bounded: the oldest line goes first.
    for (uint32_t i = 0; i <= CachedStores::MAX_LINES; ++i) s.write(c, 0xFFF00000u + i * 32, i, 4, fill);
    CHECK(s.lines.size() == CachedStores::MAX_LINES);
    CHECK(s.read(c, 0xFFF00000u, 4, 7) == 7 && s.read(c, 0xFFF00020u, 4, 7) == 1);

    if (g_fail) { fprintf(stderr, "%d check(s) failed\n", g_fail); return 1; }
    printf("cached_stores: all checks passed\n");
    return 0;
}
