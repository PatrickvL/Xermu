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
//     can make at some LOD is allowed by the class.
#include <cstdint>
#include <cstdio>

#include "gpu/nv2a_fs_key.hpp"
#include "gpu/nv2a_fs_key_tex.hpp"

namespace {

long g_bad = 0, g_tests = 0;

constexpr uint32_t DS_TEX_FORMAT = 57, DS_TEX_CONTROL0 = 61, DS_TEX_FILTER = 65, EXT_TEX_ADDRESS = 8,
                   EXT_SHADER_STAGES = 12;

// am: SET_TEXTURE_ADDRESS (U [3:0], V [11:8], P [19:16]); host: the texture has a host image.
uint32_t key(uint32_t mode, uint32_t fmt, uint32_t c0, uint32_t filt, unsigned stage = 0, bool host = false,
             uint32_t am = 0x10101u) {
    uint32_t ds[128] = {}, ext[64] = {};
    ds[DS_TEX_FORMAT + stage] = fmt;
    ds[DS_TEX_CONTROL0 + stage] = c0;
    ds[DS_TEX_FILTER + stage] = filt;
    ext[EXT_SHADER_STAGES] = mode << (stage * 5u);
    ext[EXT_TEX_ADDRESS + stage] = am;
    return xbox::nv2a_tex_stage_key(ds, ext, stage, host);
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

void cases() {
    const uint32_t A4R4G4B4 = 0x04, A8R8G8B8 = 0x06, DXT1 = 0x0C, DXT5 = 0x0F, P8 = 0x0B, YUY2 = 0x24,
                   YB16YA16 = 0x33, Z24 = 0x2A, LU_A8R8G8B8 = 0x12;
    // Halo: A4R4G4B4 swizzled, PROJECT2D, TENT_TENT_LOD (6) / TENT (2), mips.
    expect("A4R4G4B4 trilinear", key(1, fmt_word(A4R4G4B4, 2, 8, false), EN, filt_word(6, 2)), word(2, 1, 3));
    expect("DXT1 bilinear one level", key(1, fmt_word(DXT1, 2, 1, false), EN, filt_word(6, 2)), word(2, 3, 2));
    expect("DXT5 mip nearest", key(1, fmt_word(DXT5, 2, 4, false), EN, filt_word(4, 2)), word(2, 3, 2));
    // Gauntlet: P8 bilinear.
    expect("P8 bilinear", key(1, fmt_word(P8, 2, 1, false), EN, filt_word(2, 2)), word(2, 4, 2));
    expect("point", key(1, fmt_word(A8R8G8B8, 2, 4, false), EN, filt_word(3, 1)), word(2, 1, 1));
    expect("point, NEAREST_MIPMAP_LINEAR one level", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(5, 1)),
           word(2, 1, 1));
    expect("NEAREST_MIPMAP_LINEAR levels", key(1, fmt_word(A8R8G8B8, 2, 4, false), EN, filt_word(5, 1)),
           word(2, 1, 3));
    // A linear format has one level whatever the format's level count.
    expect("LU_A8R8G8B8 trilinear filter", key(1, fmt_word(LU_A8R8G8B8, 2, 4, false), EN, filt_word(6, 2)),
           word(2, 1, 2));
    expect("convolution mag", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(2, 4)), word(2, 1, 0));
    expect("convolution min", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(7, 2)), word(2, 1, 0));
    expect("3D bilinear", key(2, fmt_word(A8R8G8B8, 3, 1, false), EN, filt_word(2, 2)), word(2, 1, 0));
    expect("3D point", key(2, fmt_word(A8R8G8B8, 3, 1, false), EN, filt_word(1, 1)), word(2, 1, 1));
    expect("cube map", key(3, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2)), word(3, 1, 2));
    expect("PROJECT2D of a cube map", key(1, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2)), word(3, 1, 2));
    expect("cube mode of a 2D texture", key(3, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(2, 2)), word(0, 1, 2));
    expect("PROJECT3D of a cube map", key(2, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2)), word(0, 1, 2));
    expect("YUY2", key(1, fmt_word(YUY2, 2, 1, false), EN, filt_word(2, 2)), word(2, 5, 2));
    expect("YB16YA16", key(1, fmt_word(YB16YA16, 2, 1, false), EN, filt_word(2, 2)), word(2, 2, 2));
    expect("Z24 shadow", key(2, fmt_word(Z24, 2, 1, false), EN, filt_word(2, 2)), word(2, 6, 2));
    expect("colour key", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN | 2u, filt_word(2, 2)), word(2, 1, 2) | 0x400u);
    expect("signed", key(1, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(2, 2, 6)), word(2, 1, 2) | 0x800u);
    expect("disabled 2D", key(1, fmt_word(A8R8G8B8, 2, 1, false), 0, filt_word(2, 2)), word(1, 7, 1));
    expect("NONE", key(0, fmt_word(DXT1, 2, 1, false), EN, filt_word(6, 2)), word(1, 7, 1));
    expect("PASS_THROUGH", key(4, fmt_word(DXT1, 2, 1, false), EN, filt_word(6, 2)), word(1, 7, 1));
    expect("CLIP_PLANE", key(5, fmt_word(DXT1, 2, 1, false), EN, filt_word(6, 2)), word(1, 7, 1));
    expect("bump env map", key(6, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(2, 2)), word(0, 1, 2));
    expect("dot ST disabled", key(9, fmt_word(A8R8G8B8, 2, 1, false), 0, filt_word(2, 2)), word(0, 7, 1));
    expect("DOT_ZW", key(10, fmt_word(A8R8G8B8, 2, 1, false), EN, filt_word(2, 2)), word(0, 7, 1));
    expect("stage 3", key(1, fmt_word(DXT1, 2, 1, false), EN, filt_word(2, 2), 3), word(2, 3, 2));

    // Bit 9 (host image): only with a host image and a state the device's
    // sampler covers.
    const uint32_t H = 0x200u;
    const uint32_t a8 = fmt_word(A8R8G8B8, 2, 4, false);
    expect("host trilinear", key(1, a8, EN, filt_word(6, 2), 0, true), word(2, 1, 3) | H);
    expect("host, no image", key(1, a8, EN, filt_word(6, 2), 0, false), word(2, 1, 3));
    expect("host point", key(1, a8, EN, filt_word(3, 1), 2, true), word(2, 1, 1) | H);
    expect("host DXT1", key(1, fmt_word(DXT1, 2, 1, false), EN, filt_word(2, 2), 1, true), word(2, 3, 2) | H);
    expect("host P8", key(1, fmt_word(P8, 2, 1, false), EN, filt_word(2, 2), 0, true), word(2, 4, 2) | H);
    expect("host mirror U, clamp V", key(1, a8, EN, filt_word(6, 2), 0, true, 0x302u), word(2, 1, 3) | H);
    expect("host PROJECT3D", key(2, a8, EN, filt_word(6, 2), 0, true), word(2, 1, 3) | H);
    expect("host border U", key(1, a8, EN, filt_word(6, 2), 0, true, 0x104u), word(2, 1, 3));
    expect("host OGL clamp V", key(1, a8, EN, filt_word(6, 2), 0, true, 0x501u), word(2, 1, 3));
    expect("host address 0", key(1, a8, EN, filt_word(6, 2), 0, true, 0x100u), word(2, 1, 3));
    expect("host colour key", key(1, a8, EN | 1u, filt_word(6, 2), 0, true), word(2, 1, 3) | 0x400u);
    expect("host signed", key(1, a8, EN, filt_word(6, 2, 1), 0, true), word(2, 1, 3) | 0x800u);
    expect("host convolution", key(1, a8, EN, filt_word(7, 2), 0, true), word(2, 1, 0));
    expect("host cube mode", key(3, fmt_word(A8R8G8B8, 2, 1, true), EN, filt_word(2, 2), 0, true), word(3, 1, 2));
    expect("host bump env map", key(6, a8, EN, filt_word(2, 2), 0, true), word(0, 1, 2));
    expect("host YB16YA16", key(1, fmt_word(YB16YA16, 2, 1, false), EN, filt_word(2, 2), 0, true), word(2, 2, 2));
    expect("host Z24", key(1, fmt_word(Z24, 2, 1, false), EN, filt_word(2, 2), 0, true), word(2, 6, 2));
    expect("host disabled", key(1, a8, 0, filt_word(2, 2), 0, true), word(1, 7, 1));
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
        // The modes past 5 (and any unknown one) run code only the generic class keeps.
        if (mode > 5 && mc != 0) fail("mode past 5 not generic");
        if (samples && (mc == 1 || fc == 7)) fail("sampled stage classed as no sample");
        if (!samples && mc == 1 && fc != 7) fail("unsampled stage with a format class");
        if (!samples) continue;
        // sample_stage(): cube face selection for mode 3 or PROJECT2D of a cube map.
        const bool face = mode == 3 || (mode == 1 && cube) || mode == 11 || mode == 12 || mode == 14 || mode == 18;
        if (face && mc != 0 && mc != 3) fail("cube face selection not allowed");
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
            if (!conv && linear && dims == 3 && kc != 0) fail("8-texel filter not generic");
            if (two && kc != 0 && kc != 3) fail("two levels not allowed");
        }
    }
}


// The renderer's per-draw-slot key memo reuses a cached Nv2aFsKey when
// nv2a_fs_inputs_match() accepts the current snapshot.  That is only safe if
// the comparison covers every word the key reads: whenever a changed
// snapshot yields a different key, the comparison must reject it.  Check
// every ds/ext dword of several random states under each axis combination.
void memo() {
    uint32_t seed = 0x12345678u;
    auto rnd = [&seed]() { seed = seed * 1664525u + 1013904223u; return seed; };
    const xbox::Nv2aFsAxes axes[3] = {{true, true}, {true, false}, {false, true}};
    for (int rep = 0; rep < 4; ++rep) {
        uint32_t ds[128], ext[64];
        for (uint32_t& v : ds) v = rnd();
        for (uint32_t& v : ext) v = rnd();
        // Plausible combiner stage counts and host masks too.
        ds[20] = (ds[20] & ~0xFFu) | uint32_t(1 + rnd() % 8);
        for (int a = 0; a < 3; ++a) {
            const uint32_t host = rnd() & 0xFu;
            const bool tc = (rnd() & 1) != 0;
            const xbox::Nv2aFsKey k0 = xbox::nv2a_fs_key_for(ds, ext, tc, axes[a], host);
            xbox::Nv2aFsKeyInputs in;
            xbox::nv2a_fs_inputs_for(in, ds, ext);
            ++g_tests;
            if (!xbox::nv2a_fs_inputs_match(in, ds, ext, axes[a])) {
                std::printf("FAIL memo: same state does not match\n");
                ++g_bad;
            }
            auto probe = [&](uint32_t* block, unsigned i) {
                const uint32_t save = block[i];
                block[i] = save ^ 0x9E3779B9u;
                const xbox::Nv2aFsKey k1 = xbox::nv2a_fs_key_for(ds, ext, tc, axes[a], host);
                const bool m1 = xbox::nv2a_fs_inputs_match(in, ds, ext, axes[a]);
                ++g_tests;
                if (k1 != k0 && m1) {
                    std::printf("FAIL memo: dword %u changed the key but matched\n", i);
                    ++g_bad;
                }
                block[i] = save;
            };
            for (unsigned i = 0; i < 128; ++i) probe(ds, i);
            for (unsigned i = 0; i < 64; ++i) probe(ext, i);
        }
    }
}

} // namespace

int main() {
    cases();
    model();
    memo();
    std::printf("%ld tests, %ld failures\n", g_tests, g_bad);
    return g_bad == 0 ? 0 : 1;
}
