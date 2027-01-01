#pragma once
// Stores the CPU's write-back cache keeps for a device that ignores writes
// (a flash or ROM). On hardware a store to a write-back range sits in a cache
// line, and later loads hit that line, until INVD or WBINVD empties the cache.
// The device never sees the store: WBINVD writes it back to a chip that drops
// it. Boot code can rely on this, using a word in flash as a variable for a
// short while: the 1.1-era flash boot loaders do this (noted in xemu's
// hw/xbox/xbox.c).
//
// The store is kept when caching is on (CR0.CD clear) and the address's MTRR
// memory type is write-back. Under paging the page's PCD/PWT bits also count,
// but the device's access callback does not see them, so with paging on the
// stores go to the device as before. Bounded by a 128 KiB second-level
// cache's 32-byte lines; past that the oldest line is evicted, losing its store.

#include "context.hpp"

#include <cstdint>
#include <cstring>
#include <vector>

namespace cpu_cache {

enum MemoryType : uint8_t { MT_UC = 0, MT_WC = 1, MT_WT = 4, MT_WP = 5, MT_WB = 6 };

// The MTRR memory type of physical address `pa` (Intel SDM vol. 3, 11.11.4):
// fixed ranges below 1 MiB when enabled, then the variable ranges (UC wins an
// overlap, WT wins over WB), else the default type. MTRRs off: UC.
inline MemoryType mtrr_memory_type(const GuestContext& c, uint32_t pa) {
    constexpr uint64_t MTRR_ENABLE = 1u << 11, FIXED_ENABLE = 1u << 10, VALID = 1u << 11;
    if (!(c.mtrr_def_type & MTRR_ENABLE)) return MT_UC;
    if ((c.mtrr_def_type & FIXED_ENABLE) && pa < 0x100000) {
        uint64_t r; unsigned i;
        if (pa < 0x80000)      { r = c.mtrr_fix64k;                      i = pa >> 16; }
        else if (pa < 0xC0000) { r = c.mtrr_fix16k[(pa - 0x80000) >> 17]; i = (pa >> 14) & 7; }
        else                   { r = c.mtrr_fix4k[(pa - 0xC0000) >> 15];  i = (pa >> 12) & 7; }
        return MemoryType((r >> (i * 8)) & 0xFF);
    }
    int type = -1;
    for (int i = 0; i < 8; ++i) {
        const uint64_t mask = c.mtrr_physmask[i];
        if (!(mask & VALID) || ((pa ^ c.mtrr_physbase[i]) & mask & ~0xFFFull) != 0) continue;
        const int t = int(c.mtrr_physbase[i] & 0xFF);
        if (t == MT_UC) return MT_UC;
        type = (type < 0 || t == MT_WT) ? t : type;
    }
    return MemoryType(type < 0 ? (c.mtrr_def_type & 0xFF) : unsigned(type));
}

struct CachedStores {
    static constexpr uint32_t LINE = 32;
    static constexpr size_t MAX_LINES = 128 * 1024 / LINE;
    static constexpr uint32_t CR0_CD = 1u << 30, CR0_PG = 1u << 31;
    struct Line { uint32_t base; uint8_t data[LINE]; };

    std::vector<Line> lines;   // oldest first
    uint32_t flushes = 0;      // GuestContext::cache_flushes the lines belong to

    // Patches the device's value `val` of the `size` bytes at `pa` with the
    // cached bytes.
    uint32_t read(const GuestContext& c, uint32_t pa, unsigned size, uint32_t val) {
        if (lines.empty() || drop_if_flushed(c)) return val;
        for (unsigned i = 0; i < size; ++i)
            if (const Line* l = find(pa + i))
                val = (val & ~(0xFFu << (i * 8))) | uint32_t(l->data[(pa + i) & (LINE - 1)]) << (i * 8);
        return val;
    }
    // True when the cache keeps the store (the device must not see it).
    // fill(line base, 32-byte buffer) reads a missing line from the device.
    template <class Fill>
    bool write(const GuestContext& c, uint32_t pa, uint32_t val, unsigned size, Fill&& fill) {
        drop_if_flushed(c);
        if ((c.cr0 & (CR0_CD | CR0_PG)) || mtrr_memory_type(c, pa) != MT_WB) return false;
        for (unsigned i = 0; i < size; ++i) {
            Line* l = find(pa + i);
            if (!l) {
                if (lines.size() == MAX_LINES) lines.erase(lines.begin());
                lines.push_back({(pa + i) & ~(LINE - 1), {}});
                l = &lines.back();
                fill(l->base, l->data);
            }
            l->data[(pa + i) & (LINE - 1)] = uint8_t(val >> (i * 8));
        }
        return true;
    }

private:
    Line* find(uint32_t pa) {
        for (Line& l : lines) if (l.base == (pa & ~(LINE - 1))) return &l;
        return nullptr;
    }
    bool drop_if_flushed(const GuestContext& c) {
        if (flushes == c.cache_flushes) return false;
        flushes = c.cache_flushes;
        lines.clear();
        return true;
    }
};

// Save states: the cached lines (guest stores the device never saw) and the
// cache generation they belong to.
template<class Ar> void state(Ar& ar, CachedStores::Line& l) { ar(l.base, l.data); }
template<class Ar> void state(Ar& ar, CachedStores& c) { ar(c.lines, c.flushes); }

} // namespace cpu_cache
