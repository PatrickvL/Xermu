// test_nv2a_vertex_arena: the vertex arena (gpu/nv2a_vertex_arena.hpp) against
// the draws' vertex fetch (shaders/nv2a_fetch.glsl through nv2a_xform_draw.glsl,
// compiled as C++ as the single-source rule asks): for generated batches of
// array and indexed draws (every attribute type, 1..4 components, odd strides,
// bases beyond the RAM size, ranges at the RAM's end), every attribute of every
// stream vertex a draw fetches from the arena equals, bit for bit, what the
// same fetch read from guest RAM when the arena was filled, also after the RAM
// has changed since.  Attributes the arena leaves on RAM (no room, GPU writes,
// a range that wraps at the RAM's end) are counted, and their masks are 0.
// With a kick snapshot (Nv2aVertexArena::Snapshot) of random RAM ranges that
// change before the fill, the arena still holds the bytes of the snapshot.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "gpu/nv2a_glsl_cpp.hpp"
#include "gpu/nv2a_vertex_arena.hpp"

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
#pragma warning(disable : 5030)
#pragma warning(disable : 5222)
#pragma warning(disable : 4244)
#pragma warning(disable : 4146)
#endif

namespace systems::inline microsoft::xbox {
namespace {
using namespace glsl;
using uint = uint32_t;

#define NV2A_CPP
#define CONST static constexpr
#define INOUT(T) T&
#define OUT(T) T&
#define CONST_ARRAY(T, name, n) static constexpr T name[n] = {
#define CONST_ARRAY_END }
#define XYZ(v) xyz_(v)
#define XY(v) xy_(v)
#define ZW(v) zw_(v)
#define YYYY(v) yyyy_(v)
#define ZYXW(v) zyxw_(v)
#define SET_XY(v, e) set_xy_(v, e)
#define SET_XYZ(v, e) set_xyz_(v, e)
#define PROF_ZONE(category)
#define PROF_COUNT(expr)
#define PROF_METHOD(kelvin, method)

// The draw vertex shader's resources, on a host state buffer (with the
// slot's vertex arena after it) and RAM.
struct Xform {
    struct Data {
        uint* s;
        uint& operator[](uint i) const { return s[i]; }
    };
    struct Gpu { Data data; } gpu;
    struct RamData {
        uint* d; uint mask;
        uint& operator[](uint i) const { return d[i & mask]; }
    };
    struct Ram { RamData d; } ram;
    struct VarenaData {   // (binding 9: the arena's data, a power of two dwords)
        uint* s = nullptr; uint n = 0;
        uint& operator[](uint i) const { return s[i]; }
        int length() const { return int(n); }
    };
    struct Varena { VarenaData d; } varena;

#include "gpu/shaders/nv2a_common.glsl"

#include "gpu/shaders/nv2a_xform_draw.glsl"
};

static_assert(Xform::VARENA_DW * 4u == 0x8D0000u, "the arena follows the state");
static_assert(Xform::VARENA_MASK_DW - Xform::VARENA_DW == Nv2aVertexArena::MASK_DW &&
              Xform::VARENA_BASE_DW - Xform::VARENA_DW == Nv2aVertexArena::BASE_DW &&
              Xform::DS_ATTR_FORMAT == Nv2aVertexArena::DS_ATTR_FORMAT &&
              Xform::DS_STREAM_COUNT == Nv2aVertexArena::DS_STREAM_COUNT &&
              Xform::DS_ATTR_OFFSET == Nv2aVertexArena::DS_ATTR_OFFSET &&
              Xform::DS_DRAW_KIND == Nv2aVertexArena::DS_DRAW_KIND && Xform::DS_FIRST == Nv2aVertexArena::DS_FIRST &&
              Xform::DRAW_STATE_DW == Nv2aVertexArena::DRAW_STATE_DW &&
              Xform::DRAW_STATE_DWORDS == Nv2aVertexArena::DRAW_STATE_DWORDS &&
              Xform::SCRATCH_DW == Nv2aVertexArena::SCRATCH_DW && Xform::MAX_SCRATCH == Nv2aVertexArena::MAX_SCRATCH,
              "nv2a_vertex_arena.hpp mirrors the shaders' layout");

constexpr uint RAM_BYTES = 1u << 20;
std::vector<uint> g_state(Xform::VARENA_DW + Nv2aVertexArena::MAP_BYTES / 4);
std::vector<uint> g_data;   // (the data binding: data_dwords)
std::vector<uint> g_ram(RAM_BYTES / 4);

Xform make() {
    Xform x;
    x.gpu.data.s = g_state.data();
    x.varena.d = {g_data.data(), uint(g_data.size())};
    x.ram.d = {g_ram.data(), uint(g_ram.size()) - 1u};
    return x;
}

struct Rng {
    uint64_t s;
    uint32_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return uint32_t(s >> 11); }
    uint32_t below(uint32_t n) { return n ? next() % n : 0; }
};

int g_fail = 0;
void fail(const char* what, uint trial, uint d, uint s, uint i) {
    if (g_fail < 20) std::printf("FAIL %s (trial %u draw %u vertex %u attribute %u)\n", what, trial, d, s, i);
    ++g_fail;
}

uint* ds(uint d) { return g_state.data() + Xform::DRAW_STATE_DW + d * Xform::DRAW_STATE_DWORDS; }

// A random attribute format: type (0 UB_D3D, 1 S1, 2 F, 4 UB_OGL, 5 S32K,
// 6 CMP), components, stride (odd ones too, 0 sometimes).
uint random_format(Rng& r) {
    static const uint types[6] = {0, 1, 2, 4, 5, 6};
    const uint type = types[r.below(6)];
    const uint comps = type == 6 ? 1 : 1 + r.below(4);
    const uint bytes = Nv2aVertexArena::attr_bytes(type | comps << 4);
    uint stride;
    switch (r.below(4)) {
    case 0: stride = 0; break;
    case 1: stride = bytes + r.below(40); break;   // any, odd included
    default: stride = (bytes + 3) & ~3u; stride += 4 * r.below(8); break;
    }
    return type | comps << 4 | stride << 8;
}

// One generated batch: `draws` draws, written to g_state; RAM random.
uint make_batch(Rng& r, uint trial) {
    std::memset(g_state.data() + Xform::DRAW_STATE_DW, 0, size_t(Xform::MAX_DRAWS) * Xform::DRAW_STATE_DWORDS * 4);
    for (uint& w : g_ram) w = r.next();
    const uint draws = 1 + r.below(48);
    uint scratch = 0;
    // A shared base (an interleaved vertex buffer) or one per attribute.
    for (uint d = 0; d < draws; ++d) {
        uint* rec = ds(d);
        const bool indexed = r.below(2) == 0;
        const uint count = 1 + r.below(40);
        rec[Xform::DS_DRAW_KIND] = indexed ? 1u : 0u;
        rec[Xform::DS_STREAM_COUNT] = count;
        const uint vmax = 1 + r.below(200);
        if (indexed) {
            rec[Xform::DS_FIRST] = scratch;
            for (uint s = 0; s < count; ++s) g_state[Xform::SCRATCH_DW + scratch + s] = r.below(vmax);
            scratch += count;
        } else {
            rec[Xform::DS_FIRST] = r.below(vmax);
        }
        uint vb = r.below(RAM_BYTES);
        switch (r.below(8)) {
        case 0: vb = RAM_BYTES - 1 - r.below(256); break;           // at the RAM's end (wraps)
        case 1: vb += RAM_BYTES * (1 + r.below(15)); break;          // beyond the RAM size (masked)
        case 2: vb = (d ? ds(d - 1)[Xform::DS_ATTR_OFFSET] : vb); break;   // the previous draw's buffer
        default: break;
        }
        const bool interleaved = r.below(2) == 0;
        for (uint i = 0; i < 16; ++i) {
            if (r.below(3) == 0) { rec[Xform::DS_ATTR_FORMAT + i] = r.below(2) ? 0u : (r.next() & ~0xF0u); continue; }   // absent
            rec[Xform::DS_ATTR_FORMAT + i] = random_format(r);
            rec[Xform::DS_ATTR_OFFSET + i] = interleaved ? vb + i * 4u : r.below(RAM_BYTES) | (r.below(4) == 0 ? 0xF0000000u : 0u);
        }
    }
    (void)trial;
    return draws;
}

// All 16 attributes of stream vertex s of draw d, as the draw shader fetches.
void fetch(Xform& x, uint d, uint s, uint out[16][4]) {
    x.g_draw = d;
    x.select_vstate(0u);
    x.fetch_vertex(d, s);
    for (uint i = 0; i < 16; ++i)
        for (uint c = 0; c < 4; ++c) out[i][c] = floatBitsToUint(x.v_regs[i][c]);
}

void run(uint trials, uint data_dwords, bool hazard, bool snapshot = false) {
    Rng r{0x9E3779B97F4A7C15ull ^ (uint64_t(data_dwords) << 8) ^ (hazard ? 1u : 0u) ^ (snapshot ? 2u : 0u)};
    Nv2aVertexArena::Snapshot snap;
    uint64_t snap_copies = 0;
    g_state[Xform::CTL_RAM_SIZE] = RAM_BYTES;
    uint* arena = g_state.data() + Xform::VARENA_DW;
    g_data.assign(data_dwords, 0);
    Nv2aVertexArena::Stats total;
    uint64_t enabled = 0;
    for (uint trial = 0; trial < trials; ++trial) {
        const uint draws = make_batch(r, trial);
        // What the draws fetch from RAM now (all masks 0: the RAM path).
        Nv2aVertexArena::clear_masks(arena);
        Xform x = make();
        std::vector<uint> want;
        for (uint d = 0; d < draws; ++d)
            for (uint s = 0; s < ds(d)[Xform::DS_STREAM_COUNT]; ++s) {
                uint v[16][4];
                fetch(x, d, s, v);
                want.insert(want.end(), &v[0][0], &v[0][0] + 64);
            }
        // The arena, with GPU writes on a random 64 KB area when asked.
        const uint wlo = r.below(RAM_BYTES), whi = wlo + 0x10000u;
        auto writes = [&](uint32_t lo, uint32_t hi) { return hazard && lo < whi && hi > wlo; };
        // The kick's snapshot of a few ranges, which change in RAM before
        // the fill (stores after the kick).
        snap.clear();
        uint8_t* ram8 = reinterpret_cast<uint8_t*>(g_ram.data());
        for (uint n = snapshot ? 1 + r.below(6) : 0, lo = r.below(RAM_BYTES / 8); n; --n) {
            const uint hi = std::min<uint>(lo + 1 + r.below(RAM_BYTES / 8), RAM_BYTES);
            if (snap.data.size() < snap.used + (hi - lo)) snap.data.resize(snap.used + (hi - lo));
            std::memcpy(snap.data.data() + snap.used, ram8 + lo, hi - lo);
            snap.spans.push_back({lo, hi, snap.used});
            snap.used += hi - lo;
            for (uint b = lo; b < hi; ++b) ram8[b] ^= 0x5Au;
            if (hi >= RAM_BYTES) break;
            lo = hi + r.below(RAM_BYTES / 8);
            if (lo >= RAM_BYTES) break;
        }
        Nv2aVertexArena::Stats st;
        uint32_t masks[Nv2aVertexArena::MAX_DRAWS];
        Nv2aVertexArena::fill(arena, g_data.data(), data_dwords, g_state.data(), draws,
                              ram8, RAM_BYTES, writes, st, masks, snapshot ? &snap : nullptr);
        snap_copies += st.snap_copies + st.snap_partial;
        // The RAM changes after the fill: the arena keeps what was read.
        for (uint& w : g_ram) w = ~w * 2654435761u;
        x = make();
        size_t k = 0;
        for (uint d = 0; d < draws; ++d) {
            if (masks[d] != arena[Nv2aVertexArena::MASK_DW + d]) fail("host mask copy", trial, d, 0, 0);
            for (uint i = 0; i < 16; ++i)
                if (((ds(d)[Xform::DS_ATTR_FORMAT + i] >> 4) & 0xFu) != 0u) ++enabled;
            for (uint s = 0; s < ds(d)[Xform::DS_STREAM_COUNT]; ++s, k += 64) {
                uint v[16][4];
                fetch(x, d, s, v);
                for (uint i = 0; i < 16; ++i) {
                    if (!((masks[d] >> i) & 1u)) continue;
                    if (std::memcmp(v[i], &want[k + i * 4], 16) != 0) fail("arena fetch != RAM fetch at fill time", trial, d, s, i);
                }
            }
        }
        total.attrs += st.attrs; total.attrs_full += st.attrs_full; total.attrs_hazard += st.attrs_hazard;
        total.attrs_odd += st.attrs_odd; total.reused += st.reused; total.bytes += st.bytes;
        total.draws += st.draws;
    }
    // Every enabled attribute of an array / indexed draw is accounted for.
    if (total.attrs + total.attrs_full + total.attrs_hazard + total.attrs_odd != enabled) {
        std::printf("FAIL attribute count: %llu + %llu + %llu + %llu != %llu\n", (unsigned long long)total.attrs,
                    (unsigned long long)total.attrs_full, (unsigned long long)total.attrs_hazard,
                    (unsigned long long)total.attrs_odd, (unsigned long long)enabled);
        ++g_fail;
    }
    std::printf("arena %u dwords%s: %llu attributes copied (%llu reused), left on RAM: no room %llu, GPU writes %llu, "
                "other %llu; %llu KB\n", data_dwords, hazard ? ", GPU writes" : "", (unsigned long long)total.attrs,
                (unsigned long long)total.reused, (unsigned long long)total.attrs_full,
                (unsigned long long)total.attrs_hazard, (unsigned long long)total.attrs_odd,
                (unsigned long long)(total.bytes >> 10));
    if (total.attrs == 0) { std::printf("FAIL nothing copied\n"); ++g_fail; }
    if (data_dwords < 4096 && total.attrs_full == 0) { std::printf("FAIL no 'no room' case\n"); ++g_fail; }
    if (hazard && total.attrs_hazard == 0) { std::printf("FAIL no GPU-write case\n"); ++g_fail; }
    if (total.attrs_odd == 0) { std::printf("FAIL no wrapping case\n"); ++g_fail; }
    if (snapshot && snap_copies == 0) { std::printf("FAIL nothing copied from the snapshot\n"); ++g_fail; }
}

} // namespace
} // namespace systems::xbox

int main() {
    using namespace systems::xbox;
    run(60, Nv2aVertexArena::MIN_DATA_DWORDS, false);
    run(60, 2048, false);   // a small arena: some attributes stay on RAM
    run(60, Nv2aVertexArena::MIN_DATA_DWORDS, true);
    run(60, Nv2aVertexArena::MIN_DATA_DWORDS, false, true);
    if (g_fail) { std::printf("%d failures\n", g_fail); return 1; }
    std::printf("vertex arena: all passed\n");
    return 0;
}
