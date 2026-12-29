#pragma once
// ---------------------------------------------------------------------------
// nv2a_surface_pool.hpp — which render targets hold which guest surfaces
// (the Vulkan renderer's surface residency).  Vulkan-free bookkeeping.
//
// Entry 0 is the full-size render target; entries 1.. are smaller targets
// (at least the surface's extent), made on demand within a byte budget.  A
// CPU-known batch draws into one entry.  After its store the entry holds
// what a load of the same surfaces would read back (surface.comp.glsl), so
// a later batch with the same key skips its load while the entry is valid:
// no RAM write there since (the renderer checks the pages' write
// generations, and written() drops the parts, colour or zeta, a parsed RAM
// write overlaps, but for a batch's own stores into its own entry).  The
// load is skipped only with both parts valid; a texture over one part
// reads that part (part_holding()).  Between batches an entry's images are
// untouched, so any number of surfaces stay resident.
//
// Key: colour offset, pitch, format, the extent (clip rectangle fields: 0,
// 0, its end x, y), zeta offset, pitch, format, enable
// (PfifoControlBlock::batch_surface / batch_zeta).  The surface (the key
// but the extent) is unique among the entries: a batch with a smaller
// extent (another clip rectangle on the same surfaces) uses the entry
// while it holds its extent (holds()); a larger one loads into it with its
// own extent (an entry too small for it is given up first).  A miss takes
// a free slot within the budget, else the least recently used entry the
// extent fits (entry 0 fits all).
// A swizzled surface's entry holds the same image (x, y) as a pitch-linear
// one (the load and store swizzle the RAM address); its RAM range is the
// whole surface, which every clip's pixels scatter over (surface_end()).
// (A later resident-texture path can match a swizzled texture with the
// entry's address, log2 size and format, key[0] and key[2]: texel (u, v)
// is the target's pixel (u, v).)
// test_nv2a_surface_pool.
// ---------------------------------------------------------------------------
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>
#include "shaders/nv2a_regs.h"

namespace systems::inline microsoft::xbox {

struct Nv2aSurfacePool {
    static constexpr uint32_t MAX_ENTRIES = 64;
    static constexpr uint32_t KEY_DW = 11;
    struct Entry {
        bool     part[2] = {};             // colour, zeta: the target holds what RAM does
        uint32_t key[KEY_DW] = {};
        uint32_t lo[2] = {}, hi[2] = {};   // colour, zeta RAM [lo, hi) (hi = lo: none)
        std::vector<uint32_t> gens;        // their pages' write generations (the renderer's)
        uint32_t width = 0, height = 0;    // the entry's target size (pixels)
        uint64_t used = 0;                 // LRU stamp
        bool valid() const { return part[0] && part[1]; }
        bool any() const { return part[0] || part[1]; }
        void set_valid(bool v) { part[0] = part[1] = v; }
    };
    Entry e[MAX_ENTRIES];
    uint32_t count = 1;            // entries made (entry 0: the full-size target)
    uint64_t bytes = 0, budget = 0;   // extra entries' target bytes, their limit
    uint64_t clock = 0;
    uint64_t skipped = 0, loaded = 0, pool_hits = 0, evicted = 0;   // (statistics; pool_hits: skipped, entry 1..;
                                                                 //  evicted: misses that reused a valid entry)

    static uint64_t entry_bytes(uint32_t w, uint32_t h) { return uint64_t(w) * h * 8u; }   // RGBA8 + R32UI
    // The size an entry for an extent of w x h gets (64-pixel steps).
    static uint32_t round_size(uint32_t v) { return (v + 63u) & ~63u; }

    void invalidate_all() { for (uint32_t i = 0; i < count; ++i) e[i].set_valid(false); }
    bool any_valid() const {
        for (uint32_t i = 0; i < count; ++i) if (e[i].any()) return true;
        return false;
    }
    // The entry and part (0 colour, 1 zeta) whose valid RAM range holds
    // [lo, hi), else -1.
    int part_holding(uint32_t lo, uint32_t hi, int* part) const {
        for (uint32_t i = 0; i < count; ++i)
            for (int s = 0; s < 2; ++s)
                if (e[i].part[s] && e[i].lo[s] <= lo && hi <= e[i].hi[s] && lo < hi) { *part = s; return int(i); }
        return -1;
    }
    // Key fields 3..6: the extent.  Not the format's anti-aliasing: the
    // load and store address the surface's samples alike (a target holds
    // them as pixels), so both modes' targets hold the same image.
    static bool same_surface(const uint32_t* a, const uint32_t* b) {
        constexpr uint32_t aa = NV_PLACE(NV097_SET_SURFACE_FORMAT_ANTI_ALIASING);
        return a[0] == b[0] && a[1] == b[1] && ((a[2] ^ b[2]) & ~aa) == 0 &&
               std::memcmp(a + 7, b + 7, (KEY_DW - 7) * 4) == 0;
    }
    // Whether SET_SURFACE_FORMAT word `format` is swizzled.
    static bool swizzled(uint32_t format) {
        return NV_GET(format, NV097_SET_SURFACE_FORMAT_TYPE) == NV097_SET_SURFACE_FORMAT_TYPE_SWIZZLE;
    }
    // The end of the RAM a surface at `base` holds for extent x1 x y1
    // (both > 0) of bpp-byte pixels: the rows to the extent's end when
    // pitch-linear, the whole 2^WIDTH x 2^HEIGHT surface when swizzled
    // (at most 2^32 - 1).
    static uint32_t surface_end(uint32_t base, uint32_t pitch, uint32_t format, uint32_t x1, uint32_t y1, uint32_t bpp) {
        const uint64_t n = swizzled(format)
            ? (uint64_t(1) << std::min(NV_GET(format, NV097_SET_SURFACE_FORMAT_WIDTH), 16u)) *
                  (uint64_t(1) << std::min(NV_GET(format, NV097_SET_SURFACE_FORMAT_HEIGHT), 16u)) * bpp
            : uint64_t(y1 - 1) * pitch + uint64_t(x1) * bpp;
        return uint32_t(std::min<uint64_t>(uint64_t(base) + n, 0xFFFFFFFFu));
    }
    // Whether entry i's extent covers key's.
    bool holds(int i, const uint32_t* key) const { return e[i].key[5] >= key[5] && e[i].key[6] >= key[6]; }
    // A postponed store continued by the next batch on its resident entry:
    // the clip rectangle (x, y, w, h) the store then writes, the larger when
    // one holds the other, an earlier larger one only when the next batch's
    // store is postponed too (keep_ok), else nullptr (no chain).  Both are
    // within the entry's extent (holds), whose pixels outside the batches'
    // drawing equal RAM while it stays valid (written drops it).
    static const uint32_t* chain_clip(const uint32_t* pend, const uint32_t* next, bool keep_ok) {
        const auto within = [](const uint32_t* a, const uint32_t* b) {
            return a[0] >= b[0] && a[1] >= b[1] && a[0] + a[2] <= b[0] + b[2] && a[1] + a[3] <= b[1] + b[3];
        };
        return within(pend, next) ? next : keep_ok && within(next, pend) ? pend : nullptr;
    }
    // The entry with this key's surface (valid or not), else -1.
    int find(const uint32_t* key) const {
        for (uint32_t i = 0; i < count; ++i)
            if (same_surface(e[i].key, key)) return int(i);
        return -1;
    }
    // Entry i no longer stands for any surface.
    void drop(int i) { e[i].set_valid(false); std::memset(e[i].key, 0xFF, sizeof e[i].key); }
    // A RAM write [lo, hi): drops every valid part it overlaps, but those of
    // the entry with the surface of key `own` (a batch's own surface store;
    // nullptr: none).
    void written(uint64_t lo, uint64_t hi, const uint32_t* own) {
        for (uint32_t i = 0; i < count; ++i) {
            Entry& x = e[i];
            if (!x.any() || (own && same_surface(x.key, own))) continue;
            for (int s = 0; s < 2; ++s)
                if (lo < x.hi[s] && x.lo[s] < hi) x.part[s] = false;
        }
    }
    // A miss for an extent of w x h: the entry to load into, or -1 when the
    // budget allows a new one (the caller makes its targets, then added()).
    // Never one of `pinned` (bits; never entry 0): the batch samples those.
    int victim(uint32_t w, uint32_t h, uint64_t pinned = 0) const {
        const uint32_t rw = round_size(w), rh = round_size(h);
        if (count < MAX_ENTRIES && bytes + entry_bytes(rw, rh) <= budget) return -1;
        int best = 0;   // (entry 0 fits every extent)
        for (uint32_t i = 1; i < count; ++i)
            if (!(pinned >> i & 1u) && e[i].width >= w && e[i].height >= h && e[i].used < e[best].used) best = int(i);
        return best;
    }
    int added(uint32_t w, uint32_t h) {
        Entry& x = e[count];
        x = Entry{};
        x.width = round_size(w);
        x.height = round_size(h);
        bytes += entry_bytes(x.width, x.height);
        return int(count++);
    }
    void touch(int i) { e[i].used = ++clock; }
    // Entry i now takes key `key` (its gens and extent set by the caller).
    void assign(int i, const uint32_t* key) {
        evicted += e[i].any() && !same_surface(e[i].key, key);
        std::memcpy(e[i].key, key, sizeof e[i].key);
        e[i].set_valid(false);
    }
};

} // namespace systems::xbox
