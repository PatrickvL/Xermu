// nv2a_fs_key.hpp -- the specialisation key of the NV2A draw fragment shader.
//
// A key holds one 32-bit value per specialisation constant of
// nv2a_draw.frag.glsl / nv2a_texel.glsl (index = constant_id); 0 means
// "generic" (read the value from the draw's state at run time, as the uber
// shader does).  The all-zero key (with TC_ON) is the uber pipeline; the
// renderer builds the other keys' pipelines in the background and draws with
// the uber pipeline until a variant is ready (nv2a_vk_renderer.cpp, FS
// variants).
//
// Index ranges:
//   0        RASTER: the seldom used parts of the fragment's path the draw
//            can reach (nv2a_raster_key(); nv2a_draw.frag.glsl SC_RASTER)
//   1        CULL, 2 VERT (no fragment shader constants)
//   6 - 9    the colour write's state (nv2a_draw.frag.glsl SC_SURFACE_ON ..
//            SC_MASK): the surface's colour format and the colour mask
//   10       MSAA: the raster mode of an anti-aliased surface (nv2a_common.glsl
//            MSAA_*; the vertex shader's constant 10 too): set by the
//            renderer per batch, also in the uber pipelines' constants
//   3 - 5, 11 - 14  reserved (render-perf)
//   15       OPT_COST: the GPU time model counts the draws' pixels (a
//            renderer switch, as 21)
//   16       TC_ON: the texture cache's paths compiled in (texcache)
//   17 - 20  per texture stage: the sample-path class word (texcache,
//            nv2a_tex_stage_key)
//   21       OPT_ISUM_BYTES: the integer filter sums decoded bytes (a
//            renderer switch, set in every pipeline's constants, not part
//            of a draw's key)
//   22       OPT_TEXREC: the texture layout from the draw's texture record
//            (a renderer switch, as 21)
//   23       OPT_LEAN: the lean pipeline's shader (set by the renderer for
//            that pipeline only, not part of a draw's key)
//   24 - 31  reserved (texcache)
//   32 - 68  the combiner configuration (see nv2a_draw.frag.glsl SC_COMB_*)
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "nv2a_xf_class.hpp"
#include "shaders/nv2a_regs.h"
#include "shaders/nv2a_slots.h"
// The texture stage's class word for key index TEX_STAGE + stage (texcache,
// nv2a_fs_key_tex.hpp): nv2a_tex_stage_key(ds, ext, stage, host_image), 0 = generic.
#if __has_include("nv2a_fs_key_tex.hpp")
#include "nv2a_fs_key_tex.hpp"
#define NV2A_FS_KEY_TEX 1
#endif

namespace systems::inline microsoft::xbox {
#ifndef NV2A_FS_KEY_TEX
inline uint32_t nv2a_tex_stage_key(const uint32_t*, const uint32_t*, unsigned, bool = false) { return 0; }
inline bool nv2a_tex_lean_ok(uint32_t) { return false; }
inline bool nv2a_tex_host_class(const uint32_t*, const uint32_t*, unsigned) { return false; }
inline bool nv2a_tex_samples(const uint32_t*, const uint32_t*, unsigned) { return true; }
#endif

struct Nv2aFsKey {
    static constexpr uint32_t COUNT = 69;
    static constexpr uint32_t RASTER = 0;
    static constexpr uint32_t CULL = 1;                // (the rasteriser's, no shader constant)
    static constexpr uint32_t VERT = 2;                // (the vertex shader's constant 5)
    static constexpr uint32_t SURFACE_ON = 6, SURFACE_COLOR = 7;     // SET_SURFACE_FORMAT COLOR
    static constexpr uint32_t MASK_ON = 8, MASK = 9;                 // SET_COLOR_MASK's four enables
    static constexpr uint32_t MSAA = 10;               // the batch's raster mode (renderer)
    static constexpr uint32_t OPT_COST = 15;
    static constexpr uint32_t TC_ON = 16;
    static constexpr uint32_t TEX_STAGE = 17;          // + stage
    static constexpr uint32_t OPT_ISUM_BYTES = 21;
    static constexpr uint32_t OPT_TEXREC = 22;
    static constexpr uint32_t OPT_LEAN = 23;
    static constexpr uint32_t COMB_ON = 32, COMB_STAGES = 33, COMB_CONTROL = 34;
    static constexpr uint32_t COMB_CICW = 35, COMB_COCW = 43, COMB_AICW = 51, COMB_AOCW = 59;   // + stage
    static constexpr uint32_t COMB_CW0 = 67, COMB_CW1 = 68;

    uint32_t sc[COUNT] = {};

    bool operator==(const Nv2aFsKey& o) const { return std::memcmp(sc, o.sc, sizeof sc) == 0; }
    bool operator!=(const Nv2aFsKey& o) const { return !(*this == o); }
    // The uber pipeline's key (TC_ON and the raster mode aside, every value generic).
    bool generic() const {
        for (uint32_t i = 0; i < COUNT; ++i)
            if (i != TC_ON && i != MSAA && sc[i] != 0) return false;
        return true;
    }
    // (Four independent multiply chains over dword pairs, then mixed: a
    // quarter of one chain's latency.  Any COUNT.)
    size_t hash() const {
        constexpr uint64_t K = 0x9E3779B97F4A7C15ull;
        uint64_t h[4] = {K, K + 1, K + 2, K + 3};
        uint32_t i = 0;
        for (; i + 8 <= COUNT; i += 8)
            for (uint32_t j = 0; j < 4; ++j) {
                uint64_t v;
                std::memcpy(&v, sc + i + 2 * j, sizeof v);
                h[j] = (h[j] ^ v) * K;
            }
        for (; i < COUNT; ++i) h[i & 3] = (h[i & 3] ^ sc[i]) * K;
        uint64_t r = h[0] ^ (h[1] << 16 | h[1] >> 48) ^ (h[2] << 32 | h[2] >> 32) ^ (h[3] << 48 | h[3] >> 16);
        r = (r ^ (r >> 29)) * K;
        return size_t(r ^ (r >> 32));
    }
};
struct Nv2aFsKeyHash { size_t operator()(const Nv2aFsKey& k) const { return k.hash(); } };


// Which axes the key builder fills (XERMU_FS_VARIANTS: 0 = none, i.e. the uber
// pipeline only; default all).
struct Nv2aFsAxes { bool combiner = true, texture = true, raster = true; };

// The raster word of a draw (key index RASTER; nv2a_draw.frag.glsl RK_*):
// bit 0 set, and a part's bit whenever the draw's state lets that part act
// (a set bit only keeps code in).  ds / ext: the draw's snapshot and
// extension record; regs: its vertex state version (a register at its
// NAME_VS, nv2a_slots.h), or null (generic).
// scissor: the rectangle the draw's fragments are bound to, [x, y, width,
// height] in surface samples (the batch's surface clip), or null (none).
// RGB dead (RASTER bit RK_RGB_DEAD, nv2a_draw.frag.glsl): no channel the
// draw stores depends on the final combiner's RGB (only its alpha, for the
// alpha test, the smoothing and the stored alpha), so the shader may leave
// it 0 and the compiler drop every RGB term that feeds no alpha.  Either the
// colour mask writes none of R, G, B (each channel of the blend, logic op
// and dither reads only its own), or the blend (no logic op replacing it)
// weighs the source by ZERO in an equation that multiplies it by its factor
// (ADD, SUBTRACT, REVERSE_SUBTRACT; not MIN, MAX or the signed ones), and
// the destination factor reads no source RGB.  (The combiner's colour is
// finite, q8(), so its product with 0 is 0 either way.)  Unlike the other
// bits, a set bit takes code out.
constexpr uint32_t RK_RGB_DEAD = 0x20000u;
// Line (RASTER bit RK_LINE): a LINES / LINE_LOOP / LINE_STRIP draw, or
// polygons in the LINE mode, with SET_SMOOTHING_CONTROL's multisample enable
// clear: the aliased line's pixel test.
constexpr uint32_t RK_LINE = 0x40000u;
inline bool nv2a_rgb_dead(const uint32_t* ds, bool logic_op) {
    using namespace nv2a_rec;
    constexpr uint32_t rgb = NV_PLACE(NV097_SET_COLOR_MASK_RED_WRITE_ENABLE) | NV_PLACE(NV097_SET_COLOR_MASK_GREEN_WRITE_ENABLE) |
                             NV_PLACE(NV097_SET_COLOR_MASK_BLUE_WRITE_ENABLE);
    if ((ds[DS_COLOR_MASK] & rgb) == 0u) return true;
    const uint32_t eq = ds[DS_BLEND_EQUATION], df = ds[DS_BLEND_SFACTOR + 1u];
    return ds[DS_BLEND_ENABLE] && !logic_op && ds[DS_BLEND_SFACTOR] == NV097_SET_BLEND_FUNC_SFACTOR_V_ZERO &&
           (eq == NV097_SET_BLEND_EQUATION_V_FUNC_ADD || eq == NV097_SET_BLEND_EQUATION_V_FUNC_SUBTRACT ||
            eq == NV097_SET_BLEND_EQUATION_V_FUNC_REVERSE_SUBTRACT) &&
           df != NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_COLOR && df != NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_SRC_COLOR;
}

// Alpha blend (RASTER bit RK_BLEND_ALPHA, nv2a_draw.frag.glsl): the blend
// is on with SRC_ALPHA, ONE_MINUS_SRC_ALPHA and FUNC_ADD, the common one;
// the shader then takes these factors as constants (no factor switches).
constexpr uint32_t RK_BLEND_ALPHA = 0x80000u;
inline bool nv2a_blend_alpha(const uint32_t* ds) {
    using namespace nv2a_rec;
    return ds[DS_BLEND_ENABLE] && ds[DS_BLEND_SFACTOR] == NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_ALPHA &&
           ds[DS_BLEND_SFACTOR + 1u] == NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_SRC_ALPHA &&
           ds[DS_BLEND_EQUATION] == NV097_SET_BLEND_EQUATION_V_FUNC_ADD;
}

// Fixed depth (RASTER bit RK_ZFIXED, nv2a_draw.frag.glsl): CONTROL0 has
// neither the float zeta format nor perspective (w) depth; the shader then
// compiles neither path of fragment_depth().
constexpr uint32_t RK_ZFIXED = 0x100000u;
constexpr uint32_t NV2A_ZFIXED_OFF = NV_PLACE(NV097_SET_CONTROL0_Z_FORMAT) | NV_PLACE(NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE);

inline uint32_t nv2a_raster_key(const uint32_t* ds, const uint32_t* ext, const uint32_t* regs,
                                const uint32_t* scissor = nullptr) {
    using namespace nv2a_rec;
    if (!regs) return 0;
    uint32_t k = 1;
    if (ext[EXT_TWO_SIDE_LIGHT] & 1u) k |= 0x2u;                                    // SET_TWO_SIDE_LIGHT_EN
    if (regs[NV097_SET_LINE_SMOOTH_ENABLE_VS]) k |= 0x4u;
    // Polygon smoothing, or an anti-aliased surface with the multisample
    // enable off: the coverage test (nv2a_draw.vert.glsl v_psc).
    if (regs[NV097_SET_POLY_SMOOTH_ENABLE_VS] || (NV_GET(ds[DS_SURFACE_FORMAT], NV097_SET_SURFACE_FORMAT_ANTI_ALIASING) != 0u &&
                                              (regs[NV097_SET_SMOOTHING_CONTROL_VS] & 0xFu) == 0u)) k |= 0x8u;
    // SET_SMOOTHING_CONTROL acts on a fragment only with a sample write
    // mask bit clear, alpha to coverage or alpha opaque (smoothing_control()).
    const uint32_t smc = regs[NV097_SET_SMOOTHING_CONTROL_VS];
    if ((NV_GET(smc, NV097_SET_SMOOTHING_CONTROL_SAMPLE_MASKS) != NV_FIELD_MASK(NV097_SET_SMOOTHING_CONTROL_SAMPLE_MASKS) ||
                NV_TEST(smc, NV097_SET_SMOOTHING_CONTROL_ALPHA_TO_COVERAGE) || NV_TEST(smc, NV097_SET_SMOOTHING_CONTROL_ALPHA_OPAQUE))) k |= 0x10u;
    // The window clip passes every pixel when its type is inclusive and a
    // rectangle spans all 12 bits of both axes, or every pixel the scissor
    // lets through ([sx0, sx1] x [sy0, sy1], in the clip's units: a pixel
    // is 2 x 1 or 2 x 2 samples of an anti-aliased surface).
    bool clip = NV_TEST(regs[NV097_SET_WINDOW_CLIP_TYPE_VS], NV097_SET_WINDOW_CLIP_TYPE_EXCLUSIVE);
    if (!clip) {
        clip = true;
        const bool sc = scissor && scissor[2] && scissor[3];
        const uint32_t aa = NV_GET(ds[DS_SURFACE_FORMAT], NV097_SET_SURFACE_FORMAT_ANTI_ALIASING);
        const uint32_t ax = aa == NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_CENTER_CORNER_2 ||
                            aa == NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_SQUARE_OFFSET_4 ? 1u : 0u;
        const uint32_t ay = aa == NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_SQUARE_OFFSET_4 ? 1u : 0u;
        const uint32_t sx0 = sc ? scissor[0] >> ax : 0u, sx1 = sc ? (scissor[0] + scissor[2] - 1u) >> ax : 0u;
        const uint32_t sy0 = sc ? scissor[1] >> ay : 0u, sy1 = sc ? (scissor[1] + scissor[3] - 1u) >> ay : 0u;
        for (uint32_t i = 0; i < 8 && clip; ++i) {
            const uint32_t h = regs[NV097_SET_WINDOW_CLIP_HORIZONTAL_VS + i], v = regs[NV097_SET_WINDOW_CLIP_VERTICAL_VS + i];
            const uint32_t h0 = NV_GET(h, NV097_SET_WINDOW_CLIP_HORIZONTAL_XMIN), h1 = NV_GET(h, NV097_SET_WINDOW_CLIP_HORIZONTAL_XMAX);
            const uint32_t v0 = NV_GET(v, NV097_SET_WINDOW_CLIP_VERTICAL_YMIN), v1 = NV_GET(v, NV097_SET_WINDOW_CLIP_VERTICAL_YMAX);
            if ((h0 ^ h1) == 0xFFFu && (h0 == 0 || h1 == 0) && (v0 ^ v1) == 0xFFFu && (v0 == 0 || v1 == 0)) clip = false;
            if (sc && (h0 < h1 ? h0 : h1) <= sx0 && (h0 < h1 ? h1 : h0) >= sx1 &&
                (v0 < v1 ? v0 : v1) <= sy0 && (v0 < v1 ? v1 : v0) >= sy1) clip = false;
        }
    }
    if (clip) k |= 0x20u;
    if (ds[DS_STIPPLE_CONTROL]) k |= 0x40u;
    if (regs[NV097_SET_LOGIC_OP_ENABLE_VS]) k |= 0x80u;
    if (NV_GET(ext[EXT_CONTROL0], NV097_SET_CONTROL0_COLOR_SPACE_CONVERT)) k |= 0x100u;
    if (ext[EXT_STENCIL_TEST] && ext[EXT_ZETA_KIND] == 2u) k |= 0x200u;                      // stencil test, a Z24S8 zeta
    if (regs[NV097_SET_POLYGON_OFFSET_POINT_ENABLE_VS] | regs[NV097_SET_POLYGON_OFFSET_LINE_ENABLE_VS] |
        regs[NV097_SET_POLYGON_OFFSET_FILL_ENABLE_VS]) k |= 0x400u;
    if (ext[EXT_TWO_SIDE_LIGHT] & 2u) k |= 0x800u;                                  // SET_ZPASS_PIXEL_COUNT_ENABLE
    if (ext[EXT_ALPHA_TEST]) k |= 0x1000u;                                      // SET_ALPHA_TEST_ENABLE
    if (ds[DS_DEPTH_TEST] && ext[EXT_ZETA_KIND]) k |= 0x2000u;                            // depth test, a zeta
    if (ds[DS_BLEND_ENABLE]) k |= 0x4000u;                                       // SET_BLEND_ENABLE
    if (regs[NV097_SET_DITHER_ENABLE_VS] && NV_GET(ds[DS_SURFACE_FORMAT], NV097_SET_SURFACE_FORMAT_COLOR) <= 3u) k |= 0x8000u;   // a 16-bit colour surface
    if (nv2a_rgb_dead(ds, (k & 0x80u) != 0u)) k |= RK_RGB_DEAD;
    if ((smc & 0xFu) == 0u && ds[DS_PRIMITIVE] >= NV097_SET_BEGIN_END_OP_LINES &&
        (ds[DS_PRIMITIVE] <= NV097_SET_BEGIN_END_OP_LINE_STRIP || ext[EXT_POLYGON_MODE] == NV097_SET_FRONT_POLYGON_MODE_V_LINE)) k |= RK_LINE;
    if (nv2a_blend_alpha(ds)) k |= RK_BLEND_ALPHA;
    if ((ext[EXT_CONTROL0] & NV2A_ZFIXED_OFF) == 0u) k |= RK_ZFIXED;
    return k;
}

// Early depth (RASTER bit RK_EARLY_DEPTH, nv2a_draw.frag.glsl): a fragment
// whose depth fails against the zeta value it reads before its colour
// fails at its turn in the interlock too, when no depth in the zeta target
// rose since the render pass began (every draw before it in the pass
// passes nv2a_depth_never_rises()): the value it read is then never below
// the one it meets.  Such a fragment then changes nothing when the draw
// has a LESS or LEQUAL depth test, takes its depth from the rasteriser (no
// DOT_ZW stage) and writes no stencil where the depth fails: no stencil
// write, or KEEP for both a failed stencil test and a failed depth test
// (the ZPASS op is a passing fragment's only), so its colour may go
// uncomputed.
constexpr uint32_t RK_EARLY_DEPTH = 0x10000u;
inline bool nv2a_depth_never_rises(const uint32_t* ds, const uint32_t* ext) {
    using namespace nv2a_rec;
    return !ds[DS_DEPTH_TEST] || !ext[EXT_ZETA_KIND] || !ds[DS_DEPTH_MASK] ||
           (ds[DS_DEPTH_FUNC] >= NV097_SET_DEPTH_FUNC_V_NEVER && ds[DS_DEPTH_FUNC] <= NV097_SET_DEPTH_FUNC_V_LEQUAL);
}
inline bool nv2a_early_depth_ok(const uint32_t* ds, const uint32_t* ext) {
    using namespace nv2a_rec;
    static_assert(EXT_STENCIL_OP_FAIL == EXT_STENCIL_FUNC + (NV097_SET_STENCIL_OP_FAIL - NV097_SET_STENCIL_FUNC) / 4u &&
                  EXT_STENCIL_OP_ZFAIL == EXT_STENCIL_OP_FAIL + 1u);
    const uint32_t stages = ext[EXT_SHADER_STAGES];
    return ds[DS_DEPTH_TEST] && ext[EXT_ZETA_KIND] &&
           (ds[DS_DEPTH_FUNC] == NV097_SET_DEPTH_FUNC_V_LESS || ds[DS_DEPTH_FUNC] == NV097_SET_DEPTH_FUNC_V_LEQUAL) &&
           !(ext[EXT_STENCIL_TEST] && ext[EXT_ZETA_KIND] == 2u && NV_TEST(ext[EXT_CONTROL0], NV097_SET_CONTROL0_STENCIL_WRITE_ENABLE) &&
             (ext[EXT_STENCIL_MASK] & 0xFFu) != 0u &&
             (ext[EXT_STENCIL_OP_FAIL] != NV097_SET_STENCIL_OP_V_KEEP || ext[EXT_STENCIL_OP_ZFAIL] != NV097_SET_STENCIL_OP_V_KEEP)) &&
           NV_GET(stages, NV097_SET_SHADER_STAGE_PROGRAM_STAGE2) != NV097_SET_SHADER_STAGE_PROGRAM_STAGE2_DOT_ZW &&
           NV_GET(stages, NV097_SET_SHADER_STAGE_PROGRAM_STAGE3) != NV097_SET_SHADER_STAGE_PROGRAM_STAGE3_DOT_ZW;
}

// The cull word of a draw (key index CULL): the faces the rasteriser drops,
// in the pipeline's terms (VkCullModeFlagBits: bit 0 its front faces,
// counter-clockwise on screen, bit 1 its back faces); 0 = none.  Exactly the
// faces the fragment shader's cull test kills (nv2a_draw.frag.glsl): only
// filled polygons (points, lines and the LINE / POINT fill modes are drawn
// as triangles of their own winding).
inline uint32_t nv2a_cull_key(const uint32_t* ds, const uint32_t* ext) {
    using namespace nv2a_rec;
    if (!ext[EXT_CULL_ENABLE] || ds[DS_PRIMITIVE] <= NV097_SET_BEGIN_END_OP_LINE_STRIP) return 0;
    if (ext[EXT_POLYGON_MODE] == NV097_SET_FRONT_POLYGON_MODE_V_POINT || ext[EXT_POLYGON_MODE] == NV097_SET_FRONT_POLYGON_MODE_V_LINE) return 0;
    const bool ccw_front = ext[EXT_FRONT_FACE] == NV097_SET_FRONT_FACE_V_CCW;
    switch (ext[EXT_CULL_FACE]) {
    case NV097_SET_CULL_FACE_V_FRONT: return ccw_front ? 1u : 2u;
    case NV097_SET_CULL_FACE_V_BACK: return ccw_front ? 2u : 1u;
    case NV097_SET_CULL_FACE_V_FRONT_AND_BACK: return 3u;
    default: return 0;
    }
}

// The vertex word of a draw (key index VERT, nv2a_draw.vert.glsl SC_VERT):
// bit 0 set, and a bit for each path of the draw vertex shader that the
// draw's state could take (the shader still tests the state itself).
inline uint32_t nv2a_vert_key(const uint32_t* ds, const uint32_t* ext, const uint32_t* regs) {
    using namespace nv2a_rec;
    uint32_t k = 1;
    if (ds[DS_PRIMITIVE] <= NV097_SET_BEGIN_END_OP_LINE_STRIP || ext[EXT_POLYGON_MODE] == NV097_SET_FRONT_POLYGON_MODE_V_POINT ||
        ext[EXT_POLYGON_MODE] == NV097_SET_FRONT_POLYGON_MODE_V_LINE) k |= 0x2u;
    if (regs[NV097_SET_SHADE_MODE_VS] == NV097_SET_SHADE_MODE_V_FLAT) k |= 0x4u;
    if (NV_TEST(ds[DS_ZMIN_MAX_CONTROL], NV097_SET_ZMIN_MAX_CONTROL_CULL_NEAR_FAR_EN)) k |= 0x8u;
    if (regs[NV097_SET_POLYGON_OFFSET_FILL_ENABLE_VS] && regs[NV097_SET_POLYGON_OFFSET_SCALE_FACTOR_VS]) k |= 0x10u;
    if ((regs[NV097_SET_SMOOTHING_CONTROL_VS] & 0xFu) == 0u &&
        (regs[NV097_SET_POLY_SMOOTH_ENABLE_VS] || NV_GET(ds[DS_SURFACE_FORMAT], NV097_SET_SURFACE_FORMAT_ANTI_ALIASING) != 0u)) k |= 0x20u;
    for (unsigned t = 0; t < 4; ++t)
        if (NV_TEST(ext[EXT_TEX_ADDRESS + t], NV097_SET_TEXTURE_ADDRESS_CYLWRAP_U)) return k | 0x40u;
    return k;
}

// The key of a draw: ds / ext as above; tc_on = the texture cache's paths;
// host_mask: bit t, stage t's texture has a host image this batch (the
// texture cache's, Nv2aTexCache::host_mask(); 0: none).
inline Nv2aFsKey nv2a_fs_key_for(const uint32_t* ds, const uint32_t* ext, bool tc_on, const Nv2aFsAxes& axes,
                                 uint32_t host_mask = 0, const uint32_t* regs = nullptr,
                                 const uint32_t* scissor = nullptr) {
    Nv2aFsKey k;
    k.sc[Nv2aFsKey::TC_ON] = tc_on ? 1u : 0u;
    if (axes.raster) k.sc[Nv2aFsKey::RASTER] = nv2a_raster_key(ds, ext, regs, scissor);
    if (k.sc[Nv2aFsKey::RASTER]) {
        k.sc[Nv2aFsKey::CULL] = nv2a_cull_key(ds, ext);
        k.sc[Nv2aFsKey::VERT] = nv2a_vert_key(ds, ext, regs);
        // The colour write's state, as the shader reads it from the snapshot.
        using namespace nv2a_rec;
        k.sc[Nv2aFsKey::SURFACE_ON] = 1;
        k.sc[Nv2aFsKey::SURFACE_COLOR] = NV_GET(ds[DS_SURFACE_FORMAT], NV097_SET_SURFACE_FORMAT_COLOR);
        k.sc[Nv2aFsKey::MASK_ON] = 1;
        k.sc[Nv2aFsKey::MASK] = ds[DS_COLOR_MASK] &
            (NV_PLACE(NV097_SET_COLOR_MASK_RED_WRITE_ENABLE) | NV_PLACE(NV097_SET_COLOR_MASK_GREEN_WRITE_ENABLE) |
             NV_PLACE(NV097_SET_COLOR_MASK_BLUE_WRITE_ENABLE) | NV_PLACE(NV097_SET_COLOR_MASK_ALPHA_WRITE_ENABLE));
    }
    if (axes.texture)
        for (unsigned t = 0; t < 4; ++t) k.sc[Nv2aFsKey::TEX_STAGE + t] = nv2a_tex_stage_key(ds, ext, t, (host_mask >> t) & 1u);
    if (axes.combiner) {
        // Snapshot dwords (nv2a_common.glsl DS_*): 20 COMBINER_CONTROL, 21 /
        // 29 / 37 / 45 + s colour / alpha input and output words, 108 / 109
        // the final combiner's.  Only the stages in use count.
        const uint32_t control = ds[nv2a_rec::DS_COMBINER_CONTROL];
        uint32_t stages = control & 0xFFu;
        stages = stages < 1 ? 1 : stages > 8 ? 8 : stages;
        k.sc[Nv2aFsKey::COMB_ON] = 1;
        k.sc[Nv2aFsKey::COMB_STAGES] = stages;
        k.sc[Nv2aFsKey::COMB_CONTROL] = control;
        for (uint32_t s = 0; s < stages; ++s) {
            k.sc[Nv2aFsKey::COMB_CICW + s] = ds[nv2a_rec::DS_COLOR_ICW + s];
            k.sc[Nv2aFsKey::COMB_COCW + s] = ds[nv2a_rec::DS_COLOR_OCW + s];
            k.sc[Nv2aFsKey::COMB_AICW + s] = ds[nv2a_rec::DS_ALPHA_ICW + s];
            k.sc[Nv2aFsKey::COMB_AOCW + s] = ds[nv2a_rec::DS_ALPHA_OCW + s];
        }
        k.sc[Nv2aFsKey::COMB_CW0] = ds[nv2a_rec::DS_SPEC_FOG_CW0];
        k.sc[Nv2aFsKey::COMB_CW1] = ds[nv2a_rec::DS_SPEC_FOG_CW1];
    }
    return k;
}

} // namespace systems::xbox
