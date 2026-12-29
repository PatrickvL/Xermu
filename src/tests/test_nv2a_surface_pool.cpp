// test_nv2a_surface_pool: the surface pool's bookkeeping (gpu/nv2a_surface_pool.hpp):
// keys stay unique, a miss grows the pool within its budget and then takes the
// least recently used entry the extent fits (entry 0 fits all), and a RAM write
// drops exactly the valid parts (colour, zeta) it overlaps, but the batch's own;
// clip rectangles on the same surfaces share its entry while it holds their extent.
#include <cstdio>
#include "gpu/nv2a_surface_pool.hpp"

using systems::xbox::Nv2aSurfacePool;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

static void key_of(uint32_t base, uint32_t k[Nv2aSurfacePool::KEY_DW], uint32_t w = 640, uint32_t h = 480) {
    for (uint32_t i = 0; i < Nv2aSurfacePool::KEY_DW; ++i) k[i] = 0;
    k[0] = base;
    k[1] = 2560;
    k[2] = 8;
    k[5] = w;
    k[6] = h;
}

// What the renderer does for a batch's key (Nv2aVkRenderer::surface_resident):
// hit, else victim / grow, assign.
static int pick(Nv2aSurfacePool& p, uint32_t base, uint32_t w, uint32_t h, bool* hit, uint32_t zeta = 0) {
    uint32_t k[Nv2aSurfacePool::KEY_DW];
    key_of(base, k, w, h);
    int i = p.find(k);
    if (i >= 0 && (p.e[i].width < w || p.e[i].height < h)) { p.drop(i); i = -1; }
    *hit = i >= 0 && p.e[i].valid() && p.holds(i, k);
    if (*hit) { p.touch(i); return i; }
    if (i < 0) {
        i = p.victim(w, h);
        if (i < 0) i = p.added(w, h);
    }
    p.assign(i, k);
    p.touch(i);
    auto& x = p.e[i];
    x.set_valid(true);
    x.lo[0] = base;
    x.hi[0] = base + (h - 1) * 2560 + w * 4;
    x.lo[1] = x.hi[1] = zeta;
    if (zeta) x.hi[1] = zeta + 479 * 2560 + 640 * 4;
    return i;
}

int main() {
    Nv2aSurfacePool p;
    p.e[0].width = p.e[0].height = 2048;
    p.budget = 2 * Nv2aSurfacePool::entry_bytes(640, 512);   // two 640 x 480 entries
    bool hit = false;
    check(Nv2aSurfacePool::round_size(480) == 512 && Nv2aSurfacePool::round_size(640) == 640, "64-pixel steps");

    // Two alternating surfaces: each gets an entry, then both stay resident.
    const int a = pick(p, 0x01504000u, 640, 480, &hit);
    check(!hit && a == 1, "A: new entry 1");
    const int b = pick(p, 0x01630000u, 640, 480, &hit);
    check(!hit && b == 2, "B: new entry 2");
    for (int n = 0; n < 4; ++n) {
        check(pick(p, 0x01504000u, 640, 480, &hit) == a && hit, "A resident");
        check(pick(p, 0x01630000u, 640, 480, &hit) == b && hit, "B resident");
    }
    check(p.count == 3 && p.bytes == p.budget, "budget reached");

    // A third surface: the budget is spent, the least recently used entry
    // that fits (A's, or entry 0, older still) takes it.
    const int c = pick(p, 0x02000000u, 640, 480, &hit);
    check(!hit && c == 0, "C: entry 0 (least recently used, fits all)");
    const int d = pick(p, 0x02200000u, 640, 480, &hit);
    check(!hit && d == a, "D: A's entry (least recently used)");
    check(p.evicted == 1, "D evicted A (C took the unused entry 0)");
    uint32_t k[Nv2aSurfacePool::KEY_DW];
    key_of(0x01504000u, k);
    check(p.find(k) < 0, "A's key gone");

    // An extent no extra entry fits: entry 0.
    check(p.victim(1024, 1024) == 0, "large extent: entry 0");
    // An entry the batch samples is never the victim: the next least recently used.
    check(p.victim(640, 480) == b && p.victim(640, 480, uint64_t(1) << b) == 0, "a sampled entry is kept");

    // Writes: an overlapping one drops the entry, the batch's own does not,
    // one beside it does not.
    key_of(0x01630000u, k);
    p.written(0x01630000u, 0x01630004u, k);
    check(p.e[b].valid(), "own store keeps the entry");
    p.written(0x0162F000u, 0x01630000u, nullptr);
    check(p.e[b].valid(), "a write ending at the entry keeps it");
    p.written(0x01800000u, 0x01800100u, nullptr);
    check(p.e[b].valid(), "a write elsewhere keeps it");
    p.written(0x01630000u + 2560 * 100, 0x01630000u + 2560 * 100 + 4, nullptr);
    check(!p.e[b].valid(), "a write inside drops it");
    check(pick(p, 0x01630000u, 640, 480, &hit) == b && !hit, "B reloaded into its own entry");
    key_of(0x02200000u, k);
    p.written(0x01630000u, 0x01630004u, k);   // (D's store over B: B dropped)
    check(!p.e[b].valid() && p.e[d].valid(), "another batch's store drops the entry");

    // Per part: another batch's store over the shared zeta drops only the
    // zeta part; the colour still serves a texture, the load is not skipped.
    const uint32_t zb = 0x03000000u, cl = 0x01630000u;
    check(pick(p, cl, 640, 480, &hit, zb) == b && !hit, "B with zeta: reloaded");
    p.written(zb + 8, zb + 12, nullptr);
    int part = -1;
    check(!p.e[b].valid() && p.e[b].part[0] && !p.e[b].part[1], "a zeta write drops only the zeta part");
    check(p.part_holding(cl + 2560, cl + 2560 * 2, &part) == b && part == 0, "the colour part still holds a texture");
    check(p.part_holding(zb, zb + 16, &part) < 0, "the zeta part does not");
    check(p.part_holding(cl + 2560, cl + 0x200000, &part) < 0, "a range past the part is not held");

    // Clip rectangles on one surface: a smaller extent uses the entry, its
    // store keeps it; a larger one reloads it with its extent; an entry too
    // small is given up for one that fits.
    check(pick(p, cl, 640, 480, &hit) == b && !hit, "B reloaded");
    check(pick(p, cl, 320, 240, &hit) == b && hit, "a smaller clip on B: resident in B's entry");
    key_of(cl, k, 320, 240);
    p.written(cl, cl + 4, k);
    check(p.e[b].valid(), "the smaller clip's store keeps B's entry");
    check(pick(p, cl, 320, 240, &hit) == b && hit, "B's entry still holds it");
    p.e[b].key[5] = 320;   // (B's entry as loaded for a 320-wide extent)
    check(pick(p, cl, 640, 480, &hit) == b && !hit && p.e[b].key[5] == 640, "a larger clip reloads with its extent");
    check(pick(p, cl, 1024, 480, &hit) != b && !hit && p.find(k) != b, "too small: B's entry given up");

    // A postponed store chained across clip rectangles on one resident
    // entry: the larger rectangle is stored, an earlier larger one only when
    // the next store is postponed too; a write to the entry's RAM between
    // the batches (CPU or another store), or a reload, leaves no resident
    // entry to chain on.
    const int e = pick(p, cl, 640, 480, &hit);
    const uint32_t full[4] = { 0, 0, 640, 480 }, inner[4] = { 16, 32, 320, 200 }, side[4] = { 400, 0, 240, 480 };
    check(Nv2aSurfacePool::chain_clip(inner, full, false) == full, "a larger next clip: stored with it");
    check(Nv2aSurfacePool::chain_clip(full, inner, true) == full, "a smaller next clip, postponed: the earlier one");
    check(Nv2aSurfacePool::chain_clip(full, inner, false) == nullptr, "a smaller next clip stored at once: no chain");
    check(Nv2aSurfacePool::chain_clip(inner, side, true) == nullptr, "neither holds the other: no chain");
    check(Nv2aSurfacePool::chain_clip(full, full, false) == full, "the same clip");
    check(pick(p, cl, 336, 232, &hit) == e && hit, "the smaller clip's batch: resident");
    p.written(cl + 2560 * 300 + 2000, cl + 2560 * 300 + 2004, nullptr);   // (outside the smaller clip)
    check(pick(p, cl, 336, 232, &hit) == e && !hit, "a write outside the smaller clip, inside the entry: reloaded");

    // A swizzled surface: its RAM is the whole 2^W x 2^H surface whatever
    // the extent; its key (the format word) keeps it apart from a
    // pitch-linear surface at the same address.
    const uint32_t lin = 0x00000118u, swz = 0x08080211u;   // A8R8G8B8 pitch; X1R5G5B5 swizzled 256 x 256
    check(!Nv2aSurfacePool::swizzled(lin) && Nv2aSurfacePool::swizzled(swz), "swizzled()");
    check(Nv2aSurfacePool::surface_end(0x1000u, 2560, lin, 640, 480, 4) == 0x1000u + 479 * 2560 + 640 * 4, "pitch-linear end");
    check(Nv2aSurfacePool::surface_end(0x1000u, 512, swz, 16, 8, 2) == 0x1000u + 256 * 256 * 2, "swizzled: the whole surface");
    check(Nv2aSurfacePool::surface_end(0xFFFF0000u, 0, 0x10100212u, 1, 1, 4) == 0xFFFFFFFFu, "clamped");
    {
        Nv2aSurfacePool q;
        uint32_t a[Nv2aSurfacePool::KEY_DW], b[Nv2aSurfacePool::KEY_DW];
        key_of(cl, a); key_of(cl, b); b[2] = swz;
        const int ia = q.added(640, 480); q.assign(ia, a);
        check(q.find(b) < 0, "a swizzled surface at a pitch-linear one's address: its own entry");
        b[2] = a[2] | NV_FIELD(NV097_SET_SURFACE_FORMAT_ANTI_ALIASING, 2u);
        check(q.find(b) == ia, "another anti-aliasing mode: the same entry");
    }

    p.invalidate_all();
    check(!p.any_valid(), "invalidate_all");
    if (failures) return 1;
    std::printf("test_nv2a_surface_pool: OK\n");
    return 0;
}
