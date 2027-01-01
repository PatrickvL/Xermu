#pragma once
// RAM pages (4 KB, one bit each) the raster passes of the batches still on
// the GPU may write (clears, surface stores) or read: a CPU pusher access
// there, or a texture cache hash, waits for them first.  At a deferred
// render end (Nv2aVkRenderer::render) the written pages get a guard with
// the newest serial: only those written since the last guard, so a page an
// earlier batch wrote keeps the serial of that batch (or no guard once that
// serial is done) instead of waiting for later, unrelated work.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

struct Nv2aHazardPages {
    std::vector<uint8_t> pages;        // written
    std::vector<uint8_t> read_pages;   // read or written (a CPU pusher write there waits)
    std::vector<uint8_t> fresh;        // pages' marks since the last guard
    bool     marked = false;
    uint32_t lo = ~0u, hi = 0;         // the pages any set holds lie in [lo, hi)

    void reset(uint32_t ram_bytes) {
        pages.assign(size_t(ram_bytes >> 12) / 8 + 1, 0);
        read_pages.assign(pages.size(), 0);
        fresh.assign(pages.size(), 0);
        marked = false;
        lo = ~0u; hi = 0;
    }
    void clear() {
        if (marked && lo < hi) {   // (the bytes holding [lo, hi) only: none set outside)
            clear_bytes(pages);
            clear_bytes(read_pages);
            clear_bytes(fresh);
        }
        marked = false;
        lo = ~0u; hi = 0;
    }
    // RAM [pa, pa + bytes) (wrapping at the RAM's size): may be written
    // (write) or read by a queued batch.
    void mark(uint32_t pa, uint64_t bytes, uint32_t ram_bytes, bool write = true) {
        if (!bytes || pages.empty() || !ram_bytes) return;
        const uint32_t n_pages = ram_bytes >> 12;
        const uint64_t n = std::min<uint64_t>(((pa & 0xFFFu) + bytes + 0xFFFu) >> 12, n_pages);
        uint32_t p = (pa & (ram_bytes - 1)) >> 12;
        for (uint64_t i = 0; i < n; ++i, p = (p + 1) & (n_pages - 1)) {
            const uint8_t bit = uint8_t(1u << (p & 7));
            if (write) { pages[p >> 3] |= bit; fresh[p >> 3] |= bit; }
            read_pages[p >> 3] |= bit;
            lo = std::min(lo, p); hi = std::max(hi, p + 1);
        }
        marked = true;
    }
    bool overlaps(uint32_t a, uint32_t b, uint32_t ram_bytes) const {
        if (!marked || b <= a || !ram_bytes) return false;
        const uint32_t n_pages = ram_bytes >> 12;
        const uint32_t n = std::min<uint32_t>(((a & 0xFFFu) + (b - a) + 0xFFFu) >> 12, n_pages);
        uint32_t p = (a & (ram_bytes - 1)) >> 12;
        for (uint32_t i = 0; i < n; ++i, p = (p + 1) & (n_pages - 1))
            if ((pages[p >> 3] >> (p & 7)) & 1u) return true;
        return false;
    }
    // The deferred end: guard(bits, pages, first) with the pages written
    // since the last guard, except the owned ones (own: one bit per page,
    // set only in [own_lo, own_hi); nullptr: none), which then join the
    // written and read sets.  Returns guard's result (true when nothing is
    // marked).
    template <class Guard>
    bool guard_fresh(const uint8_t* own, uint32_t own_lo, uint32_t own_hi, Guard&& guard) {
        const size_t ob = own ? std::min<size_t>((own_hi + 7) / 8, pages.size()) : 0;
        const size_t oa = own ? std::min<size_t>(own_lo / 8, ob) : 0;
        for (size_t i = oa; i < ob; ++i) fresh[i] &= uint8_t(~own[i]);
        const bool guarded = !marked || guard(fresh.data(), hi, lo);
        if (marked && lo < hi) clear_bytes(fresh);
        for (size_t i = oa; i < ob; ++i) { pages[i] |= own[i]; read_pages[i] |= own[i]; }
        if (own && own_lo < own_hi) { lo = std::min(lo, own_lo); hi = std::max(hi, own_hi); }
        marked = marked || own != nullptr;
        return guarded;
    }

    // How a queued batch touches its colour surface: written when its store
    // may write it (a colour write or clear of its own, or a postponed store
    // it continues, whose pixels it then stores), else read when its load
    // reads the colour from RAM (a CPU write there waits), else not at all.
    enum ColorUse { COLOR_NONE, COLOR_READ, COLOR_WRITE };
    static ColorUse color_use(bool store_writes, bool continues_store, bool loads) {
        return store_writes || continues_store ? COLOR_WRITE : loads ? COLOR_READ : COLOR_NONE;
    }

private:
    void clear_bytes(std::vector<uint8_t>& v) const {
        std::fill(v.begin() + lo / 8, v.begin() + (hi + 7) / 8, uint8_t(0));
    }
};
