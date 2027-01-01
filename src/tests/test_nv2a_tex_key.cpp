// test_nv2a_tex_key — the texture stages' class words of the draw fragment
// shader's key (src/gpu/shaders/nv2a_tex_key.glsl, compiled as C++ by
// nv2a_fs_key_tex.cpp).  A class must cover every path the shader can take
// for the stage's state, or the specialised shader drops code the draw
// needs.  Checked here:
//   - hand-picked states (the common Halo / Gauntlet stage states among
//     them) against their expected words;
//   - every mode x enable x MIN / MAG filter x levels x dimensionality x
//     cube bit against a model of texture_stages() / sample_stage()'s
//     choices (sampled or not, cube face selection, LOD-dependent linear,
//     two levels, convolution, 8-texel 3D filtering): each choice the shader
//     can make at some LOD is allowed by the class;
//   - the lean pipeline's stages (nv_tex_lean_ok(), specialization constant
//     23): over every word, exactly those that leave tk_setup()'s four flags
//     off which the lean shader forces off; and over the same states as the
//     model, a stage that passes takes none of the paths those flags guard
//     in nv2a_draw.frag.glsl / nv2a_texel.glsl (a mode past 5, a 2D texture
//     in the cube mode, convolution, the 8-texel filter, a depth format, a
//     16-bit pair format);
//   - the linear bit (16): set exactly for nv_tex_setup()'s linear formats,
//     since a keyed stage takes its layout from it (sample_stage()).
#include <cstdint>
#include <cstdio>

#include "gpu/nv2a_fs_key.hpp"
#include "gpu/nv2a_fs_key_tex.hpp"
#include "gpu/nv2a_texdecode_cpp.hpp"

namespace {

long g_bad = 0, g_tests = 0, g_lean = 0, g_lean_sampled = 0;

using namespace systems::xbox::nv2a_rec;

// am: SET_TEXTURE_ADDRESS (U [3:0], V [11:8], P [19:16]); host: the texture has a host image.
uint32_t key(uint32_t mode, uint32_t fmt, uint32_t c0, uint32_t filt, unsigned stage = 0, bool host = false,
             uint32_t am = 0x10101u) {
    uint32_t ds[DRAW_STATE_DWORDS] = {}, ext[DRAW_EXT_DWORDS] = {};
    ds[DS_TEX_FORMAT + stage] = fmt;
    ds[DS_TEX_CONTROL0 + stage] = c0;
    ds[DS_TEX_FILTER + stage] = filt;
    ext[EXT_SHADER_STAGES] = mode << (stage * 5u);
    ext[EXT_TEX_ADDRESS + stage] = am;
    return systems::xbox::nv2a_tex_stage_key(ds, ext, stage, host);
}

// TEXTURE_FORMAT: colour format, dimensionality, levels, cube bit, log2 sizes 8x8x8.
uint32_t fmt_word(uint32_t cf, uint32_t dims, uint32_t levels, bool cube) {
    return (cube ? 4u : 0u) | 8u | (dims << 4) | (cf << 8) | (levels << 16) | (3u << 20) | (3u << 24) |
           (3u << 28);
}
uint32_t filt_word(uint32_t minf, uint32_t magf, uint32_t sign = 0) { return (minf << 16) | (magf << 24) | (sign << 28); }
constexpr uint32_t EN = 0x40000000u;

void expect(const char* what, uint32_t got, uint32_t want) {
    ++g_tests;
    if (got != want) {
        std::printf("FAIL %s: %03X, expected %03X\n", what, got, want);
        ++g_bad;
    }
}

uint32_t word(uint32_t m, uint32_t f, uint32_t k) { return m | (f << 3) | (k << 7); }
const uint32_t L = 0x1000u;   // bit 12: MAG and MIN both linear
const uint32_t DEP2D = 0x20000000u;
uint32_t GM(uint32_t mode) { return mode << 18; }

void cases() {
    const uint32_t A4R4G4B4 = 0x04, A8R8G8B8 = 0x06, DXT1 = 0x0C, DXT5 = 0x0F, P8 = 0x0B, YUY2 = 0x24,
                   YB16YA16 = 0x33, Z24 = 0x2A, LU_A8R8G8B8 = 0x12;
    // Halo: A4R4G4B4 swizzled, PROJECT2D, TENT_TENT_LOD (6) / TENT (2), mips.
    expect("A4R4G4B4 trilinear", key(1, fmt_word(A4R4G4B4, 2, 8, false), EN, filt_word(6, 2)), word(2, 1, 3) | L);
    expect("DXT1 bilinear one level", key(1, fmt_word(DXT1, 2, 1, false), EN, filt_word(6, 2)), word(2, 3, 2) | L);
    expect("DXT5 mip nearest", key(1, fmt_word(DXT5, 2, 4, false), EN, filt_word(4, 2)), word(2, 3, 2) | L);
    // Gauntlet: P8 bilinear.
    expect("P8 bilinear", key(1, fmt_word(P8, 2, 1, false), EN, filt_word(2, 2)), word(2, 4, 2) | L);
    expect("point", key(1, fmt_word(A8R8G8B8, 2, 4, false), EN, filt_word(3, 1)), word(2, 1, 1));
    expect("point, NEAREST_MIPMAP_LINEAR one level", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(5, 1)),
           word(2, 1, 1));
    expect("NEAREST_MIPMAP_LINEAR levels", key(1, fmt_word(A8R8G8B8, 2, 4, false), EN, filt_word(5, 1)),
           word(2, 1, 3));
    // A linear format has one level whatever the format's level count.
    // (Bit 16: a linear format.)
    expect("LU_A8R8G8B8 trilinear filter", key(1, fmt_word(LU_A8R8G8B8, 2, 4, false), EN, filt_word(6, 2)),
           word(2, 1, 2) | L | 0x10000u);
    expect("convolution mag", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(2, 4)), word(2, 1, 0));
    expect("convolution min", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(7, 2)), word(2, 1, 0));
    // Bit 14: the convolution at every LOD; bit 15: its GAUSSIAN_3 kernel (FILTER [15:13] = 2).
    expect("convolution both", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(7, 4)), word(2, 1, 0) | 0x4000u);
    expect("convolution both, quincunx", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(7, 4) | (1u << 13)),
           word(2, 1, 0) | 0x4000u);
    expect("convolution both, gaussian", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(7, 4) | (2u << 13)),
           word(2, 1, 0) | 0xC000u);
    expect("convolution mag, linear format", key(1, fmt_word(LU_A8R8G8B8, 2, 1, false), EN, filt_word(2, 4)),
           word(2, 1, 0) | 0x14000u);
    expect("convolution both, 3D", key(2, fmt_word(A8R8G8B8, 3, 1, false), EN, filt_word(7, 4)), word(2, 1, 0));
    expect("3D bilinear", key(2, fmt_word(A8R8G8B8, 3, 1, false), EN, filt_word(2, 2)), word(2, 1, 0) | 0x40000000u);
    expect("3D point", key(2, fmt_word(A8R8G8B8, 3, 1, false), EN, filt_word(1, 1)), word(2, 1, 1) | 0x40000000u);
    expect("cube map", key(3, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2)), word(3, 1, 2) | L);
    expect("PROJECT2D of a cube map", key(1, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2)), word(3, 1, 2) | L);
    expect("cube mode of a 2D texture", key(3, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(2, 2)), word(0, 1, 2) | L);
    expect("PROJECT3D of a cube map", key(2, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2)), word(0, 1, 2) | L);
    expect("YUY2", key(1, fmt_word(YUY2, 2, 1, false), EN, filt_word(2, 2)), word(2, 5, 2) | L | 0x10000u);   // (a linear format)
    expect("YB16YA16", key(1, fmt_word(YB16YA16, 2, 1, false), EN, filt_word(2, 2)), word(2, 2, 2) | L);
    expect("Z24 shadow", key(2, fmt_word(Z24, 2, 1, false), EN, filt_word(2, 2)), word(2, 6, 2) | L);
    expect("colour key", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN | 2u, filt_word(2, 2)), word(2, 1, 2) | L | 0x400u);
    expect("signed", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(2, 2, 6)), word(2, 1, 2) | 0x800u | L);
    expect("disabled 2D", key(1, fmt_word(A8R8G8B8, 2, 1, false), 0, filt_word(2, 2)), word(5, 7, 1));
    expect("NONE", key(0, fmt_word(DXT1, 2, 1, false), EN, filt_word(6, 2)), word(4, 7, 1));
    expect("PASS_THROUGH", key(4, fmt_word(DXT1, 2, 1, false), EN, filt_word(6, 2)), word(1, 7, 1));
    expect("CLIP_PLANE", key(5, fmt_word(DXT1, 2, 1, false), EN, filt_word(6, 2)), word(1, 7, 1));
    // A generic class word's mode [22:18]; bit 29: it samples a 2D texture at computed (s, t).
    expect("bump env map", key(6, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(2, 2)), word(0, 1, 2) | L | GM(6) | DEP2D);
    expect("bump env map of a cube map", key(6, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2)), word(0, 1, 2) | L | GM(6));
    expect("dot ST disabled", key(9, fmt_word(A8R8G8B8, 2, 1, false), 0, filt_word(2, 2)), word(0, 7, 1) | GM(9));
    expect("DOT_ZW", key(10, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(2, 2)), word(0, 7, 1) | GM(10));
    expect("dot reflect specular", key(12, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2)), word(0, 1, 2) | L | GM(12));
    {   // [24:23] the input stage (at most the stage before), [28:25] the dot mapping: stages 1-3.
        uint32_t ds[DRAW_STATE_DWORDS] = {}, ext[DRAW_EXT_DWORDS] = {};
        for (unsigned t = 0; t < 4; ++t) {
            ds[DS_TEX_FORMAT + t] = fmt_word(A8R8G8B8, 2, 1, false);
            ds[DS_TEX_CONTROL0 + t] = EN;
            ds[DS_TEX_FILTER + t] = filt_word(2, 2);
        }
        ext[EXT_SHADER_STAGES] = 1u | (17u << 5) | (9u << 10) | (1u << 15);
        ext[EXT_STAGE_INPUT] = 0x330000u;
        ext[EXT_DOT_MAPPING] = 0x654u;
        expect("dot product, stage 1", systems::xbox::nv2a_tex_stage_key(ds, ext, 1), word(0, 7, 1) | GM(17) | (4u << 25));
        expect("dot ST, stage 2", systems::xbox::nv2a_tex_stage_key(ds, ext, 2),
               word(0, 1, 2) | L | GM(9) | DEP2D | (1u << 23) | (5u << 25));
        expect("2D, stage 3", systems::xbox::nv2a_tex_stage_key(ds, ext, 3), word(2, 1, 2) | L);
    }
    expect("stage 3", key(1, fmt_word(DXT1, 2, 1, false), EN, filt_word(2, 2), 3), word(2, 3, 2) | L);

    // Bit 9 (host image): only with a host image and a state the device's
    // sampler covers.
    const uint32_t H = 0x200u;
    const uint32_t a8 = fmt_word(A8R8G8B8, 2, 4, false);
    expect("host trilinear", key(1, a8, EN, filt_word(6, 2), 0, true), word(2, 1, 3) | L | H);
    expect("host, no image", key(1, a8, EN, filt_word(6, 2), 0, false), word(2, 1, 3) | L);
    expect("host point", key(1, a8, EN, filt_word(3, 1), 2, true), word(2, 1, 1) | H);
    expect("host DXT1", key(1, fmt_word(DXT1, 2, 1, false), EN, filt_word(2, 2), 1, true), word(2, 3, 2) | L | H);
    expect("host P8", key(1, fmt_word(P8, 2, 1, false), EN, filt_word(2, 2), 0, true), word(2, 4, 2) | L | H);
    expect("host mirror U, clamp V", key(1, a8, EN, filt_word(6, 2), 0, true, 0x302u), word(2, 1, 3) | L | H);
    expect("host PROJECT3D", key(2, a8, EN, filt_word(6, 2), 0, true), word(2, 1, 3) | L | H);
    expect("host cube map", key(3, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2), 0, true), word(3, 1, 2) | L | H);
    expect("host cube mode of a 2D texture", key(3, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(2, 2), 0, true),
           word(0, 1, 2) | L);
    // Border (mode 4) on a 2D read: bit 9 and bit 31 (the shader's border
    // taps); not for a cube map.
    expect("host border U", key(1, a8, EN, filt_word(6, 2), 0, true, 0x104u), word(2, 1, 3) | L | H | 0x80000000u);
    expect("host border U and V", key(1, a8, EN, filt_word(6, 2), 0, true, 0x404u), word(2, 1, 3) | L | H | 0x80000000u);
    expect("host cube map border", key(3, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2), 0, true, 0x104u),
           word(3, 1, 2) | L);
    expect("host OGL clamp V", key(1, a8, EN, filt_word(6, 2), 0, true, 0x501u), word(2, 1, 3) | L);
    expect("host address 0", key(1, a8, EN, filt_word(6, 2), 0, true, 0x100u), word(2, 1, 3) | L);
    expect("host colour key", key(1, a8, EN | 1u, filt_word(6, 2), 0, true), word(2, 1, 3) | L | 0x400u);
    expect("host signed", key(1, a8, EN, filt_word(6, 2, 1), 0, true), word(2, 1, 3) | 0x800u | L);
    // Anisotropy (CONTROL0 [5:4]): bit 13, never lean; a host image per tap.
    expect("aniso 1", key(1, a8, EN | 0x10u, filt_word(6, 2)), word(2, 1, 3) | L | 0x2000u);
    expect("aniso 3", key(1, a8, EN | 0x30u, filt_word(2, 2)), word(2, 1, 2) | L | 0x2000u);
    expect("host aniso", key(1, a8, EN | 0x20u, filt_word(6, 2), 0, true), word(2, 1, 3) | L | 0x2000u | H);
    ++g_tests;
    if (systems::xbox::nv2a_tex_lean_ok(word(2, 1, 3) | L | 0x2000u) || !systems::xbox::nv2a_tex_lean_ok(word(2, 1, 3) | L)) {
        std::printf("FAIL lean: anisotropy\n"); ++g_bad;
    }
    expect("host convolution", key(1, a8, EN, filt_word(7, 2), 0, true), word(2, 1, 0));
    expect("host bump env map", key(6, a8, EN, filt_word(2, 2), 0, true), word(0, 1, 2) | L | GM(6) | DEP2D | H);
    expect("host bump env map of a cube map", key(6, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2), 0, true),
           word(0, 1, 2) | L | GM(6));
    expect("host dot reflect specular", key(12, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2), 0, true),
           word(0, 1, 2) | L | GM(12));
    expect("host YB16YA16", key(1, fmt_word(YB16YA16, 2, 1, false), EN, filt_word(2, 2), 0, true), word(2, 2, 2) | L);
    expect("host Z24", key(1, fmt_word(Z24, 2, 1, false), EN, filt_word(2, 2), 0, true), word(2, 6, 2) | L);
    expect("host disabled", key(1, a8, 0, filt_word(2, 2), 0, true), word(5, 7, 1));
}

// The shader's choices for a stage's state (texture_stages(), sample_stage()):
// whether it samples, and at some LOD, linear / two levels / convolution / 8
// texels / cube face selection.
void model() {
    const uint32_t cfs[] = { 0x06, 0x0C, 0x0B, 0x24, 0x33, 0x2A, 0x12 };
    for (uint32_t mode = 0; mode < 32; ++mode)
    for (int en = 0; en < 2; ++en)
    for (uint32_t cf : cfs)
    for (uint32_t dims = 2; dims <= 3; ++dims)
    for (uint32_t lv = 1; lv <= 2; ++lv)
    for (int cube = 0; cube < 2; ++cube)
    for (uint32_t minf = 0; minf < 9; ++minf)
    for (uint32_t magf = 0; magf < 6; ++magf) {
        const uint32_t fmt = fmt_word(cf, dims, lv, cube != 0);
        const uint32_t k = key(mode, fmt, en ? EN : 0u, filt_word(minf, magf));
        const uint32_t mc = k & 7u, fc = (k >> 3) & 15u, kc = (k >> 7) & 3u;
        ++g_tests;
        char what[96];
        std::snprintf(what, sizeof what, "mode %u en %d cf %02X dims %u lv %u cube %d min %u mag %u", mode, en, cf,
                      dims, lv, cube, minf, magf);
        auto fail = [&](const char* why) {
            if (g_bad < 30) std::printf("FAIL %s: %s (word %03X)\n", what, why, k);
            ++g_bad;
        };
        // texture_stages(): the modes that sample their stage's texture.
        const bool samples = en && (mode == 1 || mode == 2 || mode == 3 || mode == 6 || mode == 7 || mode == 9 ||
                                    (mode >= 11 && mode <= 16) || mode == 18);
        // (The texture cache prepares a stage's texture by the same rule.)
        {
            uint32_t ds[DRAW_STATE_DWORDS] = {}, ext[DRAW_EXT_DWORDS] = {};
            ds[DS_TEX_CONTROL0 + 2] = en ? EN : 0u;
            ext[EXT_SHADER_STAGES] = mode << 10;
            if (systems::xbox::nv2a_tex_samples(ds, ext, 2) != samples) fail("nv2a_tex_samples differs");
        }
        // The lean pipeline's stages: none of the paths behind the flags it
        // forces off (TK_HAS_MODE_GENERIC, TK_HAS_FILT_GENERIC, TK_HAS_DEPTH,
        // TK_HAS_WIDE16).
        const bool lean = systems::xbox::nv2a_tex_lean_ok(k);
        if (lean) {
            ++g_lean;
            if (samples) ++g_lean_sampled;
            if (mode > 5) fail("lean: a mode past 5");
            if (samples && mode == 3 && !cube) fail("lean: cube mode of a 2D texture");
            if (samples && cf == 0x2A) fail("lean: a depth format sampled");
            if (samples && cf == 0x33) fail("lean: a 16-bit pair format sampled");
            for (int pos = 0; samples && pos < 2; ++pos) {
                const bool conv = pos == 0 ? magf == 4 : minf == 7;
                bool linear;
                if (pos == 0 || minf <= 2 || minf == 7) linear = pos == 0 ? magf != 1 : minf != 1;
                else linear = minf == 4 || minf == 6;
                if (conv) fail("lean: convolution");
                if (!conv && linear && dims == 3) fail("lean: the 8-texel filter");
            }
        }
        // The modes past 5 (and any unknown one) run code only the generic class keeps.
        if (mode > 5 && mc != 0) fail("mode past 5 not generic");
        if (mode > 5 && ((k >> 18) & 0x1Fu) != mode) fail("generic word without its mode");
        if (mode <= 5 && ((k >> 18) & 0xFFFu) != 0) fail("mode bits on a mode up to 5");
        // Bit 30: a 3D texture through the point or linear filters, nothing else.
        const bool vol = dims == 3 && !cube && magf >= 1 && magf <= 2 && minf >= 1 && minf <= 6;
        if (((k & 0x40000000u) != 0) != (samples && vol)) fail("3D texture bit");
        if (samples && (mc == 1 || mc == 4 || mc == 5 || fc == 7)) fail("sampled stage classed as no sample");
        if (!samples && (mc == 1 || mc == 4 || mc == 5) && fc != 7) fail("unsampled stage with a format class");
        // texture_stage(): class 4 is mode NONE, class 5 a disabled texture in mode 1-3 (constant results);
        // classes 2 and 3 always sample, at the stage's own coordinates (mode 1-3, enabled).
        if (mc == 4 && mode != 0) fail("class NONE of another mode");
        if (mc == 5 && (en || mode < 1 || mode > 3)) fail("class disabled of an enabled texture or another mode");
        if ((mc == 2 || mc == 3) && (!en || mode < 1 || mode > 3)) fail("direct class of an unsampled stage");
        if (mc > 5) fail("unknown mode class");
        if (!samples) continue;
        // sample_stage(): cube face selection for mode 3 or PROJECT2D of a cube map.
        const bool face = mode == 3 || (mode == 1 && cube) || mode == 11 || mode == 12 || mode == 14 || mode == 18;
        if (face && mc != 0 && mc != 3) fail("cube face selection not allowed");
        // Bit 29: sample mode 1 (texture_stage()) of a 2D texture, no face selection.
        if ((k & DEP2D) && (face || cube || !(mode == 6 || mode == 7 || mode == 9 || mode == 15 || mode == 16)))
            fail("bit 29 of a mode that is not a 2D dependent read");
        // A 2D texture in cube mode: the remap only generic keeps.
        if (mode == 3 && !cube && mc != 0) fail("cube mode of a 2D texture not generic");
        // The LOD-dependent choices (lod <= 0: MAG; lod > 0: MIN).
        const uint32_t levels = cf == 0x12 || cf == 0x24 ? 1u : lv;   // (LU_A8R8G8B8 and YUY2 are linear)
        for (int pos = 0; pos < 2; ++pos) {
            bool linear, two = false;
            const bool conv = pos == 0 ? magf == 4 : minf == 7;
            if (pos == 0 || minf <= 2 || minf == 7) {
                linear = pos == 0 ? magf != 1 : minf != 1;
            } else {
                linear = minf == 4 || minf == 6;
                two = minf >= 5 && levels > 1;   // (one level: both levels are level 0, weight 0)
            }
            if (conv && kc != 0) fail("convolution not generic");
            if (!conv && linear && kc == 1) fail("linear in the point class");
            if (!linear && (k & L) != 0) fail("a point sample in the linear-only class");
            if (!conv && linear && dims == 3 && kc != 0) fail("8-texel filter not generic");
            if (two && kc != 0 && kc != 3) fail("two levels not allowed");
        }
    }
}


// nv_tex_lean_ok() over every class word: true exactly where a key of that
// word leaves off the flags the lean shader forces off (nv2a_texel.glsl
// tk_setup(): TK_HAS_MODE_GENERIC = modes & 1, TK_HAS_FILT_GENERIC = filts & 1,
// TK_HAS_DEPTH = fmts & 0x41, TK_HAS_WIDE16 = fmts & 0x05; a host image stage
// only narrows its format class to 7, and the lean pipeline has none).
void lean_words() {
    for (uint32_t w = 0; w < 0x1000u; ++w) {
        const uint32_t modes = 1u << (w & 7u), fmts = 1u << ((w >> 3) & 15u), filts = 1u << ((w >> 7) & 3u);
        const bool flags_off = (modes & 1u) == 0 && (filts & 1u) == 0 && (fmts & 0x41u) == 0 && (fmts & 0x05u) == 0;
        ++g_tests;
        if (systems::xbox::nv2a_tex_lean_ok(w) != flags_off) {
            if (g_bad < 30) std::printf("FAIL lean word %03X: %d, flags off %d\n", w, int(!flags_off), int(flags_off));
            ++g_bad;
        }
    }
    // (Not vacuous: the model has lean stages, sampled ones among them.)
    ++g_tests;
    if (g_lean_sampled == 0 || g_lean == g_lean_sampled) { std::printf("FAIL lean: no stage passes\n"); ++g_bad; }
}

// The raster word's window clip bit (0x20): clear only for an inclusive
// clip with a rectangle over every pixel the scissor lets through.
void window_clip() {
    using namespace systems::xbox;
    static uint32_t regs[Nv2aXfLayout::VSTATE_REG_DWORDS];
        uint32_t ds[DRAW_STATE_DWORDS] = {}, ext[DRAW_EXT_DWORDS] = {};
    const uint32_t sc[4] = {0, 0, 640, 480};
    struct Case { const char* what; uint32_t h, v, type, aa; const uint32_t* scissor; bool bit; };
    const Case cs[] = {
        {"covers the scissor", 639u << 16, 479u << 16, 0, 0, sc, false},
        {"covers it, reversed bounds", 639u, 479u, 0, 0, sc, false},
        {"no scissor", 639u << 16, 479u << 16, 0, 0, nullptr, true},
        {"a column short", 638u << 16, 479u << 16, 0, 0, sc, true},
        {"a row short", 639u << 16, 478u << 16, 0, 0, sc, true},
        {"starts after the scissor", (639u << 16) | 1u, 479u << 16, 0, 0, sc, true},
        {"exclusive", 639u << 16, 479u << 16, 1, 0, sc, true},
        {"2 x 1 samples: 320 pixels wide", 319u << 16, 479u << 16, 0, 1, sc, false},
        {"2 x 2 samples: 320 x 240 pixels", 319u << 16, 239u << 16, 0, 2, sc, false},
        {"2 x 1 samples: a row short", 319u << 16, 478u << 16, 0, 1, sc, true},
        {"all 12 bits, no scissor", 0xFFFu << 16, 0xFFFu << 16, 0, 0, nullptr, false},
    };
    for (const Case& c : cs) {
        for (uint32_t i = 0; i < 8; ++i) { regs[NV097_SET_WINDOW_CLIP_HORIZONTAL_VS + i] = 0; regs[NV097_SET_WINDOW_CLIP_VERTICAL_VS + i] = 0; }
        regs[NV097_SET_WINDOW_CLIP_HORIZONTAL_VS + 3] = c.h;
        regs[NV097_SET_WINDOW_CLIP_VERTICAL_VS + 3] = c.v;
        regs[NV097_SET_WINDOW_CLIP_TYPE_VS] = c.type;
        ds[DS_SURFACE_FORMAT] = c.aa << 12;   // SET_SURFACE_FORMAT ANTI_ALIASING
        ++g_tests;
        if (((nv2a_raster_key(ds, ext, regs, c.scissor) & 0x20u) != 0u) != c.bit) { std::printf("FAIL window clip: %s\n", c.what); ++g_bad; }
    }
}

// The colour write's key words: the surface's colour format and the colour
// mask's enables; the raster word's smoothing bit only for a value that acts.
void color_write_words() {
    using namespace systems::xbox;
    static uint32_t regs[Nv2aXfLayout::VSTATE_REG_DWORDS];
    uint32_t ds[DRAW_STATE_DWORDS] = {}, ext[DRAW_EXT_DWORDS] = {};
    const Nv2aFsAxes axes;
    auto check = [&](bool ok, const char* what) { ++g_tests; if (!ok) { std::printf("FAIL colour write: %s\n", what); ++g_bad; } };
    ds[DS_SURFACE_FORMAT] = 0x2128u;   // (colour 8, with zeta, type and anti-aliasing fields set)
    ds[DS_COLOR_MASK] = 0xFE010100u;   // (red and green enabled, other bits set)
    Nv2aFsKey k = nv2a_fs_key_for(ds, ext, true, axes, 0, regs);
    check(k.sc[Nv2aFsKey::SURFACE_ON] == 1 && k.sc[Nv2aFsKey::SURFACE_COLOR] == 8, "surface colour format");
    check(k.sc[Nv2aFsKey::MASK_ON] == 1 && k.sc[Nv2aFsKey::MASK] == 0x00010100u, "colour mask enables");
    k = nv2a_fs_key_for(ds, ext, true, axes, 0, nullptr);   // (no vertex state: the generic raster word)
    check(!k.sc[Nv2aFsKey::SURFACE_ON] && !k.sc[Nv2aFsKey::MASK_ON], "generic without a raster word");
    const struct { uint32_t smc; bool bit; } sm[] = { {0, true}, {0xFFFF0000u, false}, {0xFFFF0001u, false}, {0xFFFE0000u, true},
                                                     {0xFFFF0010u, true}, {0xFFFF0100u, true} };
    for (const auto& c : sm) {
        regs[NV097_SET_SMOOTHING_CONTROL_VS] = c.smc;
        check(((nv2a_raster_key(ds, ext, regs) & 0x10u) != 0u) == c.bit, "smoothing bit");
    }
    regs[NV097_SET_SMOOTHING_CONTROL_VS] = 0xFFFF0000u;
    // RGB dead: the mask writes no RGB, or the blend weighs the source RGB by ZERO.
    const struct { uint32_t mask, blend, sf, df, eq, logic; bool bit; } rd[] = {
        {0x01000000u, 0, 0, 0, 0, 1, true},
        {0x01010101u, 0, 0, 0, 0, 0, false},
        {0x01010101u, 1, NV097_SET_BLEND_FUNC_SFACTOR_V_ZERO, NV097_SET_BLEND_FUNC_SFACTOR_V_ONE, NV097_SET_BLEND_EQUATION_V_FUNC_ADD, 0, true},
        {0x01010101u, 1, NV097_SET_BLEND_FUNC_SFACTOR_V_ZERO, NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_ALPHA, NV097_SET_BLEND_EQUATION_V_FUNC_REVERSE_SUBTRACT, 0, true},
        {0x01010101u, 1, NV097_SET_BLEND_FUNC_SFACTOR_V_ZERO, NV097_SET_BLEND_FUNC_SFACTOR_V_ONE, NV097_SET_BLEND_EQUATION_V_FUNC_ADD, 1, false},
        {0x01010101u, 0, NV097_SET_BLEND_FUNC_SFACTOR_V_ZERO, NV097_SET_BLEND_FUNC_SFACTOR_V_ONE, NV097_SET_BLEND_EQUATION_V_FUNC_ADD, 0, false},
        {0x01010101u, 1, NV097_SET_BLEND_FUNC_SFACTOR_V_ONE, NV097_SET_BLEND_FUNC_SFACTOR_V_ONE, NV097_SET_BLEND_EQUATION_V_FUNC_ADD, 0, false},
        {0x01010101u, 1, NV097_SET_BLEND_FUNC_SFACTOR_V_ZERO, NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_COLOR, NV097_SET_BLEND_EQUATION_V_FUNC_ADD, 0, false},
        {0x01010101u, 1, NV097_SET_BLEND_FUNC_SFACTOR_V_ZERO, NV097_SET_BLEND_FUNC_SFACTOR_V_ONE, NV097_SET_BLEND_EQUATION_V_MAX, 0, false},
        {0x01010101u, 1, NV097_SET_BLEND_FUNC_SFACTOR_V_ZERO, NV097_SET_BLEND_FUNC_SFACTOR_V_ONE, NV097_SET_BLEND_EQUATION_V_FUNC_ADD_SIGNED, 0, false},
    };
    for (const auto& c : rd) {
        ds[DS_COLOR_MASK] = c.mask; ds[DS_BLEND_ENABLE] = c.blend; ds[DS_BLEND_SFACTOR] = c.sf; ds[DS_BLEND_SFACTOR + 1] = c.df;
        ds[DS_BLEND_EQUATION] = c.eq; regs[NV097_SET_LOGIC_OP_ENABLE_VS] = c.logic;
        check(((nv2a_raster_key(ds, ext, regs) & RK_RGB_DEAD) != 0u) == c.bit, "RGB dead bit");
    }
    regs[NV097_SET_LOGIC_OP_ENABLE_VS] = 0;
}

// The cull word (nv2a_cull_key): the rasteriser drops a face exactly where
// the fragment shader's cull test (nv2a_draw.frag.glsl) kills its fragments.
void cull_word() {
    using namespace systems::xbox;
    uint32_t ds[DRAW_STATE_DWORDS] = {}, ext[DRAW_EXT_DWORDS] = {};
    const uint32_t faces[] = {0, NV097_SET_CULL_FACE_V_FRONT, NV097_SET_CULL_FACE_V_BACK, NV097_SET_CULL_FACE_V_FRONT_AND_BACK, 0x406u};
    const uint32_t fronts[] = {0, NV097_SET_FRONT_FACE_V_CW, NV097_SET_FRONT_FACE_V_CCW};
    const uint32_t fills[] = {0, NV097_SET_FRONT_POLYGON_MODE_V_POINT, NV097_SET_FRONT_POLYGON_MODE_V_LINE, NV097_SET_FRONT_POLYGON_MODE_V_FILL};
    for (uint32_t enable = 0; enable < 2; ++enable)
        for (uint32_t prim = 0; prim <= 10; ++prim)
            for (uint32_t fill : fills)
                for (uint32_t cf : faces)
                    for (uint32_t ff : fronts) {
                        ext[EXT_CULL_ENABLE] = enable; ds[DS_PRIMITIVE] = prim; ext[EXT_POLYGON_MODE] = fill;
                        ext[EXT_CULL_FACE] = cf; ext[EXT_FRONT_FACE] = ff;
                        const uint32_t k = nv2a_cull_key(ds, ext);
                        // The shader's test, for the pipeline's front (counter-clockwise, bit 0) and back (bit 1) faces.
                        const bool fill_mode = fill == NV097_SET_FRONT_POLYGON_MODE_V_POINT || fill == NV097_SET_FRONT_POLYGON_MODE_V_LINE;
                        for (uint32_t face = 0; face < 2; ++face) {
                            const bool ccw = face == 0;
                            const bool front = (ff == NV097_SET_FRONT_FACE_V_CCW) == ccw;
                            const bool killed = enable != 0 && prim > 4u && !fill_mode &&
                                                (cf == NV097_SET_CULL_FACE_V_FRONT_AND_BACK || (cf == NV097_SET_CULL_FACE_V_FRONT && front) ||
                                                 (cf == NV097_SET_CULL_FACE_V_BACK && !front));
                            ++g_tests;
                            if ((((k >> face) & 1u) != 0u) != killed) {
                                std::printf("FAIL cull word: enable %u prim %u fill %x cull %x front %x face %u\n", enable, prim, fill, cf, ff, face);
                                ++g_bad;
                            }
                        }
                    }
}

// The vertex word (nv2a_vert_key): a path of the draw vertex shader that
// the state takes (the shader's conditions, nv2a_draw.vert.glsl main())
// always has its bit.
void vert_word() {
    using namespace systems::xbox;
    static uint32_t regs[Nv2aXfLayout::VSTATE_REG_DWORDS];
    uint32_t ds[DRAW_STATE_DWORDS] = {}, ext[DRAW_EXT_DWORDS] = {};
    uint32_t seed = 12345u;
    auto rnd = [&seed](uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; };
    const uint32_t fills[] = {0, NV097_SET_FRONT_POLYGON_MODE_V_POINT, NV097_SET_FRONT_POLYGON_MODE_V_LINE, NV097_SET_FRONT_POLYGON_MODE_V_FILL};
    const uint32_t shades[] = {0, NV097_SET_SHADE_MODE_V_FLAT, NV097_SET_SHADE_MODE_V_SMOOTH};
    for (uint32_t n = 0; n < 200000; ++n) {
        const uint32_t prim = rnd(11), fill_reg = fills[rnd(4)], zmm = rnd(4), control0 = rnd(2) ? NV_PLACE(NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE) : 0u;
        const uint32_t off_fill = rnd(2), off_scale = rnd(2) ? 0x3F800000u : 0u, smoothing = rnd(3), psm = rnd(4) == 0, aa = rnd(3);
        const uint32_t shade = shades[rnd(3)];
        ds[DS_PRIMITIVE] = prim; ext[EXT_POLYGON_MODE] = fill_reg; ds[DS_ZMIN_MAX_CONTROL] = zmm; ext[EXT_CONTROL0] = control0;
        ds[DS_SURFACE_FORMAT] = aa << 12;   // SET_SURFACE_FORMAT ANTI_ALIASING
        regs[NV097_SET_SHADE_MODE_VS] = shade; regs[NV097_SET_POLYGON_OFFSET_FILL_ENABLE_VS] = off_fill;
        regs[NV097_SET_POLYGON_OFFSET_SCALE_FACTOR_VS] = off_scale; regs[NV097_SET_SMOOTHING_CONTROL_VS] = smoothing;
        regs[NV097_SET_POLY_SMOOTH_ENABLE_VS] = psm;
        bool cyl = false;
        for (unsigned t = 0; t < 4; ++t) { ext[EXT_TEX_ADDRESS + t] = rnd(8) == 0 ? rnd(0x40) : rnd(0x10); cyl = cyl || ((ext[EXT_TEX_ADDRESS + t] >> 4) & 1u); }
        const uint32_t k = nv2a_vert_key(ds, ext, regs);
        // The shader's conditions.
        const uint32_t fill = prim >= 5u ? fill_reg : NV097_SET_FRONT_POLYGON_MODE_V_FILL;
        const bool fill_line = fill == NV097_SET_FRONT_POLYGON_MODE_V_LINE, fill_point = fill == NV097_SET_FRONT_POLYGON_MODE_V_POINT;
        const bool line = (prim >= 2u && prim <= 4u) || fill_line, point = prim == 1u || fill_point;
        const bool flat_shade = !point && shade == NV097_SET_SHADE_MODE_V_FLAT;
        const bool near_far = NV_TEST(zmm, NV097_SET_ZMIN_MAX_CONTROL_CULL_NEAR_FAR_EN);   // (and more: a superset)
        const bool tri = prim >= 5u && !fill_line && !fill_point;
        const bool slope = tri && off_fill != 0u && off_scale != 0u;   // wslope or zslope
        const bool psmooth = tri && (smoothing & 0xFu) == 0u && (psm != 0u || aa == 1u || aa == 2u);
        const bool cyl_path = tri && cyl;
        const struct { bool taken; uint32_t bit; const char* what; } paths[] = {
            {line || point || fill_line || fill_point, 0x2u, "lines"}, {flat_shade, 0x4u, "flat"}, {near_far, 0x8u, "near / far"},
            {slope, 0x10u, "slope"}, {psmooth, 0x20u, "smoothing"}, {cyl_path, 0x40u, "cylinder wrap"}, {true, 0x1u, "keyed"} };
        for (const auto& p : paths) {
            ++g_tests;
            if (p.taken && !(k & p.bit)) { std::printf("FAIL vertex word: %s (prim %u fill %x)\n", p.what, prim, fill_reg); ++g_bad; }
        }
    }
}

} // namespace

// Over every colour format code, a sampling stage's word (format class
// neither generic nor none) has TK_NPOT exactly where nv_tex_setup() finds
// the format linear.
void linear_bits() {
    constexpr uint32_t TK_FMT_GENERIC = 0u, TK_FMT_NONE = 7u, TK_NPOT = 0x10000u;
    systems::xbox::glsl::TexDecode d;
    for (uint32_t cf = 0; cf < 0x100u; ++cf) {
        const uint32_t fmt = fmt_word(cf, 2, 1, false), w = key(1, fmt, EN, filt_word(1, 1));
        const uint32_t fc = (w >> 3) & 15u;
        if (fc == TK_FMT_GENERIC || fc == TK_FMT_NONE) continue;
        ++g_tests;
        const bool lin = d.nv_tex_setup(fmt, 0u, 0u, 0u, 0u).lin;
        if (((w & TK_NPOT) != 0u) != lin) {
            std::printf("FAIL format %02X: word %05X, linear %d\n", cf, w, int(lin));
            ++g_bad;
        }
    }
}

int main() {
    cases();
    linear_bits();
    window_clip();
    color_write_words();
    cull_word();
    vert_word();
    model();
    lean_words();
    std::printf("lean stages: %ld of the model's states, %ld of them sampled\n", g_lean, g_lean_sampled);
    std::printf("%ld tests, %ld failures\n", g_tests, g_bad);
    return g_bad == 0 ? 0 : 1;
}
