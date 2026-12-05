// test_nv2a_xform: the vertex transform (shaders/nv2a_xform.glsl, with
// nv2a_vsh.glsl and nv2a_fetch.glsl) compiled as C++, as the single-source
// rule asks of shader code the vertex pre-transform pass shares; checks
// program and fixed-function vertices against outputs worked out by hand.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "gpu/nv2a_glsl_cpp.hpp"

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

namespace xbox {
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

// The draw vertex shader's resources and includer functions, on a host state
// buffer and RAM.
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

#include "gpu/shaders/nv2a_common.glsl"

#include "gpu/shaders/nv2a_xform_draw.glsl"
    struct Vxf { Data data; } vxf;
#define NV2A_VXF_WRITE
#include "gpu/shaders/nv2a_vxf.glsl"
};


// ---- Test harness ----
std::vector<uint> g_state(4u << 20), g_ram(1u << 20), g_vxf(1u << 16);   // 16 MB state, 4 MB RAM

Xform make() {
    Xform x;
    x.gpu.data.s = g_state.data();
    x.ram.d = {g_ram.data(), uint(g_ram.size()) - 1u};
    x.vxf.data.s = g_vxf.data();
    return x;
}
void setf(uint dw, float v) { g_state[dw] = floatBitsToUint(v); }
void ramf(uint addr, float v) { g_ram[addr / 4u] = floatBitsToUint(v); }

// One transform program instruction (the fields nv2a_vsh.glsl decodes).
// mux: 1 temp, 2 input, 3 constant; swizzle 0x1B = xyzw.
struct Ins {
    uint mac = 0, vidx = 0, cidx = 0;
    uint a_mux = 0, a_r = 0, b_mux = 0, b_r = 0;
    uint out_addr = 0, o_mask = 0, final_ = 0;
};
void put(uint slot, const Ins& in) {
    uint w[4] = {0u, 0u, 0u, 0u};
    w[1] |= in.mac << 21 | in.cidx << 13 | in.vidx << 9 | 0x1Bu;          // A swizzle xyzw
    w[2] |= in.a_mux << 26 | in.a_r << 28 | in.b_mux << 11 | in.b_r << 13 | 0x1Bu << 17 | 0x1Bu << 2;
    w[3] |= in.o_mask << 12 | in.out_addr << 3 | 1u << 11 | in.final_ | 1u << 28;   // output, C mux temp
    for (uint k = 0; k < 4u; k++) g_state[Xform::VS_PROGRAM_DW + slot * 4u + k] = w[k];
}

int g_fail = 0;
void check(const char* what, vec4 got, vec4 want) {
    for (uint c = 0; c < 4u; c++)
        if (!(got[c] == want[c])) {
            std::printf("FAIL %s: (%.9g %.9g %.9g %.9g), want (%.9g %.9g %.9g %.9g)\n", what, double(got.x), double(got.y),
                        double(got.z), double(got.w), double(want.x), double(want.y), double(want.z), double(want.w));
            g_fail++;
            return;
        }
}

// Draw 0 reads attribute i as 4 floats from RAM at 0x1000 + i * 16 (stride 0).
void attributes(uint draw, const vec4* v, uint n) {
    for (uint i = 0; i < n; i++) {
        g_state[Xform::DRAW_STATE_DW + draw * Xform::DRAW_STATE_DWORDS + Xform::DS_ATTR_FORMAT + i] = 2u | 4u << 4;
        g_state[Xform::DRAW_STATE_DW + draw * Xform::DRAW_STATE_DWORDS + Xform::DS_ATTR_OFFSET + i] = 0x1000u + i * 16u;
        for (uint c = 0; c < 4u; c++) ramf(0x1000u + i * 16u + c * 4u, v[i][c]);
    }
}
} // namespace
} // namespace xbox

int main() {
    using namespace xbox;
    g_state[Xform::CTL_RAM_SIZE] = uint(g_ram.size() * 4u);
    const uint ext = Xform::DRAW_EXT_DW;   // draw 0's extension block
    const uint dsb = Xform::DRAW_STATE_DW;  // draw 0's state block

    // 1. Vertex program: MOV oPos, v0; MUL oD0, v3, c0 (final).
    {
        vec4 v[4] = {vec4(10.25f, 20.5f, 0.5f, 1.0f), vec4(0.0f), vec4(0.0f), vec4(0.5f, 0.25f, 1.0f, 0.5f)};
        attributes(0, v, 4);
        g_state[ext + Xform::EXT_TRANSFORM_MODE] = 2u;
        g_state[ext + Xform::EXT_PROGRAM_START] = 0u;
        Ins mov; mov.mac = 1; mov.vidx = 0; mov.a_mux = 2; mov.out_addr = 0; mov.o_mask = 0xF;
        Ins mul; mul.mac = 2; mul.vidx = 3; mul.cidx = 0; mul.a_mux = 2; mul.b_mux = 3; mul.out_addr = 3; mul.o_mask = 0xF; mul.final_ = 1;
        put(0, mov); put(1, mul);
        Xform x = make();
        uint c0 = x.vconst_dword(Xform::VSTATE_PTAB_DW, 0u);
        setf(c0, 2.0f); setf(c0 + 1u, 2.0f); setf(c0 + 2u, 0.5f); setf(c0 + 3u, 1.0f);
        x.select_vstate(0u);
        vec4 screen = x.transform_vertex(0u, 0u);
        check("program oPos", screen, vec4(10.25f, 20.5f, 0.5f, 1.0f));
        check("program oD0", x.o_regs[3], vec4(1.0f, 0.5f, 0.5f, 0.5f));
        check("program oD1 default", x.o_regs[4], vec4(0.0f, 0.0f, 0.0f, 1.0f));
    }
    // 2. Fixed function, no lighting: composite diag(2, 3, 1, 1), viewport
    //    offset (100, 50); x, y snap to 1/16 (no sub-pixel nudge).
    {
        vec4 v[5] = {vec4(1.0f, 2.03f, 0.25f, 1.0f), vec4(0.0f), vec4(0.0f), vec4(0.1f, 0.2f, 0.3f, 0.4f), vec4(0.5f, 0.6f, 0.7f, 0.8f)};
        attributes(0, v, 5);
        g_state[ext + Xform::EXT_TRANSFORM_MODE] = 0u;
        Xform x = make();
        uint m = Xform::VSTATE_DW + x.vstate_index(Xform::NV097_SET_COMPOSITE_MATRIX);
        setf(m + 0u, 2.0f); setf(m + 5u, 3.0f); setf(m + 10u, 1.0f); setf(m + 15u, 1.0f);
        setf(dsb + 4u, 100.0f); setf(dsb + 5u, 50.0f);
        x.select_vstate(0u);
        vec4 screen = x.transform_vertex(0u, 0u);
        // y: 3 * 2.03 = 6.09 (+ 50) -> 56.0625 on the 1/16 grid.
        check("fixed function position", screen, vec4(102.0f, 56.0625f, 0.25f, 1.0f));
        check("fixed function oD0", x.o_regs[3], v[3]);
        check("fixed function oD1", x.o_regs[4], v[4]);
        check("fixed function oB0", x.o_regs[7], vec4(0.0f, 0.0f, 0.0f, 1.0f));
        x.specular_outputs(false);   // SPECULAR_ENABLE off: oD1 (0, 0, 0, 1)
        check("specular off", x.o_regs[4], vec4(0.0f, 0.0f, 0.0f, 1.0f));
        // 3. The record of this vertex: stored and loaded back.
        float psize = x.point_size(false);
        x.o_regs[9] = vec4(0.25f, 0.5f, 0.75f, 1.0f);
        x.vxf_store(7u, screen, psize);
        Xform y = make();
        float psize2 = -1.0f;
        vec4 s2 = y.vxf_load(7u, psize2);
        check("record screen", s2, screen);
        check("record oD0", y.o_regs[3], x.o_regs[3]);
        check("record oD1", y.o_regs[4], x.o_regs[4]);
        check("record oB0", y.o_regs[7], x.o_regs[7]);
        check("record tex0", y.o_regs[9], vec4(0.25f, 0.5f, 0.75f, 1.0f));
        check("record fog, point size", vec4(y.o_regs[5].x, psize2, 0.0f, 0.0f), vec4(x.o_regs[5].x, psize, 0.0f, 0.0f));
    }
    std::printf("test_nv2a_xform: %s\n", g_fail ? "FAILED" : "ok");
    return g_fail ? 1 : 0;
}
