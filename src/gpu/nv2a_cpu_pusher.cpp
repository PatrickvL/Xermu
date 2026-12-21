// ---------------------------------------------------------------------------
// nv2a_cpu_pusher.cpp — the NV2A PFIFO DMA pusher + PGRAPH method processing
// on the CPU ("CPU pusher").
//
// The parser itself is src/gpu/shaders/pushbuf_parse.glsl, the GPU parser's
// source (with the parts of nv2a_common.glsl, nv2a_vsh.glsl and
// nv2a_fetch.glsl it includes), compiled here as C++: the body of struct
// Parser below, with NV2A_CPP defined and PARSE_LANES = 1.  One dispatch()
// writes exactly the state buffer and RAM dwords one vkCmdDispatch of the
// shader with PARSE_LANES = 1 writes.  This file is the prelude that makes
// that source C++: GLSL's types and built-in functions (with GLSL's
// semantics where C++'s differ), the shader's resources and the macros
// nv2a_common.glsl documents.
//
// Mapping of the shader's resources:
//   - gpu.data[] / gpu4.data4[]: the state buffer.  Reads come from a host
//                 copy (Nv2aCpuPusher::shadow: mapped GPU memory can be
//                 uncached for CPU reads), writes go to the copy and to the
//                 state buffer.
//   - ram.d[]:    guest RAM (an out-of-range index stays inside it).
//   - shared variables: members of Parser, a fresh object per dispatch (as
//                 are the shader's other globals, with their initial values).
//   - barriers:   nothing to order with one lane.
//   - s_draw_copy[]: its set-up loop (the same every dispatch) is a copy
//                 of a table built once per process.
// ---------------------------------------------------------------------------
#include "nv2a_cpu_pusher.hpp"
#include "nv2a_fetch.hpp"
#include "nv2a_glsl_cpp.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include "cpu/log.hpp"
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif

// The parser's source is GLSL: [[dont_unroll]] / [[unroll]]
// (GL_EXT_control_flow_attributes) are statement attributes C++ compilers
// do not know (ignored), and GLSL's implicit conversions, unused lane
// parameters and switch fall-through are not C++ style.
#if defined(__clang__)
#pragma clang diagnostic ignored "-Wunknown-attributes"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wunused-but-set-variable"
#pragma clang diagnostic ignored "-Wsign-compare"
#pragma clang diagnostic ignored "-Wimplicit-fallthrough"
#pragma clang diagnostic ignored "-Wunused-function"
#elif defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wattributes"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wunused-function"
#elif defined(_MSC_VER)
#pragma warning(disable : 5030)    // attribute is not recognized
#pragma warning(disable : 5222)    // unscoped attribute names are reserved
#pragma warning(disable : 4244)    // GLSL's implicit int / float conversions
#pragma warning(disable : 4146)    // unary minus on unsigned (GLSL defines it)
#endif

namespace systems::inline microsoft::xbox {
namespace {

using namespace glsl;   // (GLSL's types and built-ins: nv2a_glsl_cpp.hpp)

// ===================== Profile (XERMU_PUSHER_PROFILE=1) ====================
// Where the CPU pusher's time goes, by category (exclusive: a nested zone's
// time is its own), and the dwords it reads by kind.  TSC cycles, converted
// with the dispatches' steady-clock time.  Off: one predictable branch per
// zone.  (PROF_* in the parser's source.)
enum ProfCat : int { PC_WALK, PC_DECODE, PC_SIDE, PC_PAYLOAD, PC_SNAPSHOT, PC_CARRY, PC_2D, PC_SETUP, PC_ATTR, PC_N };
enum ProfDw : int { PD_HEADER, PD_STATE, PD_PAYLOAD, PD_SIDE, PD_N };
struct Prof {
    bool on = [] { const char* e = std::getenv("XERMU_PUSHER_PROFILE"); return e && *e == '1'; }();
    uint64_t cyc[PC_N] = {}, dw[PD_N] = {}, draws = 0, dispatches = 0, prog_runs = 0, carry_resolves = 0;
    uint64_t reused = 0;                               // draws that copied the previous draw's records
    uint64_t vreg_versions = 0, vconst_versions = 0;   // vertex state versions copied
    double ns = 0;
    int cur = PC_SETUP;
    uint64_t t0 = 0;
    std::chrono::steady_clock::time_point last_print = std::chrono::steady_clock::now();
};
Prof g_prof;
inline uint64_t prof_tsc() {
#if defined(_MSC_VER) || defined(__x86_64__) || defined(__i386__)
    return __rdtsc();
#else
    return uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}
struct Zone {
    int prev = -1;
    explicit Zone(int cat) {
        if (!g_prof.on) return;
        uint64_t t = prof_tsc();
        g_prof.cyc[g_prof.cur] += t - g_prof.t0;
        prev = g_prof.cur; g_prof.cur = cat; g_prof.t0 = t;
    }
    ~Zone() {
        if (prev < 0) return;
        uint64_t t = prof_tsc();
        g_prof.cyc[g_prof.cur] += t - g_prof.t0;
        g_prof.cur = prev; g_prof.t0 = t;
    }
};
void prof_print() {
    static const char* cn[PC_N] = { "walk", "decode", "side", "payload", "snapshot", "carry", "2d", "setup", "attr-carry" };
    static const char* dn[PD_N] = { "header", "state", "payload", "side" };
    uint64_t tot = 0;
    for (uint64_t c : g_prof.cyc) tot += c;
    if (!tot) return;
    char line[640];
    int n = std::snprintf(line, sizeof line, "[cpu-pusher-profile] %.1f ms in %llu dispatches, %llu draws (%llu copied the draw before):",
                          g_prof.ns * 1e-6, (unsigned long long)g_prof.dispatches, (unsigned long long)g_prof.draws,
                          (unsigned long long)g_prof.reused);
    for (int i = 0; i < PC_N && n < int(sizeof line); ++i)
        n += std::snprintf(line + n, sizeof line - n, " %s %.1f", cn[i], g_prof.ns * 1e-6 * double(g_prof.cyc[i]) / double(tot));
    n += std::snprintf(line + n, sizeof line - n, " | vertex state versions: registers %llu, constants %llu",
                       (unsigned long long)g_prof.vreg_versions, (unsigned long long)g_prof.vconst_versions);
    n += std::snprintf(line + n, sizeof line - n, " | program runs %llu in %llu carry resolves | dwords",
                       (unsigned long long)g_prof.prog_runs, (unsigned long long)g_prof.carry_resolves);
    for (int i = 0; i < PD_N && n < int(sizeof line); ++i)
        n += std::snprintf(line + n, sizeof line - n, " %s %llu", dn[i], (unsigned long long)g_prof.dw[i]);
    xlog::print(xlog::Level::info, "%s\n", line);
}

// ===================== The source's macros (see nv2a_common.glsl) ==========

#define NV2A_CPP
#define CONST static constexpr
#define INOUT(T) T&
#define CONST_ARRAY(T, name, n) static constexpr T name[n] = {
#define CONST_ARRAY_END }
#define XYZ(v) xyz_(v)
#define XY(v) xy_(v)
#define ZW(v) zw_(v)
#define YYYY(v) yyyy_(v)
#define ZYXW(v) zyxw_(v)
#define SET_XY(v, e) set_xy_(v, e)
#define PROF_ZONE(category) Zone zone_(category)
#define PROF_COUNT(expr) do { if (g_prof.on) g_prof.expr; } while (0)
#define PROF_METHOD(kelvin, method)                                                                  \
    const int prof_kind_ = prof_kind(kelvin, method);                                               \
    if (g_prof.on) g_prof.dw[prof_kind_ == PC_SIDE ? PD_SIDE : prof_kind_ == PC_PAYLOAD ? PD_PAYLOAD : PD_STATE]++; \
    Zone zone_(prof_kind_)
#define shared
// The lag model's hooks (Nv2aCpuPusher::fetch, fence_log): the source's push
// buffer reads and fence writes (see pushbuf_parse.glsl, where the GPU build
// defines them as plain RAM accesses).
#define PB_FETCH32(b, g) pb_fetch32_(b, g)
#define fence_write32(a, v) fence_write32_(a, v)
#define PARSE_LANES 1u
#define gl_LocalInvocationIndex 0u

// ===================== The invocation ======================================

struct Parser {
    // ---- The shader's resources ----
    // A state buffer dword: reads from the host copy, writes to both (and,
    // with state slots, marks the dword's block in Nv2aCpuPusher::written).
    static void mark(uint64_t* w, size_t i) {
        if (w) w[i >> (Nv2aCpuPusher::BLOCK_SHIFT + 6)] |= 1ull << ((i >> Nv2aCpuPusher::BLOCK_SHIFT) & 63u);
    }
    struct Ref {
        uint* s; ptrdiff_t delta; uint64_t* w; size_t i;
        operator uint() const { return *s; }
        Ref& operator=(uint v) { *s = v; s[delta] = v; mark(w, i); return *this; }
        Ref& operator=(const Ref& o) { return *this = uint(o); }
        Ref& operator+=(uint v) { return *this = *s + v; }
        Ref& operator-=(uint v) { return *this = *s - v; }
        Ref& operator|=(uint v) { return *this = *s | v; }
        Ref& operator&=(uint v) { return *this = *s & v; }
        Ref& operator^=(uint v) { return *this = *s ^ v; }
    };
    struct Data {
        uint* s; ptrdiff_t delta; uint64_t* w;
        Ref operator[](uint i) const { return Ref{s + i, delta, w, i}; }
    };
    struct Gpu { Data data; } gpu;
    // The state buffer as uvec4s (dword offset / 4).
    struct Ref4 {
        uint* s; ptrdiff_t delta; uint64_t* w; size_t i;
        operator uvec4() const { return uvec4(s[0], s[1], s[2], s[3]); }
        Ref4& operator=(uvec4 v) {
            s[0] = v.x; s[1] = v.y; s[2] = v.z; s[3] = v.w;
            s[delta] = v.x; s[delta + 1] = v.y; s[delta + 2] = v.z; s[delta + 3] = v.w;
            mark(w, i);   // (16-byte aligned: one block)
            return *this;
        }
    };
    struct Data4 {
        uint* s; ptrdiff_t delta; uint64_t* w;
        Ref4 operator[](uint i) const { return Ref4{s + size_t(i) * 4u, delta, w, size_t(i) * 4u}; }
    };
    struct Gpu4 { Data4 data4; } gpu4;
    // RAM dwords (the index wraps at the RAM's size): reads from the RAM
    // the GPU passes see, writes also to the second image when there is
    // one (Nv2aCpuPusher::dispatch's ram_copy).  While GPU work queued
    // earlier still runs (Nv2aCpuPusher::hazard active), a read of a page
    // that work writes, or a write to a page it reads or writes, waits for
    // it first.
    using Hazard = Nv2aCpuPusher::RamHazard;
    static void hazard_drain(const Hazard* hz, bool write) {
        if (hz->drain) hz->drain(hz->user, write);
    }
    struct RamRef {
        uint* p; uint* q; const Hazard* hz; uint idx;
        operator uint() const {
            if (hz->active && ((hz->pages[idx >> 13] >> ((idx >> 10) & 7u)) & 1u) != 0u) hazard_drain(hz, false);
            return *p;
        }
        RamRef& operator=(uint v) {
            if (hz->active && ((hz->read_pages[idx >> 13] >> ((idx >> 10) & 7u)) & 1u) != 0u) hazard_drain(hz, true);
            *p = v; if (q) *q = v; return *this;
        }
        RamRef& operator=(const RamRef& o) { return *this = uint(o); }
    };
    struct RamData {
        uint* d; uint* copy; uint mask; const Hazard* hz;
        RamRef operator[](uint i) const {
            const uint k = i & mask;
            return RamRef{d + k, copy ? copy + k : nullptr, hz, k};
        }
    };
    struct Ram { RamData d; } ram;
    // A draw's records (state, extension, texture) hold the registers in
    // cpp_record_reg[] (by s_reg index) besides the fields emit_draw()
    // writes per draw.  While none of those registers changes, the next
    // draw of the same kind copies the previous draw's records instead of
    // building them: the same dwords with the same values.  cpp_reuse_at is
    // that draw's index (0: none); cpp_record_runs the dwords of the state
    // and extension records the registers fill, as {first dword, count}
    // runs (extension: | DRAW_COPY_EXT; ends at count 0).  Immediate draws,
    // whose record leaves a register out, take no part.
    const uint8_t* cpp_record_reg = nullptr;
    const uint16_t* cpp_record_runs = nullptr;
    // s_draw_copy[] as runs of consecutive destination and register dwords
    // (ends at n 0); DS_IMM_ATTR_MASK's dword is a run of its own.
    struct CopyRun { uint16_t to, src, n; };
    const CopyRun* cpp_copy_runs = nullptr;
    bool cpp_record_reuse = true;
    uint cpp_reuse_at = 0u, cpp_reuse_kind = 0u, cpp_reused = 0u;
    void cpp_copy_down(uint dst, uint n, uint back) {   // n dwords at dst from those `back` before (n <= a block)
        uint* d = gpu.data.s + dst;
        std::memcpy(d, d - back, n * 4u);
        std::memcpy(d + gpu.data.delta, d - back, n * 4u);
        mark(gpu.data.w, dst); mark(gpu.data.w, dst + n - 1u);
    }
    // A queued copy4(): n4 quads of the register file at quad src4 to the
    // state buffer at quad dst4.
    void cpp_copy4(uint dst4, uint src4, uint n4) {
        uint* d = gpu.data.s + size_t(dst4) * 4u;
        std::memcpy(d, s_reg + size_t(src4) * 4u, size_t(n4) * 16u);
        std::memcpy(d + gpu.data.delta, s_reg + size_t(src4) * 4u, size_t(n4) * 16u);
        for (uint i = 0u; i < n4; i++) mark(gpu.data.w, size_t(dst4 + i) * 4u);
    }
    // A draw's queued copy: the registers of s_draw_copy[] into its state
    // (st) and extension (ex) records.  (An immediate draw's DS_IMM_ATTR_MASK
    // dword is emit_draw()'s; its block is written either way.)
    void cpp_draw_copy(uint st, uint ex, bool immediate) {
        uint* const d = gpu.data.s;
        const ptrdiff_t delta = gpu.data.delta;
        for (const CopyRun* c = cpp_copy_runs; c->n != 0u; ++c) {
            if (c->to == DS_IMM_ATTR_MASK && immediate) continue;
            uint* const dst = d + ((c->to & DRAW_COPY_EXT) != 0u ? ex + (c->to & ~DRAW_COPY_EXT) : st + c->to);
            std::memcpy(dst, s_reg + c->src, size_t(c->n) * 4u);
            std::memcpy(dst + delta, dst, size_t(c->n) * 4u);
        }
        for (const uint16_t* r = cpp_record_runs; r[1] != 0u; r += 2) {
            const uint dst = (r[0] & DRAW_COPY_EXT) != 0u ? ex + (r[0] & ~DRAW_COPY_EXT) : st + r[0];
            mark(gpu.data.w, dst); mark(gpu.data.w, dst + r[1] - 1u);
        }
    }
    bool cpp_reuse_records(uint draw, uint kind) {
        const bool reuse = draw != 0u && cpp_reuse_at == draw && cpp_reuse_kind == kind && s_copy_draw == COPY_NONE;
        cpp_reuse_at = cpp_record_reuse && kind != 3u ? draw + 1u : 0u;
        cpp_reuse_kind = kind;
        if (!reuse) return false;
        cpp_reused++;
        PROF_COUNT(reused++);
        const uint st = DRAW_STATE_DW + draw * DRAW_STATE_DWORDS, ex = DRAW_EXT_DW + draw * DRAW_EXT_DWORDS;
        for (const uint16_t* r = cpp_record_runs; r[1] != 0u; r += 2) {
            if ((r[0] & DRAW_COPY_EXT) != 0u) cpp_copy_down(ex + (r[0] & ~DRAW_COPY_EXT), r[1], DRAW_EXT_DWORDS);
            else cpp_copy_down(st + r[0], r[1], DRAW_STATE_DWORDS);
        }
        if ((gpu.data[CTL_OPT_OFF] & 1u) == 0u) {
            const uint stages = pg_read(NV097_SET_SHADER_STAGE_PROGRAM);
            for (uint t = 0u; t < NV097_TEXTURE_STAGES; t++) {
                if (((stages >> (t * 5u)) & 0x1Fu) == 0u) continue;
                const uint dst = TEXREC_DW + (draw * 4u + t) * TEXREC_DWORDS;
                cpp_copy_down(dst, TEXREC_LEVEL + ((gpu.data.s[dst - 4u * TEXREC_DWORDS] >> 8) & 0xFu), 4u * TEXREC_DWORDS);
            }
        }
        return true;
    }
    // A queued 2D copy or SRCCOPY blit a row at a time, where two_d_run()'s
    // pixel loop gives the same bytes: aligned pixels in rows that do not
    // wrap at the RAM's end (the caller: no overlap, no tile limit).
    // and_ / or_: the bits the format clears and sets in each pixel.  The
    // hazard waits are the pixel loop's, a page at a time.  False: not such
    // an operation, nothing done.
    bool cpp_row_copies = true;
    bool cpp_copy_rows(uint src, uint dst, uint sp, uint dp, uint w, uint h, uint tail, uint bpp, uint and_, uint or_) {
        const RamData& r = ram.d;
        const uint64_t size = (uint64_t(r.mask) + 1u) * 4u;
        const uint amask = uint(size - 1u), rows = h + (tail ? 1u : 0u);
        if (!cpp_row_copies || (bpp != 1u && bpp != 2u && bpp != 4u)) return false;
        for (uint y = 0; y < rows; ++y) {
            const uint n = (y < h ? w : tail) * bpp, sa = (src + y * sp) & amask, da = (dst + y * dp) & amask;
            if (((sa | da) & (bpp - 1u)) != 0u || uint64_t(sa) + n > size || uint64_t(da) + n > size) return false;
        }
        const auto wait = [&r](const uint8_t* pages, uint a, uint n, bool write) {
            for (uint pg = a >> 12; pg <= (a + n - 1u) >> 12; ++pg)
                if (r.hz->active && ((pages[pg >> 3] >> (pg & 7u)) & 1u) != 0u) hazard_drain(r.hz, write);
        };
        auto* ram8 = reinterpret_cast<uint8_t*>(r.d);
        auto* copy8 = reinterpret_cast<uint8_t*>(r.copy);
        for (uint y = 0; y < rows; ++y) {
            const uint n = (y < h ? w : tail) * bpp, sa = (src + y * sp) & amask, da = (dst + y * dp) & amask;
            if (!n) continue;
            if (r.hz->active) {
                wait(r.hz->pages, sa, n, false);
                if (bpp != 4u) wait(r.hz->pages, da, n, false);   // (a narrow pixel's dword is read first)
                wait(r.hz->read_pages, da, n, true);
            }
            if (and_ == 0xFFFFFFFFu && or_ == 0u) {
                std::memcpy(ram8 + da, ram8 + sa, n);
            } else {
                for (uint i = 0; i < n; i += bpp) {
                    uint v = 0;
                    std::memcpy(&v, ram8 + sa + i, bpp);
                    v = (v & and_) | or_;
                    std::memcpy(ram8 + da + i, &v, bpp);
                }
            }
            if (copy8) std::memcpy(copy8 + da, ram8 + da, n);
        }
        return true;
    }
    uint frame_id = 0u;   // (the push constant)
    // The evaluator's working set (pushbuf_parse.glsl EV_*): host memory
    // only, Nv2aCpuPusher::eval_scratch.
    uint* eval_mem = nullptr;
    // The lag model's hooks (Nv2aCpuPusher::fetch, fence_log, flip_fill).
    const Nv2aFetchSource* pb_src = nullptr;
    std::vector<Nv2aFenceWrite>* fence_log = nullptr;
    bool cpp_flip_fill = false;
    bool cpp_trap_fill = false;
    bool cpp_carry_busy = false;
    bool cpp_carry_resolve_all = false;
    // (Specialization constant 1 of the GPU build.)
    bool TEX_EXTENT_BY_FORMAT = true;
    // (Specialization constant 2 of the GPU build.)
    bool PROGRAM_SAME = true;
    uint pb_fetch32_(uint b, uint g) {
        uint32_t v;
        if (pb_src && pb_src->read(g, v)) return v;
        return ram_read32(b + g);
    }
    void fence_write32_(uint a, uint v, Nv2aFenceWrite::Kind kind = Nv2aFenceWrite::PLAIN) {
        if (!fence_log) { ram_write32(a, v); return; }
        const uint d = gpu.data[CTL_DRAW_COUNT], hi = gpu.data[CTL_PTIMER_HI], lo = gpu.data[CTL_PTIMER_LO];
        fence_log->push_back(Nv2aFenceWrite{a & ram_mask(), v, d < MAX_DRAWS ? d : uint(MAX_DRAWS), kind,
                                            uint64_t(hi) << 32 | lo});
    }
    void fence_write_time(uint a) {
        fence_write32_(a, gpu.data[CTL_PTIMER_LO] & NV_PLACE(NV_PTIMER_TIME_0_NSEC), Nv2aFenceWrite::TIME_LO);
        fence_write32_(a + 4u, gpu.data[CTL_PTIMER_HI], Nv2aFenceWrite::TIME_HI);
    }

    // GLSL's barriers and atomics: one lane.
    static void barrier() {}
    static void memoryBarrierShared() {}
    static void memoryBarrierBuffer() {}
    static uint atomicOr(uint& m, uint v) { uint o = m; m = o | v; return o; }
    static uint atomicAnd(uint& m, uint v) { uint o = m; m = o & v; return o; }
    static uint atomicAdd(uint& m, uint v) { uint o = m; m = o + v; return o; }
    static uint atomicOr(Ref m, uint v) { uint o = m; m = o | v; return o; }
    static uint atomicAnd(Ref m, uint v) { uint o = m; m = o & v; return o; }
    static uint atomicAdd(Ref m, uint v) { uint o = m; m = o + v; return o; }
    static uint atomicOr(RamRef m, uint v) { uint o = m; m = o | v; return o; }
    static uint atomicAnd(RamRef m, uint v) { uint o = m; m = o & v; return o; }
    static uint atomicAdd(RamRef m, uint v) { uint o = m; m = o + v; return o; }

    static const Hazard* no_hazard() { static const Hazard h; return &h; }
    Parser(uint* shadow, uint* state, uint8_t* ram_ptr, uint ram_bytes, uint8_t* ram_copy,
           uint64_t* written = nullptr, const Hazard* hz = nullptr)
        : gpu{{shadow, state - shadow, written}}, gpu4{{shadow, state - shadow, written}},
          ram{{reinterpret_cast<uint*>(ram_ptr), reinterpret_cast<uint*>(ram_copy), ram_bytes / 4u - 1u,
               hz ? hz : no_hazard()}} {}

    // ---- The per-dispatch tables, built once ----
    void cpp_draw_copy_init(uint lane);
    // A Kelvin method Xermu does not implement (it is stored and has no
    // effect): logged at warning level, once per method and run.
    static void cpp_note_unhandled(uint method);
    // A curve kind the evaluator leaves out (pushbuf_parse.glsl "The
    // evaluator"): logged at warning level, once per kind and run.
    static void cpp_note_curve_kind(uint kind) {
        static std::atomic<uint32_t> seen{0};
        const uint32_t bit = 1u << (kind & 31u);
        if (seen.fetch_or(bit, std::memory_order_relaxed) & bit) return;
        xlog::print(xlog::Level::warning, "[nv2a] evaluator: curve kind %u left out (logged once)\n", kind);
    }

    // The profile category of a general-path method (PROF_METHOD): side
    // effects the guest waits on, bulk payload (vertex data, program /
    // constant uploads), or state.
    static int prof_kind(bool kelvin, uint m) {
        if (m == NV_SET_REFERENCE || m == NV_NOTIFY) return PC_SIDE;
        if (!kelvin) return PC_DECODE;
        if (m == NV097_GET_REPORT || m == NV097_BACK_END_WRITE_SEMAPHORE_RELEASE || m == NV097_FLIP_STALL) return PC_SIDE;
        if ((m >= NV097_SET_TRANSFORM_PROGRAM && m < NV097_SET_TRANSFORM_CONSTANT_END) ||
            (m >= NV097_SET_VERTEX3F && m < NV097_SET_WEIGHT2F) || (m >= NV097_ARRAY_ELEMENT16 && m < NV097_SET_TEXTURE_OFFSET))
            return PC_PAYLOAD;
        return PC_DECODE;
    }

    // ---- The parser (pushbuf_parse.glsl) ----
#include "shaders/pushbuf_parse.glsl"
};
static_assert(Parser::EV_DWORDS <= Nv2aCpuPusher::EVAL_SCRATCH_DWORDS, "the evaluator's working set");

// The table of draw_copy_init(), computed by the source's own functions on
// first use.
struct ConstTables {
    uint draw_copy[Parser::DRAW_COPY_N + Parser::DRAW_COPY_TAIL];
    uint8_t record_reg[Parser::S_REGS];   // Parser::cpp_record_reg
    uint16_t record_runs[2u * (Parser::DRAW_COPY_N + Parser::DRAW_COPY_TAIL + 3u)];   // Parser::cpp_record_runs
    Parser::CopyRun copy_runs[Parser::DRAW_COPY_N + Parser::DRAW_COPY_TAIL + 1u];        // Parser::cpp_copy_runs
};
const ConstTables& const_tables(Parser& p) {
    static const ConstTables t = [&p] {
        ConstTables c = {};
        std::vector<bool> filled(Parser::DRAW_COPY_EXT + Parser::DRAW_EXT_DWORDS);
        for (uint f = 0u; f < Parser::DRAW_COPY_N + Parser::DRAW_COPY_TAIL; f++) {
            uvec2 e = f < Parser::DRAW_COPY_N
                ? p.draw_copy_entry(f)
                : uvec2(Parser::DRAW_COPY_TAIL_E[f - Parser::DRAW_COPY_N].x,
                        Parser::DRAW_COPY_TAIL_E[f - Parser::DRAW_COPY_N].y / 4u);
            c.draw_copy[f] = e.x | (e.y << 16);
            c.record_reg[e.y] = 1;
            filled[e.x] = true;
        }
        Parser::CopyRun* cr = c.copy_runs;
        for (uint f = 0u; f < Parser::DRAW_COPY_N + Parser::DRAW_COPY_TAIL; f++) {
            const uint to = c.draw_copy[f] & 0xFFFFu, src = c.draw_copy[f] >> 16;
            const bool alone = to == Parser::DS_IMM_ATTR_MASK;
            if (cr != c.copy_runs && !alone && cr[-1].to != Parser::DS_IMM_ATTR_MASK &&
                cr[-1].to + cr[-1].n == to && cr[-1].src + cr[-1].n == src) { cr[-1].n++; continue; }
            *cr++ = Parser::CopyRun{uint16_t(to), uint16_t(src), 1u};
        }
        // (EXT_ZETA_KIND and EXT_TWO_SIDE_LIGHT: emit_draw()'s, from these registers.)
        for (uint m : {NV097_SET_SURFACE_FORMAT, NV097_SET_TWO_SIDE_LIGHT_EN,
                       NV097_SET_ZPASS_PIXEL_COUNT_ENABLE})
            c.record_reg[m / 4u] = 1;
        filled[Parser::DRAW_COPY_EXT | Parser::EXT_ZETA_KIND] = filled[Parser::DRAW_COPY_EXT | Parser::EXT_TWO_SIDE_LIGHT] = true;
        uint16_t* run = c.record_runs;
        for (uint to = 0u; to < filled.size(); to++) {
            if (!filled[to]) continue;
            if (to != 0u && filled[to - 1u] && to != Parser::DRAW_COPY_EXT) { run[-1]++; continue; }
            *run++ = uint16_t(to); *run++ = 1;
        }
        return c;
    }();
    return t;
}
// The Kelvin methods Xermu does not implement: of the evaluator
// (higher-order patches and curves, which D3D's DrawRectPatch /
// DrawTriPatch send), those whose meaning is not known (pushbuf_parse.glsl
// "The evaluator" uses PATCH0, PATCH2, PATCH3 (the edges), END_PATCH,
// CURVE, the coefficients and TRANSITION2 (a transition's steps)).
void Parser::cpp_note_unhandled(uint method) {
    // Indexed by (method - SET_BEGIN_PATCH0) / 4; nullptr: implemented.
    static const char* const unhandled[] = {
        nullptr, "SET_BEGIN_PATCH1", nullptr, nullptr,              // PATCH0 .. PATCH3
        nullptr, "SET_BEGIN_END_SWATCH", nullptr, "",               // END_PATCH, SWATCH, CURVE, 0x1DFC
        nullptr, nullptr, nullptr, nullptr,                         // SET_CURVE_COEFFICIENTS
        "SET_BEGIN_TRANSITION0", "SET_BEGIN_TRANSITION1", nullptr, "SET_END_TRANSITION",
    };
    if (method < NV097_SET_BEGIN_PATCH0 || method > NV097_SET_END_TRANSITION) return;
    const uint32_t i = (method - NV097_SET_BEGIN_PATCH0) / 4u;
    const char* name = unhandled[i];
    if (!name) return;
    static std::atomic<uint32_t> seen{0};
    if (seen.fetch_or(1u << i, std::memory_order_relaxed) & (1u << i)) return;
    xlog::print(xlog::Level::warning, "[nv2a] unhandled method 0x%04X%s%s (not implemented; logged once)\n", method,
                *name ? " NV097_" : "", name);
}

void Parser::cpp_draw_copy_init(uint) {
    std::memcpy(s_draw_copy, const_tables(*this).draw_copy, sizeof s_draw_copy);
}

} // namespace

void Nv2aCpuPusher::dispatch(uint32_t* state, uint8_t* ram, uint32_t ram_bytes, uint32_t frame_id, uint8_t* ram_copy) {
    const bool prof = g_prof.on;
    std::chrono::steady_clock::time_point t_start;
    if (prof) { t_start = std::chrono::steady_clock::now(); g_prof.cur = PC_SETUP; g_prof.t0 = prof_tsc(); }
    if (!shadow_valid || shadow.size() != state_dwords) {
        shadow.assign(state, state + state_dwords);
        shadow_valid = true;
    } else {
        for (int i = 0; i < refresh_n; ++i)
            std::memcpy(shadow.data() + refresh[i].first, state + refresh[i].first, size_t(refresh[i].count) * 4u);
        static const bool check = [] { const char* e = std::getenv("XERMU_PUSHER_SHADOW_CHECK"); return e && *e == '1'; }();
        if (check) {
            uint32_t n = 0, first = 0;
            for (uint32_t i = 0; i < state_dwords; ++i)
                if (shadow[i] != state[i]) { if (!n++) first = i; shadow[i] = state[i]; }
            if (n) xlog::print(xlog::Level::warning, "[cpu-pusher] shadow check: %u dwords differ, first at dword %u\n", n, first);
        }
    }
    {
        // A fresh invocation: the source's globals and shared variables
        // start as in a dispatch (those without an initializer zeroed).
        alignas(Parser) static thread_local unsigned char storage[sizeof(Parser)];
        std::memset(storage, 0, sizeof storage);
        Parser* p = new (storage) Parser(shadow.data(), state, ram, ram_bytes, ram_copy,
                                         written.empty() ? nullptr : written.data(), &hazard);
        p->frame_id = frame_id;
        p->eval_mem = eval_scratch;
        p->pb_src = fetch;
        p->fence_log = fence_log;
        p->cpp_flip_fill = flip_fill;
        p->cpp_trap_fill = trap_fill;
        p->cpp_carry_busy = carry_busy;
        p->cpp_carry_resolve_all = carry_resolve_all;
        p->cpp_row_copies = row_copies;
        p->cpp_record_reg = const_tables(*p).record_reg;
        p->cpp_record_runs = const_tables(*p).record_runs;
        p->cpp_copy_runs = const_tables(*p).copy_runs;
        p->cpp_record_reuse = record_reuse;
        p->TEX_EXTENT_BY_FORMAT = tex_extent_by_format;
        p->PROGRAM_SAME = program_same;
        p->main();
        records_reused += p->cpp_reused;
        p->~Parser();
    }
    if (prof) {
        g_prof.cyc[g_prof.cur] += prof_tsc() - g_prof.t0;
        auto t_end = std::chrono::steady_clock::now();
        g_prof.ns += std::chrono::duration<double, std::nano>(t_end - t_start).count();
        g_prof.dispatches++;
        if (t_end - g_prof.last_print > std::chrono::seconds(2)) { prof_print(); g_prof.last_print = t_end; }
    }
}

void Nv2aCpuPusher::mark_dirty(uint32_t* state, uint32_t start, uint32_t size) {
    Parser p(state, state, nullptr, 4u, nullptr);   // (reads and writes only the control block)
    p.mark_dirty(start, size);
}

float Nv2aCpuPusher::unorm_to_float(uint32_t v, uint32_t n) {
    Parser p(nullptr, nullptr, nullptr, 4u, nullptr);   // (the function reads no buffer)
    return p.nv_unorm_to_float(v, n);
}

} // namespace systems::xbox
