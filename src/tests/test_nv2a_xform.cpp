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
#include "gpu/nv2a_xf_class.hpp"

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
    struct VarenaData {   // (binding 9: the arena's data, a power of two dwords)
        uint* s = nullptr; uint n = 0;
        uint& operator[](uint i) const { return s[i]; }
        int length() const { return int(n); }
    };
    struct Varena { VarenaData d; } varena;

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
    for (uint k = 0; k < 4u; k++) g_state[Xform::VPROG_DW + slot * 4u + k] = w[k];   // (version 0, EXT_VPROG 0)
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
} // namespace systems::xbox

int main() {
    using namespace systems::xbox;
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
        g_state[ext + Xform::EXT_TRANSFORM_MODE] = NV_FIELD(NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE, NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE_PRIV);   // fixed function, privileged range
        Xform x = make();
        uint m = x.vstate_base(0u) + NV097_SET_COMPOSITE_MATRIX_SLOT;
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
    // 4. The vertex state words the shaders read by index (vs_reg(),
    //    pg_vec3(), pg_vec4(): no test that the method is versioned): every
    //    run's words are in the vertex state, and the vectors read the words
    //    vs_read() reads method by method.
    {
        Xform x = make();
        for (uint i = 0; i < Xform::VSTATE_REG_DWORDS; i++) g_state[Xform::VSTATE_DW + i] = 0x9E3779B9u * (i + 1u);   // (version 0)
        for (uint i = 0; i < 0x2000u / 4u; i++) g_state[Xform::PGRAPH_DW + i] = 0x85EBCA6Bu * (i + 7u);
        x.select_vstate(0u);
        struct Run { const char* what; uint method, step, count; };
        const Run runs[] = {
            // vs_reg(): step = the method distance of consecutive words.
            {"TEXGEN_S[4][4]", NV097_SET_TEXGEN_S, 4u, 16u},
            {"TEXTURE_MATRIX_ENABLE[4]", NV097_SET_TEXTURE_MATRIX_ENABLE, 4u, 4u},
            {"LIGHT[8] (LOCAL_RANGE, vectors)", NV097_SET_LIGHT, 4u, 256u},
            {"COLOR_KEY_COLOR[4] (fragment shader)", NV097_SET_COLOR_KEY_COLOR, 4u, 4u},
            {"TEXTURE_BORDER_COLOR[4] (fragment shader)", NV097_SET_TEXTURE_BORDER_COLOR, 64u, 4u},
            {"WINDOW_CLIP_HORIZONTAL[8] (fragment shader)", NV097_SET_WINDOW_CLIP_HORIZONTAL, 4u, 8u},
            {"WINDOW_CLIP_VERTICAL[8] (fragment shader)", NV097_SET_WINDOW_CLIP_VERTICAL, 4u, 8u},
            // pg_vec3() / pg_vec4(): the vectors' words.
            {"MODEL_VIEW_MATRIX[4]", NV097_SET_MODEL_VIEW_MATRIX0, 4u, 64u},
            {"INVERSE_MODEL_VIEW_MATRIX[4]", NV097_SET_INVERSE_MODEL_VIEW_MATRIX0, 4u, 64u},
            {"TEXTURE_MATRIX[4]", NV097_SET_TEXTURE_MATRIX0, 4u, 64u},
            {"TEXGEN_PLANE[4][4]", NV097_SET_TEXGEN_PLANE_S, 4u, 64u},
            {"FOG_PLANE", NV097_SET_FOG_PLANE, 4u, 4u},
            {"SCENE_AMBIENT_COLOR", NV097_SET_SCENE_AMBIENT_COLOR, 4u, 3u},
            {"BACK_SCENE_AMBIENT_COLOR", NV097_SET_BACK_SCENE_AMBIENT_COLOR, 4u, 3u},
            {"MATERIAL_EMISSION", NV097_SET_MATERIAL_EMISSION, 4u, 3u},
            {"BACK_MATERIAL_EMISSION", NV097_SET_BACK_MATERIAL_EMISSION, 4u, 3u},
            {"SPECULAR_PARAMS", NV097_SET_SPECULAR_PARAMS, 4u, 6u},
            {"SPECULAR_PARAMS_BACK", NV097_SET_SPECULAR_PARAMS_BACK, 4u, 6u},
            {"BACK_LIGHT[8]", NV097_SET_BACK_LIGHT, 4u, 128u},
        };
        for (const Run& r : runs) {
            bool ok = true;
            for (uint k = 0; ok && k < r.count; k++) {
                ok = x.vstate_tracks(r.method + k * r.step) &&
                     x.vs_at(x.method_slot(r.method) + k * r.step / 4u) == x.vs_slot(x.method_slot(r.method + k * r.step));
                if (r.step != 4u) continue;
                auto bits = [](float f) { return floatBitsToUint(f); };
                if (k + 3u <= r.count) {
                    vec3 v = x.vs_vec3(x.method_slot(r.method) + k);
                    for (uint c = 0; c < 3u; c++) ok = ok && bits(v[c]) == x.vs_slot(x.method_slot(r.method + (k + c) * 4u));
                }
                if (k + 4u <= r.count) {
                    vec4 v = x.vs_vec4(x.method_slot(r.method) + k);
                    for (uint c = 0; c < 4u; c++) ok = ok && bits(v[c]) == x.vs_slot(x.method_slot(r.method + (k + c) * 4u));
                }
            }
            if (!ok) { std::printf("FAIL vertex state run %s\n", r.what); g_fail++; }
        }
        // vs_reg4() (fragment shader): a run read four words at a time starts
        // at a quadruple of the state buffer, in every version.
        const uint quads[] = {NV097_SET_WINDOW_CLIP_HORIZONTAL, NV097_SET_WINDOW_CLIP_VERTICAL};
        for (uint m : quads)
            for (uint v = 0; v < 3u; v++)
                if ((x.vstate_base(v) + x.method_slot(m)) % 4u != 0u) { std::printf("FAIL vertex state quadruple %x\n", m); g_fail++; }
    }
    // 5. The vertex state's layout: a register version's block holds the
    //    register of every versioned method at dword method / 4 from
    //    vstate_base().  Against the layout it replaces (a range chain to a
    //    packed block, old_index() below), for every method value of the
    //    method space (unaligned ones included): the same methods are
    //    versioned, a method and its aligned method share one dword, two
    //    methods share a dword only where they did, every dword is inside
    //    the version's block and off the current attributes' 64 dwords, and
    //    the blocks of all MAX_VSTATE versions tile the region below the
    //    constant pages.
    {
        Xform x = make();
        auto old_index = [](uint method) -> uint {
            const uint first = Xform::VSTATE_FIRST_METHOD, border = NV097_SET_TEXTURE_BORDER_COLOR;
            const uint lights_end = NV097_LIGHT_N(NV097_SET_LIGHT, NV097_LIGHTS);
            const uint back_end = NV097_BACK_LIGHT_N(NV097_SET_BACK_LIGHT, NV097_LIGHTS);
            const uint border_end = NV097_TEX(border, NV097_TEXTURE_STAGES);
            if (method >= first && method < NV097_SET_TRANSFORM_PROGRAM) return (method - first) / 4u;
            if (method >= NV097_SET_LIGHT && method < lights_end) return 544u + (method - NV097_SET_LIGHT) / 4u;
            if (method >= border && method < border_end && ((method - border) & (NV097_TEXTURE_STRIDE - 1u)) == 0u)
                return 864u + (method - border) / NV097_TEXTURE_STRIDE;
            if (method == NV097_SET_ZMIN_MAX_CONTROL || method == NV097_SET_SMOOTHING_CONTROL)
                return 864u + 4u + (method - NV097_SET_ZMIN_MAX_CONTROL) / 4u;
            if (method >= NV097_SET_BACK_LIGHT && method < back_end) return 872u + (method - NV097_SET_BACK_LIGHT) / 4u;
            if (method >= NV097_SET_BACK_SCENE_AMBIENT_COLOR && method < NV097_SET_LOGIC_OP)
                return 1000u + (method - NV097_SET_BACK_SCENE_AMBIENT_COLOR) / 4u;
            if (method >= NV097_SET_SPECULAR_FOG_FACTOR && method < NV097_SET_COMBINER_COLOR_OCW)
                return 1008u + (method - NV097_SET_SPECULAR_FOG_FACTOR) / 4u;
            if (method >= NV097_SET_LOGIC_OP && method < NV097_SET_TWO_SIDE_LIGHT_EN) return 1016u;   // (added: SET_LOGIC_OP)
            if (method >= NV097_SET_STIPPLE_CONTROL && method < NV097_SET_VERTEX3F)
                return 1017u + (method - NV097_SET_STIPPLE_CONTROL) / 4u;                          // (added: stipple)
            return 0xFFFFFFFFu;
        };
        const uint first = Xform::VSTATE_FIRST, n = Xform::VSTATE_REG_DWORDS, attr = Xform::VSTATE_CUR_ATTR;
        std::vector<uint> owner(n, 0xFFFFFFFFu);   // new dword -> the old index stored there
        uint versioned = 0, bad = 0;
        for (uint m = 0; m < 0x10000u; m++) {
            const uint o = old_index(m);
            if (x.vstate_has(m) != (o != 0xFFFFFFFFu)) { bad++; continue; }
            if (o == 0xFFFFFFFFu) continue;
            versioned++;
            const uint i = x.method_slot(m);
            if (i != x.method_slot(m & ~3u) || i < first || i - first >= n || (i >= attr && i < attr + 64u)) { bad++; continue; }
            if (owner[i - first] == 0xFFFFFFFFu) owner[i - first] = o;
            else if (owner[i - first] != o) bad++;
        }
        // (and no two old indices on one new dword: as many dwords as before)
        uint used = 0;
        std::vector<bool> seen(1050u, false);
        for (uint i = 0; i < n; i++) {
            if (owner[i] == 0xFFFFFFFFu) continue;
            used++;
            if (seen[owner[i]]) bad++;
            seen[owner[i]] = true;
        }
        if (attr < first || attr + 64u > first + n) bad++;
        if (x.vstate_base(0u) + first != Xform::VSTATE_DW ||
            x.vstate_base(Xform::MAX_VSTATE - 1u) + first + n != Xform::VSTATE_CONST_DW ||
            x.vstate_base(1u) - x.vstate_base(0u) != n) bad++;
        // (984 register dwords: 544 + 256 + 6 + 128 + 8 + 8 + 1 + 33; with the
        // 64 of the current attributes, 1014 of the 1016 the old block had,
        // then SET_LOGIC_OP and the stipple.)
        if (bad || used != 984u) {
            std::printf("FAIL vertex state layout: %u bad, %u versioned methods, %u dwords\n", bad, versioned, used);
            g_fail++;
        }
        std::printf("vertex state layout: %u versioned method values on %u dwords of %u (+ 64 current attribute dwords)\n",
                    versioned, used, n);
    }
    // 6. The transform classes (nv2a_xform.glsl XF_HAS_PROGRAM / XF_HAS_FIXED:
    //    a pipeline with one part only transforms the draws of its class).
    //    a) Over every SET_TRANSFORM_EXECUTION_MODE [2:0] and LIGHTING_ENABLE
    //       zero / non-zero: the class is (program ? 1 : 0) | (!program ||
    //       lit ? 2 : 0), and with the parts of any pipeline that covers the
    //       class, xf_program() and xf_lighting() -- all that reads the parts
    //       -- give what they give with both parts.
    //    b) Vertices of class 1 (the program of 1.) and class 2 (the fixed
    //       function, lit and unlit, with and without point parameters and
    //       specular) through transform_vertex(), point_size() and
    //       specular_outputs() with their class's part only and with both:
    //       the same screen position, point size and outputs, bit for bit.
    {
        Xform x = make();
        const uint lit_dw = x.vstate_base(0u) + NV097_SET_LIGHTING_ENABLE_SLOT;
        if (!x.vstate_has(NV097_SET_LIGHTING_ENABLE)) { std::printf("FAIL LIGHTING_ENABLE not versioned\n"); g_fail++; }
        g_state[ext + Xform::EXT_VSTATE] = 0u;
        uint decisions = 0, bad = 0;
        const uint lits[] = {0u, 1u, 0x80000000u};
        for (uint mode = 0; mode < 8u; mode++)
            for (uint lit : lits) {
                g_state[ext + Xform::EXT_TRANSFORM_MODE] = mode;
                g_state[lit_dw] = lit;
                const bool program = (mode & 3u) == 2u;
                const uint cls = x.xf_draw_class(0u);
                if (nv2a_xf_class(g_state.data(), 0u) != cls) bad++;   // (the renderer's)
                if (cls != ((program ? 1u : 0u) | (!program || lit != 0u ? 2u : 0u))) bad++;
                x.XF_HAS_PROGRAM = x.XF_HAS_FIXED = true;
                x.select_vstate(0u);   // (as the shaders' main() does first)
                const bool p = x.xf_program(0u), l = x.xf_lighting();
                if (p != program || l != (lit != 0u)) bad++;
                for (uint parts = 1; parts <= 3u; parts++) {
                    if ((cls & ~parts) != 0u) continue;   // (the pipeline does not cover the class)
                    x.XF_HAS_PROGRAM = (parts & 1u) != 0u;
                    x.XF_HAS_FIXED = (parts & 2u) != 0u;
                    if (x.xf_program(0u) != p || x.xf_lighting() != l) bad++;
                    decisions++;
                }
            }
        // (The renderer's, for other draws and vertex state versions.)
        for (uint draw : {1u, 1023u})
            for (uint version : {1u, 255u, 256u, 0xFFFFu})
                for (uint mode = 0; mode < 4u; mode++)
                    for (uint lit : lits) {
                        const uint e = Xform::DRAW_EXT_DW + draw * Xform::DRAW_EXT_DWORDS;
                        g_state[e + Xform::EXT_TRANSFORM_MODE] = mode;
                        g_state[e + Xform::EXT_VSTATE] = version | 0x30000u;   // (constants version 3)
                        const uint dw = x.vstate_base(version & 255u) + NV097_SET_LIGHTING_ENABLE_SLOT;
                        g_state[dw] = lit;
                        const uint want = version >= Xform::MAX_VSTATE && mode == 2u ? 3u : x.xf_draw_class(draw);
                        if (nv2a_xf_class(g_state.data(), draw) != want) bad++;
                        g_state[dw] = 0u;
                        g_state[e + Xform::EXT_TRANSFORM_MODE] = g_state[e + Xform::EXT_VSTATE] = 0u;
                        decisions++;
                    }
        x.select_vstate(0u);
        if (bad) { std::printf("FAIL transform classes: %u wrong decisions\n", bad); g_fail++; }

        uint rng = 0x1234567u, vertices = 0, differ = 0;
        auto next = [&] { rng = rng * 1664525u + 1013904223u; return rng >> 8; };
        auto rf = [&] {   // a float: mostly moderate values, some special ones
            const uint k = next() % 40u;
            if (k == 0u) return 0.0f;
            if (k == 1u) return uintBitsToFloat(0x7F800000u);
            if (k == 2u) return uintBitsToFloat(0x7FC00000u);
            if (k == 3u) return uintBitsToFloat(0x00000001u);
            return (float(next() % 20001u) - 10000.0f) / 512.0f;
        };
        const uint m = x.vstate_base(0u) + NV097_SET_COMPOSITE_MATRIX_SLOT;
        for (uint n = 0; n < 4000u; n++) {
            vec4 v[5];
            for (vec4& a : v) a = vec4(rf(), rf(), rf(), rf());
            attributes(0, v, 5);
            const uint cls = 1u + (n & 1u);
            g_state[ext + Xform::EXT_TRANSFORM_MODE] = cls == 1u ? 2u : NV_FIELD(NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE, NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE_PRIV);
            g_state[ext + Xform::EXT_PROGRAM_START] = 0u;
            g_state[lit_dw] = cls == 2u && (n & 2u) != 0u ? 1u : 0u;
            g_state[x.vstate_base(0u) + NV097_SET_SPECULAR_ENABLE_SLOT] = (n >> 2) & 1u;
            g_state[x.vstate_base(0u) + NV097_SET_LIGHT_CONTROL_SLOT] = ((n >> 3) & 1u) | ((n >> 4) & 1u) << 17;
            g_state[x.vstate_base(0u) + NV097_SET_POINT_PARAMS_ENABLE_SLOT] = (n >> 5) & 1u;
            g_state[x.vstate_base(0u) + NV097_SET_POINT_SIZE_SLOT] = next() & 0x1FFu;
            for (uint i = 0; i < 16u; i++) setf(m + i, rf());
            struct Out { vec4 screen; float psize; vec4 o[16]; } out[2];
            for (uint k = 0; k < 2u; k++) {
                Xform y = make();
                y.XF_HAS_PROGRAM = k == 0u || cls == 1u;
                y.XF_HAS_FIXED = k == 0u || cls == 2u;
                y.g_draw = 0u;
                y.select_vstate(0u);
                const bool program = y.xf_program(0u);
                out[k] = Out{};
                out[k].screen = y.transform_vertex(0u, 0u);
                out[k].psize = y.point_size(program);
                y.specular_outputs(program);
                for (uint i = 0; i < 16u; i++) out[k].o[i] = y.o_regs[i];
            }
            vertices++;
            if (std::memcmp(&out[0], &out[1], sizeof out[0]) != 0) differ++;
        }
        if (differ) { std::printf("FAIL transform classes: %u of %u vertices differ\n", differ, vertices); g_fail++; }
        std::printf("transform classes: %u decisions, %u vertices with one part as with both, %u differ\n", decisions,
                    vertices, differ);
        g_state[lit_dw] = 0u;
    }
    // 7. The vertex fetch decodes, words read on the console (Emusyne hardware
    //    research, raddad772: fetch; the F size 7 floats are this test's).
    {
        Xform x = make();
        struct Case { const char* what; uint fmt, in[4], want[4]; };
        const Case cases[] = {
            {"UB_OGL x4", 4u | 4u << 4, {0x80808080u}, {0x3F008080u, 0x3F008080u, 0x3F008080u, 0x3F008080u}},
            {"UB_D3D x4", 0u | 4u << 4, {0x12345678u}, {0x3E50D0D0u, 0x3EACACACu, 0x3EF0F0F0u, 0x3D909090u}},
            {"S1 x4", 1u | 4u << 4, {0x80008000u, 0x7FFF7FFFu}, {0xBF800000u, 0xBF800000u, 0x3F800000u, 0x3F800000u}},
            {"S1 x4 -32767", 1u | 4u << 4, {0x80018001u, 0x00010001u}, {0xBF7FFDFFu, 0xBF7FFDFFu, 0x384000C0u, 0x384000C0u}},
            {"CMP -1", 6u | 1u << 4, {0xFFFFFFFFu}, {0xB7800080u, 0xB7800080u, 0xB7800080u, 0x3F800000u}},
            {"CMP 0, 16, -512", 6u | 1u << 4, {0x80008000u}, {0x37800080u, 0x3C802080u, 0xBF800000u, 0x3F800000u}},
            {"CMP 3FF, -2, 3FF", 6u | 1u << 4, {0x7FF003FFu}, {0x3F800000u, 0xBEFFBEFFu, 0x3F800000u, 0x3F800000u}},
            {"F size 7", 2u | 7u << 4, {0x3F800000u, 0xBF800000u, 0x40000000u, 0x40400000u}, {0x3F800000u, 0xBF800000u, 0u, 0x40000000u}},
        };
        for (const Case& c : cases) {
            for (uint k = 0; k < 4u; k++) g_ram[0x2000u / 4u + k] = c.in[k];
            x.g_from_scratch = false;
            vec4 got = x.decode_attribute(c.fmt, 0x2000u);
            for (uint k = 0; k < 4u; k++)
                if (floatBitsToUint(got[k]) != c.want[k]) {
                    std::printf("FAIL fetch %s component %u: %08X, want %08X\n", c.what, k, floatBitsToUint(got[k]), c.want[k]);
                    g_fail++;
                }
        }
    }
    // RCP / RSQ: hardware results, most one ulp below the exact value truncated: each table's first
    // rows are nxdk_low_level_nv2a_tests' vsh rounding probes, its last row is from the ILU tables of
    // the Emusyne hardware research (raddad772) and needs the 7-bit first estimate (a 13-bit estimate
    // truncated from the exact value gives one ulp more there, as it does for RSQ(1.25)).
    {
        Xform x = make();
        struct Case { uint in, want; };
        const Case rcp[] = {
            {0x3F800000u, 0x3F800000u}, {0x3F800001u, 0x3F7FFFFDu}, {0x3F800010u, 0x3F7FFFDFu},
            {0x3FA00000u, 0x3F4CCCCCu}, {0x3FFFFFFFu, 0x3F000000u}, {0x40E00000u, 0x3E124924u},
            {0x42200000u, 0x3CCCCCCCu}, {0x42E38E37u, 0x3C100001u}, {0xC2E38E38u, 0xBC100000u},
            {0x3FC5048Cu, 0x3F2651EDu}, {0x3FF50CB3u, 0x3F05B848u},
            {0x3F863C86u, 0x3F741B4Bu}, {0x3FC89186u, 0x3F236029u}, {0xC1B8FF09u, 0xBD3120BFu},
        };
        const Case rsq[] = {
            {0x3E800000u, 0x40000000u}, {0x3F800001u, 0x3F7FFFFEu}, {0x3FC00000u, 0x3F5105EBu},
            {0x3FFFFFFFu, 0x3F3504F3u}, {0x40400000u, 0x3F13CD39u}, {0x40600000u, 0x3F08D676u},
            {0x407FFFFFu, 0x3F000000u}, {0x41100000u, 0x3EAAAAAAu}, {0xC0000000u, 0x3F3504F3u},
            {0x42E38E38u, 0x3DC00000u}, {0x3FA00000u, 0x3F64F92Du},
            {0x3F818309u, 0x3F7E805Bu}, {0x3F85AB60u, 0x3F7A831Fu}, {0x41A29C17u, 0x3E6320E6u},
        };
        for (const Case& c : rcp) {
            const uint got = floatBitsToUint(x.hw_rcp1(uintBitsToFloat(c.in)));
            if (got != c.want) { std::printf("FAIL rcp %08X: %08X, want %08X\n", c.in, got, c.want); g_fail++; }
        }
        for (const Case& c : rsq) {
            const uint got = floatBitsToUint(x.hw_rsq1(uintBitsToFloat(c.in)));
            if (got != c.want) { std::printf("FAIL rsq %08X: %08X, want %08X\n", c.in, got, c.want); g_fail++; }
        }
    }
    // The 8-bit fog factor (fog_factor8()): hardware, Fog_eye_space_W FactorCurves (bias 1.5, scale
    // -1/4096, t = k * scale: the levels at k = 256 n, and steps) and FogCoordFF (scale -1/60, the
    // factor is 255 minus the value the page prints).
    {
        Xform x = make();
        x.select_vstate(0u);
        auto put = [&](uint m, uint v) {
            if (x.vstate_has(m)) g_state[x.g_vstate_regs + x.method_slot(m)] = v;
            else g_state[Xform::PGRAPH_DW + x.method_slot(m)] = v;
        };
        struct Case { uint mode; float d, scale; uint want; };
        const uint E = NV097_SET_FOG_MODE_V_EXP, E2 = NV097_SET_FOG_MODE_V_EXP2, L = NV097_SET_FOG_MODE_V_LINEAR;
        const uint EA = NV097_SET_FOG_MODE_V_EXP_ABS, E2A = NV097_SET_FOG_MODE_V_EXP2_ABS;
        const float c = -1.0f / 4096.0f, f = -1.0f / 60.0f;
        const Case fog[] = {
            {E, 0, c, 255}, {E, 256, c, 128}, {E, 512, c, 64}, {E, 768, c, 32}, {E, 1024, c, 16},
            {E, 1280, c, 8}, {E, 1536, c, 4}, {E, 1792, c, 2}, {E, 1248, c, 9}, {E, 1249, c, 8},
            {E, 1888, c, 2}, {E, 1889, c, 1}, {E, 2047, c, 1}, {E, 2048, c, 0},
            {E2, 0, c, 255}, {E2, 32, c, 255}, {E2, 33, c, 254}, {E2, 256, c, 234}, {E2, 512, c, 180},
            {E2, 768, c, 117}, {E2, 1024, c, 64}, {E2, 1280, c, 29}, {E2, 1536, c, 11}, {E2, 1792, c, 4},
            {E2, 1952, c, 2}, {E2, 1953, c, 1},
            {L, 0, c, 127}, {L, 9, c, 127}, {L, 10, c, 126}, {L, 1792, c, 15}, {L, 2032, c, 1}, {L, 2033, c, 0},
            {E, 10, f, 40}, {E, -10, f, 255}, {E, 0.5f, f, 233}, {E, 1.5f, f, 193}, {EA, -10, f, 40},
            {E2, 10, f, 137}, {E2, -10, f, 138}, {E2A, 10, f, 137}, {E2A, -10, f, 138},
            {E2, 0.5f, f, 254}, {E2, -0.5f, f, 254}, {E2, 1.5f, f, 252}, {L, 0.5f, f, 125}, {L, -0.5f, f, 129},
        };
        for (const Case& t : fog) {
            put(NV097_SET_FOG_MODE, t.mode);
            put(NV097_SET_FOG_PARAMS, floatBitsToUint(1.5f));
            put(NV097_SET_FOG_PARAMS_SCALE, floatBitsToUint(t.scale));
            const uint got = x.fog_factor8(t.d * t.scale);
            if (got != t.want) { std::printf("FAIL fog mode %X d %g: %u, want %u\n", t.mode, static_cast<double>(t.d), got, t.want); g_fail++; }
        }
    }
    // The texture unit's s / q (nv2a_draw.frag.glsl): s times hw_rcp1(q), the product rounded toward zero.
    // Hardware, Texture_projective_2D ExplicitQ_UnitRatio (256 texels, wrap): coordinates around a whole ratio
    // read texel 0 or the last texel.
    {
        Xform x = make();
        struct Case { uint s, q; bool texel0; };
        const Case div[] = {
            {0x3E800000u, 0x3E800000u, true},  {0x3E800001u, 0x3E800001u, false}, {0x3E800002u, 0x3E800001u, true},
            {0x3EEDB6DCu, 0x3EEDB6DBu, false}, {0x3EEDB6DDu, 0x3EEDB6DBu, true},  {0xBEAAAAABu, 0xBEAAAAABu, false},
            {0x3ECEFF22u, 0xBD89FF6Bu, true},  {0x3ECEFF25u, 0xBD89FF6Bu, false},  // N -6: +1.39, +4.17 ulps past
            {0xBEC80A14u, 0x3D649DCCu, true},  {0xBEC80A16u, 0x3D649DCCu, false},  // N -7: +1.68, +3.92
            {0x3EAB2303u, 0xBC981F1Eu, true},  {0x3EAB2307u, 0xBC981F1Eu, false},  // N -18: +1.05, +4.42
            {0xBEDD4CBAu, 0x3C64703Du, true},                                      // N -31: 1.23 before
        };
        for (const Case& c : div) {
            const double p = static_cast<double>(uintBitsToFloat(c.s)) * static_cast<double>(x.hw_rcp1(uintBitsToFloat(c.q)));
            float r = static_cast<float>(p);
            if (std::fabs(static_cast<double>(r)) > std::fabs(p)) r = std::nextafter(r, 0.0f);
            const double u = std::floor(static_cast<double>(r) * 256.0);
            if ((u - 256.0 * std::floor(u / 256.0) == 0.0) != c.texel0) { std::printf("FAIL s/q %08X / %08X\n", c.s, c.q); g_fail++; }
        }
    }
    // The composites the fixed function shares with the programs' units: a / b is a times RCP(b) (a
    // quotient below 2^-126 is 0: Lighting_spotlight AttenSpotScale_Finite), a b + c, and a vector
    // times a factor (0 times infinity is 0).
    {
        Xform x = make();
        check("div 1 / 2^126", vec4(x.hw_div1(1.0f, 0x1p126f)), vec4(0x1p-126f));
        check("div 0.5 / 2^126", vec4(x.hw_div1(0.5f, 0x1p126f)), vec4(0.0f));
        check("div 3 / 0", vec4(x.hw_div1(3.0f, 0.0f)), vec4(uintBitsToFloat(0x7F800000u)));
        check("mad", vec4(x.hw_mad1(3.0f, 0.5f, 0.25f)), vec4(1.75f));
        check("scale by infinity", vec4(x.hw_scale3(vec3(0.0f, 1.0f, -2.0f), uintBitsToFloat(0x7F800000u)), 0.0f),
              vec4(0.0f, uintBitsToFloat(0x7F800000u), uintBitsToFloat(0xFF800000u), 0.0f));
    }
    // MUL's rounded-product path equals the full 48-bit product, bit for bit: every exponent sum
    // around the normal range's ends, mantissas near rounding ties, and random bits.
    {
        Xform x = make();
        uint rng = 0x13579BDu, differ = 0, pairs = 0;
        auto next = [&] { rng = rng * 1664525u + 1013904223u; return rng; };
        auto one = [&](uint ua, uint ub) {
            const float a = uintBitsToFloat(ua), b = uintBitsToFloat(ub);
            const uint got = floatBitsToUint(x.hw_mul1(a, b)), want = floatBitsToUint(x.hw_mul_wide(a, b));
            if (got != want && differ++ < 8u) std::printf("FAIL mul %08X * %08X: %08X, want %08X\n", ua, ub, got, want);
            pairs++;
        };
        for (uint ea = 0u; ea < 256u; ea++)
            for (uint k = 0; k < 64u; k++) {
                const uint eb = k < 8u ? 127u - ea + k - 4u : next() % 256u;   // sums near 0 and 254 too
                const uint ma = k & 1u ? 0x7FFFFFu - (next() & 7u) : next() & 0x7FFFFFu;
                one((next() & 0x80000000u) | ea << 23 | ma, (next() & 0x807FFFFFu) | (eb & 0xFFu) << 23);
                one((next() & 0x80000000u) | ea << 23 | ma, (next() & 0x807FFFFFu) | ((381u - ea - k % 8u) & 0xFFu) << 23);
            }
        for (uint n = 0; n < 2000000u; n++) one(next(), next());
        if (differ) { std::printf("FAIL mul: %u of %u pairs differ\n", differ, pairs); g_fail++; }
    }
    // The sums (hw_sum(), hw_add1()) equal the term-by-term description they were written from
    // (ref_sum() below: each term truncated to 2^-28 of the largest one's leading bit, added, the
    // result truncated to 24 bits by a scaled conversion), bit for bit: every pair and every four
    // of the edge operands (zeros, denormals, the normal range's ends, infinities, NaNs, values a
    // unit apart, cancelling pairs), exponents up to 34 apart with random and tie mantissas, and
    // random bits.
    {
        Xform x = make();
        auto ref_sum = [](vec4 t) -> float {
            const uvec4 u = floatBitsToUint(t);
            const uint e[4] = { (u.x >> 23) & 0xFFu, (u.y >> 23) & 0xFFu, (u.z >> 23) & 0xFFu, (u.w >> 23) & 0xFFu };
            const uint ub[4] = { u.x, u.y, u.z, u.w };
            for (uint i = 0u; i < 4u; i++)
                if (e[i] == 0xFFu) {
                    const float r = t.x + t.y + t.z + t.w;
                    return (floatBitsToUint(r) & 0x7FFFFFFFu) > 0x7F800000u ? uintBitsToFloat(0x7FFFFFFFu) : r;
                }
            const uint emax = std::max(std::max(e[0], e[1]), std::max(e[2], e[3]));
            if (emax == 0u) return 0.0f;
            int64_t sum = 0;
            for (uint i = 0u; i < 4u; i++) {
                const uint d = emax - e[i];
                if (e[i] == 0u || d > 28u) continue;
                const int64_t m = (((ub[i] & 0x7FFFFFu) | 0x800000u) << 5) >> d;
                sum += (ub[i] >> 31) != 0u ? -m : m;
            }
            if (sum == 0) return 0.0f;
            uint a = static_cast<uint>(sum < 0 ? -sum : sum);
            int msb = 31;
            while (!(a >> msb)) msb--;
            if (msb > 23) a &= ~((1u << (msb - 23)) - 1u);
            const int re = static_cast<int>(emax) - 155 + msb + 127;
            if (re >= 255) return uintBitsToFloat((sum < 0 ? 0x80000000u : 0u) | 0x7F7FFFFFu);
            if (re <= 0) return 0.0f;
            const float r = std::ldexp(static_cast<float>(a), static_cast<int>(emax) - 155);
            return sum < 0 ? -r : r;
        };
        uint rng = 0x2468ACEu, differ = 0;
        unsigned long long sums = 0;
        auto next = [&] { rng = rng * 1664525u + 1013904223u; return rng; };
        auto four = [&](uint a, uint b, uint c, uint d) {
            const vec4 t(uintBitsToFloat(a), uintBitsToFloat(b), uintBitsToFloat(c), uintBitsToFloat(d));
            const uint got = floatBitsToUint(x.hw_sum(t)), want = floatBitsToUint(ref_sum(t));
            if (got != want && differ++ < 8u) std::printf("FAIL sum %08X %08X %08X %08X: %08X, want %08X\n", a, b, c, d, got, want);
            sums++;
        };
        auto two = [&](uint a, uint b) {
            const uint got = floatBitsToUint(x.hw_add1(uintBitsToFloat(a), uintBitsToFloat(b)));
            const uint want = floatBitsToUint(ref_sum(vec4(uintBitsToFloat(a), uintBitsToFloat(b), 0.0f, 0.0f)));
            if (got != want && differ++ < 8u) std::printf("FAIL add %08X %08X: %08X, want %08X\n", a, b, got, want);
            sums++;
            four(a, b, 0u, 0u);
        };
        std::vector<uint> edge;
        for (uint m : { 0x00000000u, 0x00000001u, 0x007FFFFFu, 0x00800000u, 0x00800001u, 0x00FFFFFFu, 0x01000000u,
                        0x3F7FFFFFu, 0x3F800000u, 0x3F800001u, 0x3FC00000u, 0x40000000u, 0x4B000000u, 0x4D800000u,
                        0x7E800000u, 0x7EFFFFFFu, 0x7F000000u, 0x7F7FFFFEu, 0x7F7FFFFFu, 0x7F800000u, 0x7F800001u,
                        0x7FC00000u, 0x7FFFFFFFu }) {
            edge.push_back(m);
            edge.push_back(m | 0x80000000u);
        }
        for (uint a : edge)
            for (uint b : edge) {
                two(a, b);
                for (uint c : edge)
                    for (uint d : edge) four(a, b, c, d);
            }
        for (uint ea = 0u; ea < 256u; ea++)
            for (uint k = 0; k < 4096u; k++) {
                // The second term up to 34 exponents below or above; mantissas random, all ones less a few
                // units, or a few units (borrows and carries across the truncated bits).
                const uint eb = (ea + 34u - k % 69u) & 0xFFu;
                auto mant = [&](uint how) { return how == 0u ? 0x7FFFFFu - (next() & 7u) : how == 1u ? next() & 7u : next() & 0x7FFFFFu; };
                const uint a = (next() & 0x80000000u) | ea << 23 | mant((k / 69u) % 3u);
                const uint b = (next() & 0x80000000u) | eb << 23 | mant((k / 207u) % 3u);
                two(a, b);
                four(a, b, (next() & 0x80000000u) | ((ea + next() % 60u - 30u) & 0xFFu) << 23 | mant(next() % 3u),
                     (next() & 0x80000000u) | ((eb + next() % 60u - 30u) & 0xFFu) << 23 | mant(next() % 3u));
                four(a, a ^ 0x80000000u, b, (b ^ 0x80000000u) + (next() & 3u) - 1u);   // cancelling pairs
            }
        for (uint n = 0; n < 4000000u; n++) {
            // Random bits, the exponents within 32 of the first one's.
            const uint a = next(), ea = (a >> 23) & 0xFFu;
            auto near = [&] { return (next() & 0x807FFFFFu) | ((ea + next() % 64u - 32u) & 0xFFu) << 23; };
            const uint b = near(), c = near(), d = near();
            two(a, b);
            four(a, b, c, d);
            two(next(), next());
        }
        std::printf("sums: %llu, %u differ from the term-by-term sum\n", sums, differ);
        if (differ) g_fail++;
    }
    // Records by vertex index (nv2a_vxf.glsl VXF_BY_INDEX): the pre-transform pass fetches an indexed
    // draw's vertex by its index (g_fetch_by_index) as the stream vertex with that index, and a stream
    // vertex's record under such a header is its index's, also when the header wraps below zero.
    {
        Xform x = make();
        const uint dsb = Xform::DRAW_STATE_DW, ix[6] = { 5u, 2u, 7u, 2u, 5u, 3u }, first = 40u;
        g_state[dsb + Xform::DS_DRAW_KIND] = 1u;
        g_state[dsb + Xform::DS_FIRST] = first;
        g_state[dsb + Xform::DS_ATTR_FORMAT] = 2u | 4u << 4 | 16u << 8;
        g_state[dsb + Xform::DS_ATTR_OFFSET] = 0x2000u;
        for (uint v = 0; v < 8u; v++)
            for (uint c = 0; c < 4u; c++) ramf(0x2000u + v * 16u + c * 4u, float(v * 4u + c) + 0.5f);
        for (uint s = 0; s < 6u; s++) g_state[Xform::SCRATCH_DW + first + s] = ix[s];
        uint bad = 0;
        for (uint s = 0; s < 6u; s++) {
            x.g_fetch_by_index = false;
            x.fetch_vertex(0u, s);
            const vec4 by_stream = x.v_regs[0];
            x.g_fetch_by_index = true;
            x.fetch_vertex(0u, ix[s]);
            if (std::memcmp(&by_stream, &x.v_regs[0], sizeof by_stream) != 0 || by_stream.x != float(ix[s] * 4u) + 0.5f) bad++;
            for (uint rec : { 100u, 1u }) {   // the range's first record; index base 2
                const uint header = (rec - 2u) | Xform::VXF_BY_INDEX;
                if (x.vxf_record(header, ix[s]) != rec + ix[s] - 2u) bad++;
            }
            if (x.vxf_record(100u, s) != 100u + s) bad++;
        }
        if (bad) { std::printf("FAIL records by vertex index: %u\n", bad); g_fail++; }
        g_state[dsb + Xform::DS_DRAW_KIND] = g_state[dsb + Xform::DS_FIRST] = 0u;
    }
    std::printf("test_nv2a_xform: %s\n", g_fail ? "FAILED" : "ok");
    return g_fail ? 1 : 0;
}
