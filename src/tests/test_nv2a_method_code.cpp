// test_nv2a_method_code — the parser's method codes (shaders/
// nv2a_method_code.glsl, NV_METHOD_CODE) against the rules they come from:
// which Kelvin methods process_method() / kelvin_method() / ends_batch() /
// method_done() treat as more than a register write (the general path),
// whose change makes a vertex state version (nv2a_common.glsl vstate_tracks()), the named
// attribute methods' dwords (NAMED_ATTRIBUTE) and the two methods whose value
// the fast path checks.  `--print` prints the table from the rules.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "gpu/nv2a_glsl_cpp.hpp"

#if defined(__clang__)
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wsign-compare"
#elif defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wtype-limits"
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

struct Codes {
    // (nv2a_common.glsl's resources: not read here.)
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
#include "gpu/shaders/nv2a_method_code.glsl"

    // A method the general path takes: object, notifier, flip, semaphore
    // and surface methods, uploads, vertices, draws (but DRAW_ARRAYS),
    // reports, clears, the evaluator (the CPU parser reports it), state that
    // is also a transform constant row.
    bool general(uint m) {
        if (m == NV097_DRAW_ARRAYS) return false;
        if (m < 0x0140u || m == NV_SET_CONTEXT_DMA_NOTIFIES || m == NV097_SET_CONTEXT_DMA_COLOR ||   // (0x0140: no method; below it object, notify, flip)
            m == NV097_SET_CONTEXT_DMA_ZETA || m == NV097_SET_CONTEXT_DMA_SEMAPHORE) return true;
        return (m >= NV097_SET_SURFACE_CLIP_HORIZONTAL && m <= NV097_SET_SURFACE_ZETA_OFFSET) ||
               (m >= NV097_SET_WINDOW_CLIP_HORIZONTAL && m < NV097_SET_ALPHA_TEST_ENABLE) ||   // window clip
               m == NV097_SET_POINT_SIZE ||
               xf_row_dword(m) != 0u ||                                              // transform constant rows
               (m >= NV097_SET_TRANSFORM_PROGRAM && m < NV097_SET_TRANSFORM_CONSTANT + 128u) ||
               (m >= NV097_SET_VERTEX3F && m < NV097_SET_WEIGHT2F) || named_attribute(m) < MC_ATTRS ||   // named attributes
               (m >= NV097_ARRAY_ELEMENT16 && m < NV097_SET_TEXTURE_OFFSET) ||       // vertices, attributes
               m == NV097_SET_BEGIN_END || m == NV097_GET_REPORT || m == NV097_CLEAR_REPORT_VALUE ||
               m == NV097_SET_SEMAPHORE_OFFSET || m == NV097_BACK_END_WRITE_SEMAPHORE_RELEASE ||
               m == NV097_CLEAR_SURFACE || m == NV097_LAUNCH_TRANSFORM_PROGRAM ||
               m == NV097_SET_TRANSFORM_PROGRAM_LOAD || m == NV097_SET_TRANSFORM_CONSTANT_LOAD ||
               (m >= NV097_SET_BEGIN_PATCH0 && m < NV097_SET_SPECULAR_FOG_FACTOR);       // the evaluator
    }
    // The NAMED_ATTRIBUTE entry whose dwords hold method m, or MC_ATTRS.
    static uint named_attribute(uint m) {
        for (uint i = 0u; i < MC_ATTRS; ++i) {
            const uvec4 e = NAMED_ATTRIBUTE[i];
            const uint dwords = e.z == 0u ? e.w : e.z == 1u || e.z == 3u ? (e.w + 1u) / 2u : 1u;
            if (m >= e.x && m < e.x + dwords * 4u) return i;
        }
        return MC_ATTRS;
    }
    uint gen_code(uint m) {
        const uint a = named_attribute(m);
        if (a < MC_ATTRS) return a;
        const bool versioned = vstate_tracks(m);
        if (general(m)) return versioned ? MC_GENERAL_VERSIONED : MC_GENERAL;
        if (m == NV097_DRAW_ARRAYS) return MC_DRAW_ARRAYS;
        if (m == NV097_SET_DEPTH_FUNC) return MC_DEPTH_FUNC;
        if ((m >= NV097_SET_VERTEX_DATA_ARRAY_FORMAT && m < NV097_SET_VERTEX_DATA_ARRAY_FORMAT + 64u) ||
            (m & ~0x1Fu) == NV097_SET_COMBINER_ALPHA_ICW || (m & ~0x1Fu) == NV097_SET_COMBINER_COLOR_ICW ||
            m == NV097_SET_COMBINER_SPECULAR_FOG_CW0 || m == NV097_SET_COMBINER_SPECULAR_FOG_CW1 ||
            (((m - NV097_SET_TEXTURE_OFFSET) % NV097_TEXTURE_STRIDE == 0u || (m - NV097_SET_TEXTURE_CONTROL1) % NV097_TEXTURE_STRIDE == 0u) &&
                m - NV097_SET_TEXTURE_OFFSET < NV097_TEXTURE_STRIDE * NV097_TEXTURE_STAGES)) return versioned ? MC_CHECKED_VERSIONED : MC_CHECKED;
        return versioned ? MC_VERSIONED : MC_PLAIN;
    }
    uint table_code(uint m) { return (NV_METHOD_CODE[m >> 4] >> ((m & 0xCu) << 1)) & 0xFFu; }
};

int g_bad = 0;
void check(bool ok, const char* what, uint m) {
    if (ok) return;
    if (g_bad < 20) std::printf("FAIL method 0x%04X: %s\n", m, what);
    ++g_bad;
}

}  // namespace
}  // namespace systems::xbox

using namespace systems::xbox;

int main(int argc, char** argv) {
    Codes c;
    if (argc > 1 && std::strcmp(argv[1], "--print") == 0) {
        for (uint w = 0u; w < 512u; ++w) {
            uint v = 0u;
            for (uint k = 0u; k < 4u; ++k) v |= c.gen_code(w * 16u + k * 4u) << (k * 8u);
            if (w % 8u == 0u) std::printf("    ");
            std::printf("0x%08Xu%s", v, w == 511u ? "" : ",");
            if (w % 8u == 7u) std::printf("%s// 0x%04X\n", w == 511u ? "  " : " ", (w - 7u) * 16u);
            else std::printf(" ");
        }
        return 0;
    }
    uint used[256] = {};
    for (uint m = 0u; m < 0x2000u; m += 4u) {
        const uint t = c.table_code(m), g = c.gen_code(m);
        check(t == g, "the table differs from the rules (test_nv2a_method_code --print)", m);
        ++used[t];
        // Each test is one compare: the ranges the parser tests mean what
        // the rules say.
        check((t >= Codes::MC_FAST) == !c.general(m) && (t < Codes::MC_ATTRS) == (Codes::named_attribute(m) < Codes::MC_ATTRS),
              "general / fast / attribute range", m);
        if (t >= Codes::MC_FAST || t == Codes::MC_GENERAL_VERSIONED || t == Codes::MC_GENERAL)
            check((t >= Codes::MC_VERSIONED || t == Codes::MC_GENERAL_VERSIONED) == c.vstate_tracks(m), "versioned", m);
    }
    // The attribute codes are the attribute indexes, each used.
    for (uint i = 0u; i < Codes::MC_ATTRS; ++i) check(used[i] != 0u && Codes::named_attribute(Codes::NAMED_ATTRIBUTE[i].x) == i, "attribute code unused", i);
    // The transform constant rows of fixed-function state, as a console's
    // RDI reads them (Emusyne hardware research, raddad772: xf_context):
    // {method, row * 4 + component + 1}, 0 = no row.
    const uint xf[][2] = {
        {0x0680u, 1u}, {0x06BCu, 16u},                      // composite c0-c3
        {0x0440u, 4u * 4u + 1u}, {0x0480u, 8u * 4u + 1u},   // projection c4, model view 0 c8
        {0x04C0u, 16u * 4u + 1u}, {0x0540u, 32u * 4u + 1u}, // model view 1 c16, 3 c32
        {0x0580u, 12u * 4u + 1u}, {0x067Cu, 39u * 4u + 4u}, // inverse model view 0 c12, 3 c39.w
        {0x06C0u, 68u * 4u + 1u}, {0x0780u, 92u * 4u + 1u}, // texture matrix 0 c68, 3 c92
        {0x0840u, 64u * 4u + 1u}, {0x0900u, 88u * 4u + 1u}, // texgen planes 0 c64, 3 c88
        {0x09D0u, 57u * 4u + 1u}, {0x0A20u, 59u * 4u + 1u}, {0x0A50u, 56u * 4u + 1u}, {0x0AF0u, 58u * 4u + 1u},
        {0x104Cu, 48u * 4u + 1u}, {0x105Cu, 40u * 4u + 1u}, {0x1064u, 40u * 4u + 3u},   // light 0
        {0x13D8u, 55u * 4u + 4u}, {0x13DCu, 47u * 4u + 1u},                             // light 7
        {0x07C0u, 0u}, {0x09C0u, 0u}, {0x09E0u, 0u}, {0x0A10u, 0u}, {0x0A30u, 0u}, {0x03A8u, 0u},
        {0x0C00u, 0u}, {0x1000u, 0u}, {0x1068u, 0u}, {0x17E0u, 0u}, {0x1E28u, 0u}};
    for (const auto& e : xf) check(c.xf_row_dword(e[0]) == e[1], "transform constant row", e[0]);
    check(c.xf_light_w(0x1064u) && !c.xf_light_w(0x1060u), "light position z also writes w", 0x1064u);
    uint n = 0u, top = 0u;
    for (uint i = 0u; i < 256u; ++i) if (used[i]) { ++n; top = i; }
    std::printf("test_nv2a_method_code: %u codes in use (highest %u)\n", n, top);
    check(top < 64u, "codes fit in 6 bits", top);
    std::printf("test_nv2a_method_code: %s (%d failures)\n", g_bad ? "FAILED" : "all passed", g_bad);
    return g_bad ? 1 : 0;
}
