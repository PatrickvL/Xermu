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
//   - at a flip stall: it stops in front of FLIP_STALL (GET stays there), as
//     the parser does; filling there is a flag, off by default
//     (Nv2aStallScanner::flip_fill, XERMU_FETCH_FLIP_FILL=1), until hardware
//     says otherwise (design H4);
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
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <vector>

// The method errors (shaders/nv2a_method_error.glsl).
namespace nv2a_merr {
using uint = uint32_t;
#define NV2A_MERR_FN inline
#include "shaders/nv2a_method_error.glsl"
#undef NV2A_MERR_FN
}  // namespace nv2a_merr

namespace systems::inline microsoft::xbox {

// Push buffer dwords as the fetcher read them, by GET offset (from the push
// buffer DMA object's base).  The parser's push buffer reads come from here
// (Nv2aCpuPusher::fetch); a read outside what was fetched (the parser's
// one-dword read-ahead past the end) falls back to RAM.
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
    bool in_draw = false, idx_any = false;
    uint32_t idx_min = 0, idx_max = 0;
    // This walk's output.  Vertex ranges: one span per attribute, extended
    // while the next range lies within MERGE bytes of it (else the span is
    // emitted first).  Textures: the stage parameters, a repeat of a stage's
    // last one skipped.  Surfaces: RAM ranges.
    static constexpr uint64_t MERGE = 64 * 1024;
    struct Range { uint32_t lo, hi; };
    std::vector<Range> vertex, surfaces;
    struct Tex { uint32_t fmt, off, ctl1, pal, rect; };
    std::vector<Tex> textures;
    uint64_t span_lo[16] = {}, span_hi[16] = {};
    bool span_valid[16] = {};
    Tex last_tex[4] = {};
    bool last_tex_valid[4] = {};
    uint32_t ram_mask = 0;

    void init(const uint32_t* pg) {   // pg: the parser's method registers (dword per method)
        for (uint32_t i = 0; i < 16; ++i) { attr_off[i] = pg[(0x1720 + 4 * i) / 4]; attr_fmt[i] = pg[(0x1760 + 4 * i) / 4]; }
        for (uint32_t t = 0; t < 4; ++t) {
            const uint32_t m = 0x1B00 + 64 * t;
            tex_off[t] = pg[m / 4]; tex_fmt[t] = pg[(m + 4) / 4]; tex_ctl0[t] = pg[(m + 0xC) / 4];
            tex_ctl1[t] = pg[(m + 0x10) / 4]; tex_rect[t] = pg[(m + 0x1C) / 4]; tex_pal[t] = pg[(m + 0x20) / 4];
        }
        dma_color = pg[0x194 / 4]; dma_zeta = pg[0x198 / 4];
        clip_h = pg[0x200 / 4]; clip_v = pg[0x204 / 4]; surf_fmt = pg[0x208 / 4]; surf_pitch = pg[0x20C / 4];
        color_off = pg[0x210 / 4]; zeta_off = pg[0x214 / 4];
        color_mask = pg[0x358 / 4]; depth_test = pg[0x30C / 4]; stencil_test = pg[0x32C / 4];
        in_draw = false; idx_any = false;
    }
    void begin_walk(uint32_t mask) {
        ram_mask = mask;
        vertex.clear(); surfaces.clear(); textures.clear();
        for (bool& v : span_valid) v = false;
        for (bool& v : last_tex_valid) v = false;
    }
    void end_walk() {
        for (uint32_t i = 0; i < 16; ++i)
            if (span_valid[i]) { vertex.push_back(Range{uint32_t(span_lo[i]), uint32_t(span_hi[i])}); span_valid[i] = false; }
    }
    // Vertices [first, last] of every array the draw fetches.
    void vertices(uint32_t first, uint32_t last) {
        for (uint32_t i = 0; i < 16; ++i) {
            const uint32_t fmt = attr_fmt[i], comps = (fmt >> 4) & 0xFu;
            if (!comps) continue;
            const uint32_t type = fmt & 0xFu;
            const uint32_t bytes = type == 0u || type == 4u || type == 6u ? 4u : type == 1u || type == 5u ? comps * 2u : comps * 4u;
            const uint32_t stride = fmt >> 8;
            const uint64_t base = attr_off[i] & 0x0FFFFFFFu;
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
        for (uint32_t t = 0; t < 4; ++t) {
            if (!(tex_ctl0[t] & 0x40000000u)) continue;
            const Tex x{tex_fmt[t], tex_off[t], tex_ctl1[t], tex_pal[t], tex_rect[t]};
            if (last_tex_valid[t] && std::memcmp(&x, &last_tex[t], sizeof x) == 0) continue;
            last_tex[t] = x; last_tex_valid[t] = true;
            textures.push_back(x);
        }
        surfaces_used(dma_base, (color_mask & 0x01010101u) != 0u, depth_test != 0u || stencil_test != 0u);
    }
    // The surfaces a draw or clear loads and stores: every byte of rows
    // [0, y1) and columns [0, x1) at 4 bytes per pixel, or the whole
    // swizzled surface (an upper bound, as the renderer's hz_mark_batch).
    // Only those the batch's store may write, as the renderer watches them
    // (watch_draw_reads): the colour surface with a colour mask or clear, or
    // in A8R8G8B8 (batch_may_write_color); the zeta surface with a depth or
    // stencil test or a zeta clear (the parser's batch_uses_zeta).
    template <class DmaBase> void surfaces_used(DmaBase&& dma_base, bool color, bool zeta) {
        const uint32_t x1 = (clip_h & 0xFFFFu) + (clip_h >> 16), y1 = (clip_v & 0xFFFFu) + (clip_v >> 16);
        auto add = [&](uint32_t base, uint32_t pitch) {
            uint64_t bytes;
            if (((surf_fmt >> 8) & 0xFu) == 2u)
                bytes = 4ull << std::min(((surf_fmt >> 16) & 0xFFu) + ((surf_fmt >> 24) & 0xFFu), 40u);
            else
                bytes = (y1 ? uint64_t(y1 - 1) * pitch : 0) + uint64_t(x1) * 4;
            const uint32_t lo = base & ram_mask;
            const uint64_t hi = std::min<uint64_t>(uint64_t(lo) + bytes, uint64_t(ram_mask) + 1);
            if (hi <= lo) return;
            for (const Range& r : surfaces) if (r.lo == lo && r.hi == hi) return;
            surfaces.push_back(Range{lo, uint32_t(hi)});
        };
        if ((surf_fmt & 0xFu) && dma_color && (color || (surf_fmt & 0xFu) == 8u))
            add(dma_base(dma_color) + color_off, surf_pitch & 0xFFFFu);
        const uint32_t zk = (surf_fmt >> 4) & 0xFu;
        if (dma_zeta && zeta && (zk == 1u || zk == 2u)) add(dma_base(dma_zeta) + zeta_off, surf_pitch >> 16);
    }
    template <class DmaBase> void method(uint32_t m, uint32_t d, DmaBase&& dma_base) {
        if (m >= 0x1720u && m < 0x1760u) { attr_off[(m - 0x1720u) / 4] = d; return; }
        if (m >= 0x1760u && m < 0x17A0u) { attr_fmt[(m - 0x1760u) / 4] = d; return; }
        if (m >= 0x1B00u && m < 0x1C00u) {
            const uint32_t t = (m - 0x1B00u) / 64, r = (m - 0x1B00u) % 64;
            switch (r) {
            case 0x00: tex_off[t] = d; break;
            case 0x04: tex_fmt[t] = d; break;
            case 0x0C: tex_ctl0[t] = d; break;
            case 0x10: tex_ctl1[t] = d; break;
            case 0x1C: tex_rect[t] = d; break;
            case 0x20: tex_pal[t] = d; break;
            default: break;
            }
            return;
        }
        switch (m) {
        case 0x0194: dma_color = d; break;
        case 0x0198: dma_zeta = d; break;
        case 0x0200: clip_h = d; break;
        case 0x0204: clip_v = d; break;
        case 0x0208: surf_fmt = d; break;
        case 0x020C: surf_pitch = d; break;
        case 0x0210: color_off = d; break;
        case 0x0214: zeta_off = d; break;
        case 0x030C: depth_test = d; break;
        case 0x032C: stencil_test = d; break;
        case 0x0358: color_mask = d; break;
        case 0x1D94: surfaces_used(dma_base, (d & 0xF0u) != 0u, (d & 0x03u) != 0u); break;   // CLEAR_SURFACE
        case 0x17FC:                                    // SET_BEGIN_END
            if (d != 0u) { in_draw = true; idx_any = false; draw_starts(dma_base); break; }
            if (idx_any) vertices(idx_min, idx_max);
            in_draw = false; idx_any = false;
            break;
        case 0x1800: {   // ARRAY_ELEMENT16: two indices
            const uint32_t a = d & 0xFFFFu, b = d >> 16;
            const uint32_t lo = std::min(a, b), hi = std::max(a, b);
            idx_min = idx_any ? std::min(idx_min, lo) : lo;
            idx_max = idx_any ? std::max(idx_max, hi) : hi;
            idx_any = true;
            break;
        }
        case 0x1808:     // ARRAY_ELEMENT32
            idx_min = idx_any ? std::min(idx_min, d) : d;
            idx_max = idx_any ? std::max(idx_max, d) : d;
            idx_any = true;
            break;
        case 0x1810: {   // DRAW_ARRAYS: start [23:0], count - 1 [31:24]
            const uint32_t start = d & 0xFFFFFFu, count = (d >> 24) + 1u;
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
    uint32_t cls[8] = {};
    // The 2D state a blit's format exception depends on (the parser's
    // CTL_2D S2D_FORMAT and BLT_OP), followed from power-on like the
    // parser's (not resynced: neither changes outside these methods).
    uint32_t fmt2d = 0, op2d = 0;
    struct Entry { uint32_t mw, d; };   // method | subchannel << 13, data
    Entry q[CACHE1_DEPTH] = {};
    uint32_t qhead = 0, qcount = 0;
    // (Set: the walk notes the RAM the methods it passes will read.)
    Nv2aKickReads* reads = nullptr;
    // Fill CACHE1 at a flip stall as at a trap (off: stop in front of it).
    bool flip_fill = false;
    static bool flip_fill_from_env() {
        const char* e = std::getenv("XERMU_FETCH_FLIP_FILL");
        return e && e[0] == '1';
    }

    // What one run reads: guest RAM (`ram_mask` + 1 bytes, a power of two),
    // the push buffer base (RAM offset), PUT, the DMA limit, PFIFO_RAMHT and
    // the instance memory base as the parser takes it (Nv2aState::
    // pramin_gpu_base: bit 0 = the hardware's top-down layout).
    struct Env {
        const uint8_t* ram = nullptr;
        uint32_t ram_mask = 0, base = 0, put = 0, dma_limit = 0xFFFFFFFFu, ramht = 0, pramin_base = 0;
    };

    // NV_PGRAPH_SURFACE: READ_3D advanced (the guest's INCREMENT).
    static uint32_t increment_read(uint32_t s) {
        const uint32_t modulo = (s >> 8) & 7u;
        const uint32_t read = modulo ? ((s & 7u) + 1u) % modulo : 0u;
        return (s & ~7u) | read;
    }
    static bool flip_stalled(uint32_t s) { return (s & 7u) == ((s >> 4) & 7u); }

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
        uint32_t stall = trap_fill ? uint32_t(TRAP) : 0u;
        uint64_t walked = 0;
        for (;;) {
            if (++walked > max_dwords) return MORE;
            uint32_t method, subch, d;
            const bool queued = !prefetch && qcount != 0;
            if (queued) {
                const Entry& en = q[qhead];
                method = en.mw & 0x1FFCu;
                subch = (en.mw >> 13) & 7u;
                d = en.d;
            } else {
                if (prefetch && qcount == CACHE1_DEPTH) break;
                if (get > e.dma_limit) { if (stall != TRAP) stall = FAULT; break; }   // (a trap stays the stop)
                if (pc == 0u) {
                    if (get == e.put) break;
                    const uint32_t hdr = pb(get);
                    get += 4u;
                    if (hdr == 0u) continue;                                              // NOP
                    if ((hdr & 0xE0000003u) == 0x20000000u) { get = hdr & 0x1FFFFFFCu; continue; }  // OLD_JUMP
                    if ((hdr & 3u) == 1u) { get = hdr & 0xFFFFFFFCu; continue; }               // JUMP
                    // The subroutine errors (hardware, nxdk_low_level_nv2a_tests,
                    // one record-only run each): a CALL while one is active
                    // (CALL_SUBR_ACTIVE) stores its return address in
                    // DMA_SUBROUTINE but does not jump, GET stays past it; a
                    // RETURN without one (RET_SUBR_INACTIVE) leaves DMA_SUBROUTINE
                    // and moves GET one more word on.
                    if ((hdr & 3u) == 2u) {                                               // CALL
                        const bool in_call = (subr & 1u) != 0u;
                        subr = (get & 0x1FFFFFFCu) | 1u;
                        if (in_call) { if (stall != TRAP) stall = FAULT; break; }          // (CALL_SUBR_ACTIVE)
                        get = hdr & 0xFFFFFFFCu;
                        continue;
                    }
                    if (hdr == 0x00020000u) {                                             // RETURN
                        if ((subr & 1u) == 0u) { get += 4u; if (stall != TRAP) stall = FAULT; break; }               // (RET_SUBR_INACTIVE)
                        get = subr & 0x1FFFFFFCu; subr = 0u;
                        continue;
                    }
                    const uint32_t masked = hdr & 0xE0030003u;
                    if (masked != 0u && masked != 0x40000000u) { get -= 4u; if (stall != TRAP) stall = FAULT; break; }   // (INVALID_CMD)
                    pm = hdr;
                    pc = (hdr >> 18) & 0x7FFu;
                    continue;
                }
                method = pm & 0x1FFCu;
                subch = (pm >> 13) & 7u;
                d = pb(get);
            }
            const bool kelvin = cls[subch] == 0u || cls[subch] == 0x97u;
            if (!prefetch && kelvin && method == 0x0130u && flip_stalled(surface)) {   // FLIP_STALL waits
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
                if ((pm & 0x40000000u) == 0u) pm = (pm & ~0x1FFCu) | ((method + 4u) & 0x1FFCu);   // increasing
                if (prefetch) {
                    q[(qhead + qcount) % CACHE1_DEPTH] = Entry{method | (subch << 13), d};
                    ++qcount;
                    // (Behind a trap: run as soon as it is released; their
                    // RAM is noted now too, and again when they run.)
                    if (reads && kelvin && method != 0x0000u) note_reads(e, method, d);
                    continue;
                }
            }
            // The methods that change where the pusher stops.
            if (method == 0x0000u) {   // SET_OBJECT: the class bound to the subchannel
                const uint32_t inst = ramht_lookup(e, d);
                cls[subch] = inst != 0xFFFFFFFFu ? (pramin_read(e, inst) & 0xFFu) : 0u;
                continue;
            }
            if (!kelvin) {
                const uint32_t c = cls[subch];
                if ((c == 0x42u || c == 0x62u) && method == 0x0300u) fmt2d = d & 0xFFu;
                else if (c == 0x9Fu && method == 0x02FCu) op2d = d;
                else if (c == 0x9Fu && method == 0x0308u && nv2a_merr::nv_blit_format_error(op2d, fmt2d)) {
                    stall = TRAP; prefetch = true;   // a method error (nv2a_method_error.glsl)
                }
                continue;
            }
            if (reads) note_reads(e, method, d);
            switch (method) {
            case 0x0120u: surface = (surface & ~0x7u) | (d & 7u); break;            // SET_FLIP_READ
            case 0x0124u: surface = (surface & ~0x70u) | ((d & 7u) << 4); break;    // SET_FLIP_WRITE
            case 0x0128u: surface = (surface & ~0x700u) | ((d & 7u) << 8); break;   // SET_FLIP_MODULO
            case 0x012Cu: {                                                         // FLIP_INCREMENT_WRITE
                const uint32_t modulo = (surface >> 8) & 7u;
                const uint32_t w = modulo ? (((surface >> 4) & 7u) + 1u) % modulo : 0u;
                surface = (surface & ~0x70u) | (w << 4);
                break;
            }
            case 0x0100u:   // NO_OPERATION with a parameter: a software method trap
                if (d != 0u) { stall = TRAP; prefetch = true; }
                break;
            default:
                if (nv2a_merr::nv_method_value_error(method, d)) { stall = TRAP; prefetch = true; }
                break;
            }
        }
        return stall != 0u ? stall : (pc == 0u && get == e.put && qcount == 0u) ? uint32_t(IDLE) : uint32_t(MORE);
    }

    void note_reads(const Env& e, uint32_t method, uint32_t d) {
        reads->method(method, d, [&](uint32_t handle) {
            const uint32_t inst = ramht_lookup(e, handle);
            const uint32_t o = inst != 0xFFFFFFFFu ? inst : (handle & 0xFFFFu) << 4;
            const uint32_t flags = pramin_read(e, o), frame = pramin_read(e, o + 8u);
            return ((frame & 0xFFFFF000u) | ((flags >> 20) & 0xFFFu)) & e.ram_mask;
        });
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
