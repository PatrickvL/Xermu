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
#include "gpu/shaders/nv2a_convert.glsl"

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
        g_state[ext + Xform::EXT_PROGRAM_START] = 0u; g_state[ext + Xform::EXT_VREADS] = 0xFFFFu;   // (all inputs: no parser here)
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
        uint m = x.vstate_base(0u) + NV097_SET_COMPOSITE_MATRIX_VS;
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
    // 4. The transform classes (nv2a_xform.glsl XF_HAS_PROGRAM / XF_HAS_FIXED:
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
        const uint lit_dw = x.vstate_base(0u) + NV097_SET_LIGHTING_ENABLE_VS;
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
                        const uint dw = x.vstate_base(version & 255u) + NV097_SET_LIGHTING_ENABLE_VS;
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
        const uint m = x.vstate_base(0u) + NV097_SET_COMPOSITE_MATRIX_VS;
        for (uint n = 0; n < 4000u; n++) {
            vec4 v[5];
            for (vec4& a : v) a = vec4(rf(), rf(), rf(), rf());
            attributes(0, v, 5);
            const uint cls = 1u + (n & 1u);
            g_state[ext + Xform::EXT_TRANSFORM_MODE] = cls == 1u ? 2u : NV_FIELD(NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE, NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE_PRIV);
            g_state[ext + Xform::EXT_PROGRAM_START] = 0u; g_state[ext + Xform::EXT_VREADS] = 0xFFFFu;   // (all inputs: no parser here)
            g_state[lit_dw] = cls == 2u && (n & 2u) != 0u ? 1u : 0u;
            g_state[x.vstate_base(0u) + NV097_SET_SPECULAR_ENABLE_VS] = (n >> 2) & 1u;
            g_state[x.vstate_base(0u) + NV097_SET_LIGHT_CONTROL_VS] = ((n >> 3) & 1u) | ((n >> 4) & 1u) << 17;
            g_state[x.vstate_base(0u) + NV097_SET_POINT_PARAMS_ENABLE_VS] = (n >> 5) & 1u;
            g_state[x.vstate_base(0u) + NV097_SET_POINT_SIZE_VS] = next() & 0x1FFu;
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
    // 4c. The fixed function's inputs (fixed_function_reads(), a fixed-function
    //     draw's EXT_VREADS): over random fixed-function state (skinning,
    //     lighting with up to eight lights, texgen, texture matrices, every fog
    //     generator, point parameters, two-sided lighting) and random vertices,
    //     fetching only the mask's attributes gives the outputs of fetching all
    //     16 and always working out the eye space, bit for bit; the attributes
    //     left out and an eye space not worked out hold a poison value.
    {
        Xform x = make();
        const uint vs = x.vstate_base(0u);
        uint rng = 0x2468ACEu, vertices = 0, differ = 0, narrowed = 0;
        auto next = [&] { rng = rng * 1664525u + 1013904223u; return rng >> 8; };
        auto rf = [&] {   // (special values are rare: a NaN in a matrix would hide most differences)
            const uint k = next() % 4000u;
            if (k < 40u) return 0.0f;
            if (k == 40u) return uintBitsToFloat(0x7F800000u);
            if (k == 41u) return uintBitsToFloat(0x7FC00000u);
            if (k == 42u) return uintBitsToFloat(0x00000001u);
            return (float(next() % 20001u) - 10000.0f) / 512.0f;
        };
        const uint texgens[] = {0u, NV097_SET_TEXGEN_S_V_EYE_LINEAR, NV097_SET_TEXGEN_S_V_OBJECT_LINEAR, NV097_SET_TEXGEN_S_V_SPHERE_MAP,
                                NV097_SET_TEXGEN_S_V_NORMAL_MAP, NV097_SET_TEXGEN_S_V_REFLECTION_MAP};
        const uint fog_gens[] = {0u, 1u, 2u, 3u, 6u};
        g_state[ext + Xform::EXT_TRANSFORM_MODE] = NV_FIELD(NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE, NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE_PRIV);
        for (uint n = 0; n < 20000u; n++) {
            vec4 v[16];
            for (vec4& a : v) a = vec4(rf(), rf(), rf(), rf());
            attributes(0, v, 16);
            for (uint i = NV097_SET_MATERIAL_EMISSION_VS; i < ATTR_VS; i++) setf(vs + i, rf());   // matrices, lights, materials, planes
            const uint skin = next() % 3u == 0u ? next() % 7u : 0u;
            const bool lighting = (next() & 1u) != 0u;
            uint gen = 0u;
            const bool generate = (next() & 1u) != 0u;   // (half the states generate no coordinate)
            for (uint i = 0; i < 16u; i++) {
                const uint g = generate && next() % 4u == 0u ? texgens[next() % 6u] : 0u;
                g_state[vs + NV097_SET_TEXGEN_S_VS + i] = g;
                gen |= g;
            }
            const uint fog_gen = fog_gens[next() % 5u];
            g_state[vs + NV097_SET_SKIN_MODE_VS] = skin;
            g_state[vs + NV097_SET_LIGHTING_ENABLE_VS] = lighting ? 1u : 0u;
            g_state[vs + NV097_SET_FOG_GEN_MODE_VS] = fog_gen;
            g_state[vs + NV097_SET_LIGHT_ENABLE_MASK_VS] = next() & next() & 0xFFFFu;
            g_state[vs + NV097_SET_LIGHT_CONTROL_VS] = (next() & 1u) | (next() & 1u) << 16 | (next() & 1u) << 17;
            g_state[vs + NV097_SET_COLOR_MATERIAL_VS] = next() & 0xFFFFu;
            g_state[vs + NV097_SET_NORMALIZATION_ENABLE_VS] = next() & 1u;
            g_state[vs + NV097_SET_SPECULAR_ENABLE_VS] = next() & 1u;
            g_state[vs + NV097_SET_TEXGEN_VIEW_MODEL_VS] = next() & 1u;
            g_state[vs + NV097_SET_POINT_PARAMS_ENABLE_VS] = next() & 1u;
            g_state[vs + NV097_SET_POINT_SMOOTH_ENABLE_VS] = next() & 1u;
            g_state[vs + NV097_SET_POINT_SIZE_VS] = next() & 0x1FFu;
            for (uint t = 0; t < 4u; t++) g_state[vs + NV097_SET_TEXTURE_MATRIX_ENABLE_VS + t] = next() & 1u;
            g_state[ext + Xform::EXT_TWO_SIDE_LIGHT] = next() & 1u;
            const uint mask = x.fixed_function_reads(skin, lighting, gen != 0u, fog_gen);
            if ((mask & 0xFFFFu) != 0xFFFFu) narrowed++;
            struct Out { vec4 screen; float psize; vec4 o[16]; } out[2];
            for (uint k = 0; k < 2u; k++) {
                g_state[ext + Xform::EXT_VREADS] = k == 0u ? 0xFFFFu : mask;
                Xform y = make();
                for (vec4& r : y.v_regs) r = vec4(uintBitsToFloat(0x7FA5A5A5u));   // (poison: an attribute not fetched)
                y.g_draw = 0u;
                y.select_vstate(0u);
                // The reference has the eye space of every vertex (so a wrongly
                // skipped eye_space() shows); the other run starts from poison.
                if (k == 0u) y.eye_space(v[0], XYZ(v[2]), v[1]);
                else { y.g_eye_pos = vec4(uintBitsToFloat(0x7FA5A5A5u)); y.g_eye_normal = vec3(uintBitsToFloat(0x7FA5A5A5u)); }
                out[k] = Out{};
                out[k].screen = y.transform_vertex(0u, 0u);
                out[k].psize = y.point_size(false);
                y.specular_outputs(false);
                for (uint i = 0; i < 16u; i++) out[k].o[i] = y.o_regs[i];
            }
            vertices++;
            if (std::memcmp(&out[0], &out[1], sizeof out[0]) != 0) differ++;
        }
        if (differ || narrowed != vertices) { std::printf("FAIL fixed-function inputs: %u of %u vertices differ, %u narrowed\n", differ, vertices, narrowed); g_fail++; }
        std::printf("fixed-function inputs: %u vertices with the mask's attributes as with all 16, %u differ\n", vertices, differ);
        for (uint i = 0; i < ATTR_VS; i++) g_state[vs + i] = 0u;
        g_state[ext + Xform::EXT_TWO_SIDE_LIGHT] = 0u;
        g_state[ext + Xform::EXT_VREADS] = 0xFFFFu;
    }
    // 5. The vertex fetch decodes, words read on the console (Emusyne hardware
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
        auto put = [&](uint vs, uint v) { g_state[x.g_vstate_regs + vs] = v; };   // (a register's NAME_VS)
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
            put(NV097_SET_FOG_MODE_VS, t.mode);
            put(NV097_SET_FOG_PARAMS_VS, floatBitsToUint(1.5f));
            put(NV097_SET_FOG_PARAMS_SCALE_VS, floatBitsToUint(t.scale));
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
    // MUL's rounded-product path and its select-only wide path equal the full 48-bit product
    // worked out case by case (ref_mul() below), bit for bit: every pair of the edge operands
    // (zeros, denormals, the normal range's ends, infinities, NaNs), every exponent sum around
    // the normal range's ends, mantissas near rounding ties, and random bits.
    {
        Xform x = make();
        auto ref_mul = [](uint ua, uint ub) -> uint {
            const uint ea = (ua >> 23) & 0xFFu, eb = (ub >> 23) & 0xFFu, sign = (ua ^ ub) & 0x80000000u;
            if (ea == 0u || eb == 0u) return 0u;
            if (ea == 0xFFu || eb == 0xFFu) {
                const uint r = floatBitsToUint(uintBitsToFloat(ua) * uintBitsToFloat(ub));
                return (r & 0x7FFFFFFFu) > 0x7F800000u ? 0x7FFFFFFFu : r;
            }
            const uint64_t prod = uint64_t((ua & 0x7FFFFFu) | 0x800000u) * ((ub & 0x7FFFFFu) | 0x800000u);
            const bool top = (prod >> 47) != 0u;
            const int e = static_cast<int>(ea + eb) - 127 + (top ? 1 : 0);
            if (e >= 255) return sign | 0x7F7FFFFFu;
            if (e <= 0) return sign;
            return sign | static_cast<uint>(e) << 23 | (static_cast<uint>(prod >> (top ? 24 : 23)) & 0x7FFFFFu);
        };
        uint rng = 0x13579BDu, differ = 0, pairs = 0;
        auto next = [&] { rng = rng * 1664525u + 1013904223u; return rng; };
        auto one = [&](uint ua, uint ub) {
            const float a = uintBitsToFloat(ua), b = uintBitsToFloat(ub);
            const uint got = floatBitsToUint(x.hw_mul1(a, b)), wide = floatBitsToUint(x.hw_mul_wide(a, b)), want = ref_mul(ua, ub);
            if ((got != want || wide != want) && differ++ < 8u)
                std::printf("FAIL mul %08X * %08X: %08X, wide %08X, want %08X\n", ua, ub, got, wide, want);
            pairs++;
        };
        for (uint m : { 0x00000000u, 0x00000001u, 0x007FFFFFu, 0x00800000u, 0x00800001u, 0x00FFFFFFu, 0x1FFFFFFFu, 0x20000000u,
                        0x3F7FFFFFu, 0x3F800000u, 0x3F800001u, 0x3FC00000u, 0x5F000000u, 0x5F7FFFFFu, 0x5F800000u,
                        0x7EFFFFFFu, 0x7F000000u, 0x7F7FFFFFu, 0x7F800000u, 0x7F800001u, 0x7FC00000u, 0x7FFFFFFFu })
            for (uint n : { 0x00000000u, 0x00000001u, 0x007FFFFFu, 0x00800000u, 0x00800001u, 0x00FFFFFFu, 0x1FFFFFFFu, 0x20000000u,
                            0x3F7FFFFFu, 0x3F800000u, 0x3F800001u, 0x3FC00000u, 0x5F000000u, 0x5F7FFFFFu, 0x5F800000u,
                            0x7EFFFFFFu, 0x7F000000u, 0x7F7FFFFFu, 0x7F800000u, 0x7F800001u, 0x7FC00000u, 0x7FFFFFFFu })
                for (uint sg = 0u; sg < 4u; sg++) one(m | (sg & 1u) << 31, n | (sg >> 1) << 31);
        for (uint ea = 0u; ea < 256u; ea++)
            for (uint k = 0; k < 64u; k++) {
                const uint eb = k < 8u ? 127u - ea + k - 4u : next() % 256u;   // sums near 0 and 254 too
                const uint ma = k & 1u ? 0x7FFFFFu - (next() & 7u) : next() & 0x7FFFFFu;
                one((next() & 0x80000000u) | ea << 23 | ma, (next() & 0x807FFFFFu) | (eb & 0xFFu) << 23);
                one((next() & 0x80000000u) | ea << 23 | ma, (next() & 0x807FFFFFu) | ((381u - ea - k % 8u) & 0xFFu) << 23);
            }
        for (uint n = 0; n < 2000000u; n++) one(next(), next());
        if (differ) { std::printf("FAIL mul: %u of %u pairs differ\n", differ, pairs); g_fail++; }
        std::printf("products: %u pairs, %u differ from the 48-bit product\n", pairs, differ);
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
        x.select_vstate(0u);   // (the attributes without an array read the version's)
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
    // Colour precision (hardware, nxdk_pgraph_tests Lighting_accumulation ColorPrecision-Threshold): per
    // colour source, the lowest fp32 t whose colour byte is x + 1, as the test finds it by bisection: the
    // unlit colour (nv_colour8()) and the lit ones (fixed_function_lighting() with one or two infinite
    // lights, direction and half vector (0, 0, 1), specular curve (0, 0, 1), then nv_colour8()).
    {
        Xform x = make();
        const uint vs = x.vstate_base(0u);
        for (uint i = NV097_SET_MATERIAL_EMISSION_VS; i < ATTR_VS; i++) g_state[vs + i] = 0u;
        g_state[vs + NV097_SET_LIGHT_ENABLE_MASK_VS] = 1u | 1u << 2;   // lights 0 and 1 infinite
        g_state[vs + NV097_SET_LIGHT_CONTROL_VS] = NV_FIELD(NV097_SET_LIGHT_CONTROL_SEPARATE_SPECULAR, 1u);
        g_state[vs + NV097_SET_NORMALIZATION_ENABLE_VS] = 0u;
        for (uint k = 0; k < 2u; k++) setf(vs + NV097_SET_SPECULAR_PARAMS_VS + k * 3u + 2u, 1.0f);
        for (uint l = 0; l < 2u; l++) {
            setf(vs + NV097_SET_LIGHT_VS + l * LIGHT_SLOT_STRIDE + Xform::LIGHT_HALF_ATTENUATION + 2u, 1.0f);
            setf(vs + NV097_SET_LIGHT_VS + l * LIGHT_SLOT_STRIDE + Xform::LIGHT_DIRECTION + 2u, 1.0f);
        }
        x.select_vstate(0u);
        x.g_eye_pos = vec4(0.0f, 0.0f, 0.0f, 1.0f);
        enum Input { kUnlit, kAmbient, kNDotL, kMaterial, kNDotH };
        struct Row { const char* name; Input in; float ambient, d0, d1, spec; uint want[5]; };
        const Row rows[] = {
            {"off", kUnlit, 0, 0, 0, 0, {0x3C20A400u, 0x3EFBFC00u, 0x3EFE0000u, 0x3F000000u, 0x3F404400u}},
            {"amb", kAmbient, 0, 0, 0, 0, {0x3C20A200u, 0x3EFBFA00u, 0x3EFDFE00u, 0x3F000000u, 0x3F404200u}},
            {"N.L", kNDotL, 0, 1, 0, 0, {0x3C20A200u, 0x3EFBFA00u, 0x3EFDFE00u, 0x3F000000u, 0x3F404200u}},
            {"mat", kMaterial, 0, 1, 0, 0, {0x3C20A200u, 0x3EFBFA00u, 0x3EFDFE00u, 0x3F000000u, 0x3F404200u}},
            {"N.L*.75", kNDotL, 0, 0.75f, 0, 0, {0x3C562E00u, 0x3F280000u, 0x3F295600u, 0x3F2AAA00u, 0x3F802E00u}},
            {"N.L*1.3", kNDotL, 0, 1.3f, 0, 0, {0x3BF72200u, 0x3EC1D200u, 0x3EC36200u, 0x3EC4EA00u, 0x3F13E600u}},
            {"amb+.25", kAmbient, 0, 0.25f, 0, 0, {0u, 0x3E77F600u, 0x3E7C0000u, 0x3E800000u, 0x3F004200u}},
            {"amb+.2+.11", kAmbient, 0, 0.2f, 0.11f, 0, {0u, 0x3E3A8A00u, 0x3E3E9200u, 0x3E429200u, 0x3EE1D200u}},
            {".15+N.L*.6", kNDotL, 0.15f, 0.6f, 0, 0, {0u, 0x3F11FE00u, 0x3F13AE00u, 0x3F155600u, 0x3F803A00u}},
            {".4+N.L*.35", kNDotL, 0.4f, 0.35f, 0, 0, {0u, 0x3E86D200u, 0x3E8C9200u, 0x3E924A00u, 0x3F806200u}},
            {"2 lights", kNDotL, 0.06f, 0.5f, 0.37f, 0, {0u, 0x3EFE5600u, 0x3F005200u, 0x3F017A00u, 0x3F4B5600u}},
            {"N.H", kNDotH, 0, 0, 0, 1, {0x3C20AA00u, 0x3EFC0200u, 0x3EFE0600u, 0x3F000600u, 0x3F404A00u}},
            {"N.H*.8", kNDotH, 0, 0, 0, 0.8f, {0x3C48D600u, 0x3F1D8600u, 0x3F1ECA00u, 0x3F200A00u, 0x3F705E00u}},
        };
        const uint steps[5] = {2u, 125u, 126u, 127u, 191u};
        for (const Row& r : rows) {
            g_state[vs + NV097_SET_COLOR_MATERIAL_VS] = r.in == kMaterial ? 1u << 4 : 0u;   // (diffuse [5:4] from the vertex diffuse)
            for (uint c = 0; c < 3u; c++) {
                setf(vs + NV097_SET_LIGHT_VS + Xform::LIGHT_DIFFUSE + c, r.d0);
                setf(vs + NV097_SET_LIGHT_VS + LIGHT_SLOT_STRIDE + Xform::LIGHT_DIFFUSE + c, r.d1);
                setf(vs + NV097_SET_LIGHT_VS + Xform::LIGHT_SPECULAR + c, r.spec);
            }
            auto byte = [&](float t) {
                if (r.in == kUnlit) return x.nv_colour8(t);
                for (uint c = 0; c < 3u; c++) setf(vs + NV097_SET_SCENE_AMBIENT_COLOR_VS + c, r.in == kAmbient ? t : r.ambient);
                x.g_eye_normal = vec3(0.0f, 0.0f, r.in == kNDotL || r.in == kNDotH ? t : 1.0f);
                vec4 d0, d1;
                x.fixed_function_lighting(vec4(0.0f, 0.0f, 0.0f, 1.0f), vec3(0.0f), vec4(t, t, t, 1.0f), vec4(0.0f), false, d0, d1);
                return x.nv_colour8(r.in == kNDotH ? d1.x : d0.x);
            };
            for (uint k = 0; k < 5u; k++) {
                if (r.want[k] == 0u) continue;
                uint lo = 0x00800000u, hi = 0x3FC00000u;   // (positive floats order as their bits)
                while (hi - lo > 1u) {
                    const uint mid = lo + (hi - lo) / 2u;
                    (byte(uintBitsToFloat(mid)) > float(steps[k]) ? hi : lo) = mid;
                }
                if (hi != r.want[k]) { std::printf("FAIL colour threshold %s x = %u: %08X, want %08X\n", r.name, steps[k], hi, r.want[k]); g_fail++; }
            }
        }
    }
    std::printf("test_nv2a_xform: %s\n", g_fail ? "FAILED" : "ok");
    return g_fail ? 1 : 0;
}
