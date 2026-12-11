// ---------------------------------------------------------------------------
// test_nv2a_ramht.cpp — the RAMHT hash and lookup (gpu/shaders/nv2a_ramht.glsl)
// against a reference written from xemu's and nxbx's ramht_hash, pbkit's
// (nxdk) insertion, and the search: displaced entries within the register's
// search length, wrap-around, channel and valid checks, misses.
// ---------------------------------------------------------------------------
#include "gpu/nv2a_ramht.hpp"

#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

// xemu / nxbx: bits = ctz(table bytes) - 1; fold; ^ chid << (bits - 4).
uint32_t ref_hash(uint32_t size_field, uint32_t chid, uint32_t handle) {
    const uint32_t bits = 12u + size_field - 1u;
    uint32_t hash = 0;
    while (handle) {
        hash ^= handle & ((1u << bits) - 1u);
        handle >>= bits;
    }
    return hash ^ (chid << (bits - 4u));
}

uint32_t reg_of(uint32_t base, uint32_t size_field, uint32_t search_field, uint32_t chid) {
    return ((base >> 8) & 0x1F0u) | (size_field << 16) | (search_field << 24) | (chid << 27);
}

void test_hash() {
    std::printf("The hash: xemu's and nxbx's, inside the table; pbkit's entries\n");
    bool same = true, inside = true;
    uint32_t x = 0x12345678u;
    for (uint32_t sf = 0; sf < 4; ++sf)
        for (uint32_t chid = 0; chid < 32; ++chid)
            for (uint32_t i = 0; i < 20000; ++i) {
                x = x * 1664525u + 1013904223u;
                const uint32_t handle = i < 10000 ? i : x;
                const uint32_t reg = reg_of(0x10000, sf, 3, chid);
                const uint32_t size = 0x1000u << sf;
                const uint32_t got = nv2a_ramht::nv_ramht_first(reg, handle);
                const uint32_t want = ref_hash(sf, chid, handle) * 8u;
                inside &= got < size;
                if (want < size) same &= got == want;
                else same &= got == (want & (size - 1u));
            }
    check(same, "nv_ramht_first is xemu's / nxbx's hash * 8 (wrapped into the table)");
    check(inside, "the first entry is always inside the table");
    // pbkit (pb_bind_channel): entry = (((h >> 11) ^ h) >> 11) ^ h for a
    // 4 KB table, channel 0; its handles stay below 512 entries.
    bool pbkit = true;
    for (uint32_t h = 0; h < 512; ++h)
        pbkit &= nv2a_ramht::nv_ramht_first(reg_of(0x10000, 0, 3, 0), h) == ((((h >> 11) ^ h) >> 11) ^ h) * 8u;
    check(pbkit, "pbkit's entries (handles below 512) are where the lookup starts");
}

struct Table {
    std::vector<uint32_t> pramin = std::vector<uint32_t>(0x20000 / 4, 0);
    mutable uint32_t reads = 0;
    void put(uint32_t off, uint32_t handle, uint32_t ctx) { pramin[off / 4] = handle; pramin[off / 4 + 1] = ctx; }
    uint32_t lookup(uint32_t reg, uint32_t handle) const {
        reads = 0;
        return nv2a_ramht::lookup(reg, handle, [&](uint32_t o) { ++reads; return pramin[o / 4]; });
    }
};

void test_lookup() {
    std::printf("The lookup: hashed entry, displaced entries, search length, channel, misses\n");
    const uint32_t base = 0x10000;
    const uint32_t reg = reg_of(base, 0, 0, 0);   // 4 KB, search 16, channel 0
    Table t;
    t.put(base + 0x11 * 8, 0x11, 0x80000000u | (0x2000 >> 4));
    check(t.lookup(reg, 0x11) == 0x2000 && t.reads == 2, "a handle at its hashed entry: one entry read");
    // 0x22's entry is taken by another handle: the next free one holds it.
    t.put(base + 0x22 * 8, 0x99999, 0x80000000u | (0x2010 >> 4));
    t.put(base + 0x23 * 8, 0x22, 0x80000000u | (0x2020 >> 4));
    check(t.lookup(reg, 0x22) == 0x2020, "a displaced entry within the search length is found");
    t.put(base + (0x40 + 16) * 8, 0x40, 0x80000000u | (0x2030 >> 4));
    check(t.lookup(reg, 0x40) == ~0u, "an entry past the search length (16) is not");
    check(t.lookup(reg_of(base, 0, 1, 0), 0x40) == 0x2030, "with search length 32 it is");
    // Wrap-around: handle 511 starts at the last entry; its entry is the first.
    t.put(base + 0, 511, 0x80000000u | (0x2040 >> 4));
    check(t.lookup(reg, 511) == 0x2040, "the search wraps from the table's end to its start");
    // Channel and valid bits.
    t.put(base + 0x50 * 8, 0x50, 0x80000000u | (1u << 24) | (0x2050 >> 4));
    check(t.lookup(reg, 0x50) == ~0u, "an entry of another channel does not match");
    check(t.lookup(reg_of(base, 0, 0, 1), 0x50) == ~0u, "channel 1 looks elsewhere (the hash includes it)");
    t.put(base + ((0x50 ^ (1u << 7)) * 8), 0x50, 0x80000000u | (1u << 24) | (0x2060 >> 4));
    check(t.lookup(reg_of(base, 0, 0, 1), 0x50) == 0x2060, "channel 1 finds its own entry");
    t.put(base + 0x60 * 8, 0x60, 0x2070 >> 4);   // not valid
    t.put(base + 0x61 * 8, 0x60, 0x80000000u | (0x2080 >> 4));
    check(t.lookup(reg, 0x60) == 0x2080, "an entry that is not valid is passed over");
    // A miss: handle 0 (a null object) matches every empty entry's handle.
    check(t.lookup(reg, 0) == ~0u && t.reads <= 2 * 16, "a miss reads the search length's entries, no more");
    check(t.lookup(reg_of(base, 3, 3, 0), 0) == ~0u && t.reads <= 2 * 128, "32 KB, search 128: 128 entries, not 4096");
}

}  // namespace

int main() {
    test_hash();
    test_lookup();
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
