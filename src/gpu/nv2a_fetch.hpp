#pragma once
// ---------------------------------------------------------------------------
// nv2a_fetch.hpp — the NV2A DMA pusher's fetch on the CPU thread, for the lag
// model (XERMU_GPU_MODEL=lag; render-thread design, section 3.3: the CACHE1
// fetch model).
//
// The pusher is split: the fetcher (GET, the partial method header,
// SUBROUTINE, JUMP / CALL / RETURN, the DMA limit) walks the push buffer on
// the guest's CPU thread at the input event (a kick or a stall release), and
// the puller, the shared parser (pushbuf_parse.glsl, its C++ build),
// executes the methods from what the fetcher read (Nv2aFetchSource), not
// from RAM as it is later.  To know where the pusher stops, the fetcher
// carries a stall scanner: it follows the parser's control flow for the
// methods that stall it (subchannel classes through RAMHT, the flip
// counters, NO_OPERATION with a parameter, FLIP_STALL), in execution order,
// with the parser's CACHE1 rules:
//   - not stalled: the walk goes to PUT (the puller drains CACHE1 at once);
//   - behind a software method trap: it fetches on into CACHE1 until it
//     holds CACHE1_DEPTH (128) entries or GET reaches PUT, then stops;
//   - at a flip stall: it fetches on into CACHE1 as behind a trap,
//     FLIP_STALL first (hardware, nxdk_low_level_nv2a_tests PGRAPH Flip
//     Stall: GET reaches PUT during the stall).  Nv2aStallScanner::flip_fill
//     off stops in front of FLIP_STALL (GET stays there), as the parser does
//     outside the lag model;
//   - a release drains the held entries in order (stopping at the next
//     stall), then the walk goes on from RAM as it is at that device time.
// The scanner must agree with the parser on every stop: the lag model
// compares the two after each run and counts disagreements (and resyncs the
// scanner from the parser's control block); test_nv2a_fetch checks them
// against each other on generated push buffers.
//
// Header decode on the guest CPU thread is an approved exception to the
// placement rule (decision D5, 2026-12-10): the walk decodes headers and
// these few methods, nothing else.
// ---------------------------------------------------------------------------

#include "nv2a_ramht.hpp"
#include "shaders/nv2a_regs.h"
#include "shaders/nv2a_slots.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

// The method errors (shaders/nv2a_method_error.glsl).
namespace nv2a_merr {
using uint = uint32_t;
#define NV2A_MERR_FN inline
#include "shaders/nv2a_method_error.glsl"
#undef NV2A_MERR_FN
}  // namespace nv2a_merr

namespace systems::inline microsoft::xbox {

// Bytes per pixel of a colour surface format (SET_SURFACE_FORMAT_COLOR, as
// surface_color_bpp in nv2a_common.glsl) and of a zeta kind (Z16, Z24S8).
inline uint32_t nv2a_color_bpp(uint32_t fmt) {
    fmt &= 0xFu;
    return fmt <= NV097_SET_SURFACE_FORMAT_COLOR_LE_R5G6B5 || fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_G8B8 ? 2u
         : fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_B8                                                       ? 1u
                                                                                                             : 4u;
}
inline uint32_t nv2a_zeta_bpp(uint32_t kind) { return kind == NV097_SET_SURFACE_FORMAT_ZETA_Z16 ? 2u : 4u; }

// Push buffer dwords as the fetcher read them, by GET offset (from the push
// buffer DMA object's base).  The parser's push buffer reads come from here
// (Nv2aCpuPusher::fetch); a read outside what was fetched falls back to
// RAM.
struct Nv2aFetchSource {
    struct Seg { uint32_t start, first, n; };   // GET offset, index into words, dwords
    std::vector<Seg> segs;
    std::vector<uint32_t> words;
    mutable size_t cur = 0;   // the segment of the last read (reads are sequential)

    void clear() { segs.clear(); words.clear(); cur = 0; }
    void add(uint32_t g, uint32_t v) {
        if (segs.empty() || segs.back().start + segs.back().n * 4u != g)
            segs.push_back(Seg{g, uint32_t(words.size()), 0u});
        ++segs.back().n;
        words.push_back(v);
    }
    // n dwords from GET `g` on, as add() n times.
    void add_run(uint32_t g, const uint8_t* src, uint32_t n) {
        if (segs.empty() || segs.back().start + segs.back().n * 4u != g)
            segs.push_back(Seg{g, uint32_t(words.size()), 0u});
        segs.back().n += n;
        const size_t at = words.size();
        words.resize(at + n);
        std::memcpy(&words[at], src, size_t(n) * 4u);
    }
    // The n dwords from GET `g` when one segment holds them all, else null.
    const uint32_t* span(uint32_t g, uint32_t n) const {
        uint32_t v;
        if (!n || !read(g, v)) return nullptr;   // (finds the segment: cur)
        const Seg& s = segs[cur];
        const uint32_t o = (g - s.start) >> 2;
        return n <= s.n - o ? &words[s.first + o] : nullptr;
    }
    bool read(uint32_t g, uint32_t& v) const {
        if (cur < segs.size()) {
            const Seg& s = segs[cur];
            const uint32_t o = (g - s.start) >> 2;
            if (o < s.n && ((g - s.start) & 3u) == 0u) { v = words[s.first + o]; return true; }
        }
        for (size_t i = 0; i < segs.size(); ++i) {
            const Seg& s = segs[i];
            const uint32_t o = (g - s.start) >> 2;
            if (o < s.n && ((g - s.start) & 3u) == 0u) { cur = i; v = words[s.first + o]; return true; }
        }
        return false;
    }
};

// The guest RAM the fetched methods will read (the lag model with the render
// thread): the walk notes, per kick, the vertex arrays the draws fetch, the
// textures and surfaces they use, from the Kelvin methods that carry those
// addresses and the bindings already live (this state persists across
// walks; init() loads it from the parser's method registers).  The lag
// model watches those pages at once (Nv2aLagModelT::watch_kicked): a CPU
// store there, before the render thread has parsed the draw, runs it first,
// as the real GPU has fetched it within microseconds of the kick.  Only
// noted here: no RAM is read but the DMA objects of the surfaces.
struct Nv2aKickReads {
    // Method registers (by method / 4): what the parser keeps in pg_read.
    uint32_t attr_off[16] = {}, attr_fmt[16] = {};
    uint32_t tex_off[4] = {}, tex_fmt[4] = {}, tex_ctl0[4] = {}, tex_ctl1[4] = {}, tex_rect[4] = {}, tex_pal[4] = {};
    uint32_t dma_color = 0, dma_zeta = 0, clip_h = 0, clip_v = 0, surf_fmt = 0, surf_pitch = 0, color_off = 0, zeta_off = 0;
    uint32_t color_mask = 0, depth_test = 0, stencil_test = 0;
    bool in_draw = false, idx_any = false;   // in_draw: begun, its textures and surfaces not noted yet
    uint32_t idx_min = 0, idx_max = 0;
    // This walk's output.  Vertex ranges: one span per attribute, extended
    // while the next range lies within MERGE bytes of it (else the span is
    // emitted first).  Textures: the stage parameters, a repeat of a stage's
    // last one skipped.  Surfaces: RAM ranges.
    static constexpr uint64_t MERGE = 64 * 1024;
    struct Range { uint32_t lo, hi; };
    std::vector<Range> vertex, surfaces;
    // The surfaces of the draw that is open (begun with vertices, its END
    // not walked yet): it runs at its END, so every kick up to that one
    // notes them.
    std::vector<Range> open_surfaces;
    bool draw_open = false;
    bool other = false;   // methods of other classes (the 2D engine's RAM writes are not noted), but register-only ones
    struct Tex { uint32_t fmt, off, ctl1, pal, rect; };
    std::vector<Tex> textures;
    uint64_t span_lo[16] = {}, span_hi[16] = {};
    bool span_valid[16] = {};
    Tex last_tex[4] = {};
    bool last_tex_valid[4] = {};
    uint32_t ram_mask = 0;

    void init(const uint32_t* pg) {   // pg: the parser's method registers (dword per method)
        for (uint32_t i = 0; i < NV097_VERTEX_ATTRIBUTES; ++i) {
            attr_off[i] = pg[NV097_SET_VERTEX_DATA_ARRAY_OFFSET_SLOT + i];
            attr_fmt[i] = pg[NV097_SET_VERTEX_DATA_ARRAY_FORMAT_SLOT + i];
        }
        for (uint32_t t = 0; t < NV097_TEXTURE_STAGES; ++t) {
            tex_off[t] = pg[TEX_SLOT(NV097_SET_TEXTURE_OFFSET, t)];
            tex_fmt[t] = pg[TEX_SLOT(NV097_SET_TEXTURE_FORMAT, t)];
            tex_ctl0[t] = pg[TEX_SLOT(NV097_SET_TEXTURE_CONTROL0, t)];
            tex_ctl1[t] = pg[TEX_SLOT(NV097_SET_TEXTURE_CONTROL1, t)];
            tex_rect[t] = pg[TEX_SLOT(NV097_SET_TEXTURE_IMAGE_RECT, t)];
            tex_pal[t] = pg[TEX_SLOT(NV097_SET_TEXTURE_PALETTE, t)];
        }
        dma_color = pg[NV097_SET_CONTEXT_DMA_COLOR_SLOT]; dma_zeta = pg[NV097_SET_CONTEXT_DMA_ZETA_SLOT];
        clip_h = pg[NV097_SET_SURFACE_CLIP_HORIZONTAL_SLOT]; clip_v = pg[NV097_SET_SURFACE_CLIP_VERTICAL_SLOT];
        surf_fmt = pg[NV097_SET_SURFACE_FORMAT_SLOT]; surf_pitch = pg[NV097_SET_SURFACE_PITCH_SLOT];
        color_off = pg[NV097_SET_SURFACE_COLOR_OFFSET_SLOT]; zeta_off = pg[NV097_SET_SURFACE_ZETA_OFFSET_SLOT];
        color_mask = pg[NV097_SET_COLOR_MASK_SLOT]; depth_test = pg[NV097_SET_DEPTH_TEST_ENABLE_SLOT];
        stencil_test = pg[NV097_SET_STENCIL_TEST_ENABLE_SLOT];
        in_draw = false; idx_any = false; draw_open = false;
    }
    void begin_walk(uint32_t mask) {
        ram_mask = mask;
        vertex.clear(); surfaces.clear(); textures.clear();
        if (draw_open) surfaces = open_surfaces;
        other = false;
        for (bool& v : span_valid) v = false;
        for (bool& v : last_tex_valid) v = false;
    }
    void end_walk() {
        for (uint32_t i = 0; i < NV097_VERTEX_ATTRIBUTES; ++i)
            if (span_valid[i]) { vertex.push_back(Range{uint32_t(span_lo[i]), uint32_t(span_hi[i])}); span_valid[i] = false; }
    }
    // Vertices [first, last] of every array the draw fetches.
    void vertices(uint32_t first, uint32_t last) {
        for (uint32_t i = 0; i < NV097_VERTEX_ATTRIBUTES; ++i) {
            const uint32_t fmt = attr_fmt[i], comps = NV_GET(fmt, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_SIZE);
            if (!comps) continue;
            const uint32_t type = NV_GET(fmt, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE);
            const uint32_t bytes = type == NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_D3D || type == NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_OGL ||
                                   type == NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_CMP ? 4u
                                 : type == NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S1 || type == NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S32K ? comps * 2u : comps * 4u;
            const uint32_t stride = NV_GET(fmt, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_STRIDE);
            const uint64_t base = NV_GET(attr_off[i], NV097_SET_VERTEX_DATA_ARRAY_OFFSET_ADDRESS);
            const uint64_t lo = base + uint64_t(first) * stride, hi = base + uint64_t(last) * stride + bytes;
            if (lo > ram_mask) continue;
            const uint64_t h = std::min<uint64_t>(hi, uint64_t(ram_mask) + 1);
            if (span_valid[i] && lo + MERGE >= span_lo[i] && lo <= span_hi[i] + MERGE) {
                span_lo[i] = std::min(span_lo[i], lo);
                span_hi[i] = std::max(span_hi[i], h);
                continue;
            }
            if (span_valid[i]) vertex.push_back(Range{uint32_t(span_lo[i]), uint32_t(span_hi[i])});
            span_lo[i] = lo; span_hi[i] = h; span_valid[i] = true;
        }
    }
    // A draw starts: its textures and surfaces.  `dma_base(handle)`: the
    // RAM base of a DMA object.
    template <class DmaBase> void draw_starts(DmaBase&& dma_base) {
        for (uint32_t t = 0; t < NV097_TEXTURE_STAGES; ++t) {
            if (!NV_TEST(tex_ctl0[t], NV097_SET_TEXTURE_CONTROL0_ENABLE)) continue;
            const Tex x{tex_fmt[t], tex_off[t], tex_ctl1[t], tex_pal[t], tex_rect[t]};
            if (last_tex_valid[t] && std::memcmp(&x, &last_tex[t], sizeof x) == 0) continue;
            last_tex[t] = x; last_tex_valid[t] = true;
            textures.push_back(x);
        }
        surfaces_used(dma_base, (color_mask & (NV_PLACE(NV097_SET_COLOR_MASK_ALPHA_WRITE_ENABLE) | NV_PLACE(NV097_SET_COLOR_MASK_RED_WRITE_ENABLE) |
                                                    NV_PLACE(NV097_SET_COLOR_MASK_GREEN_WRITE_ENABLE) | NV_PLACE(NV097_SET_COLOR_MASK_BLUE_WRITE_ENABLE))) != 0u, depth_test != 0u || stencil_test != 0u, true);
    }
    // The surfaces a draw or clear loads and stores: every byte of rows
    // [0, y1) and columns [0, x1) at the surface's bytes per pixel, or the
    // whole swizzled surface (an upper bound, as the renderer's
    // hz_mark_batch).
    // Only those the batch's store may write, as the renderer watches them
    // (watch_draw_reads): the colour surface with a colour mask or clear, or
    // in A8R8G8B8 (batch_may_write_color); the zeta surface with a depth or
    // stencil test or a zeta clear (the parser's batch_uses_zeta).
    template <class DmaBase> void surfaces_used(DmaBase&& dma_base, bool color, bool zeta, bool draw = false) {
        if (draw) { open_surfaces.clear(); draw_open = true; }
        const uint32_t x1 = NV_GET(clip_h, NV097_SET_SURFACE_CLIP_HORIZONTAL_X) + NV_GET(clip_h, NV097_SET_SURFACE_CLIP_HORIZONTAL_WIDTH);
        const uint32_t y1 = NV_GET(clip_v, NV097_SET_SURFACE_CLIP_VERTICAL_Y) + NV_GET(clip_v, NV097_SET_SURFACE_CLIP_VERTICAL_HEIGHT);
        auto add = [&](uint32_t base, uint32_t pitch, uint32_t bpp) {
            uint64_t bytes;
            if (NV_IS(surf_fmt, NV097_SET_SURFACE_FORMAT_TYPE, SWIZZLE))
                bytes = uint64_t(bpp) << std::min(NV_GET(surf_fmt, NV097_SET_SURFACE_FORMAT_WIDTH) + NV_GET(surf_fmt, NV097_SET_SURFACE_FORMAT_HEIGHT), 40u);
            else
                bytes = (y1 ? uint64_t(y1 - 1) * pitch : 0) + uint64_t(x1) * bpp;
            const uint32_t lo = base & ram_mask;
            const uint64_t hi = std::min<uint64_t>(uint64_t(lo) + bytes, uint64_t(ram_mask) + 1);
            if (hi <= lo) return;
            if (draw) open_surfaces.push_back(Range{lo, uint32_t(hi)});
            for (const Range& r : surfaces) if (r.lo == lo && r.hi == hi) return;
            surfaces.push_back(Range{lo, uint32_t(hi)});
        };
        if (NV_GET(surf_fmt, NV097_SET_SURFACE_FORMAT_COLOR) && dma_color && (color || NV_IS(surf_fmt, NV097_SET_SURFACE_FORMAT_COLOR, LE_A8R8G8B8)))
            add(dma_base(dma_color) + color_off, NV_GET(surf_pitch, NV097_SET_SURFACE_PITCH_COLOR),
                nv2a_color_bpp(NV_GET(surf_fmt, NV097_SET_SURFACE_FORMAT_COLOR)));
        const uint32_t zk = NV_GET(surf_fmt, NV097_SET_SURFACE_FORMAT_ZETA);
        if (dma_zeta && zeta && (zk == NV097_SET_SURFACE_FORMAT_ZETA_Z16 || zk == NV097_SET_SURFACE_FORMAT_ZETA_Z24S8))
            add(dma_base(dma_zeta) + zeta_off, NV_GET(surf_pitch, NV097_SET_SURFACE_PITCH_ZETA), nv2a_zeta_bpp(zk));
    }
    // A method that gives a draw vertices (an upper bound of the parser's:
    // every immediate-mode attribute counts, not only the position).
    static bool vertex_input(uint32_t m) {
        return (m >= NV097_SET_VERTEX3F && m < NV097_SET_NORMAL3F) || m == NV097_ARRAY_ELEMENT16 || m == NV097_ARRAY_ELEMENT32 ||
               m == NV097_DRAW_ARRAYS || m == NV097_INLINE_ARRAY || (m >= NV097_SET_VERTEX_DATA2F_M && m < NV097_SET_TEXTURE_OFFSET);
    }
    static bool index_method(uint32_t m) { return m == NV097_ARRAY_ELEMENT16 || m == NV097_ARRAY_ELEMENT32; }
    // n dwords of index method m (index_method) from `src`, as method() n
    // times once the draw has its first vertex.
    void indices(uint32_t m, const uint8_t* src, uint32_t n) {
        uint32_t lo = ~0u, hi = 0;
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t d;
            std::memcpy(&d, src + 4u * i, 4);
            if (m == NV097_ARRAY_ELEMENT16) {
                const uint32_t a = NV_GET(d, NV097_ARRAY_ELEMENT16_VERTEX0), b = NV_GET(d, NV097_ARRAY_ELEMENT16_VERTEX1);
                lo = std::min(lo, std::min(a, b));
                hi = std::max(hi, std::max(a, b));
            } else {
                lo = std::min(lo, d);
                hi = std::max(hi, d);
            }
        }
        idx_min = idx_any ? std::min(idx_min, lo) : lo;
        idx_max = idx_any ? std::max(idx_max, hi) : hi;
        idx_any = true;
    }
    template <class DmaBase> void method(uint32_t m, uint32_t d, DmaBase&& dma_base) {
        // A draw reads its textures and surfaces once it has vertices: one
        // without (BEGIN, END) draws nothing, as in the parser, whose zeta
        // test then leaves the zeta surface alone.
        if (in_draw && vertex_input(m)) { in_draw = false; draw_starts(dma_base); }
        constexpr uint32_t attr_off0 = NV097_SET_VERTEX_DATA_ARRAY_OFFSET, attr_fmt0 = NV097_SET_VERTEX_DATA_ARRAY_FORMAT;
        constexpr uint32_t tex0 = NV097_SET_TEXTURE_OFFSET;
        if (m >= attr_off0 && m < NV097_ATTR(attr_off0, NV097_VERTEX_ATTRIBUTES)) { attr_off[(m - attr_off0) / 4] = d; return; }
        if (m >= attr_fmt0 && m < NV097_ATTR(attr_fmt0, NV097_VERTEX_ATTRIBUTES)) { attr_fmt[(m - attr_fmt0) / 4] = d; return; }
        if (m >= tex0 && m < NV097_TEX(tex0, NV097_TEXTURE_STAGES)) {
            const uint32_t t = (m - tex0) / NV097_TEXTURE_STRIDE, r = (m - tex0) % NV097_TEXTURE_STRIDE;
            switch (r) {   // (offsets in the stage)
            case NV097_SET_TEXTURE_OFFSET - tex0: tex_off[t] = d; break;
            case NV097_SET_TEXTURE_FORMAT - tex0: tex_fmt[t] = d; break;
            case NV097_SET_TEXTURE_CONTROL0 - tex0: tex_ctl0[t] = d; break;
            case NV097_SET_TEXTURE_CONTROL1 - tex0: tex_ctl1[t] = d; break;
            case NV097_SET_TEXTURE_IMAGE_RECT - tex0: tex_rect[t] = d; break;
            case NV097_SET_TEXTURE_PALETTE - tex0: tex_pal[t] = d; break;
            default: break;
            }
            return;
        }
        switch (m) {
        case NV097_SET_CONTEXT_DMA_COLOR: dma_color = d; break;
        case NV097_SET_CONTEXT_DMA_ZETA: dma_zeta = d; break;
        case NV097_SET_SURFACE_CLIP_HORIZONTAL: clip_h = d; break;
        case NV097_SET_SURFACE_CLIP_VERTICAL: clip_v = d; break;
        case NV097_SET_SURFACE_FORMAT: surf_fmt = d; break;
        case NV097_SET_SURFACE_PITCH: surf_pitch = d; break;
        case NV097_SET_SURFACE_COLOR_OFFSET: color_off = d; break;
        case NV097_SET_SURFACE_ZETA_OFFSET: zeta_off = d; break;
        case NV097_SET_DEPTH_TEST_ENABLE: depth_test = d; break;
        case NV097_SET_STENCIL_TEST_ENABLE: stencil_test = d; break;
        case NV097_SET_COLOR_MASK: color_mask = d; break;
        case NV097_CLEAR_SURFACE:
            surfaces_used(dma_base, NV_TEST(d, NV097_CLEAR_SURFACE_COLOR), NV_TEST(d, NV097_CLEAR_SURFACE_ZETA));
            break;
        case NV097_SET_BEGIN_END:
            if (d != 0u) { in_draw = true; idx_any = false; break; }
            if (idx_any) vertices(idx_min, idx_max);
            in_draw = false; idx_any = false; draw_open = false;
            break;
        case NV097_ARRAY_ELEMENT16: {   // two indices
            const uint32_t a = NV_GET(d, NV097_ARRAY_ELEMENT16_VERTEX0), b = NV_GET(d, NV097_ARRAY_ELEMENT16_VERTEX1);
            const uint32_t lo = std::min(a, b), hi = std::max(a, b);
            idx_min = idx_any ? std::min(idx_min, lo) : lo;
            idx_max = idx_any ? std::max(idx_max, hi) : hi;
            idx_any = true;
            break;
        }
        case NV097_ARRAY_ELEMENT32:
            idx_min = idx_any ? std::min(idx_min, d) : d;
            idx_max = idx_any ? std::max(idx_max, d) : d;
            idx_any = true;
            break;
        case NV097_DRAW_ARRAYS: {
            const uint32_t start = NV_GET(d, NV097_DRAW_ARRAYS_START_INDEX), count = NV_GET(d, NV097_DRAW_ARRAYS_COUNT) + 1u;
            vertices(start, start + count - 1u);
            break;
        }
        default: break;
        }
    }
};

// The stall scanner (see above).  Its state is the parser's pusher state
// (PfifoControlBlock: dma_get, partial method, subroutine, subchannel
// classes, NV_PGRAPH_SURFACE, CACHE1); run() is one render() of the CPU
// parser for the stops: it ends where the parser's render loop ends.
struct Nv2aStallScanner {
    static constexpr uint32_t CACHE1_DEPTH = 128;   // PfifoControlBlock::CACHE1_DEPTH
    enum Status : uint32_t { IDLE = 0, MORE = 1, TRAP = 2, FLIP = 3, FAULT = 4 };   // PfifoControlBlock::status

    uint32_t get = 0, pm = 0, pc = 0, subr = 0, surface = 0;
    uint32_t jmp_shadow = 0, data_shadow = 0;   // the parser's (CACHE1_DMA_GET_JMP_SHADOW, _DATA_SHADOW)
    bool     pulled = false;                    // the last run() took a method out of CACHE1 or met a pusher error (not a fetch alone)
    bool     fault = false;                     // the last run() met a pusher error (also behind a trap, which stays the stop)
    uint32_t cls[8] = {};
    // The 2D state a blit's format exception depends on (the parser's
    // CTL_2D S2D_FORMAT and BLT_OP), followed from power-on like the
    // parser's (not resynced: neither changes outside these methods).
    uint32_t fmt2d = 0, op2d = 0;
    // NV097_SET_SURFACE_FORMAT, for a clear's format exception (followed
    // from power-on as fmt2d).
    uint32_t surf_fmt = 0;
    // The values a draw that writes nothing traps on (nv_write_nothing_error):
    // SET_COLOR_MASK, SET_DEPTH_TEST_ENABLE, SET_STENCIL_TEST_ENABLE and
    // SET_BEGIN_END, followed from the parser's at a resync.
    uint32_t color_mask = 0, depth_test = 0, stencil_test = 0, begin_end = 0;
    // The general combiner words a DRAW_ARRAYS traps on (nv_combiner_output_error):
    // SET_COMBINER_COLOR_OCW [0-7], _ALPHA_OCW [0-7] and _CONTROL, followed
    // from the parser's at a resync (sync_combiners()); taken at each BEGIN.
    uint32_t comb_ocw[16] = {}, comb_ctl = 0;
    bool comb_invalid = false;
    void comb_check() {
        uint32_t ns = 0;
        for (uint32_t s = 0, n = std::min<uint32_t>(NV_GET(comb_ctl, NV097_SET_COMBINER_CONTROL_ITERATION_COUNT), 8u); s < n; ++s)
            ns |= nv2a_merr::nv_combiner_output_error(comb_ocw[s], comb_ocw[8 + s]);
        comb_invalid = ns != 0u;
    }
    void sync_combiners(const uint32_t* regs) {
        for (uint32_t s = 0; s < 8; ++s) {
            comb_ocw[s] = regs[NV097_SET_COMBINER_COLOR_OCW_SLOT + s];
            comb_ocw[8 + s] = regs[NV097_SET_COMBINER_ALPHA_OCW_SLOT + s];
        }
        comb_ctl = regs[NV097_SET_COMBINER_CONTROL_SLOT];
        comb_check();
    }
    // The executed methods' other guest-visible effects, for the lag model's
    // commits that do not wait for the parser (Nv2aLagModelT::post): the
    // mirrored methods' values (the registers that read them back),
    // CACHE1_REF and NV_PGRAPH_PATT_COLOR0 with the parser's
    // ref_seen bits, the methods executed so far (the parser's
    // stat_methods), and NV097_SET_ZPASS_PIXEL_COUNT_ENABLE (a counting
    // draw logs for the report list).  Followed from the parser's at a
    // resync, like the stop state.
    uint32_t mirrors[7] = {};   // (in pgraph_ctl::METHOD_MIRRORS' order)
    uint32_t ref = 0, pgraph_ref = 0, ref_seen = 0, methods = 0, zpass_en = 0;
    // The semaphore releases' RAM writes (address, value), as the parser
    // logs them (pushbuf_parse.glsl: the semaphore context and offset
    // followed like the stop state).
    uint32_t sem_ctx = 0, sem_offset = 0;
    struct SemWrite { uint32_t addr, value; };
    std::vector<SemWrite> sem_writes;   // (the last run's)
    // The last run() executed a method with an effect not among these: a
    // write to guest RAM (a notifier, a report, the 2D engine) or to the
    // report list, or a draw's or a clear's store into a
    // surface: a guest that waits for the commit and then reads the surface
    // must find the job's guard on its pages, and the kick's pending guard
    // does not stand in for it.  Measured without this rule on Point_size:
    // the pending guard is refused on pages that still carry an earlier
    // job's guard or are GPU-owned (Executor::guard_gpu_pending), so the
    // read waits only for the older work; and where it is set, the 2D
    // engine of an earlier job lifts the run from the render thread.  A
    // third way a draw's pixels were missed was not found.  (Any vertex or
    // BEGIN_END method: a draw runs at its END, which may come in a later
    // kick than its first vertex.)
    bool     uncovered = false;
    // The last run() may have drawn or cleared (the GPU time model prices
    // those): a draw open at its start, a BEGIN_END or a CLEAR_SURFACE.
    bool     costed = false;
    // The trap the last run raised (not one it waited behind), as the
    // parser's pgraph_trap records it: method | subchannel << 16, data,
    // NV_PGRAPH_NSOURCE.
    bool     trap_new = false;
    uint32_t trap_addr = 0, trap_data = 0, trap_nsource = 0;
    struct Entry { uint32_t mw, d; bool noted = false; };   // method | subchannel << 13, data; its reads noted (behind a stall)
    Entry q[CACHE1_DEPTH] = {};
    uint32_t qhead = 0, qcount = 0;
    // (Set: the walk notes the RAM the methods it passes will read.)
    Nv2aKickReads* reads = nullptr;
    // Fill CACHE1 at a flip stall as at a trap (off: stop in front of it).
    bool flip_fill = true;
    // Walk on through traps and flip stalls to PUT (the sync model's kick
    // notes: every method queued will read its RAM once it runs).
    bool note_all = false;

    // What one run reads: guest RAM (`ram_mask` + 1 bytes, a power of two),
    // the push buffer base (RAM offset), PUT, the DMA limit, PFIFO_RAMHT,
    // the instance memory base as the parser takes it (Nv2aState::
    // pramin_gpu_base: bit 0 = the hardware's top-down layout) and
    // NV_PGRAPH_DEBUG_7.
    struct Env {
        const uint8_t* ram = nullptr;
        uint32_t ram_mask = 0, base = 0, put = 0, dma_limit = 0xFFFFFFFFu, ramht = 0, pramin_base = 0, debug7 = 0;
    };

    // NV_PGRAPH_SURFACE: READ_3D advanced (the guest's INCREMENT).
    static uint32_t increment_read(uint32_t s) {
        const uint32_t modulo = NV_GET(s, NV_PGRAPH_SURFACE_MODULO_3D);
        const uint32_t read = modulo ? (NV_GET(s, NV_PGRAPH_SURFACE_READ_3D) + 1u) % modulo : 0u;
        return NV_SET(s, NV_PGRAPH_SURFACE_READ_3D, read);
    }
    static bool flip_stalled(uint32_t s) { return NV_GET(s, NV_PGRAPH_SURFACE_READ_3D) == NV_GET(s, NV_PGRAPH_SURFACE_WRITE_3D); }

    // A method of another class that only sets a register (no RAM access, no
    // engine work): the pattern colour some titles use as a fence counter
    // (Morrowind: one per kick), the reference, the notifier context.
    static bool register_only(uint32_t cls, uint32_t method) {
        return (cls == NV04_CONTEXT_PATTERN && method == NV044_SET_MONOCHROME_COLOR0) || method == NV_SET_REFERENCE ||
               method == NV_SET_CONTEXT_DMA_NOTIFIES;
    }
    // Kelvin methods the walk passes without an effect of its own: none of
    // run()'s cases, no value check (nv_method_value_error), nothing
    // Nv2aKickReads::method keeps (its vertex inputs aside: they start a
    // draw's reads, see inert_run).  A run of them is taken in one step.
    // (A method added to either switch must be added here too;
    // test_nv2a_fetch checks every inert method against run()'s step.)
    static bool inert(uint32_t m) {
        static const std::array<uint64_t, 32> bits = [] {
            std::array<uint64_t, 32> b{};   // (bit per method: m / 4)
            auto no = [&](uint32_t m0, uint32_t bytes) {
                for (uint32_t x = m0; x < m0 + bytes; x += 4u) b[x >> 8] |= uint64_t(1) << ((x >> 2) & 63u);
            };
            for (uint32_t x : {NV_SET_OBJECT, NV_SET_REFERENCE, NV097_NO_OPERATION, NV_NOTIFY, NV097_FLIP_STALL,
                               NV097_SET_CONTEXT_DMA_SEMAPHORE, NV097_SET_SEMAPHORE_OFFSET, NV097_BACK_END_WRITE_SEMAPHORE_RELEASE,
                               NV097_SET_ZPASS_PIXEL_COUNT_ENABLE, NV097_CLEAR_REPORT_VALUE, NV097_GET_REPORT,
                               NV097_SET_ZSTENCIL_CLEAR_VALUE, NV097_SET_COLOR_CLEAR_VALUE, NV097_SET_CLEAR_RECT_HORIZONTAL,
                               NV097_SET_CLEAR_RECT_VERTICAL, NV097_SET_OCCLUDE_ZSTENCIL_EN, NV097_SET_SMOOTHING_CONTROL, NV097_DRAW_ARRAYS,
                               NV097_SET_COMBINER_SPECULAR_FOG_CW0, NV097_SET_COMBINER_SPECULAR_FOG_CW1,
                               NV097_SET_CONTEXT_DMA_COLOR, NV097_SET_CONTEXT_DMA_ZETA, NV097_SET_SURFACE_CLIP_HORIZONTAL,
                               NV097_SET_SURFACE_CLIP_VERTICAL, NV097_SET_SURFACE_FORMAT, NV097_SET_SURFACE_PITCH,
                               NV097_SET_SURFACE_COLOR_OFFSET, NV097_SET_SURFACE_ZETA_OFFSET, NV097_SET_DEPTH_TEST_ENABLE,
                               NV097_SET_STENCIL_TEST_ENABLE, NV097_SET_COLOR_MASK, NV097_CLEAR_SURFACE, NV097_SET_BEGIN_END,
                               NV097_ARRAY_ELEMENT16, NV097_ARRAY_ELEMENT32, NV097_SET_COMBINER_CONTROL})
                no(x, 4u);
            no(NV097_SET_FLIP_READ, NV097_FLIP_INCREMENT_WRITE + 4u - NV097_SET_FLIP_READ);
            no(NV097_SET_COMBINER_ALPHA_ICW, 32u);
            no(NV097_SET_COMBINER_COLOR_ICW, 32u);
            no(NV097_SET_COMBINER_ALPHA_OCW, 32u);
            no(NV097_SET_COMBINER_COLOR_OCW, 32u);
            no(NV097_SET_WINDOW_CLIP_HORIZONTAL, NV097_SET_WINDOW_CLIP_VERTICAL - NV097_SET_WINDOW_CLIP_HORIZONTAL);
            no(NV097_SET_VERTEX_DATA_ARRAY_OFFSET, 4u * NV097_VERTEX_ATTRIBUTES);
            no(NV097_SET_VERTEX_DATA_ARRAY_FORMAT, 4u * NV097_VERTEX_ATTRIBUTES);
            no(NV097_SET_TEXTURE_OFFSET, NV097_TEXTURE_STRIDE * NV097_TEXTURE_STAGES);
            for (uint64_t& w : b) w = ~w;
            return b;
        }();
        return (bits[(m & NV_DMA_CMD_METHOD_OFFSET) >> 8] >> ((m >> 2) & 63u)) & 1u;
    }
    // How many of the current method's next `pc` dwords (at most `limit`)
    // are inert ones.  A vertex input while a draw waits for its first
    // vertex is not (its reads start there).
    // `vertex_check`: a vertex word is not either (it may trap:
    // nv_write_nothing_error).
    uint32_t inert_run(uint32_t limit, bool vertex_check) const {
        const bool vin = reads && reads->in_draw;
        uint32_t m = pm & NV_DMA_CMD_METHOD_OFFSET;
        const uint32_t step = (pm & NV_DMA_CMD_NON_INCREASING) ? 0u : 4u;
        uint32_t n = 0;
        if (!step && !vin && Nv2aKickReads::index_method(m)) return limit;   // (the indices: Nv2aKickReads::indices)
        for (; n < limit; ++n, m = (m + step) & NV_DMA_CMD_METHOD_OFFSET) {
            if (!inert(m) || (vin && Nv2aKickReads::vertex_input(m)) || (vertex_check && nv2a_merr::nv_vertex_word(m))) break;
            if (!step) return limit;
        }
        return n;
    }

    // One render: the walk from GET until the parser's render loop would
    // end, the dwords read going to `out` (if any).  Returns the status the
    // parser ends with.  `trap_fill`: the pusher waits at a trap (a kick
    // before the release): only fetch on into CACHE1.  `max_dwords` bounds
    // a push buffer that never reaches PUT (a JUMP onto itself): then MORE.
    uint32_t run(const Env& e, Nv2aFetchSource* out, bool trap_fill = false, uint64_t max_dwords = uint64_t(1) << 28) {
        auto rd = [&](uint32_t addr) {
            uint32_t v;
            memcpy(&v, e.ram + ((addr & e.ram_mask) & ~3u), 4);
            return v;
        };
        auto pb = [&](uint32_t g) {
            const uint32_t v = rd(e.base + g);
            if (out) out->add(g, v);
            return v;
        };
        bool prefetch = trap_fill;
        pulled = fault = false;
        uncovered = false;
        costed = begin_end != 0u;
        sem_writes.clear();
        trap_new = false;
        uint32_t stall = trap_fill ? uint32_t(TRAP) : 0u;
        uint32_t subch = 0;   // (the method's)
        auto trap = [&](uint32_t method, uint32_t d, uint32_t nsource) {
            if (note_all) return;
            stall = TRAP; prefetch = true;
            trap_new = true; trap_addr = method | (subch << 16); trap_data = d; trap_nsource = nsource;
        };
        // A value the method refuses is a method error (nv2a_method_error.glsl): a trap, the value not stored.
        auto value_ok = [&](uint32_t method, uint32_t d) {
            const uint32_t ns = nv2a_merr::nv_method_value_error(method, d);
            if (!ns) return true;
            trap(method, d, ns);
            return false;
        };
        // (DEBUG_7's WRITE_CHECK set: a vertex word may trap.)
        const bool vertex_check = NV_TEST(e.debug7, NV_PGRAPH_DEBUG_7_WRITE_CHECK);
        bool queue_noted = false;   // (the queued entries' reads noted, in order, before the first fetched behind a stall)
        uint64_t walked = 0;
        for (;;) {
            if (++walked > max_dwords) return MORE;
            uint32_t method, d;
            const bool queued = !prefetch && qcount != 0;
            bool noted = false;
            if (queued) {
                const Entry& en = q[qhead];
                method = en.mw & NV_DMA_CMD_METHOD_OFFSET;
                subch = NV_GET(en.mw, NV_DMA_CMD_SUBCHANNEL);
                d = en.d;
                noted = en.noted;
            } else {
                if (prefetch && qcount == CACHE1_DEPTH) break;
                if (get > e.dma_limit) { pulled = fault = true; if (stall != TRAP) stall = FAULT; break; }   // (a trap stays the stop)
                if (pc == 0u) {
                    if (get == e.put) break;
                    const uint32_t hdr = pb(get);
                    get += 4u;
                    if (hdr == 0u) { pm = 0u; continue; }                                 // NOP
                    if ((hdr & NV_DMA_CMD_OLD_JUMP_MASK) == NV_DMA_CMD_OLD_JUMP) { jmp_shadow = get; get = hdr & NV_DMA_CMD_OLD_JUMP_ADDRESS; continue; }
                    if (NV_IS(hdr, NV_DMA_CMD_TYPE, JUMP)) { jmp_shadow = get; get = hdr & NV_DMA_CMD_JUMP_ADDRESS; continue; }
                    // The subroutine errors (hardware, nxdk_low_level_nv2a_tests,
                    // one record-only run each): a CALL while one is active
                    // (CALL_SUBR_ACTIVE) stores its return address in
                    // DMA_SUBROUTINE but does not jump, GET stays past it; a
                    // RETURN without one (RET_SUBR_INACTIVE) leaves DMA_SUBROUTINE
                    // and moves GET one more word on.
                    if (NV_IS(hdr, NV_DMA_CMD_TYPE, CALL)) {
                        const bool in_call = (subr & NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE) != 0u;
                        subr = (get & NV_PFIFO_CACHE1_DMA_SUBROUTINE_RETURN_OFFSET) | NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE;
                        if (in_call) { pulled = fault = true; if (stall != TRAP) stall = FAULT; break; }          // (CALL_SUBR_ACTIVE)
                        get = hdr & NV_DMA_CMD_JUMP_ADDRESS;
                        continue;
                    }
                    if (hdr == NV_DMA_CMD_RETURN) {
                        if ((subr & NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE) == 0u) { get += 4u; pulled = fault = true; if (stall != TRAP) stall = FAULT; break; }               // (RET_SUBR_INACTIVE)
                        get = subr & NV_PFIFO_CACHE1_DMA_SUBROUTINE_RETURN_OFFSET; subr = 0u;
                        continue;
                    }
                    const uint32_t masked = hdr & NV_DMA_CMD_METHODS_MASK;
                    if (masked != 0u && masked != NV_DMA_CMD_NON_INCREASING) { get -= 4u; pulled = fault = true; if (stall != TRAP) stall = FAULT; break; }   // (INVALID_CMD)
                    pm = hdr;
                    pc = NV_GET(hdr, NV_DMA_CMD_COUNT);
                    continue;
                }
                method = pm & NV_DMA_CMD_METHOD_OFFSET;
                subch = NV_GET(pm, NV_DMA_CMD_SUBCHANNEL);
                // A run of inert Kelvin methods, or of one index method
                // (not behind a stall): as many single steps, in one.
                if (!prefetch && pc > 1u && (cls[subch] == 0u || cls[subch] == NV20_KELVIN_PRIMITIVE)) {
                    const uint32_t a = (e.base + get) & e.ram_mask;
                    uint64_t room = std::min<uint64_t>(pc, max_dwords - walked + 1u);
                    room = std::min<uint64_t>(room, (uint64_t(e.ram_mask) + 1u - a) / 4u);
                    room = get <= e.dma_limit ? std::min<uint64_t>(room, (uint64_t(e.dma_limit) - get) / 4u + 1u) : 0u;
                    const uint32_t n = (a & 3u) ? 0u : inert_run(uint32_t(room), vertex_check);
                    if (n > 1u) {
                        if (out) out->add_run(get, e.ram + a, n);
                        if (reads && Nv2aKickReads::index_method(method)) reads->indices(method, e.ram + a, n);
                        memcpy(&data_shadow, e.ram + a + (n - 1u) * 4u, 4);
                        get += 4u * n;
                        pc -= n;
                        if ((pm & NV_DMA_CMD_NON_INCREASING) == 0u)
                            pm = (pm & ~NV_DMA_CMD_METHOD_OFFSET) | ((method + 4u * n) & NV_DMA_CMD_METHOD_OFFSET);
                        walked += n - 1u;
                        pulled = true;
                        methods += n;
                        if (zpass_en != 0u) uncovered = true;
                        continue;
                    }
                }
                d = pb(get);
                data_shadow = d;
            }
            const bool kelvin = cls[subch] == 0u || cls[subch] == NV20_KELVIN_PRIMITIVE;
            if (reads && !kelvin && method != NV_SET_OBJECT && !register_only(cls[subch], method)) reads->other = true;
            if (!prefetch && !note_all && kelvin && method == NV097_FLIP_STALL && flip_stalled(surface)) {   // FLIP_STALL waits
                stall = FLIP;
                if (flip_fill) { prefetch = true; continue; }
                break;
            }
            if (queued) {
                qhead = (qhead + 1u) % CACHE1_DEPTH;
                --qcount;
            } else {
                get += 4u;
                --pc;
                if ((pm & NV_DMA_CMD_NON_INCREASING) == 0u) pm = (pm & ~NV_DMA_CMD_METHOD_OFFSET) | ((method + 4u) & NV_DMA_CMD_METHOD_OFFSET);   // increasing
                if (prefetch) {
                    // (Behind a stall: run as soon as it is released, so
                    // their RAM is noted now, after the entries queued
                    // before them; not again when they run, which would
                    // note them in the state of the methods after them.)
                    if (reads && !queue_noted) {
                        queue_noted = true;
                        for (uint32_t i = 0; i < qcount; ++i) {
                            Entry& en = q[(qhead + i) % CACHE1_DEPTH];
                            const uint32_t m = en.mw & NV_DMA_CMD_METHOD_OFFSET, c = cls[NV_GET(en.mw, NV_DMA_CMD_SUBCHANNEL)];
                            if (!en.noted && (c == 0u || c == NV20_KELVIN_PRIMITIVE) && m != NV_SET_OBJECT) note_reads(e, m, en.d);
                            en.noted = true;
                        }
                    }
                    if (reads && kelvin && method != NV_SET_OBJECT) note_reads(e, method, d);
                    q[(qhead + qcount) % CACHE1_DEPTH] = Entry{method | NV_FIELD(NV_DMA_CMD_SUBCHANNEL, subch), d, reads != nullptr};
                    ++qcount;
                    continue;
                }
            }
            pulled = true;
            ++methods;
            if (zpass_en != 0u || method == NV_NOTIFY) uncovered = true;
            if (method == NV_SET_REFERENCE) { ref = d; ref_seen |= 1u; }
            // The methods that change where the pusher stops.
            if (method == NV_SET_OBJECT) {   // the class bound to the subchannel
                const uint32_t inst = ramht_lookup(e, d);
                cls[subch] = inst != 0xFFFFFFFFu ? NV_GET(pramin_read(e, inst), NV_PGRAPH_CTX_SWITCH1_GRCLASS) : 0u;
                continue;
            }
            if (!kelvin) {
                const uint32_t c = cls[subch];
                if ((c == NV04_CONTEXT_SURFACES_2D || c == NV10_CONTEXT_SURFACES_2D) && method == NV062_SET_COLOR_FORMAT)
                    fmt2d = NV_GET(d, NV062_SET_COLOR_FORMAT_VALUE);
                else if (c == NV15_IMAGE_BLIT && method == NV09F_SET_OPERATION) op2d = d;
                else if (c == NV15_IMAGE_BLIT && method == NV09F_SIZE) {
                    if (const uint32_t ns = nv2a_merr::nv_blit_format_error(op2d, fmt2d)) trap(method, d, ns);   // a method error (nv2a_method_error.glsl)
                }
                if (c == NV04_CONTEXT_PATTERN && method == NV044_SET_MONOCHROME_COLOR0) { pgraph_ref = d; ref_seen |= 2u; }
                else if (!register_only(c, method)) uncovered = true;
                continue;
            }
            if (reads && !noted) note_reads(e, method, d);
            // A vertex of a draw that writes nothing (nv2a_method_error.glsl): a trap, the vertex not taken.
            if (vertex_check && begin_end != 0u && nv2a_merr::nv_vertex_word(method)) {
                if (const uint32_t ns = nv2a_merr::nv_write_nothing_error(e.debug7, color_mask, depth_test, stencil_test)) {
                    trap(method, d, ns);
                    continue;
                }
            }
            switch (method) {
            case NV097_SET_FLIP_READ: surface = NV_SET(surface, NV_PGRAPH_SURFACE_READ_3D, d); break;
            case NV097_SET_FLIP_WRITE: surface = NV_SET(surface, NV_PGRAPH_SURFACE_WRITE_3D, d); break;
            case NV097_SET_FLIP_MODULO: surface = NV_SET(surface, NV_PGRAPH_SURFACE_MODULO_3D, d); break;
            case NV097_FLIP_INCREMENT_WRITE: {
                const uint32_t modulo = NV_GET(surface, NV_PGRAPH_SURFACE_MODULO_3D);
                const uint32_t w = modulo ? (NV_GET(surface, NV_PGRAPH_SURFACE_WRITE_3D) + 1u) % modulo : 0u;
                surface = NV_SET(surface, NV_PGRAPH_SURFACE_WRITE_3D, w);
                break;
            }
            case NV097_NO_OPERATION:   // with a parameter: a software method trap
                if (d != 0u) trap(method, d, nv2a_merr::nv_nsource_notification());
                break;
            case NV097_SET_SURFACE_FORMAT: surf_fmt = d; break;
            case NV097_SET_COLOR_MASK: color_mask = d; break;
            case NV097_SET_DEPTH_TEST_ENABLE: depth_test = d; break;
            case NV097_SET_STENCIL_TEST_ENABLE: stencil_test = d; break;
            case NV097_SET_BEGIN_END:   // (a BEGIN while one is open: ignored)
                costed = true;
                if (d != 0u && begin_end == 0u) comb_check();
                if (d == 0u || begin_end == 0u) begin_end = d;
                break;
            case NV097_SET_COMBINER_CONTROL: comb_ctl = d; break;
            case NV097_DRAW_ARRAYS:
                if (comb_invalid) trap(method, d, nv2a_merr::nv_nsource_state_invalid());
                else value_ok(method, d);
                break;
            case NV097_CLEAR_SURFACE:
                costed = true;
                if (const uint32_t ns = nv2a_merr::nv_clear_format_error(surf_fmt, d)) trap(method, d, ns);
                break;
            case NV097_CLEAR_REPORT_VALUE:
            case NV097_GET_REPORT:
                uncovered = true;
                value_ok(method, d);
                break;
            case NV097_SET_SEMAPHORE_OFFSET: if (value_ok(method, d)) sem_offset = d; break;
            case NV097_SET_CONTEXT_DMA_SEMAPHORE: if (value_ok(method, d)) sem_ctx = d; break;
            case NV097_BACK_END_WRITE_SEMAPHORE_RELEASE:
                if (value_ok(method, d) && sem_ctx != 0u)
                    sem_writes.push_back(SemWrite{(dma_base(e, sem_ctx) + sem_offset) & e.ram_mask & ~3u, d});
                break;
            case NV097_SET_ZPASS_PIXEL_COUNT_ENABLE: if (value_ok(method, d)) zpass_en = d; break;
            case NV097_SET_ZSTENCIL_CLEAR_VALUE: if (value_ok(method, d)) mirrors[0] = d; break;
            case NV097_SET_COLOR_CLEAR_VALUE: if (value_ok(method, d)) mirrors[1] = d; break;
            case NV097_SET_CLEAR_RECT_HORIZONTAL: if (value_ok(method, d)) mirrors[2] = d; break;
            case NV097_SET_CLEAR_RECT_VERTICAL: if (value_ok(method, d)) mirrors[3] = d; break;
            case NV097_SET_TEXTURE_PALETTE: if (value_ok(method, d)) mirrors[4] = d; break;
            case NV097_SET_OCCLUDE_ZSTENCIL_EN: if (value_ok(method, d)) mirrors[5] = d; break;
            case NV097_SET_SMOOTHING_CONTROL: if (value_ok(method, d)) mirrors[6] = d; break;
            default:
                if (method - NV097_SET_COMBINER_ALPHA_OCW < 32u) comb_ocw[8 + (method - NV097_SET_COMBINER_ALPHA_OCW) / 4u] = d;
                else if (method - NV097_SET_COMBINER_COLOR_OCW < 32u) comb_ocw[(method - NV097_SET_COMBINER_COLOR_OCW) / 4u] = d;
                value_ok(method, d);
                break;
            }
        }
        return stall != 0u ? stall : (pc == 0u && get == e.put && qcount == 0u) ? uint32_t(IDLE) : uint32_t(MORE);
    }

    void note_reads(const Env& e, uint32_t method, uint32_t d) {
        reads->method(method, d, [&](uint32_t handle) { return dma_base(e, handle); });
    }
    // The RAM base of a DMA object (pushbuf_parse.glsl dma_handle_base).
    static uint32_t dma_base(const Env& e, uint32_t handle) {
        const uint32_t inst = ramht_lookup(e, handle);
        const uint32_t o = inst != 0xFFFFFFFFu ? inst : NV_GET(handle, NV_RAMHT_INSTANCE) << 4;
        const uint32_t flags = pramin_read(e, o), frame = pramin_read(e, o + 8u);
        return ((frame & NV_DMA_ADDRESS) | NV_GET(flags, NV_DMA_ADJUST)) & e.ram_mask;
    }

    // The parser's instance memory and RAMHT reads (pushbuf_parse.glsl
    // pramin_read, ramht_lookup).
    static uint32_t pramin_read(const Env& e, uint32_t off) {
        const uint32_t b = e.pramin_base;
        const uint32_t a = (b & 1u) ? (b & ~1u) - (off & ~63u) - 64u + (off & 60u) : b + off;
        uint32_t v;
        memcpy(&v, e.ram + ((a & e.ram_mask) & ~3u), 4);
        return v;
    }
    static uint32_t ramht_lookup(const Env& e, uint32_t handle) {
        return nv2a_ramht::lookup(e.ramht, handle, [&](uint32_t o) { return pramin_read(e, o); });
    }
};

} // namespace systems::xbox
