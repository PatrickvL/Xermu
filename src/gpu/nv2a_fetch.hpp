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
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <vector>

namespace xbox {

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

// The stall scanner (see above).  Its state is the parser's pusher state
// (PfifoControlBlock: dma_get, partial method, subroutine, subchannel
// classes, NV_PGRAPH_SURFACE, CACHE1); run() is one render() of the CPU
// parser for the stops: it ends where the parser's render loop ends.
struct Nv2aStallScanner {
    static constexpr uint32_t CACHE1_DEPTH = 128;   // PfifoControlBlock::CACHE1_DEPTH
    enum Status : uint32_t { IDLE = 0, MORE = 1, TRAP = 2, FLIP = 3, FAULT = 4 };   // PfifoControlBlock::status

    uint32_t get = 0, pm = 0, pc = 0, subr = 0, surface = 0;
    uint32_t cls[8] = {};
    struct Entry { uint32_t mw, d; };   // method | subchannel << 13, data
    Entry q[CACHE1_DEPTH] = {};
    uint32_t qhead = 0, qcount = 0;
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
                    if ((hdr & 3u) == 2u) {                                               // CALL
                        if ((subr & 1u) != 0u) { get -= 4u; if (stall != TRAP) stall = FAULT; break; }   // (CALL_SUBR_ACTIVE)
                        subr = (get & 0x1FFFFFFCu) | 1u; get = hdr & 0xFFFFFFFCu;
                        continue;
                    }
                    if (hdr == 0x00020000u) {                                             // RETURN
                        if ((subr & 1u) == 0u) { get -= 4u; if (stall != TRAP) stall = FAULT; break; }               // (RET_SUBR_INACTIVE)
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
                    continue;
                }
            }
            // The methods that change where the pusher stops.
            if (method == 0x0000u) {   // SET_OBJECT: the class bound to the subchannel
                const uint32_t inst = ramht_lookup(e, d);
                cls[subch] = inst != 0xFFFFFFFFu ? (pramin_read(e, inst) & 0xFFu) : 0u;
                continue;
            }
            if (!kelvin) continue;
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
            default: break;
            }
        }
        return stall != 0u ? stall : (pc == 0u && get == e.put && qcount == 0u) ? uint32_t(IDLE) : uint32_t(MORE);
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

} // namespace xbox
