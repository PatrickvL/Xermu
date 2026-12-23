#pragma once
// ---------------------------------------------------------------------------
// nv2a_state_slots.hpp — the state slots of the Vulkan renderer's CPU pusher
// path (XERMU_VK_STATE_SLOTS, default MAX).
//
// The CPU pusher (Nv2aCpuPusher) writes the GPU state buffer as it parses a
// batch, and the batch's raster passes read it.  With one state buffer the
// next parse must wait for those passes.  With N slots (N copies of the state
// buffer) the parse of batch k + 1 goes into another slot while the GPU still
// rasters batch k from its own.
//
// The parser's host copy (Nv2aCpuPusher's shadow) is the state as the last
// dispatch left it, whatever slot that wrote.  Each slot has a stale bitmap:
// the blocks (Nv2aCpuPusher::BLOCK_DWORDS dwords) that dispatches into other
// slots wrote since the slot was last brought up to date.  Before a parse
// into slot s (its earlier batch finished on the GPU), sync(s) copies those
// blocks from the host copy; the dispatch then writes slot s and the host
// copy alike, and wrote(s, written) marks its blocks stale in the other
// slots.  So the slot a batch's raster passes read holds exactly what one
// state buffer would hold after that batch's parse (test_nv2a_state_slots).
//
// Batch-local areas (set_local()): what a dispatch writes there only its
// own batch's raster passes read (the draws' commands and records, the
// vertex state versions, the texture records: each dispatch starts them
// anew), so wrote() leaves their blocks out and no other slot copies them.
// The areas a primitive left open keeps across dispatches (the immediate
// and scratch vertices) are not such areas.
//
// The dwords others write between dispatches (the renderer's CPU -> GPU
// control fields, the GPU's zpass count: Nv2aCpuPusher::refresh) follow the
// slot switch by copy_ranges() from the previous slot.  Vulkan-free.
// ---------------------------------------------------------------------------
#include "nv2a_cpu_pusher.hpp"
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <vector>

namespace systems::inline microsoft::xbox {

struct Nv2aStateSlots {
    static constexpr uint32_t MAX = 24;
    static constexpr uint32_t BLOCK_DWORDS = Nv2aCpuPusher::BLOCK_DWORDS;
    uint32_t n = 1;          // slots
    uint32_t dwords = 0;     // state buffer dwords per slot
    uint32_t words = 0;      // bitmap words per slot
    uint32_t* slot[MAX] = {};
    std::vector<uint64_t> stale[MAX];
    std::vector<uint64_t> local;   // the blocks of the batch-local areas
    uint64_t synced_bytes = 0;   // (statistics: copied by sync())
    // Statistics: sync()'s bytes by state buffer region, and its calls that
    // copied anything.  The regions' first dwords (set_regions(); ascending,
    // each a multiple of BLOCK_DWORDS; region r ends where r + 1 starts).
    static constexpr uint32_t MAX_REGIONS = 16;
    uint32_t regions = 0;
    uint32_t region_start[MAX_REGIONS] = {};
    uint64_t synced_region[MAX_REGIONS] = {};
    uint64_t sync_calls = 0, sync_copies = 0;
    void set_regions(const uint32_t* starts, uint32_t count) {
        regions = std::min(count, MAX_REGIONS);
        for (uint32_t i = 0; i < regions; ++i) region_start[i] = starts[i];
    }

    void init(uint32_t count, uint32_t state_dwords, uint32_t* const* ptrs) {
        n = std::clamp(count, 1u, MAX);
        dwords = state_dwords;
        words = (state_dwords + BLOCK_DWORDS * 64 - 1) / (BLOCK_DWORDS * 64);
        local.resize(words, 0);
        for (uint32_t s = 0; s < MAX; ++s) {
            slot[s] = s < n ? ptrs[s] : nullptr;
            stale[s].assign(s < n ? words : 0, 0);
        }
    }
    // The batch-local areas (dwords; their whole blocks), after init().
    void set_local(const Nv2aCpuPusher::Range* r, int count) {
        std::fill(local.begin(), local.end(), 0);
        for (int i = 0; i < count; ++i)
            for (uint32_t b = (r[i].first + BLOCK_DWORDS - 1) / BLOCK_DWORDS; b < (r[i].first + r[i].count) / BLOCK_DWORDS; ++b)
                local[b / 64] |= 1ull << (b % 64);
    }
    // Nothing stale (every slot holds the same state, e.g. after power-on).
    void clear() {
        for (uint32_t s = 0; s < n; ++s) std::fill(stale[s].begin(), stale[s].end(), 0);
    }
    // Every block stale in every slot but `except` (another writer changed
    // that slot's state wholesale: the GPU parser).
    void all_stale(uint32_t except) {
        for (uint32_t s = 0; s < n; ++s)
            if (s != except) std::fill(stale[s].begin(), stale[s].end(), ~0ull);
    }
    // A dispatch into slot `cur` wrote the blocks in `written` (to the host
    // copy and slot `cur`): stale in the others, but for the batch-local
    // ones.  Clears `written`.
    void wrote(uint32_t cur, std::vector<uint64_t>& written) {
        const uint32_t m = std::min<uint32_t>(words, uint32_t(written.size()));
        const uint64_t* loc = local.data();
        for (uint32_t i = 0; i < m; ++i) written[i] &= ~loc[i];
        for (uint32_t s = 0; s < n; ++s) {
            if (s == cur) continue;
            uint64_t* st = stale[s].data();
            for (uint32_t i = 0; i < m; ++i) st[i] |= written[i];
        }
        std::fill(written.begin(), written.end(), 0);
    }
    // Brings slot s up to date from the host copy `shadow` (dwords): copies
    // its stale blocks, in runs.
    void sync(uint32_t s, const uint32_t* shadow) {
        uint64_t* st = stale[s].data();
        uint32_t* dst = slot[s];
        const uint64_t before = synced_bytes;
        ++sync_calls;
        uint32_t run_start = 0, run_len = 0;   // (blocks)
        auto flush = [&] {
            if (!run_len) return;
            const uint32_t first = run_start * BLOCK_DWORDS;
            const uint32_t count = std::min(run_len * BLOCK_DWORDS, dwords - first);
            std::memcpy(dst + first, shadow + first, size_t(count) * 4u);
            synced_bytes += uint64_t(count) * 4u;
            for (uint32_t r = 0; r < regions; ++r) {   // (statistics)
                const uint32_t lo = std::max(first, region_start[r]);
                const uint32_t hi = std::min(first + count, r + 1 < regions ? region_start[r + 1] : dwords);
                if (hi > lo) synced_region[r] += uint64_t(hi - lo) * 4u;
            }
            run_len = 0;
        };
        for (uint32_t w = 0; w < words; ++w) {
            uint64_t bits = st[w];
            if (!bits) continue;
            st[w] = 0;
            while (bits) {
                const uint32_t b = w * 64u + uint32_t(std::countr_zero(bits));
                bits &= bits - 1;
                if (run_len && run_start + run_len == b) { ++run_len; continue; }
                flush();
                run_start = b;
                run_len = 1;
            }
        }
        flush();
        if (synced_bytes != before) ++sync_copies;
    }
    // The dwords in `r` (Nv2aCpuPusher::refresh ranges): slot `from` -> `to`.
    void copy_ranges(uint32_t from, uint32_t to, const Nv2aCpuPusher::Range* r, int count) {
        if (from == to) return;
        for (int i = 0; i < count; ++i)
            std::memcpy(slot[to] + r[i].first, slot[from] + r[i].first, size_t(r[i].count) * 4u);
    }
};

} // namespace systems::xbox
