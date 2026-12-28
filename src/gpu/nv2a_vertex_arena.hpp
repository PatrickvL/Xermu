#pragma once
// ---------------------------------------------------------------------------
// nv2a_vertex_arena.hpp — the vertex arena (default on, XERMU_VK_VERTEX_ARENA=0:
// off; with the CPU parser): a batch's vertex array bytes, copied out of guest
// RAM when the batch has been parsed, before its raster passes are recorded.
// The draws then fetch their array attributes from the copy
// (nv2a_fetch.glsl, NV2A_VERTEX_ARENA), not from guest RAM when the GPU runs
// them, so a CPU store into a vertex buffer page no longer has to wait for
// the GPU (only for the parse that copies it: Executor::gpu_flush_parse).
//
// The copy holds exactly what the draws' fetches would read from guest RAM:
// every dword the fetch reads, at the same guest address (masked to the RAM
// size as ram_read32 does), taken at the same point (the batch's raster
// passes run after its parse, and the guest does not run in between in the
// inline models; the render thread's stores wait for the parse).  A draw
// whose arrays the batch's own GPU passes, or the passes of batches still on
// the GPU, may write (hz: clears, surface stores), or that does not fit,
// keeps reading guest RAM for those attributes, as before.
//
// Layout, per state slot, right after the state buffer (GpuBufferLayout::
// TOTAL_SIZE; mirrored in nv2a_common.glsl as VARENA_*), in dwords:
//   MASK_DW + d           draw d's attributes taken from the arena (bit i)
//   BASE_DW + d * 16 + i  attribute i's base: data byte address of vertex 0
//                         (fetch address = base + vertex * stride, mod 2^32)
// The copied bytes: the slot's data buffer (binding 9), a power of two
// dwords (the fetch masks with its length), MIN_DATA_DWORDS at first and
// grown by the renderer when a batch's copies did not fit.
// Vulkan-free (test_nv2a_vertex_arena).
// ---------------------------------------------------------------------------
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "nv2a_draw_record.hpp"

namespace systems::inline microsoft::xbox {

struct Nv2aVertexArena {
    static constexpr uint32_t MAX_DRAWS   = nv2a_rec::MAX_DRAWS;
    static constexpr uint32_t MASK_DW     = 0;
    static constexpr uint32_t BASE_DW     = MAX_DRAWS;
    static constexpr uint32_t MAP_BYTES   = MAX_DRAWS * 17 * 4;
    static constexpr uint32_t MIN_DATA_DWORDS = 1u << 20;   // 4 MB

    // The draw state record fields read (nv2a_common.glsl).
    static constexpr uint32_t DRAW_STATE_DW = nv2a_rec::DRAW_STATE_DW;
    static constexpr uint32_t SCRATCH_DW = nv2a_rec::SCRATCH_DW, MAX_SCRATCH = nv2a_rec::MAX_SCRATCH;

    // On unless XERMU_VK_VERTEX_ARENA=0 (off: the draws read guest RAM).
    static bool on_from_env() {
        const char* e = std::getenv("XERMU_VK_VERTEX_ARENA");
        return !(e && e[0] == '0');
    }

    struct Stats {
        uint64_t batches = 0, draws = 0;          // filled, and their array / indexed draws
        uint64_t attrs = 0;                       // attributes from the arena
        uint64_t attrs_full = 0;                  // ... left on guest RAM: no room
        uint64_t attrs_hazard = 0;                // ... left on guest RAM: GPU passes may write them
        uint64_t attrs_odd = 0;                   // ... left on guest RAM: index range unknown / out of bounds
        uint64_t bytes = 0, spans = 0, reused = 0;
        uint32_t max_batch_bytes = 0;
        uint64_t snap_copies = 0;    // copies taken from the kick's snapshot
        uint64_t snap_partial = 0;   // copies a snapshot span covers in part (the rest from RAM)
        uint64_t snap_hazard = 0;    // attributes left on RAM (any cause) that a snapshot span overlaps
        // (Nv2aLagModelT, the CPU thread) the kicks' snapshots: bytes, spans
        // left watched (GPU writes or the cap), bytes held at most.
        uint64_t snap_bytes = 0, snap_left = 0, snap_peak = 0;
    };

    // The vertex spans a kick's methods read, as they were at the kick
    // (Nv2aLagModelT::snapshot_vertex): the fill takes their bytes from here,
    // the rest from guest RAM.  The storage is kept for the next kick.
    struct Snapshot {
        struct Span { uint32_t lo, hi, off; };
        std::vector<Span>    spans;
        std::vector<uint8_t> data;   // (its size: the storage held)
        uint32_t             used = 0;
        void clear() { spans.clear(); used = 0; }
        bool covers(uint64_t lo, uint64_t hi) const {
            for (const Span& s : spans)
                if (s.lo <= lo && hi <= s.hi) return true;
            return false;
        }
        bool overlaps(uint32_t lo, uint32_t hi) const {
            for (const Span& s : spans)
                if (lo < s.hi && s.lo < hi) return true;
            return false;
        }
        // The dword at RAM address `a` (a multiple of 4) when a span holds it.
        bool read32(uint32_t a, uint32_t& v) const {
            for (const Span& s : spans)
                if (a - s.lo < s.hi - s.lo) { std::memcpy(&v, data.data() + s.off + (a - s.lo), 4); return true; }
            return false;
        }
        // RAM [lo, hi) into dst: a span's bytes where one covers them, else
        // guest RAM.  Returns 1: one span covered it all, 2: spans covered a
        // part, 0: none.
        int copy(uint8_t* dst, const uint8_t* ram, uint32_t lo, uint32_t hi) const {
            for (const Span& s : spans)
                if (s.lo <= lo && hi <= s.hi) { std::memcpy(dst, data.data() + s.off + (lo - s.lo), hi - lo); return 1; }
            std::memcpy(dst, ram + lo, hi - lo);
            int any = 0;
            for (const Span& s : spans) {
                const uint32_t a = std::max(lo, s.lo), b = std::min(hi, s.hi);
                if (a >= b) continue;
                std::memcpy(dst + (a - lo), data.data() + s.off + (a - s.lo), b - a);
                any = 2;
            }
            return any;
        }
    };

    // The bytes of the arena attribute i of record `ds` fetches per vertex
    // (attr_bytes() of nv2a_fetch.glsl).
    static uint32_t attr_bytes(uint32_t fmt) {
        const uint32_t type = fmt & 0xFu, comps = (fmt >> 4) & 0xFu;
        if (type == 0u || type == 4u || type == 6u) return 4u;
        if (type == 1u || type == 5u) return comps * 2u;
        return comps * 4u;
    }

    // The stream vertex range draw record `ds` fetches ([lo, hi]); false: none
    // or unknown.  Arrays: [first, first + count - 1]; indexed: the smallest
    // and largest of its indices in the vertex scratch.
    static bool vertex_range(const uint32_t* state, const uint32_t* ds, uint32_t& lo, uint32_t& hi) {
        using namespace nv2a_rec;
        const uint32_t kind = ds[DS_DRAW_KIND], first = ds[DS_FIRST], count = ds[DS_STREAM_COUNT];
        if (!count) return false;
        if (kind == 0) {
            if (uint64_t(first) + count - 1 > 0xFFFFFFFFull) return false;
            lo = first;
            hi = first + count - 1;
            return true;
        }
        if (kind != 1 || uint64_t(first) + count > MAX_SCRATCH) return false;
        const uint32_t* ix = state + SCRATCH_DW + first;
        uint32_t mn = ix[0], mx = ix[0];
        for (uint32_t s = 1; s < count; ++s) { mn = std::min(mn, ix[s]); mx = std::max(mx, ix[s]); }
        lo = mn;
        hi = mx;
        return true;
    }

    // Fills `out` (the slot's map: MAP_BYTES) and `data` (data_dwords dwords)
    // for draws [0, draws) of
    // the parsed state `state` (the parser's host copy: draw records and the
    // vertex scratch), from guest RAM `ram` (ram_bytes, a power of two).
    // `gpu_writes(lo, hi)`: true if GPU passes queued or about to run may
    // write guest RAM [lo, hi) (those attributes stay on RAM).
    // Every draw's mask is written (0: all on RAM), also to `masks_out`
    // (draws dwords) when given.  `snap`: the kick's snapshot the bytes are
    // taken from where it has them (else all from `ram`).  Returns the data dwords used (the texture
    // cache's snapshots follow them: Nv2aTexCache::Snapshots).
    template <class GpuWrites>
    static uint32_t fill(uint32_t* out, uint32_t* data, uint32_t data_dwords, const uint32_t* state, uint32_t draws,
                         const uint8_t* ram, uint32_t ram_bytes, GpuWrites&& gpu_writes, Stats& st,
                         uint32_t* masks_out = nullptr, const Snapshot* snap = nullptr) {
        draws = std::min(draws, MAX_DRAWS);
        auto copy = [&](uint32_t* dst, uint64_t start, uint64_t n) {
            if (!snap) { std::memcpy(dst, ram + start, size_t(n) * 4u); return; }
            const int c = snap->copy(reinterpret_cast<uint8_t*>(dst), ram, uint32_t(start), uint32_t(start + n * 4u));
            st.snap_copies += c == 1;
            st.snap_partial += c == 2;
        };
        // An attribute [lo, hi) left on RAM: its bytes may have changed since
        // the snapshot (its pages were not watched).
        auto left = [&](uint64_t lo, uint64_t hi) {
            if (snap && snap->overlaps(uint32_t(lo & (ram_bytes - 1)), uint32_t(std::min<uint64_t>(hi, ram_bytes)))) ++st.snap_hazard;
        };
        ++st.batches;
        uint32_t used = 0;   // data dwords
        // The spans copied so far in this batch, most recent first (a draw
        // whose range lies inside one takes it again: the same bytes, copied
        // at the same point).
        constexpr uint32_t RECENT = 32;
        using namespace nv2a_rec;
        struct Span { uint64_t lo, hi; uint32_t off; };
        Span recent[RECENT];
        uint32_t nrecent = 0, next = 0;
        const uint32_t mask = ram_bytes - 1;
        for (uint32_t d = 0; d < draws; ++d) {
            const uint32_t* ds = state + DRAW_STATE_DW + d * DRAW_STATE_DWORDS;
            uint32_t m = 0;
            const uint32_t kind = ds[DS_DRAW_KIND];
            uint32_t vlo = 0, vhi = 0;
            const bool arrays = kind == 0 || kind == 1;
            const bool known = arrays && vertex_range(state, ds, vlo, vhi);
            if (arrays) ++st.draws;
            if (arrays && !known && snap && !snap->spans.empty()) ++st.snap_hazard;
            // Interleaved arrays (the attributes' ranges overlap): their union
            // is copied once, and each attribute takes its part below.
            // The enabled attributes (format with components; the others
            // take the current value): the bytes each fetch reads, [lo4,
            // hi4) as whole dwords.
            struct Attr { uint32_t i, base; uint64_t lo4, hi4; };
            Attr attr[16];
            uint32_t n_attr = 0;
            for (uint32_t i = 0; known && i < 16; ++i) {
                const uint32_t fmt = ds[DS_ATTR_FORMAT + i];
                if (((fmt >> 4) & 0xFu) == 0u) continue;
                const uint32_t stride = fmt >> 8, base = ds[DS_ATTR_OFFSET + i] & 0x0FFFFFFFu;
                attr[n_attr++] = Attr{i, base, (uint64_t(base) + uint64_t(vlo) * stride) & ~uint64_t(3),
                                      (uint64_t(base) + uint64_t(vhi) * stride + attr_bytes(fmt) + 3) & ~uint64_t(3)};
            }
            if (known) {
                uint64_t ulo = ~0ull, uhi = 0, sum = 0;
                for (uint32_t a = 0; a < n_attr; ++a) {
                    ulo = std::min(ulo, attr[a].lo4);
                    uhi = std::max(uhi, attr[a].hi4);
                    sum += attr[a].hi4 - attr[a].lo4;
                }
                bool have = n_attr < 2 || uhi - ulo > sum || uhi > 0x100000000ull;
                for (uint32_t k = 0; !have && k < nrecent; ++k) {
                    const Span& sp = recent[(next + RECENT - 1 - k) % RECENT];
                    have = ulo >= sp.lo && uhi <= sp.hi;
                }
                const uint64_t n = (uhi - ulo) >> 2, start = ulo & mask;
                if (!have && n <= data_dwords - used && start + (uhi - ulo) <= ram_bytes &&
                    !gpu_writes(uint32_t(start), uint32_t(start + (uhi - ulo)))) {
                    copy(data + used, start, n);
                    recent[next] = Span{ulo, uhi, used};
                    next = (next + 1) % RECENT;
                    nrecent = std::min(nrecent + 1, RECENT);
                    used += uint32_t(n);
                    st.bytes += n * 4u;
                    ++st.spans;
                }
            }
            for (uint32_t a = 0; a < n_attr; ++a) {
                const uint32_t i = attr[a].i, base = attr[a].base;
                const uint64_t lo4 = attr[a].lo4, hi4 = attr[a].hi4;
                // (The fetch computes its address in 32 bits.)
                if (hi4 > 0x100000000ull) { ++st.attrs_odd; left(0, ram_bytes); continue; }
                uint32_t off = ~0u;   // the copy's first dword (lo4's)
                for (uint32_t k = 0; k < nrecent; ++k) {
                    const Span& sp = recent[(next + RECENT - 1 - k) % RECENT];
                    if (lo4 >= sp.lo && hi4 <= sp.hi) { off = sp.off + uint32_t((lo4 - sp.lo) >> 2); break; }
                }
                if (off != ~0u) {
                    ++st.reused;
                } else {
                    const uint64_t n = (hi4 - lo4) >> 2;
                    if (n > data_dwords - used) { ++st.attrs_full; left(lo4, hi4); continue; }
                    // The fetch masks each dword's address to the RAM size
                    // (ram_read32): a range that wraps at the RAM's end stays
                    // on RAM.  Else the copy starts at lo4 & mask.
                    const uint64_t start = lo4 & mask;
                    if (start + (hi4 - lo4) > ram_bytes) { ++st.attrs_odd; left(0, ram_bytes); continue; }
                    if (gpu_writes(uint32_t(start), uint32_t(start + (hi4 - lo4)))) { ++st.attrs_hazard; left(start, start + (hi4 - lo4)); continue; }
                    off = used;
                    copy(data + off, start, n);
                    used += uint32_t(n);
                    st.bytes += n * 4u;
                    ++st.spans;
                    recent[next] = Span{lo4, hi4, off};
                    next = (next + 1) % RECENT;
                    nrecent = std::min(nrecent + 1, RECENT);
                }
                // base' + v * stride = arena byte of guest byte base + v * stride.
                out[BASE_DW + d * 16 + i] = uint32_t(uint64_t(off) * 4u - lo4 + base);
                m |= 1u << i;
                ++st.attrs;
            }
            out[MASK_DW + d] = m;
            if (masks_out) masks_out[d] = m;
        }
        st.max_batch_bytes = std::max(st.max_batch_bytes, used * 4u);
        return used;
    }

    // No draw takes the arena (the GPU parser's batches).
    static void clear_masks(uint32_t* out) { std::memset(out + MASK_DW, 0, MAX_DRAWS * 4u); }
};

} // namespace systems::xbox
