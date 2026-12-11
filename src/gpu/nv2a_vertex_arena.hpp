#pragma once
// ---------------------------------------------------------------------------
// nv2a_vertex_arena.hpp — the vertex arena (XERMU_VK_VERTEX_ARENA=1, default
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
//   BASE_DW + d * 16 + i  attribute i's base: arena byte address of vertex 0
//                         (fetch address = base + vertex * stride, mod 2^32)
//   DATA_DW ...           the copied bytes, DATA_DWORDS dwords
// Vulkan-free (test_nv2a_vertex_arena).
// ---------------------------------------------------------------------------
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace xbox {

struct Nv2aVertexArena {
    static constexpr uint32_t MAX_DRAWS   = 1024;
    static constexpr uint32_t MASK_DW     = 0;
    static constexpr uint32_t BASE_DW     = MAX_DRAWS;
    static constexpr uint32_t DATA_DW     = MAX_DRAWS * 17;
    static constexpr uint32_t DATA_DWORDS = 1u << 22;   // 16 MB (a power of two: the shader masks with it)
    static constexpr uint32_t MAP_BYTES   = DATA_DW * 4;
    static constexpr uint32_t BYTES       = MAP_BYTES + DATA_DWORDS * 4;

    // The draw state record fields read (nv2a_common.glsl).
    static constexpr uint32_t DRAW_STATE_DW = 0x20000 / 4, DRAW_STATE_DWORDS = 128;
    static constexpr uint32_t DS_ATTR_FORMAT = 73, DS_STREAM_COUNT = 89, DS_ATTR_OFFSET = 110;
    static constexpr uint32_t DS_DRAW_KIND = 126, DS_FIRST = 127;
    static constexpr uint32_t SCRATCH_DW = 0x200000 / 4, MAX_SCRATCH = 1u << 20;

    // XERMU_VK_VERTEX_ARENA=1 turns it on; off, the draws read guest RAM.
    // (Off by default until the render-end drain goes: until then it moves
    // the CPU's waits from stores to commits instead of removing them.)
    static bool on_from_env() {
        const char* e = std::getenv("XERMU_VK_VERTEX_ARENA");
        return e && e[0] == '1';
    }

    struct Stats {
        uint64_t batches = 0, draws = 0;          // filled, and their array / indexed draws
        uint64_t attrs = 0;                       // attributes from the arena
        uint64_t attrs_full = 0;                  // ... left on guest RAM: no room
        uint64_t attrs_hazard = 0;                // ... left on guest RAM: GPU passes may write them
        uint64_t attrs_odd = 0;                   // ... left on guest RAM: index range unknown / out of bounds
        uint64_t bytes = 0, spans = 0, reused = 0;
        uint32_t max_batch_bytes = 0;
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

    // Fills `out` (the slot's arena: BYTES / 4 dwords) for draws [0, draws) of
    // the parsed state `state` (the parser's host copy: draw records and the
    // vertex scratch), from guest RAM `ram` (ram_bytes, a power of two).
    // `gpu_writes(lo, hi)`: true if GPU passes queued or about to run may
    // write guest RAM [lo, hi) (those attributes stay on RAM).
    // Every draw's mask is written (0: all on RAM), also to `masks_out`
    // (draws dwords) when given.  `data_dwords`: the data area's size
    // (<= DATA_DWORDS; tests use less).
    template <class GpuWrites>
    static void fill(uint32_t* out, const uint32_t* state, uint32_t draws, const uint8_t* ram, uint32_t ram_bytes,
                     GpuWrites&& gpu_writes, Stats& st, uint32_t* masks_out = nullptr,
                     uint32_t data_dwords = DATA_DWORDS) {
        draws = std::min(draws, MAX_DRAWS);
        data_dwords = std::min(data_dwords, DATA_DWORDS);
        ++st.batches;
        uint32_t used = 0;   // data dwords
        // The spans copied so far in this batch, most recent first (a draw
        // whose range lies inside one takes it again: the same bytes, copied
        // at the same point).
        constexpr uint32_t RECENT = 32;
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
            // Interleaved arrays (the attributes' ranges overlap): their union
            // is copied once, and each attribute takes its part below.
            if (known) {
                uint64_t ulo = ~0ull, uhi = 0, sum = 0;
                uint32_t n_attr = 0;
                for (uint32_t i = 0; i < 16; ++i) {
                    const uint32_t fmt = ds[DS_ATTR_FORMAT + i];
                    if (((fmt >> 4) & 0xFu) == 0u) continue;
                    const uint64_t b = ds[DS_ATTR_OFFSET + i] & 0x0FFFFFFFu, stride = fmt >> 8;
                    const uint64_t lo4 = (b + uint64_t(vlo) * stride) & ~uint64_t(3);
                    const uint64_t hi4 = (b + uint64_t(vhi) * stride + attr_bytes(fmt) + 3) & ~uint64_t(3);
                    ulo = std::min(ulo, lo4);
                    uhi = std::max(uhi, hi4);
                    sum += hi4 - lo4;
                    ++n_attr;
                }
                bool have = n_attr < 2 || uhi - ulo > sum || uhi > 0x100000000ull;
                for (uint32_t k = 0; !have && k < nrecent; ++k) {
                    const Span& sp = recent[(next + RECENT - 1 - k) % RECENT];
                    have = ulo >= sp.lo && uhi <= sp.hi;
                }
                const uint64_t n = (uhi - ulo) >> 2, start = ulo & mask;
                if (!have && n <= data_dwords - used && start + (uhi - ulo) <= ram_bytes &&
                    !gpu_writes(uint32_t(start), uint32_t(start + (uhi - ulo)))) {
                    std::memcpy(out + DATA_DW + used, ram + start, size_t(n) * 4u);
                    recent[next] = Span{ulo, uhi, used};
                    next = (next + 1) % RECENT;
                    nrecent = std::min(nrecent + 1, RECENT);
                    used += uint32_t(n);
                    st.bytes += n * 4u;
                    ++st.spans;
                }
            }
            for (uint32_t i = 0; known && i < 16; ++i) {
                const uint32_t fmt = ds[DS_ATTR_FORMAT + i];
                if (((fmt >> 4) & 0xFu) == 0u) continue;   // the current value
                const uint32_t stride = fmt >> 8, base = ds[DS_ATTR_OFFSET + i] & 0x0FFFFFFFu;
                // The bytes the fetch reads: [lo, hi), as whole dwords.
                const uint64_t lo = uint64_t(base) + uint64_t(vlo) * stride;
                const uint64_t hi = uint64_t(base) + uint64_t(vhi) * stride + attr_bytes(fmt);
                const uint64_t lo4 = lo & ~uint64_t(3), hi4 = (hi + 3) & ~uint64_t(3);
                // (The fetch computes its address in 32 bits.)
                if (hi4 > 0x100000000ull) { ++st.attrs_odd; continue; }
                uint32_t off = ~0u;   // the copy's first dword (lo4's)
                for (uint32_t k = 0; k < nrecent; ++k) {
                    const Span& sp = recent[(next + RECENT - 1 - k) % RECENT];
                    if (lo4 >= sp.lo && hi4 <= sp.hi) { off = sp.off + uint32_t((lo4 - sp.lo) >> 2); break; }
                }
                if (off != ~0u) {
                    ++st.reused;
                } else {
                    const uint64_t n = (hi4 - lo4) >> 2;
                    if (n > data_dwords - used) { ++st.attrs_full; continue; }
                    // The fetch masks each dword's address to the RAM size
                    // (ram_read32): a range that wraps at the RAM's end stays
                    // on RAM.  Else the copy starts at lo4 & mask.
                    const uint64_t start = lo4 & mask;
                    if (start + (hi4 - lo4) > ram_bytes) { ++st.attrs_odd; continue; }
                    if (gpu_writes(uint32_t(start), uint32_t(start + (hi4 - lo4)))) { ++st.attrs_hazard; continue; }
                    off = used;
                    std::memcpy(out + DATA_DW + off, ram + start, size_t(n) * 4u);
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
    }

    // No draw takes the arena (the GPU parser's batches).
    static void clear_masks(uint32_t* out) { std::memset(out + MASK_DW, 0, MAX_DRAWS * 4u); }
};

} // namespace xbox
