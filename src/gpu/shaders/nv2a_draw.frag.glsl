// ---------------------------------------------------------------------------
// nv2a_draw.frag.glsl — NV2A texture stages + register combiners
// (ubershader).
//
// Texels are fetched from guest RAM through texel() — the single texture
// decode point (formats, swizzling, DXT) — and filtered per the stage's
// filter state.  The combiner encodings follow xemu's psh.c: input byte =
// register [3:0], alpha [4], mapping [7:5]; output word = CD [3:0], AB [7:4],
// SUM [11:8], CD dot [12], AB dot [13], mux [14], scale/bias [17:15].
//
// Then the raster operations, in NV2A order: cull, alpha test, stencil and
// depth test against the zeta render target, blending and the colour mask
// into the colour render target.  Both are storage images updated inside an
// ordered pixel interlock (primitive order, as the hardware's ROP), so each
// draw of a batch carries its own state and the arithmetic is exact.
//
// Two builds of this file (the only shader with two): the full one above,
// and NV2A_PORTABLE for devices without VK_EXT_fragment_shader_interlock
// (its execution mode makes the module unloadable there).  The portable one
// guards the raster operations with a per-pixel spinlock (a lock bit per
// render-target pixel, image atomics) instead; the renderer then also puts
// a barrier between the draws, so only overlapping primitives of one draw
// are applied in an unspecified (but atomic) order.
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#ifdef NV2A_HOST_IMAGES
#extension GL_EXT_nonuniform_qualifier : require
#endif
#ifndef NV2A_PORTABLE
#extension GL_ARB_fragment_shader_interlock : require
#endif
#include "nv2a_common.glsl"

#ifndef NV2A_PORTABLE
layout(pixel_interlock_ordered) in;
#else
// One lock bit per render-target pixel: bit x % 32 of word (x / 32, y).
layout(set = 0, binding = 4, r32ui) uniform coherent uimage2D lk;
// Spins before giving up on the lock (and applying the fragment unguarded)
// rather than hanging the GPU should a driver never schedule the holder.
const uint SPIN_LIMIT = 65536u;
#endif
// The state buffer, writable, for the occlusion query count only.
layout(set = 0, binding = 0) buffer StateBufferCounters { uint data[]; } gpu_rw;
// The state buffer as dword quadruples: four adjacent dwords at a multiple
// of four are one read (ds4(), the draw's snapshot; the extension record at x).
layout(set = 0, binding = 0) readonly buffer StateBufferQuads { uvec4 v[]; } gpu4;
layout(set = 2, binding = 0, rgba8) uniform coherent image2D rt;
layout(set = 2, binding = 1, r32ui) uniform coherent uimage2D zt;

layout(location = 0) in  vec4 v_color0;   // oD0 (diffuse)
layout(location = 1) in  vec4 v_color1;   // oD1 (specular)
layout(location = 2) in  vec4 v_tex0;
layout(location = 3) in  vec4 v_tex1;
layout(location = 4) in  vec4 v_tex2;
layout(location = 5) in  vec4 v_tex3;
layout(location = 6) in  vec4 v_fog;
layout(location = 7) flat in uint v_draw_idx;
layout(location = 8) in  vec4 v_bcolor0;  // oB0 (back diffuse)
layout(location = 9) in  vec4 v_bcolor1;  // oB1 (back specular)
layout(location = 10) in vec2 v_point;    // point sprite coordinate
layout(location = 10, component = 2) in vec2 v_org;   // the colour origin's full channels (vertex shader)
layout(location = 11) noperspective in float v_zn;
layout(location = 12) flat in float v_wslope;   // polygon offset slope of the triangle (vertex shader), -1: none
layout(location = 11, component = 1) noperspective in float v_zlo;   // exact depth (vertex shader)
layout(location = 11, component = 2) noperspective in float v_wneg;   // > 0: a triangle with a vertex of w < 0 (vertex shader)
layout(location = 12, component = 1) flat in float v_zhi;
layout(location = 12, component = 2) flat in float v_zok;
layout(location = 13, component = 1) noperspective in vec2 v_lsmooth;   // smoothed lines (vertex shader)
layout(location = 13, component = 3) noperspective in float v_lalong;
layout(location = 14) flat in vec4 v_psa;   // smoothed polygons (vertex shader)
layout(location = 15) flat in vec4 v_psc;
layout(location = 13) noperspective in float v_rw;   // 1 / w, for TEXTURE_PERSPECTIVE_ENABLE off   // z in the clip range, 0..1 (unclamped)

layout(push_constant) uniform PushConstants {
    uint rt_width;
    uint rt_height;
    uint scale;
    uint depth_unclipped;   // no Vulkan clipping at the depth range (depthClamp)
};

uint g_draw;
// The draw's records' first four dwords, each one read: the snapshot's
// (SURFACE_FORMAT, PRIMITIVE, STIPPLE_CONTROL, ZMIN_MAX_CONTROL) and the
// extension record's (VSTATE, SHADER_STAGES, CULL_ENABLE, POLYGON_MODE);
// indexed by the fields.
uvec4 g_d0, g_e0;
// Words n .. n + 3 after a method the vertex state holds (vs_reg()), where
// they are such a quadruple.
#define vs_reg4(m, n) gpu4.v[(g_vstate_regs + m##_VS + (n)) >> 2]
uvec4 ds4(uint field) { return gpu4.v[(DRAW_STATE_DW + g_draw * DRAW_STATE_DWORDS + field) >> 2]; }

// Specialization constant 0 (Nv2aFsKey::RASTER, nv2a_fs_key.hpp
// nv2a_raster_key()): which seldom used parts of the fragment's path the
// draw's state can reach.  0 = generic (every part, the uber shader); else
// bit 0 is set and a part is compiled in when its bit is: the state behind
// each part is still read where the part is in, so a bit only has to be set
// whenever the part could act.  (Read through g_rk, a run-time copy: no
// constant expressions over specialization constants, nv2a_texel.glsl.)
layout(constant_id = 0) const uint SC_RASTER = 0u;
const uint RK_TWO_SIDE = 0x2u;      // back colours (SET_TWO_SIDE_LIGHT_EN)
const uint RK_LINE_SMOOTH = 0x4u;   // SET_LINE_SMOOTH_ENABLE
const uint RK_POLY_SMOOTH = 0x8u;   // SET_POLY_SMOOTH_ENABLE, or multisample off on an AA surface
const uint RK_SMOOTHING = 0x10u;    // SET_SMOOTHING_CONTROL masks a sample or changes the alpha
const uint RK_WINDOW_CLIP = 0x20u;  // the window clip can fail
const uint RK_STIPPLE = 0x40u;      // SET_STIPPLE_CONTROL
const uint RK_LOGIC_OP = 0x80u;     // SET_LOGIC_OP_ENABLE
const uint RK_CSC = 0x100u;         // CONTROL0 COLOR_SPACE_CONVERT
const uint RK_STENCIL = 0x200u;     // the stencil test
const uint RK_POLY_OFFSET = 0x400u; // a SET_POLY_OFFSET_*_ENABLE
const uint RK_ZPASS_COUNT = 0x800u; // SET_ZPASS_PIXEL_COUNT_ENABLE
const uint RK_ALPHA_TEST = 0x1000u; // SET_ALPHA_TEST_ENABLE
const uint RK_DEPTH_TEST = 0x2000u; // the depth test
const uint RK_BLEND = 0x4000u;      // SET_BLEND_ENABLE
const uint RK_DITHER16 = 0x8000u;   // SET_DITHER_ENABLE on a 16-bit colour surface
const uint RK_EARLY_DEPTH = 0x10000u; // a failed depth test known before the colour (nv2a_fs_key.hpp nv2a_early_depth_ok())
const uint RK_RGB_DEAD = 0x20000u;   // no stored channel reads the colour's RGB (nv2a_fs_key.hpp nv2a_rgb_dead())
const uint RK_LINE = 0x40000u;       // a line draw with the multisample enable clear: the aliased line's pixels (nv2a_line.glsl)
const uint RK_BLEND_ALPHA = 0x80000u; // the blend is SRC_ALPHA, ONE_MINUS_SRC_ALPHA, FUNC_ADD (nv2a_fs_key.hpp nv2a_blend_alpha())
const uint RK_ZFIXED = 0x100000u;    // CONTROL0: no float zeta, no w depth (nv2a_fs_key.hpp RK_ZFIXED)
uint g_rk = 0u;
bool rk(uint bit) { return g_rk == 0u || (g_rk & bit) != 0u; }
// Specialization constants 6 - 9 (Nv2aFsKey::SURFACE_ON .. MASK): the
// colour write's state of the draw, each with its "on" constant (off: read
// from the draw's state, as the uber shader does): the surface's colour
// format and SET_COLOR_MASK's four enables.  (Not the blend factors and
// equation: a variant per combination a title or a test steps through.)
layout(constant_id = 6) const bool SC_SURFACE_ON = false;
layout(constant_id = 7) const uint SC_SURFACE_COLOR = 0u;
layout(constant_id = 8) const bool SC_MASK_ON = false;
layout(constant_id = 9) const uint SC_MASK = 0u;

// Specialization constant 15 (Nv2aFsKey::OPT_COST, a renderer switch: the
// GPU time model, XERMU_GPU_MODEL=cost): each draw's pixels are counted in
// its extension record, at the occlusion count's sample (the top left of
// its scale x scale block): those the alpha test kills (EXT_COST_KILLED:
// textured, not written) and those past all tests (EXT_COST_PASSED).
layout(constant_id = 15) const bool OPT_COST = false;

// Specialization constant 10 (Nv2aFsKey::MSAA, the vertex shader's too):
// the batch's raster mode (nv2a_common.glsl MSAA_*).  MSAA_OFF: a fragment
// per render target texel (an anti-aliased surface's samples as pixels).
// Else a fragment per pixel of an anti-aliased surface, at its centre, as
// the hardware shades (probe px_aa2: every sample stores the centre's
// colour), which tests and writes each sample its coverage
// (gl_SampleMaskIn) names, at the sample's own depth, into the sample's
// texel (msaa_texel()).  (Read through g_ms, a run-time copy.)
layout(constant_id = 10) const uint SC_MSAA = 0u;
uint g_ms = 0u;
// Its samples per fragment: the per-sample loops' bound, a specialisation
// constant (the loops unroll; one iteration off the pixel grid).
const uint MSAA_NS = SC_MSAA == 2u ? 4u : SC_MSAA == 0u ? 1u : 2u;
uvec2 g_aaf = uvec2(1u);          // the surface's samples per pixel (aa_factor())
// The texture and polygon offset derivatives per surface sample, as drawn
// per sample: 1 / g_aaf on the pixel grid.
vec2 g_dscale = vec2(1.0);
// The colour's inputs at the pixel's centre (MSAA_CC2_STD: 1/4 pixel after
// the fragment's, nv2a_common.glsl msaa_offset(); else the fragment's).
// In uniform control flow (derivatives; linear over the quad).
vec4 at_colour(vec4 v) { return g_ms == MSAA_CC2_STD ? v + (dFdxFine(v) + dFdyFine(v)) * 0.25 : v; }
vec2 at_colour(vec2 v) { return g_ms == MSAA_CC2_STD ? v + (dFdxFine(v) + dFdyFine(v)) * 0.25 : v; }
float at_colour(float v) { return g_ms == MSAA_CC2_STD ? v + (dFdxFine(v) + dFdyFine(v)) * 0.25 : v; }

#include "nv2a_texel.glsl"
#include "nv2a_filter.glsl"
#include "nv2a_surface_a7.glsl"
#include "nv2a_dither.glsl"
#include "nv2a_line.glsl"

// A8R8G8B8 → (r, g, b, a).
vec4 unpack_color(uint c) {
    return nv_unorm8(vec4((c >> 16) & 0xFFu, (c >> 8) & 0xFFu, c & 0xFFu, c >> 24));
}

// Whether the stage samples at its interpolated texture coordinate (the
// y tie rule in sample_level()), and that coordinate's y change per pixel
// in level-0 texels (set by sample_stage()).
bool g_tex_tie = false;
// DOT_STR_3D: a cube map texture is read as its +X face (see
// sample_stage()).
bool g_tex_str3d = false;
float g_tex_tie_dy = 0.0;

// Two's complement 8-bit channel → [-1, 1]: s / 127.5, so a signed byte s
// reads 2s / 255 (Emusyne hardware research, raddad772: tx_formats, signed
// channels shown plain and negated: 55h reads AAh, 7Fh FEh, -7Fh negated FEh,
// -80h negated FFh).
float signed8(float c) {
    float x = round(c * 255.0);
    return max((x >= 128.0 ? x - 256.0 : x) / 127.5, -1.0);
}
// A signed byte as the filter sees it: -128 stays -128 / 127.5 until after
// filtering (Texture_filter FilterTie_A8R8G8B8_Signed: 7F|80 reads 01 at
// k = -2, 127 - 255 * 126 / 256 = 1.49 rounded).
float signed8_raw(float c) {
    float x = round(c * 255.0);
    return (x >= 128.0 ? x - 256.0 : x) / 127.5;
}
// A signed channel's texel byte (0-255), its s / 127.5 undone: the clamped
// -1 is 0x80, not 0x81 (Texture_signed_component_tests DotST,
// DotSTHiLoHemiSigned, BumpEnvDecode and BumpEnvLuminance: signed 0x80
// reads as unsigned 0x80).
vec4 texel_byte(vec4 c) {
    vec4 x = mix(floor(c * 127.5 + 0.5), vec4(-128.0), lessThanEqual(c, vec4(-1.0)));
    return mix(x, x + 256.0, lessThan(x, vec4(0.0)));
}

// Y16 (G:B) and YB16YA16 (YA = G:B, YB = A:R) texels as the filter sees
// them: 16-bit integers, two's complement when the high byte's channel is
// signed; wide16_bytes() splits the filtered value afterwards (Texture signed
// component tests SignedFilter_Y16 / _R16B16).  `c`: the unsigned bytes.
vec4 wide16_values(vec4 c) {
    uint sm = g_tex.signed_mask;
    uvec4 b = uvec4(round(c * 255.0));
    float ya = float((b.g << 8) | b.b), yb = float((b.a << 8) | b.r);
    if ((sm & 4u) != 0u && ya >= 32768.0) ya -= 65536.0;
    if ((sm & 1u) != 0u && yb >= 32768.0) yb -= 65536.0;
    bool hilo = g_tex.d.cf == NV097_SET_TEXTURE_FORMAT_COLOR_SZ_YB16YA16 || g_tex.d.cf == NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_YB16YA16;
    return vec4(hilo ? 0.0 : c.r, ya, hilo ? yb : 0.0, hilo ? 0.0 : c.a);
}

// A texel as the filter sees it: signed channels (SET_TEXTURE_FILTER
// [31:28]) converted, and for depth textures the depth comparison against
// the reference (SET_SHADOW_DEPTH_FUNC: texel depth FUNC r), so that
// filtering averages the comparison results.
// want_bytes (the integer filter, sample_level(): an unsigned 8-bit colour
// texel): the texel's bytes in `ob` instead, no value.  A decoded byte b
// has the value nv_u8(b), whose colour key byte uint(v * 255 + 0.5) and
// filter byte round(v * 255) are both b (test_nv2a_texdecode, every byte),
// so the bytes skip the conversion to float and back.
// A depth texel d against the reference (SET_SHADOW_DEPTH_FUNC: d FUNC r).
vec4 shadow_compare(float d) {
    float r = g_tex.shadow_r;
    bool pass;
    switch (g_tex.shadow_func & 7u) {
    case 0u: pass = false; break;
    case 1u: pass = d < r; break;
    case 2u: pass = d == r; break;
    case 3u: pass = d <= r; break;
    case 4u: pass = d > r; break;
    case 5u: pass = d != r; break;
    case 6u: pass = d >= r; break;
    default: pass = true; break;
    }
    return vec4(pass ? 1.0 : 0.0);
}

vec4 fetch(uint base, uint x, uint y, uint z, uvec3 s, bool want_bytes, out uvec4 ob) {
    uvec4 cb;
    vec4 c;
    bool is_bytes = texel_core(base, x, y, z, s, cb, c);
    ob = uvec4(0u);
    if (want_bytes) {
        // (A texel that is no byte quadruple, the texture unit's fetch: its
        // key and filter bytes as the float path takes them.)
        uvec4 k = is_bytes ? cb : uvec4(c * 255.0 + 0.5);
        if (!is_bytes) cb = uvec4(round(c * 255.0));
        if (TK_HAS_CKEY && g_tex.ckey_mode != 0u) {
            uint argb = (k.a << 24) | (k.r << 16) | (k.g << 8) | k.b;
            if (((argb ^ g_tex.ckey) & g_tex.ckey_mask) == 0u) {
                if (g_tex.ckey_mode == 1u) cb.a = 0u;
                else if (g_tex.ckey_mode == 2u) cb = uvec4(0u);
                else g_tex.ckey_hit = true;
            }
        }
        ob = cb;
        return vec4(0.0);
    }
    if (is_bytes) c = nv_rgba8(cb.x, cb.y, cb.z, cb.w);
    if (TK_HAS_CKEY && g_tex.ckey_mode != 0u) {
        // Colour key (CONTROL0 [1:0]): the texel as A8R8G8B8 against the
        // stage's SET_COLOR_KEY_COLOR, before filtering.
        uvec4 k = uvec4(c * 255.0 + 0.5);
        uint argb = (k.a << 24) | (k.r << 16) | (k.g << 8) | k.b;
        if (((argb ^ g_tex.ckey) & g_tex.ckey_mask) == 0u) {
            if (g_tex.ckey_mode == 1u) c.a = 0.0;
            else if (g_tex.ckey_mode == 2u) c = vec4(0.0);
            else g_tex.ckey_hit = true;
        }
    }
    if (TK_HAS_DEPTH && g_tex.shadow) return shadow_compare(c.r);
    uint sm = g_tex.signed_mask;
    if (TK_HAS_WIDE16 && g_tex.wide16) return wide16_values(c);
    // (HILO16 textures: each byte channel signed on its own, Fmt_R16B16.)
    // (R6G5B5 too: its channels expand to bytes like X1R5G5B5's, and a
    // signed channel is that byte as two's complement; Bump_map R6G5B5 and
    // Bump_env_lum R6G5B5_B match the X1R5G5B5 pages in every quadrant.)
    if (TK_HAS_SIGNED && sm != 0u) {
        if ((sm & 1u) != 0u) c.a = signed8_raw(c.a);
        if ((sm & 2u) != 0u) c.r = signed8_raw(c.r);
        if ((sm & 4u) != 0u) c.g = signed8_raw(c.g);
        if ((sm & 8u) != 0u) c.b = signed8_raw(c.b);
    }
    return c;
}

// Wrap modes (SET_TEXTURE_ADDRESS, 4 bits per axis): 1 = wrap, 2 = mirror,
// 3 = clamp to edge, 4 = border, 5 = clamp.  A border texel is -1 (the
// border colour), or with the border in the texture, that border's texel:
// the result is then in the stored level, offset by 4.
int address(int c, int size, uint mode) {
    int o = g_tex.d.border ? 4 : 0;
    if (mode == 1u) return nv_wrap_coord(c, size) + o;
    if (mode == 2u) {
        int p = nv_wrap_coord(c, 2 * size);
        return (p < size ? p : 2 * size - 1 - p) + o;
    }
    if (mode == 4u) return g_tex.d.border ? clamp(c, -4, size + 3) + 4 : c < 0 || c >= size ? -1 : c;
    return clamp(c, 0, size - 1) + o;
}

// One level, point or (bi/tri)linear: `p` in the level's texel units.
// The filter footprint's texels go through a single fetch() call site (a
// loop over the corners), which keeps the inlined decoder count down.
// conv (CONVOLUTION_2D_LOD0 filters): 0 off, else the kernel (SET_TEXTURE_FILTER
// [15:13], 2 = GAUSSIAN_3, otherwise QUINCUNX): the texel holding the sample point
// (no fraction; an edge selects the right / lower texel) and its 3×3 neighbours,
// GAUSSIAN_3 (1 2 1, 2 4 2, 1 2 1) / 16, QUINCUNX 1/2 at the texel and 1/8 at
// (±1, 0) and (±1, +1) (Texture_filter Convolution2DKernel*, Texture signed
// component tests ConvolutionDomain).
// The integer filter (sample_stage() sets it per stage): an unsigned 8-bit
// colour texture filtered from 4 texels sums integers, S = sum of
// wx * wy * byte with the 8-bit weights wx, wy in 0..256, as the NV2A's
// fixed-point filter: one level's 8-bit result is (S + 32768) >> 16, an
// exact half up.  sample_level() then returns S itself (exact as a float,
// S < 2^24).
bool g_tex_isum = false;
bool g_tex_vseq = false;   // the volume filter's three rounded steps (sample_level())
bool g_tex_conv2d = false; // the stage is keyed as the 2D convolution (class bit 14)
// Specialization constant 21 (the renderer's XERMU_VK_ISUM_BYTES, default
// on): the integer filter sums the texels' bytes as decoded (fetch()'s
// want_bytes), not their float values rounded back to bytes.
layout(constant_id = 21) const bool OPT_ISUM_BYTES = true;

// Specialization constant 22 (the renderer's XERMU_VK_TEXREC, default on):
// a stage's texture layout comes from the draw's texture record
// (nv2a_texlayout.glsl nv_texrec(), written by the parser: g_texrec is the
// stage's), not from nv_tex_setup() and nv_level_base()'s loops over the
// levels per fragment.
layout(constant_id = 22) const bool OPT_TEXREC = true;
uint g_texrec = 0u;
uint stage_level_base(uint face, uint level) {
    if (OPT_TEXREC) return gpu.data[g_texrec + TEXREC_LEVEL + level] + face * gpu.data[g_texrec + TEXREC_STRIDE];
    return level_base(face, level);
}

vec4 sample_level(uint face, uint level, vec3 p, bool linear, uvec3 modes, uint conv) {
    uvec3 s = max(g_tex.size >> level, uvec3(1u));
    uint base = TC_ON && g_tex.crec != TC_NONE ? cached_level_base(face, level) : stage_level_base(face, level);
    ivec3 is = ivec3(s);
    uvec3 ss = level_size(level);
    bool vol = !g_tex_conv2d && g_tex.d.dims == 3u && !g_tex.shadow;
    vec3 q = linear ? p - 0.5 : p;
    // A point-sampled interpolated coordinate exactly on a texel boundary
    // in y takes the larger texel (Point_params SmoothOn_*_FF's
    // checkerboard; see doc/design/nv2a-xemu-lessons.md "Needs hardware").  The
    // hardware's value is exact there; Vulkan's interpolation can land just
    // below, by a rounding error that scales with the coordinate's change
    // per pixel.  Values within 1/32768 of that change (at most 1/32768
    // texel: a projected coordinate's change grows without bound near
    // q = 0, Texture_projective_2D ExplicitQ_HorizontalCross_*) below the
    // boundary count as on it.  (1/2048 was too wide: probe tx_under's v
    // offsets of -1/64 to -1/16 of a step under the edge read the texel
    // below on hardware.)  A coordinate constant over the primitive
    // has no such error and no tie (Texgen_normal_map's flat faces), nor do
    // computed coordinates (Pixel_shader BumpEnvMap).
    if (!linear && g_tex_tie) q.y += min(g_tex_tie_dy / float(1u << level), 1.0) / 32768.0;
    // Mode 5 (CLAMP_TO_EDGE_OGL) is GL_CLAMP: the coordinate clamps to the
    // level's [0, size], so a filter at the edge takes half the border colour
    // (CubemapZeroVectorAddressModes OGL column); point sampling clamps to
    // the edge texel.
    if (linear) {
        bvec3 ogl = equal(modes, uvec3(5u));
        q = mix(q, clamp(q, vec3(-0.5), vec3(s) - 0.5), ogl);
        modes = mix(modes, uvec3(4u), ogl);
    }
    // A coordinate past 2^30 (s / q at q = 0) stays a whole number that
    // every power-of-two size divides: it converts to int safely.
    q = clamp(q, vec3(-1073741824.0), vec3(1073741824.0));
    ivec3 i0 = ivec3(floor(q));
    // The filter weights are 8-bit: the fraction truncated to k / 256
    // (Texture_filter Filter_Y16, whose 16-bit texels show it: 0000|0100
    // reads k itself, FF00|00FF at k = 4 reads 0xFB08 =
    // round(0xFF00 - 0xFE01 * 4 / 256)).
    vec3 f = linear ? floor((q - vec3(i0)) * 256.0) / 256.0 : vec3(0.0);
    uint corners = conv != 0u ? 9u : !linear ? 1u : TK_HAS_FILT_GENERIC && vol && s.z > 1u ? 8u : 4u;
    bool isum = g_tex_isum && corners == 4u;
    // An unsigned 8-bit colour volume filters in three steps, each rounded
    // to 8 bits (an exact half up): the x pairs, then y, then z (probe
    // tx_volume's 4x4x4 noise: 5 of 500 bytes off by 1, against 110 for one
    // rounding of the exact trilinear sum; all 5 at x = y = .5, unexplained).
    // r sums the y results times their z weights, in bytes.
    bool seq = g_tex_vseq && corners == 8u;
    bool bytes_sum = OPT_ISUM_BYTES && (isum || seq);
    vec4 ax = vec4(0.0), ay = vec4(0.0);
    uvec2 fw = uvec2(f.xy * 256.0);
    uvec4 sum = uvec4(0u);
    vec4 r = vec4(0.0);
    [[dont_unroll]] for (uint c = 0u; c < corners; c++) {
        ivec3 o = conv != 0u ? ivec3(int(c % 3u) - 1, int(c / 3u) - 1, 0)
                             : ivec3(c & 1u, (c >> 1) & 1u, c >> 2);
        vec3 w3 = mix(1.0 - f, f, vec3(o));
        float w = linear ? w3.x * w3.y * (corners == 8u ? w3.z : 1.0) : 1.0;
        if (conv == 2u) w = float((2 - abs(o.x)) * (2 - abs(o.y))) / 16.0;
        else if (conv != 0u) w = o == ivec3(0) ? 0.5 : o.x != 0 && o.y >= 0 ? 0.125 : 0.0;
        if (w == 0.0 && !seq) continue;
        ivec3 i = i0 + o;
        ivec3 a = ivec3(address(i.x, is.x, modes.x), address(i.y, is.y, modes.y),
                        vol ? address(i.z, is.z, modes.z) : 0);
        vec4 t = g_tex.border_color;
        uvec4 tb = g_tex.border_bytes;
        if (w != 0.0 && !any(lessThan(a, ivec3(0)))) t = fetch(base, uint(a.x), uint(a.y), uint(a.z), ss, bytes_sum, tb);
        if (seq) {
            vec4 b = w == 0.0 ? vec4(0.0) : bytes_sum ? vec4(tb) : round(t * 255.0);
            if (o.x == 0) { ax = b * w3.x; continue; }
            vec4 vx = floor(ax + b * w3.x + 0.5);
            if (o.y == 0) { ay = vx * w3.y; continue; }
            r += floor(ay + vx * w3.y + 0.5) * w3.z;
        } else if (isum) sum += (o.x != 0 ? fw.x : 256u - fw.x) * (o.y != 0 ? fw.y : 256u - fw.y) *
                         (bytes_sum ? tb : uvec4(round(t * 255.0)));
        else r += w * t;
    }
    return isum ? vec4(sum) : seq ? nv_unorm8(r) : r;
}

#ifdef NV2A_HOST_IMAGES
// A host image stage (class bit 9, nv2a_tex_key.glsl): one level of the
// texture's host image (binding 10, image `img`) through the device's
// sampler `smp` (binding 11, the stage's U / V address modes, 1-3), as
// sample_level() would read the cached texels: linear, the integer filter's
// S; point, the texel.  Linear: the coordinate snapped to the NV2A's 8-bit
// weights, i0 + k / 256 (with i0 brought into one period of the address
// mode, power-of-two sizes: exact in float), which the device filters to
// S / (255 * 65536) closely enough for nv_unorm_sum() (the renderer's filter
// self-test found this device exact, or no stage has bit 9).
// address() for a host image of a power-of-two size (no border, modes 1
// to 3): wrap is a mask, no integer remainder; mirror stays address()'s.
int address_pow2(int c, int size, uint mode) {
    if (mode == 1u) return c & (size - 1);
    if (mode == 2u) return address(c, size, mode);
    return clamp(c, 0, size - 1);
}
// Stage t's host image: one texel of a level / the device's filter at uv,
// in layer `face` (a cube map's face, else 0).
vec4 host_texel(uint t, ivec2 a, uint face, int level) {
    ivec3 c = ivec3(a, int(face));
    if (t == 0u) return texelFetch(tc_stage0, c, level);
    if (t == 1u) return texelFetch(tc_stage1, c, level);
    if (t == 2u) return texelFetch(tc_stage2, c, level);
    return texelFetch(tc_stage3, c, level);
}
// Its bytes, or a border texel's (a < 0: address() in border mode) the
// border colour's (sample_level()'s integer filter: g_tex.border_bytes).
uvec4 host_texel_bytes(uint t, ivec2 a, uint face, int level) {
    if (any(lessThan(a, ivec2(0)))) return g_tex.border_bytes;
    return uvec4(round(host_texel(t, a, face, level) * 255.0));
}
vec4 host_filter(uint t, vec2 uv, uint face, float level) {
    vec3 c = vec3(uv, float(face));
    if (t == 0u) return textureLod(tc_stage0, c, level);
    if (t == 1u) return textureLod(tc_stage1, c, level);
    if (t == 2u) return textureLod(tc_stage2, c, level);
    return textureLod(tc_stage3, c, level);
}
vec4 sample_host_level(uint t, uint face, uint level, vec3 p, bool linear, uvec3 modes) {
    ivec2 is = ivec2(max(g_tex.size.xy >> level, uvec2(1u)));
    vec2 q = linear ? p.xy - 0.5 : p.xy;
    // (As sample_level(): the point-sampling y tie rule.)
    if (!linear && g_tex_tie) q.y += min(g_tex_tie_dy / float(1u << level), 1.0) / 32768.0;
    q = clamp(q, vec2(-1073741824.0), vec2(1073741824.0));
    ivec2 i0 = ivec2(floor(q));
    // (A linear texture's size need not be a power of two: address().  Only
    // a stage keyed as one, class bit 16, compiles that.)
    bool npot = (TK_WORD[t] & TK_NPOT) != 0u && any(notEqual(is & (is - 1), ivec2(0)));
    // (Border, mode 4, class bit 31: a texel outside the level is the border
    // colour, as sample_level()'s (address() -1): the point sample its float
    // (unpack_color(), not nv_rgba8() of the bytes: the two differ by an ulp
    // for some bytes), the integer filter its bytes.  A footprint inside the
    // level reads what clamp to edge reads.)
    bool border = (TK_WORD[t] & TK_BORDER) != 0u;
    bvec2 bax = equal(modes.xy, uvec2(4u));
    if (!linear) {
        if (border && any(bvec2(bax.x && uint(i0.x) >= uint(is.x), bax.y && uint(i0.y) >= uint(is.y))))
            return g_tex.border_color;
        ivec2 a = npot ? ivec2(address(i0.x, is.x, modes.x), address(i0.y, is.y, modes.y))
                       : ivec2(address_pow2(i0.x, is.x, modes.x), address_pow2(i0.y, is.y, modes.y));
        vec4 tx = host_texel(t, a, face, int(level));
        uvec4 b = uvec4(round(tx * 255.0));
        return nv_rgba8(b.x, b.y, b.z, b.w);
    }
    uvec2 w = uvec2(nv_filter_weight(q.x - float(i0.x)), nv_filter_weight(q.y - float(i0.y)));
    bool edge = border && any(bvec2(bax.x && uint(i0.x) >= uint(is.x - 1), bax.y && uint(i0.y) >= uint(is.y - 1)));
    if (npot || edge) {
        // (A non-power-of-two size: the device's filter reads its
        // coordinates inexactly; a footprint reaching a border texel.  The
        // integer filter's S from four texels, each axis addressed once for
        // both of its texels, a border texel as the border colour's bytes.)
        ivec2 a0 = ivec2(address(i0.x, is.x, modes.x), address(i0.y, is.y, modes.y));
        ivec2 a1 = ivec2(address(i0.x + 1, is.x, modes.x), address(i0.y + 1, is.y, modes.y));
        uvec2 v = 256u - w;
        uvec4 b00 = host_texel_bytes(t, a0, face, int(level));
        uvec4 b10 = host_texel_bytes(t, ivec2(a1.x, a0.y), face, int(level));
        uvec4 b01 = host_texel_bytes(t, ivec2(a0.x, a1.y), face, int(level));
        uvec4 b11 = host_texel_bytes(t, a1, face, int(level));
        return vec4(v.x * v.y * b00 + w.x * v.y * b10 + v.x * w.y * b01 + w.x * w.y * b11);
    }
    // One period: wrap [0, size), mirror [0, 2 size), clamp [-1, size - 1].
    ivec2 per = mix(is, 2 * is, equal(modes.xy, uvec2(2u)));
    ivec2 r = mix(i0 & (per - 1), clamp(i0, ivec2(-1), is - 1), equal(modes.xy, uvec2(3u)));
    vec2 uv = (vec2(r) + vec2(w) / 256.0 + 0.5) / vec2(is);
    vec4 v = host_filter(t, uv, face, float(level));
    return vec4(uvec4(nv_unorm_sum(v.x), nv_unorm_sum(v.y), nv_unorm_sum(v.z), nv_unorm_sum(v.w)));
}
// Stage t's 3D host image (class bit 30): one texel of a level, as the
// cached texel's bytes.
vec4 host_vol_texel(uint t, ivec3 a, int level) {
    vec4 v = t == 0u ? texelFetch(tc_vol0, a, level) : t == 1u ? texelFetch(tc_vol1, a, level)
           : t == 2u ? texelFetch(tc_vol2, a, level) : texelFetch(tc_vol3, a, level);
    uvec4 b = uvec4(round(v * 255.0));
    return nv_rgba8(b.x, b.y, b.z, b.w);
}
// One level of a 3D texture from its host image: sample_level()'s volume
// path (point; 4 texels of a one-deep level; else the three rounded steps,
// g_tex_vseq) with its texels read from the image, no decode.  (Modes wrap,
// mirror and clamp to edge only: nv_tex_host_ok(), no border texel.)
vec4 sample_host_vol(uint t, uint level, vec3 p, bool linear, uvec3 modes) {
    uvec3 s = max(g_tex.size >> level, uvec3(1u));
    ivec3 is = ivec3(s);
    vec3 q = linear ? p - 0.5 : p;
    if (!linear && g_tex_tie) q.y += min(g_tex_tie_dy / float(1u << level), 1.0) / 32768.0;
    q = clamp(q, vec3(-1073741824.0), vec3(1073741824.0));
    ivec3 i0 = ivec3(floor(q));
    vec3 f = linear ? floor((q - vec3(i0)) * 256.0) / 256.0 : vec3(0.0);
    uint corners = !linear ? 1u : s.z > 1u ? 8u : 4u;
    bool seq = g_tex_vseq && corners == 8u;
    vec4 ax = vec4(0.0), ay = vec4(0.0), r = vec4(0.0);
    [[dont_unroll]] for (uint c = 0u; c < corners; c++) {
        ivec3 o = ivec3(c & 1u, (c >> 1) & 1u, c >> 2);
        vec3 w3 = mix(1.0 - f, f, vec3(o));
        float w = linear ? w3.x * w3.y * (corners == 8u ? w3.z : 1.0) : 1.0;
        if (w == 0.0 && !seq) continue;
        ivec3 i = i0 + o;
        ivec3 a = ivec3(address(i.x, is.x, modes.x), address(i.y, is.y, modes.y), address(i.z, is.z, modes.z));
        vec4 tx = w != 0.0 ? host_vol_texel(t, a, int(level)) : vec4(0.0);
        if (seq) {
            vec4 b = round(tx * 255.0);
            if (o.x == 0) { ax = b * w3.x; continue; }
            vec4 vx = floor(ax + b * w3.x + 0.5);
            if (o.y == 0) { ay = vx * w3.y; continue; }
            r += floor(ay + vx * w3.y + 0.5) * w3.z;
        } else r += w * tx;
    }
    return seq ? nv_unorm8(r) : r;
}
#endif

// Cube map face (+X, -X, +Y, -Y, +Z, -Z) and its [0, 1] coordinates for a
// direction (the GL / D3D convention).
uint cube_face(vec3 r, out vec2 st) {
    vec3 a = abs(r);
    uint face;
    float sc, tc, ma;
    if (a.x >= a.y && a.x >= a.z) {
        face = r.x >= 0.0 ? 0u : 1u; ma = a.x;
        sc = r.x >= 0.0 ? -r.z : r.z; tc = -r.y;
    } else if (a.y >= a.z) {
        face = r.y >= 0.0 ? 2u : 3u; ma = a.y;
        sc = r.x; tc = r.y >= 0.0 ? r.z : -r.z;
    } else {
        face = r.z >= 0.0 ? 4u : 5u; ma = a.z;
        sc = r.z >= 0.0 ? r.x : -r.x; tc = -r.y;
    }
    // A zero-length direction (also -0) samples the +X face at (0, 0), the
    // corner of texel (0, 0) (golden: Texture_cubemap CubemapZeroVector*).
    st = ma == 0.0 ? vec2(0.0) : vec2(sc, tc) / ma * 0.5 + 0.5;
    return ma == 0.0 ? 0u : face;
}

// The filtered 16-bit values of a wide16 texture back to its byte channels,
// each read with its own sign flag (Fmt_Y16, Fmt_R16B16).
float wide16_byte(uint x, uint flag) {
    return (g_tex.signed_mask & flag) != 0u ? signed8(nv_unorm8(float(x))) : nv_unorm8(float(x));
}
vec4 wide16_bytes(vec4 r) {
    // Rounded to the nearest integer (Texture_filter Filter_Y16: 00FF|0100
    // steps at the middle of the bar; SignedFilter_Y16 0000|FFFF switches
    // from 0 to -1 at the middle).
    int ya = int(floor(r.g + 0.5)), yb = int(floor(r.b + 0.5));
    uint yah = uint(ya >> 8) & 0xFFu, yal = uint(ya) & 0xFFu;
    if (g_tex.d.cf == NV097_SET_TEXTURE_FORMAT_COLOR_SZ_YB16YA16 || g_tex.d.cf == NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_YB16YA16)
        return vec4(wide16_byte(uint(yb) & 0xFFu, 2u), wide16_byte(yah, 4u), wide16_byte(yal, 8u),
                    wide16_byte(uint(yb >> 8) & 0xFFu, 1u));
    uint sm = g_tex.signed_mask;
    return vec4((sm & 2u) != 0u ? signed8(r.r) : r.r, wide16_byte(yah, 4u), wide16_byte(yal, 8u),
                (sm & 1u) != 0u ? signed8(r.a) : r.a);
}

// Stage t's texture at coordinates `tc` for the stage mode (1 = 2D
// projective, 2 = 3D projective, 3 = cube).  Mipmap level from the screen
// space derivatives, SET_TEXTURE_FILTER's LOD bias [12:0] (s4.8) and
// CONTROL0's LOD clamps (MAX [17:6], MIN [29:18], 4.8).
vec4 sample_stage(uint t, vec4 tc, uint mode) {
    // A host image stage (nv_tex_host_ok()): a 2D colour texture, unsigned,
    // no 16-bit pairs; its state reads below are those constants.
    bool host = false;
#ifdef NV2A_HOST_IMAGES
    host = TK_HAS_HOST && (!TK_HAS_NONHOST || (TK_WORD[t] & TK_HOST_IMAGE) != 0u);
#endif
    // (A 3D host image stage, class bit 30: sample_host_vol(), the generic volume filter's arithmetic.)
    bool host_vol = host && (TK_WORD[t] & TK_VOL) != 0u;
    bool no_alpha, dfloat;
    if (OPT_TEXREC) {
        uint rec = TEXREC_DW + (g_draw * 4u + t) * TEXREC_DWORDS;
        uint w0 = gpu.data[rec];
        g_texrec = rec;
        g_tex.d = nv_texrec_tex(w0, gpu.data[rec + 1u], gpu.data[rec + 2u], gpu.data[rec + 3u], gpu.data[rec + TEXREC_LEVEL]);
        g_tex.size = uvec3(g_tex.d.sx, g_tex.d.sy, g_tex.d.sz);
        g_tex.wide16 = (w0 & 0x40000u) != 0u;
        g_tex.dfmt = (w0 >> 20) & 3u;
        g_tex.shadow = false;
        g_tex.crec = TC_NONE;
        no_alpha = (w0 & 0x80000u) != 0u;
        dfloat = (w0 & 0x400000u) != 0u;
    } else {
        tex_setup(ds(g_draw, DS_TEX_FORMAT + t), ds(g_draw, DS_TEX_OFFSET + t), dext(g_draw, EXT_TEX_CONTROL1 + t),
                  dext(g_draw, EXT_TEX_PALETTE + t), ds(g_draw, DS_TEX_IMAGE_RECT + t));
        no_alpha = nv_fmt_no_alpha(g_tex.d.cf);
        dfloat = nv_fmt_depth_float(g_tex.d.cf);
    }
    // The decoded-texture cache's record for this draw's stage, if any.
    if (TC_ON && tct.d[0] != 0u) {
        uint rec = tct.d[TC_SLOT_DW + g_draw * 4u + t];
        if (rec != TC_NONE) {
            g_tex.crec = rec;
            g_tex.cbase = tct.d[rec];
            g_tex.ckind = tct.d[rec + 1u];
            g_tex.cstride = tct.d[rec + 2u];
        }
    }
    uint filt = ds(g_draw, DS_TEX_FILTER + t);
    g_tex.signed_mask = host ? 0u : NV_GET(filt, NV097_SET_TEXTURE_FILTER_SIGNED);
    uint dfmt = host ? 0u : g_tex.dfmt;
    g_tex.shadow = TK_HAS_DEPTH && dfmt != 0u && (mode == 1u || mode == 2u);
    g_tex.shadow_func = dext(g_draw, EXT_SHADOW_FUNC);
    uint c0 = ds(g_draw, DS_TEX_CONTROL0 + t);
    g_tex.ckey_mode = TK_HAS_CKEY ? NV_GET(c0, NV097_SET_TEXTURE_CONTROL0_COLOR_KEY_OPERATION) : 0u;
    g_tex.ckey_hit = false;
    g_tex.ckey = vs_reg(NV097_SET_COLOR_KEY_COLOR, t);          // SET_COLOR_KEY_COLOR
    g_tex.ckey_mask = no_alpha ? 0x00FFFFFFu : 0xFFFFFFFFu;      // X1R5G5B5 / X8R8G8B8: no alpha
    // An 8- or 16-bit format's texel is keyed by its stored bits: the key's
    // low bits (R5G6B5 keys 4418 and FFFF4418 match texel 4418, FF4282C6,
    // its A8R8G8B8 expansion, does not; Y8 keys 80 and FF808080 match 80;
    // Emusyne hardware research, raddad772: probe tx_key).  Its decoded
    // bytes compare as the texel's (the decode is one-to-one on them).
    if (TK_HAS_CKEY && g_tex.ckey_mode != 0u && g_tex.d.bpp < 4u && !g_tex.d.dxt &&
        g_tex.d.cf != NV097_SET_TEXTURE_FORMAT_COLOR_SZ_I8_A8R8G8B8 && !nv_fmt_yuv(g_tex.d.cf) && dfmt == 0u) {
        uvec4 kb = nv_texel_bytes(g_tex.d, g_tex.ckey & ((1u << (8u * g_tex.d.bpp)) - 1u));
        g_tex.ckey = (kb.a << 24) | (kb.r << 16) | (kb.g << 8) | kb.b;
    }
    uint border = vs_at(TEX_VS(NV097_SET_TEXTURE_BORDER_COLOR, t));
    g_tex.border_color = unpack_color(border);
    // (The integer filter's border texel: round(border_color * 255) is the
    // register's bytes, whatever the device's division rounds to.)
    g_tex.border_bytes = uvec4((border >> 16) & 0xFFu, (border >> 8) & 0xFFu, border & 0xFFu, border >> 24);
    // A signed channel reads the border colour byte excess-128, not two's
    // complement: (b - 128) / 127 (Texture signed component tests
    // BorderSigned: border 00 / 7F / 80 / FF read -1, -1/127, 0, 1).
    if (TK_HAS_SIGNED) for (uint c = 0u; c < 4u; c++) {
        if ((g_tex.signed_mask & (1u << c)) == 0u) continue;
        uint ch = c == 0u ? 3u : c - 1u;   // mask bits: A, R, G, B
        g_tex.border_color[ch] = clamp((round(g_tex.border_color[ch] * 255.0) - 128.0) / 127.0, -1.0, 1.0);
    }
    if (TK_HAS_WIDE16 && g_tex.wide16) {
        // Border texels are filtered with the image's texels, so they enter
        // the filter as 16-bit values too (Texture_border_color
        // TextureBorderColorYB16YA16).  A signed byte's excess-128 read is the
        // two's complement read of the byte with bit 7 flipped, which keeps
        // the border bytes reading as above once wide16_bytes() splits them.
        uvec4 b = uvec4(round(unpack_color(border) * 255.0));
        uvec4 flip = uvec4(notEqual(uvec4(g_tex.signed_mask) & uvec4(2u, 4u, 8u, 1u), uvec4(0u))) * 0x80u;
        g_tex.border_color = wide16_values(nv_unorm8(vec4(b ^ flip)));
    }

    vec3 uvw;
    uint face = 0u;
    bool zero_dir = false;
    uint am = dext(g_draw, EXT_TEX_ADDRESS + t);
    uvec3 modes = uvec3(am & 0xFu, (am >> 8) & 0xFu, (am >> 16) & 0xFu);
    if (TK_HAS_CUBE && mode == 1u && g_tex.d.cube) {
        // A cube map in a 2D stage: (s, t) / q is a direction on the +X
        // face, (1, t, -s) (xemu's remap2DToCube).
        vec2 st = tc.w != 0.0 ? tc.xy / tc.w : tc.xy;
        tc = vec4(1.0, st.y, -st.x, 1.0);
        mode = 3u;
    }
    if (TK_HAS_MODE_GENERIC && mode == 3u && !g_tex.d.cube) {
        // A 2D texture in a cube map mode: the face coordinates in [-1, 1]
        // of the direction's major axis address the texture (xemu's
        // remapCubeTo2D), with its own wrap modes.  Ties go to x, then y; a
        // zero vector reads (0, 0) (Emusyne hardware research, raddad772:
        // probe tx_cube2d, the 27 lattice directions).
        vec3 a = abs(tc.xyz);
        vec2 uv;
        if (a.x >= a.y && a.x >= a.z) uv = vec2(tc.x > 0.0 ? -tc.z : tc.z, tc.y) / a.x;
        else if (a.y >= a.z) uv = vec2(tc.x, tc.y > 0.0 ? -tc.z : tc.z) / a.y;
        else uv = vec2(tc.z > 0.0 ? tc.x : -tc.x, tc.y) / a.z;
        uvw = vec3(a.x == 0.0 && a.y == 0.0 && a.z == 0.0 ? vec2(0.0) : uv, 0.0);
    } else if (TK_HAS_CUBE && mode == 3u) {
        vec2 st;
        face = cube_face(tc.xyz, st);
        uvw = vec3(st, 0.0);
        // The faces keep the stage's wrap modes: at a face edge the filter
        // footprint wraps, mirrors, clamps or takes the border colour within
        // the face (golden: CubemapZeroVectorAddressModes).
        zero_dir = all(equal(tc.xyz, vec3(0.0)));
    } else {
        uvw = tc.xyz;
        // The divide is s times RCP(q), the vertex unit's reciprocal
        // (hw_rcp1), the product rounded toward zero: s = q reads just below
        // 1, the texture's last row or column under wrap, except for a power
        // of two q (hardware, Texture_projective_2D ExplicitQ_UnitRatio; the
        // exactly rounded 1 / q misses its q BD89FF6B and 3D649DCC rows).
        // q = 0: s / q is a huge value of s's sign, 0 for s = 0. Clamped it
        // reads an edge (Texgen_with_texture_matrix ObjectLinear_Arbitrary:
        // four quadrants by the signs of s and t); wrapped, a huge float is
        // a whole number and reads texel 0 (Texgen_normal_map MatrixOff).
        if (tc.w != 1.0) {
            if (tc.w == 0.0) uvw = sign(tc.xyz) * 1.2676506e30; // 2^100
            else {
                float rq = hw_rcp1(tc.w);
                uvw = vec3(nv_mul_rz(tc.x, rq), nv_mul_rz(tc.y, rq), nv_mul_rz(tc.z, rq));
            }
        }
        // DOT_STR_3D on a cube map: its +X face is read as a 2D texture at
        // ((1 + s) / 2, (1 - t) / 2), whatever r and q (hardware:
        // Dot_STR_3D_cube_q DotSTR3D_CubeQ_PlusX / _MinusX: s = +1 and -1
        // read the same texels, column 0 under wrap, row (1 - t) * 32 of
        // 64, for q = 0, 1 and -1; Texture_cubemap DotSTR3D_*: small s and
        // t read the +X face's texels 32 / 31-32, not 31).
        if (g_tex_str3d && g_tex.d.cube) uvw = vec3((1.0 + tc.x) * 0.5, (1.0 - tc.y) * 0.5, 0.0);
    }
    // Shadow maps: PROJECT3D compares against r / q (clamped to the depth
    // range), PROJECT2D against 0.
    float dmax = dfloat ? (dfmt == 1u ? ZETA_F24_MAX : ZETA_F16_MAX) : dfmt == 1u ? 16777215.0 : 65535.0;
    // r / q is r times RCP(q) (hw_rcp1, as s / q above): computed for
    // PROJECT3D only, the one mode that takes it (and not in a shader without
    // depth textures, where nothing reads the reference).
    g_tex.shadow_r = 0.0;
    if (TK_HAS_DEPTH && mode == 2u) {
        float rq = tc.w != 0.0 && tc.w != 1.0 ? tc.z * hw_rcp1(tc.w) : tc.z;
        g_tex.shadow_r = clamp(rq, 0.0, dmax);
    }
    // Outside a depth map the border colour's low 24 (Z24) or 16 (Z16) bits
    // are the depth, compared as a texel's: border 0 and 80000000 read 0,
    // FFFFFFFF and 00FFFFFF the greatest depth (Emusyne hardware research,
    // raddad772: probe tx_shadow "outside 0-3", the fixed formats; the
    // float formats are decoded the same way, untested).
    if (TK_HAS_DEPTH && g_tex.shadow) {
        uint b = vs_at(TEX_VS(NV097_SET_TEXTURE_BORDER_COLOR, t));
        uint v = dfmt == 1u ? b & 0xFFFFFFu : b & 0xFFFFu;
        float d = !dfloat ? float(v)
                : dfmt == 1u ? (v == 0u ? 0.0 : uintBitsToFloat(v << 7))
                             : (v == 0u ? 0.0 : uintBitsToFloat((v << 11) + 0x3C000000u));
        g_tex.border_color = shadow_compare(d);
    }
    // The reference is compared at the depth format's precision: truncated
    // to an integer, or for the float formats to the stored encoding (as
    // the zeta write, zeta_float_encode()).  (Golden: Texture shadow
    // comparator 3P* / 3F* EQ / NE pages.)
    if (TK_HAS_DEPTH && mode == 2u) {
        float r = g_tex.shadow_r;
        if (!dfloat) r = floor(r);
        else if (dfmt == 2u) {          // Z16 float: e4m12, bias 7
            uint b = floatBitsToUint(r);
            r = r < 0.0078125 ? 0.0 : uintBitsToFloat((((b - 0x3C000000u) >> 11) << 11) + 0x3C000000u);
        } else {                        // Z24 float: fp32 >> 7
            r = uintBitsToFloat((floatBitsToUint(r) >> 7) << 7);
        }
        g_tex.shadow_r = r;
    }
    if (mode == 1u) uvw.z = 0.0;   // a volume in a 2D stage: its first layer (r = 0)
    if (g_tex.d.lin) uvw.xy /= vec2(g_tex.size.xy);   // linear textures are addressed in texels

    vec3 p0 = uvw * vec3(g_tex.size);
    vec3 dx = dFdx(p0) * g_dscale.x, dy = dFdy(p0) * g_dscale.y;
    g_tex_tie_dy = max(abs(dx.y), abs(dy.y));
    if ((host && !host_vol) || g_tex.d.dims != 3u) { dx.z = 0.0; dy.z = 0.0; }
    // Wrap (address mode 1) takes the coordinate's fraction before it is
    // scaled to texels, so a coordinate far from 0 keeps the fraction bits
    // it has (Emusyne hardware research, raddad772: probe tx_coords, u =
    // 2^17 .. 2^21 + (10.5 + k/32) / 64 on 64 texels filters halfway
    // between two texels).  (The derivatives above are taken unwrapped, and
    // two or more anisotropic taps keep the unwrapped coordinate:
    // Texture_anisotropy Anisotropy-8 reads 144 pixels further off the
    // golden with them wrapped.)
    vec3 wbase = g_tex.d.lin ? vec3(0.0) : mix(vec3(0.0), floor(uvw) * vec3(g_tex.size), equal(modes, uvec3(NV097_SET_TEXTURE_ADDRESS_U_WRAP)));
    vec3 pw = p0 - wbase;
    float rho = max(length(dx), length(dy));
    // Anisotropy (CONTROL0 [5:4] = N): the level of max(major / 2^N, minor)
    // and 2^N bilinear taps of equal weight spaced evenly along the major
    // axis, at ((i + 1/2) / 2^N - 1/2) times its footprint (Emusyne hardware
    // research, raddad772: probe tx_aniso, axes u, v and 45 degrees).
    // (Only when the major axis minifies: a magnified footprint, untested,
    // takes one tap.)
    // The taps are fewer where the footprint is less anisotropic:
    // floor(major / minor) of them, at most 2^N (ratio 3 under aniso 2 or
    // 3: three taps of 1/3, one texel apart; ratio 4 under aniso 3: four).
    uint ntap = 1u;
    vec3 major = vec3(0.0);
    if (TK_HAS_ANISO) {
        uint aniso = NV_GET(c0, NV097_SET_TEXTURE_CONTROL0_MAX_ANISOTROPY);
        major = length(dx) >= length(dy) ? dx : dy;
        float minor = min(length(dx), length(dy));
        if (aniso != 0u && rho > 1.0) {
            rho = max(rho / float(1u << aniso), minor);
            ntap = uint(clamp(floor(length(major) / max(minor, 1e-6)), 1.0, float(1u << aniso)));
        }
    }
    float bias = float(int(filt << 19) >> 19) / 256.0;
    // A zero cube direction has an infinite LOD (its smallest level, or the
    // MAX_LOD_CLAMP level: CubemapZeroVectorMipmap_*).
    // The level of detail has 8 fraction bits, rounded: the level blend's
    // weight is a 256th and MIPMAP_NEAREST rounds 2.4998 up (Emusyne
    // hardware research, raddad772: probe tx_lod_b, "min 3 scale 1+k/32").
    float lod = zero_dir ? 1e30 : floor(((rho > 0.0 ? log2(rho) : -32.0) + bias) * 256.0 + 0.5) / 256.0;
    // CONTROL0's LOD clamps apply before the min / mag choice: MIN_LOD_CLAMP
    // 1.0 minifies to level 1 even a magnified texture, MAX_LOD_CLAMP 0
    // magnifies (CubemapZeroVectorMipmap_* C / T / 0 rows).
    float max_clamp = float(NV_GET(c0, NV097_SET_TEXTURE_CONTROL0_MAX_LOD_CLAMP)) / 256.0;
    lod = clamp(lod, min(float(NV_GET(c0, NV097_SET_TEXTURE_CONTROL0_MIN_LOD_CLAMP)) / 256.0, max_clamp), max_clamp);
    uint minf = NV_GET(filt, NV097_SET_TEXTURE_FILTER_MIN), magf = NV_GET(filt, NV097_SET_TEXTURE_FILTER_MAG);
    // A linear (rectangle) texture always filters with its MAG filter
    // (Emusyne hardware research, raddad772: probes tx_lod_b, tx_shadow
    // "filter 01022000 scale 2": MAG nearest, minified, reads whole texels).
    bool magnify = lod <= 0.0 || g_tex.d.lin;
    // CONVOLUTION_2D_LOD0 (MIN 7 / MAG 4): level 0 through the kernel.
    uint conv = TK_HAS_FILT_GENERIC && (magnify ? magf == 4u : minf == 7u) ? max((filt >> 13) & 7u, 1u) : 0u;
    // (A stage keyed for it, class bit 14: always, its kernel the key's.)
    g_tex_conv2d = (TK_WORD[t] & TK_CONV) != 0u;
    if (g_tex_conv2d) conv = (TK_WORD[t] & TK_CONV_GAUSS) != 0u ? 2u : 1u;
    // The level(s) to sample: one, or two blended (*_MIPMAP_LINEAR).
    uint l0 = 0u, l1 = 0u, nlev = 1u;
    float lf = 0.0;
    bool linear;
    if (magnify || minf <= 2u || minf == 7u) {
        linear = magnify ? magf != 1u : minf != 1u;
    } else {
        lod = min(lod, float(g_tex.d.levels - 1u));
        linear = minf == 4u || minf == 6u;
        if (minf <= 4u) {                               // *_MIPMAP_NEAREST
            l0 = uint(floor(lod + 0.5));
        } else {
            l0 = uint(floor(lod)); l1 = min(l0 + 1u, g_tex.d.levels - 1u);
            lf = fract(lod); nlev = 2u;
        }
    }
    if (!TK_HAS_LINEAR) linear = false;   // point sampling only (filter class 1)
    if (!TK_HAS_POINT) linear = true;     // MAG and MIN both linear (class bit 12)
    // Filter classes 1 and 2 read one level (two levels of a one-level
    // texture are level 0 twice, the second with weight 0).
    if (!TK_HAS_LEVELS2) { nlev = 1u; l1 = l0; lf = 0.0; }
    if (g_tex_conv2d) { nlev = 1u; l0 = 0u; l1 = 0u; lf = 0.0; }   // (level 0, as found above)
    g_tex_isum = linear && conv == 0u &&
                 ((host && !host_vol) || (dfmt == 0u && !g_tex.wide16 && g_tex.signed_mask == 0u && g_tex.d.dims != 3u));
    g_tex_vseq = linear && conv == 0u && (!host || host_vol) && dfmt == 0u && !g_tex.wide16 && g_tex.signed_mask == 0u &&
                 g_tex.d.dims == 3u;
    // (A host image stage: the same arithmetic as the integer filter below,
    // g_tex_isum = linear for its states.)
    vec4 r = vec4(0.0);
#ifdef NV2A_HOST_IMAGES
    // (A host image stage's levels without the loop: fewer values live
    // across it, and its body is small.)
    if (host && TK_HAS_ANISO && ntap > 1u) {
        // (Anisotropic: the taps as the loop below, each one host sample;
        // one tap is the plain sample below.)
        for (uint i = 0u; i < nlev; i++) {
            uint l = i == 0u ? l0 : l1;
            vec4 s = vec4(0.0);
            [[dont_unroll]] for (uint j = 0u; j < ntap; j++) {
                vec3 p = (ntap == 1u ? pw : p0) + ((float(j) + 0.5) / float(ntap) - 0.5) * major;
                s += sample_host_level(t, face, l, p / float(1u << l), linear, modes);
            }
            float wl = nlev == 1u ? 1.0 : i == 0u ? 1.0 - lf : lf;
            r += wl / float(ntap) * s;
        }
    } else if (host_vol) {
        r += (nlev == 1u ? 1.0 : 1.0 - lf) * sample_host_vol(t, l0, pw / float(1u << l0), linear, modes);
        if (nlev == 2u) r += lf * sample_host_vol(t, l1, pw / float(1u << l1), linear, modes);
    } else if (host) {
        r += (nlev == 1u ? 1.0 : 1.0 - lf) * sample_host_level(t, face, l0, pw / float(1u << l0), linear, modes);
        if (nlev == 2u) r += lf * sample_host_level(t, face, l1, pw / float(1u << l1), linear, modes);
    } else
#endif
    // (Not [[dont_unroll]]: a single level's loop goes away.)
    for (uint i = 0u; i < nlev; i++) {
        uint l = i == 0u ? l0 : l1;
        vec4 s = vec4(0.0);
        if (TK_HAS_ANISO) {
            // (Only a stage keyed for anisotropy, class bit 13, compiles the taps.)
            [[dont_unroll]] for (uint j = 0u; j < ntap; j++) {
                vec3 p = (ntap == 1u ? pw : p0) + ((float(j) + 0.5) / float(ntap) - 0.5) * major;
                if (TK_HAS_NONHOST) s += sample_level(face, l, p / float(1u << l), linear && conv == 0u, modes, conv);
            }
        } else
        if (TK_HAS_NONHOST) s = sample_level(face, l, pw / float(1u << l), linear && conv == 0u, modes, conv);
        float wl = nlev == 1u ? 1.0 : i == 0u ? 1.0 - lf : lf;
        if (TK_HAS_ANISO) wl /= float(ntap);
        r += wl * s;
    }
    if (TK_HAS_WIDE16 && g_tex.wide16) return wide16_bytes(r);
    if (dfmt == 0u) {
        // A filtered 8-bit channel is rounded to 8 bits, an exact half up
        // (toward positive for signed channels); signed channels clamp to
        // -1 afterwards (Texture_filter FilterTie_A8R8G8B8, _Signed).
        uint sm = g_tex.signed_mask;
        bvec4 sg = bvec4((sm & 2u) != 0u, (sm & 4u) != 0u, (sm & 8u) != 0u, (sm & 1u) != 0u);
        // (The integer filter's sums: one level's S, or two levels' blended.)
        if (g_tex_isum) r = nv_unorm8(floor(r / 65536.0 + 0.5));
        // The mean of several point taps (anisotropy) is rounded the same
        // way: (FF + 66) / 2 gives B3 (Texture_anisotropy Anisotropy-2).
        else if (linear || nlev == 2u || conv != 0u || ntap > 1u)
            r = mix(nv_unorm8(floor(r * 255.0 + 0.5)), floor(r * 127.5 + 0.5) / 127.5, sg);
        r = mix(r, max(r, vec4(-1.0)), sg);
    }
    return r;
}

// The texture stages.  SET_SHADER_STAGE_PROGRAM selects each stage's mode
// (5 bits per stage); CONTROL0 bit 30 enables a stage's texture.
//   0 none, 1 2D projective, 2 3D projective, 3 cube, 4 pass-through,
//   5 clip plane, 6 bump env map, 7 bump env map + luminance, 8 BRDF,
//   9 dot ST, 10 dot ZW, 11 dot reflect diffuse, 12 dot reflect specular,
//   13 dot STR 3D, 14 dot STR cube, 15 dependent AR, 16 dependent GB,
//   17 dot product, 18 dot reflect specular (constant eye).
// Dependent stages read an earlier stage's result: stage 1 reads stage 0,
// stages 2 and 3 the stage SET_SHADER_OTHER_STAGE_INPUT names ([19:16],
// [23:20]).  Dot product stages dot their texture coordinates (s, t, r)
// with that result, mapped per SET_DOT_RGBMAPPING ([3:0], [7:4], [11:8]
// for stages 1-3).
bool g_clip_kill = false;
bool g_depth_replace = false;   // DOT_ZW: the fragment's depth (0..1)
float g_depth_value = 0.0;

// SET_DOT_RGBMAPPING: 0 = zero to one, 1 = -1..1 (D3D, excess 128),
// 2 = -1..1 (GL, two's complement), 3 = -1..1 (two's complement / 127);
// the HILO modes take (HI, LO) as the texture gave them (signed per its
// filter): 4 = (HI, LO, 1), 5-7 = hemisphere, (HI, LO, sqrt(1 - HI² - LO²)).
vec3 dot_map(uint m, vec4 c, uint stage) {
    // (Its signed channels: SET_TEXTURE_FILTER [28] A, [29] R, [30] G, [31] B.)
    uint sm = NV_GET(ds(g_draw, DS_TEX_FILTER + stage), NV097_SET_TEXTURE_FILTER_SIGNED);
    bvec4 sg = notEqual(uvec4(sm) & uvec4(2u, 4u, 8u, 1u), uvec4(0u));
    if (m == 4u) {
        // HILO_1 on a 32-bit texel takes the decoded channels as HI = A:R
        // and LO = G:B, / 65536 (Pixel_shader DotZW_HILO_*: the word
        // 0x12345678 gives z = 65535 * HI = 0x1233 as A8R8G8B8, 0xFF33 as
        // X8R8G8B8 (alpha 1), 0x7855 as B8G8R8A8; ZSprite XDK sample: a
        // D24S8 depth buffer read as A8R8G8B8, HI = z[23:8]).
        uint f = NV_GET(ds(g_draw, DS_TEX_FORMAT + stage), NV097_SET_TEXTURE_FORMAT_COLOR);
        if (nv_fmt_bytes4(f) || f == NV097_SET_TEXTURE_FORMAT_COLOR_SZ_YB16YA16 || f == NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_YB16YA16) {
            // (Filtered texels keep their fractions: the byte pairs are
            // filtered as 16-bit values, Bump_map R16B16 pages.)
            // The bytes are read unsigned whatever the sign flags (Bump_map
            // R16B16 Gs / As quadrants read as Gu / Au): a signed channel's
            // channel goes back to its byte.
            vec4 x = mix(c * 255.0, texel_byte(c), sg), xr = round(x);
            vec4 b = mix(x, xr, lessThan(abs(x - xr), vec4(1.0 / 1024.0)));
            return vec3((b.a * 256.0 + b.r) / 65536.0, (b.g * 256.0 + b.b) / 65536.0, 1.0);
        }
        return vec3(c.rg, 1.0);
    }
    if (m >= 5u) {
        // HILO16 and 32-bit texels: HI = YB (A:R), LO = YA (G:B), the bytes
        // as the texture stored them (a signed channel is converted back),
        // always two's complement 16-bit / 32767: the stage's sign flags do
        // not matter (Texture_signed_component_tests DotSTHiLoHemi(Signed),
        // Pixel_shader DotZW_HILOHemi_*, A8R8G8B8 and YB16YA16 alike).
        uint f = NV_GET(ds(g_draw, DS_TEX_FORMAT + stage), NV097_SET_TEXTURE_FORMAT_COLOR);
        if (f == NV097_SET_TEXTURE_FORMAT_COLOR_SZ_YB16YA16 || f == NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_YB16YA16 || nv_fmt_bytes4(f)) {
            vec4 b = mix(round(c * 255.0), texel_byte(c), sg);
            int hi = int(b.a * 256.0 + b.r), lo = int(b.g * 256.0 + b.b);
            hi -= hi >= 32768 ? 65536 : 0;
            lo -= lo >= 32768 ? 65536 : 0;
            return vec3(float(hi) / 32767.0, float(lo) / 32767.0, nv_hilo_hemi_z(hi, lo));
        }
        return vec3(c.rg, sqrt(max(1.0 - dot(c.rg, c.rg), 0.0)));
    }
    // The byte mappings read the texel bytes whatever the input's sign
    // flags (Texture signed component tests DotST: the RSIGNED rows read
    // as the unsigned ones): undo the signed conversion.
    c = mix(c, nv_unorm8(texel_byte(c)), sg);
    if (m == 0u) return c.rgb;
    vec3 x = round(c.rgb * 255.0);
    if (m == 1u) return (x - 128.0) / 127.0;
    vec3 sx = mix(x, x - 256.0, greaterThanEqual(x, vec3(128.0)));
    if (m == 2u) return nv_unorm8(2.0 * sx + 1.0);
    return sx / 127.0;
}

// A channel as a signed bump offset: the byte taken as two's complement,
// / 128, whether or not the input texture's channel is signed
// (SET_TEXTURE_FILTER); an unsigned channel is filtered as unsigned and
// wraps at 0x80 (Texture signed component tests BumpEnvDecode: with a
// 0.25 matrix 0x7F, 0x80, 0x81, 0xFF move the lookup by +63.5, -64,
// -63.5, -0.5 texels; BumpEnvFiltered).  A signed channel goes back to its
// byte (BumpEnvDecode: the signed rows read as the unsigned ones, 0x80 too).
float bump_channel(uint input_stage, uint chan_bit, float c) {
    bool sg = (ds(g_draw, DS_TEX_FILTER + input_stage) & chan_bit) != 0u;
    float x = sg ? texel_byte(vec4(c)).x : round(c * 255.0);
    return (x >= 128.0 ? x - 256.0 : x) / 128.0;
}

bool stage_enabled(uint t) { return NV_TEST(ds(g_draw, DS_TEX_CONTROL0 + t), NV097_SET_TEXTURE_CONTROL0_ENABLE); }

// w: the stage's class word when it is a constant (the unrolled stages of a
// specialised shader), else 0 (generic: every path from the state).  A
// generic class word with a mode gives the mode, input stage and dot mapping.
void texture_stage(uint t, uint w, uint modes, uint dotmaps, uint inputs, vec4 tc[4], inout vec4 tex[4],
                   inout float dots[4]) {
    uint mc = w & 7u;
    uint wmode = mc == TK_MODE_GENERIC ? (w >> TK_GMODE_SHIFT) & 0x1Fu : 0u;
    // Mode NONE and a disabled texture: constants.
    if (mc == TK_MODE_NONE) { tex[t] = vec4(0.0, 0.0, 0.0, 1.0); return; }
    if (mc == TK_MODE_DISABLED) { tex[t] = vec4(0.0); return; }
    // Classes 2 and 3: an enabled texture in mode 1, 2 or 3, sampled at the
    // stage's own coordinates.
    bool direct = mc == TK_MODE_PROJ || mc == TK_MODE_CUBE;
    {
        uint mode = wmode != 0u ? wmode : (modes >> (t * 5u)) & 0x1Fu;
        uint io = wmode != 0u ? w : nv_tex_stage_inputs(t, inputs, dotmaps);
        uint in_stage = (io >> TK_GIN_SHIFT) & 3u;
        vec4 src = tex[in_stage];
        uint dmap = (io >> TK_GMAP_SHIFT) & 0xFu;
        vec4 r = vec4(0.0);
        bool en = direct || stage_enabled(t);
        // One sample_stage() call site per stage (the modes only choose its
        // coordinates and mode): inlined per mode, the shader grows past
        // what the driver's compiler handles in reasonable time.
        vec4 scoord = tc[t];
        uint smode = 0u;
        float lum = 1.0;
        // (Without a generic mode class every stage's mode is 0-5 or its word's.)
        switch (direct ? 1u : wmode != 0u || TK_HAS_MODE_GENERIC || mode <= 5u ? mode : 0u) {
        case 0u: r = vec4(0.0, 0.0, 0.0, 1.0); break;   // NONE (so r0.a starts at 1.0)
        case 1u: case 2u: case 3u:
            if (en) smode = mode;
            break;
        // PASS_THROUGH: the coordinate as an 8-bit colour (nv_float_to_u8).
        case 4u: r = nv_unorm8(vec4(nv_float_to_u8(tc[t].x), nv_float_to_u8(tc[t].y), nv_float_to_u8(tc[t].z),
                                    nv_float_to_u8(tc[t].w))); break;
        case 5u: {
            // CLIP_PLANE: the fragment dies where a coordinate is < 0, or
            // with SET_SHADER_CLIP_PLANE_MODE's bit (4·t + component) set,
            // >= 0.  Its register reads FF000000 (Emusyne hardware
            // research, raddad772: probe tx_none "clip plane").
            r = vec4(0.0, 0.0, 0.0, 1.0);
            uint cmp = dext(g_draw, EXT_CLIP_PLANE_MODE) >> (t * 4u);
            for (uint c = 0u; c < 4u; c++)
                if (((cmp >> c) & 1u) != 0u ? tc[t][c] >= 0.0 : tc[t][c] < 0.0) g_clip_kill = true;
            break;
        }
        case 6u: case 7u: {
            // Bump env map: (du, dv) = the input's (B, G), through the
            // stage's 2×2 matrix, offset the stage's (s, t); the luminance
            // variant scales the result by R · scale + offset.  The matrix
            // words (BUMP_ENV_MAT +0..+12 = m00, m01, m10, m11) act as
            // s += m00·B + m11·G, t += m01·B + m10·G (Pixel_shader
            // BumpEnvMapChannels: B 40 moves x with m00, y with m01; G 40
            // moves y with m10, x with m11).
            if (t == 0u || !en) break;
            uint b = EXT_BUMP_ENV + (t - 1u) * 6u;
            mat2 m = mat2(uintBitsToFloat(dext(g_draw, b + 0u)), uintBitsToFloat(dext(g_draw, b + 1u)),
                          uintBitsToFloat(dext(g_draw, b + 3u)), uintBitsToFloat(dext(g_draw, b + 2u)));
            vec2 d = vec2(bump_channel(in_stage, 0x80000000u, src.b), bump_channel(in_stage, 0x40000000u, src.g));
            scoord = vec4(tc[t].xy + m * d, tc[t].z, 1.0);
            smode = 1u;
            // The luminance is R as an unsigned byte, also with RSIGNED set
            // (BumpEnvLuminance: the U and R rows read the same).
            if (mode == 7u) {
                float lr = src.r;
                if (NV_TEST(ds(g_draw, DS_TEX_FILTER + in_stage), NV097_SET_TEXTURE_FILTER_RSIGNED))
                    lr = nv_unorm8(texel_byte(vec4(lr)).x);
                lum = lr * uintBitsToFloat(dext(g_draw, b + 4u)) + uintBitsToFloat(dext(g_draw, b + 5u));
            }
            break;
        }
        case 9u: case 10u: case 11u: case 12u: case 13u: case 14u: case 17u: case 18u: {
            if (t == 0u) break;
            dots[t] = dot(tc[t].xyz, dot_map(dmap, src, in_stage));
            // DOT_PRODUCT's register holds the dot's float bits as A8R8G8B8
            // (probe tx_none "2d, dot, dot st on": 3E93C6FA, 0.2886, for
            // texel A0C040 . (.1 .2 .3)).
            if (mode == 17u) {
                uint w = floatBitsToUint(dots[t]);
                r = nv_unorm8(vec4(float((w >> 16) & 255u), float((w >> 8) & 255u), float(w & 255u), float(w >> 24)));
            }
            if (mode == 9u && t >= 2u && en) {                // DOT_ST
                scoord = vec4(dots[t - 1u], dots[t], 0.0, 1.0); smode = 1u;
            }
            if (mode == 10u && t >= 2u) {                     // DOT_ZW
                // The quotient is the depth in zeta units (ZSprite XDK
                // sample: (HI + LO / 65535) / (1 / D3DZ_MAX_D24S8), "Zfinal
                // ranges [0..Zmax]"), not a 0..1 fraction.
                g_depth_replace = true;
                g_depth_value = dots[t] != 0.0 ? dots[t - 1u] / dots[t] : uintBitsToFloat(0x7F800000u);
                // A negative quotient discards the fragment: neither colour
                // nor depth is written (Pixel_shader DotZW_HILOHemi_*: the
                // negated rows draw no quad and read back the cleared depth).
                if (g_depth_value < 0.0) g_clip_kill = true;
            }
            if (mode == 11u && t == 2u && en) {               // DOT_RFLCT_DIFF
                uint in3 = min((inputs >> 20) & 3u, 2u);
                uint map3 = (dotmaps >> 8) & 0xFu;
                scoord = vec4(dots[1], dots[2], dot(tc[3].xyz, dot_map(map3, tex[in3], in3)), 1.0);
                smode = 3u;
            }
            if ((mode == 12u || mode == 18u) && t == 3u && en) {   // DOT_RFLCT_SPEC(_CONST)
                vec3 n = vec3(dots[1], dots[2], dots[3]);
                vec3 e = mode == 12u ? vec3(tc[1].w, tc[2].w, tc[3].w)
                       : vec3(uintBitsToFloat(dext(g_draw, EXT_EYE_VECTOR)),
                              uintBitsToFloat(dext(g_draw, EXT_EYE_VECTOR + 1u)),
                              uintBitsToFloat(dext(g_draw, EXT_EYE_VECTOR + 2u)));
                float nn = dot(n, n);
                // A zero normal reflects to the zero vector whatever the
                // eye vector (Texture_cubemap DotReflectSpec(Const)ZeroVector:
                // N = 0 with E = +X or +Z reads the zero-vector texel).
                scoord = vec4(nn != 0.0 ? 2.0 * n * dot(n, e) / nn - e : vec3(0.0), 1.0);
                smode = 3u;
            }
            if ((mode == 13u || mode == 14u) && t == 3u && en) {   // DOT_STR_3D / CUBE
                // DOT_STR_3D: see g_tex_str3d.
                g_tex_str3d = mode == 13u;
                scoord = vec4(dots[1], dots[2], dots[3], 1.0);
                smode = mode == 13u ? 2u : 3u;
            }
            break;
        }
        case 15u:                                             // DPNDNT_AR
            if (t != 0u && en) { scoord = vec4(src.a, src.r, 0.0, 1.0); smode = 1u; }
            break;
        case 16u:                                             // DPNDNT_GB
            if (t != 0u && en) { scoord = vec4(src.g, src.b, 0.0, 1.0); smode = 1u; }
            break;
        default:                                              // BRDF: not modelled
            break;
        }
        if (TK_HAS_SAMPLE && (direct || smode != 0u)) {
            // (BUMPENVMAP_LUM scales the colour only: Bump_env_lum's
            // checker alpha 0x7F blends 0.5 whatever the luminance.)
            g_tex_tie = direct || mode <= 3u;
            r = sample_stage(t, scoord, smode);
            // The scaled byte is truncated after adding 34/1024 (Emusyne
            // hardware research, raddad772: probe tx_bump, the luminance
            // rows: floor(255 c lum + e) for e in 32.1 / 1024 .. 36.1 / 1024
            // reads every ARGB row exactly; rounding misses up to 96 bytes).  The
            // colour is taken as a byte first.  (A YUV luminance source,
            // Bump_env_lum BumpEnvLum_YUY2_L / _UYVY_L, reads 1 lower than
            // hardware: not modelled.)
            if (mode == 7u) r.rgb = nv_unorm8(floor(round(r.rgb * 255.0) * lum + 34.0 / 1024.0));
            if (g_tex.ckey_hit) g_clip_kill = true;   // colour key mode 3: discard
        }
        // Alpha kill (CONTROL0 bit 2): a fetched texel with alpha 0 kills
        // the fragment.
        if (TK_HAS_AKILL && (direct || (en && mode != 0u && mode != 4u && mode != 5u && mode != 10u && mode != 17u)) &&
            NV_TEST(ds(g_draw, DS_TEX_CONTROL0 + t), NV097_SET_TEXTURE_CONTROL0_ALPHA_KILL_ENABLE) && r.a == 0.0)
            g_clip_kill = true;
        tex[t] = r;
    }
}

void texture_stages(vec4 tc[4], inout vec4 tex[4]) {
    uint modes = g_e0[EXT_SHADER_STAGES];
    uint dotmaps = dext(g_draw, EXT_DOT_MAPPING);
    uint inputs = dext(g_draw, EXT_STAGE_INPUT);
    float dots[4] = float[4](0.0, 0.0, 0.0, 0.0);
    // A specialised shader (no generic stage word) unrolls the stages, each
    // with its own class (tk_stage()); a generic stage keeps the one loop
    // body: four copies of the generic sample path would take the driver's
    // compiler too long.
    if (TK_WORD[0] != 0u && TK_WORD[1] != 0u && TK_WORD[2] != 0u && TK_WORD[3] != 0u) {
        tk_stage(0u); texture_stage(0u, TK_WORD[0], modes, dotmaps, inputs, tc, tex, dots);
        tk_stage(1u); texture_stage(1u, TK_WORD[1], modes, dotmaps, inputs, tc, tex, dots);
        tk_stage(2u); texture_stage(2u, TK_WORD[2], modes, dotmaps, inputs, tc, tex, dots);
        tk_stage(3u); texture_stage(3u, TK_WORD[3], modes, dotmaps, inputs, tc, tex, dots);
        tk_setup();
    } else {
        [[dont_unroll]] for (uint t = 0u; t < NV097_TEXTURE_STAGES; t++) texture_stage(t, 0u, modes, dotmaps, inputs, tc, tex, dots);
    }
}

// SET_CONTROL0 COLOR_SPACE_CONVERT [31:28]: the final combiner's colour,
// read as R = Y, G = Cb, B = Cr, converted to RGB after fog and before the
// framebuffer blend; alpha passes unchanged (Color space convert
// Diffuse_OffVsOn, PipelineOrder_FogBlendAlpha, Stage1_YUV_WithStage0_RGB).
// 1 = CRYCB_TO_RGB, BT.601 studio swing; 2 = FULL_RANGE_CRYCB_TO_RGB, full
// range with chroma centred at 128 (FullRangeCrYCb).
vec4 csc(vec4 c) {
    uint mode = NV_GET(gpu.data[DRAW_EXT_DW + g_draw * DRAW_EXT_DWORDS + EXT_CONTROL0], NV097_SET_CONTROL0_COLOR_SPACE_CONVERT);
    if (mode != 1u && mode != 2u) return c;
    ivec3 k = ivec3(round(clamp(c.rgb, 0.0, 1.0) * 255.0));
    int u = k.y - 128, v = k.z - 128;
    ivec3 rgb;
    if (mode == 1u) {
        int luma = 298 * (k.x - 16);
        rgb = ivec3((luma + 409 * v + 128) >> 8, (luma - 100 * u - 208 * v + 128) >> 8, (luma + 516 * u + 128) >> 8);
    } else {
        int luma = 256 * k.x;
        rgb = ivec3((luma + 359 * v + 128) >> 8, (luma - 88 * u - 183 * v + 128) >> 8, (luma + 454 * u + 128) >> 8);
    }
    return vec4(nv_unorm8(vec3(clamp(rgb, 0, 255))), c.a);
}

// ===================== Register combiners ==================================
// Precision: the combiner registers hold 9-bit signed values, sign and 8
// bits of magnitude in steps of 1/255 over [-1, 1] (unsigned colours,
// n / 255, are exact in it).  The inputs are loaded into that format and
// each stage's outputs are rounded to it when written; the mappings,
// products, sums and scale / bias are evaluated exactly in between.  The
// final combiner's result is an 8-bit unsigned colour.

vec4 regs[16];
// Specialisation constants of the draw fragment shader (Nv2aFsKey,
// nv2a_fs_key.hpp: constant_id = key index; 0 = generic).  32 + : the
// combiner configuration (32 on; 33 stage count; 34 COMBINER_CONTROL;
// 35 + s colour inputs, 43 + s colour outputs, 51 + s alpha inputs,
// 59 + s alpha outputs; 67 / 68 final combiner CW0 / CW1).
layout(constant_id = 32) const bool SC_COMB_ON = false;
layout(constant_id = 33) const uint SC_COMB_STAGES = 1u;
layout(constant_id = 34) const uint SC_COMB_CONTROL = 0u;
layout(constant_id = 35) const uint SC_CICW0 = 0u;
layout(constant_id = 36) const uint SC_CICW1 = 0u;
layout(constant_id = 37) const uint SC_CICW2 = 0u;
layout(constant_id = 38) const uint SC_CICW3 = 0u;
layout(constant_id = 39) const uint SC_CICW4 = 0u;
layout(constant_id = 40) const uint SC_CICW5 = 0u;
layout(constant_id = 41) const uint SC_CICW6 = 0u;
layout(constant_id = 42) const uint SC_CICW7 = 0u;
uint sc_cicw(uint s) { return s == 0u ? SC_CICW0 : s == 1u ? SC_CICW1 : s == 2u ? SC_CICW2 : s == 3u ? SC_CICW3 : s == 4u ? SC_CICW4 : s == 5u ? SC_CICW5 : s == 6u ? SC_CICW6 : SC_CICW7; }
layout(constant_id = 43) const uint SC_COCW0 = 0u;
layout(constant_id = 44) const uint SC_COCW1 = 0u;
layout(constant_id = 45) const uint SC_COCW2 = 0u;
layout(constant_id = 46) const uint SC_COCW3 = 0u;
layout(constant_id = 47) const uint SC_COCW4 = 0u;
layout(constant_id = 48) const uint SC_COCW5 = 0u;
layout(constant_id = 49) const uint SC_COCW6 = 0u;
layout(constant_id = 50) const uint SC_COCW7 = 0u;
uint sc_cocw(uint s) { return s == 0u ? SC_COCW0 : s == 1u ? SC_COCW1 : s == 2u ? SC_COCW2 : s == 3u ? SC_COCW3 : s == 4u ? SC_COCW4 : s == 5u ? SC_COCW5 : s == 6u ? SC_COCW6 : SC_COCW7; }
layout(constant_id = 51) const uint SC_AICW0 = 0u;
layout(constant_id = 52) const uint SC_AICW1 = 0u;
layout(constant_id = 53) const uint SC_AICW2 = 0u;
layout(constant_id = 54) const uint SC_AICW3 = 0u;
layout(constant_id = 55) const uint SC_AICW4 = 0u;
layout(constant_id = 56) const uint SC_AICW5 = 0u;
layout(constant_id = 57) const uint SC_AICW6 = 0u;
layout(constant_id = 58) const uint SC_AICW7 = 0u;
uint sc_aicw(uint s) { return s == 0u ? SC_AICW0 : s == 1u ? SC_AICW1 : s == 2u ? SC_AICW2 : s == 3u ? SC_AICW3 : s == 4u ? SC_AICW4 : s == 5u ? SC_AICW5 : s == 6u ? SC_AICW6 : SC_AICW7; }
layout(constant_id = 59) const uint SC_AOCW0 = 0u;
layout(constant_id = 60) const uint SC_AOCW1 = 0u;
layout(constant_id = 61) const uint SC_AOCW2 = 0u;
layout(constant_id = 62) const uint SC_AOCW3 = 0u;
layout(constant_id = 63) const uint SC_AOCW4 = 0u;
layout(constant_id = 64) const uint SC_AOCW5 = 0u;
layout(constant_id = 65) const uint SC_AOCW6 = 0u;
layout(constant_id = 66) const uint SC_AOCW7 = 0u;
uint sc_aocw(uint s) { return s == 0u ? SC_AOCW0 : s == 1u ? SC_AOCW1 : s == 2u ? SC_AOCW2 : s == 3u ? SC_AOCW3 : s == 4u ? SC_AOCW4 : s == 5u ? SC_AOCW5 : s == 6u ? SC_AOCW6 : SC_AOCW7; }
layout(constant_id = 67) const uint SC_CW0 = 0u;
layout(constant_id = 68) const uint SC_CW1 = 0u;

// The combiner arithmetic is precise (SPIR-V NoContraction): the driver
// computes it as written, with no fused multiply-adds or refactoring, so
// that the uber pipeline (control words read at run time) and a
// specialised variant (constant control words, whose arithmetic the
// compiler can fold) give the same bits.  Without it a value that lands
// on an exact half before a round() came out 1 lower in some variants
// (the signed texture pages: t * 0.5 + 0.5 of an even t * 255).
vec4  q9(vec4 v)  { precise vec4 x = v * 255.0; precise vec4 r = nv_unorm8(clamp(round(x), -255.0, 255.0)); return r; }
vec3  q9(vec3 v)  { precise vec3 x = v * 255.0; precise vec3 r = nv_unorm8(clamp(round(x), -255.0, 255.0)); return r; }
float q9(float v) { precise float x = v * 255.0; precise float r = nv_unorm8(clamp(round(x), -255.0, 255.0)); return r; }
vec4  q8(vec4 v)  { precise vec4 x = clamp(v, 0.0, 1.0) * 255.0; precise vec4 r = nv_unorm8(round(x)); return r; }
// The interpolated vertex colours to 8 bits: truncated to 15 mantissa bits,
// then rounded half up (nv_round8()).  The vertex shader truncated them to
// 13 bits (vertex_colour()), so a flat colour rounds exactly (hardware,
// ColorPrecision-Threshold); the 15 bits are a fit to gradients
// (3D_primitive, Line_width, Shade_model, Specular: rounding the
// interpolated colour exactly reads a step high in places), not a known
// interpolator width.
float q8c1(float v) { return nv_round8(uintBitsToFloat(floatBitsToUint(v) & 0xFFFFFF00u)); }
vec4  q8c(vec4 v) { return nv_unorm8(vec4(q8c1(v.r), q8c1(v.g), q8c1(v.b), q8c1(v.a))); }


// Input mappings as f(v) * scale + bias, no switch: with run-time control
// words (the generic pipeline) all eight share one multiply-add; constant
// words fold to the single mapping as before.
// The scale and bias are selects, not float[8] tables: a table indexed at
// run time is a per-invocation copy that Intel's Windows compiler keeps in
// scratch memory (see nv2a_tables.glsl).
//   mapping  0   1   2   3   4      5     6   7
//   scale    1  -1   2  -2   1     -1     1  -1
//   bias     0   1  -1   1  -h      h     0   0     (h = 128 / 255)
vec4 apply_mapping(vec4 v, uint mapping) {
    uint m = mapping & 7u;
    // (The half bias is 128 / 255, see output_mapping().)
    float sc = ((m & 1u) != 0u ? -1.0 : 1.0) * ((m >> 1) == 1u ? 2.0 : 1.0);
    float bi = m == 1u || m == 3u ? 1.0 : m == 2u ? -1.0 : m == 4u ? -128.0 / 255.0 : m == 5u ? 128.0 / 255.0 : 0.0;
    vec4 lo = max(v, 0.0);
    vec4 f = mapping >= 6u ? v : mapping >= 2u ? lo : min(lo, 1.0);
    precise vec4 r = f * sc + bi;
    return r;
}

// Input byte → value.  For the RGB portion the alpha flag replicates alpha;
// for the alpha portion it selects alpha (else blue).
vec4 color_input(uint b) {
    vec4 v = regs[NV_GET(b, NV097_SET_COMBINER_ICW_SOURCE)];
    if (NV_TEST(b, NV097_SET_COMBINER_ICW_ALPHA)) v = vec4(v.a);
    // The final combiner's V1 + R0 (register 14, only an input there) keeps
    // its range up to 2 through the unsigned identity mapping.
    if (NV_GET(b, NV097_SET_COMBINER_ICW_SOURCE) == 14u && NV_GET(b, NV097_SET_COMBINER_ICW_MAP) == 0u) return max(v, 0.0);
    return apply_mapping(v, NV_GET(b, NV097_SET_COMBINER_ICW_MAP));
}
float alpha_input(uint b) {
    vec4 v = regs[NV_GET(b, NV097_SET_COMBINER_ICW_SOURCE)];
    return apply_mapping(vec4(NV_TEST(b, NV097_SET_COMBINER_ICW_ALPHA) ? v.a : v.b), NV_GET(b, NV097_SET_COMBINER_ICW_MAP)).x;
}

// Output mappings as (v + bias) * scale (see apply_mapping).
// The half of the biases (here and in the input mappings) is 128 / 255,
// the byte 0x80: Combiner ShiftClamping's BIAS of 191 + 191 stores 254, not
// 254.5 rounded, and Texture signed component tests' "h" readout, a signed
// byte s read as 2s / 255 times HALFBIAS_NEGATE(0) plus it, stores 255,
// 192, 127, 1 and 64 for 7F, 40, FF, 81 and C0.
//   m       0   1   2   3   4   5   6    7
//   scale   1   1   2   2   4   1   0.5  1
//   bias    0  -h   0  -h   0   0   0    0
vec4 output_mapping(vec4 v, uint m) {
    m &= 7u;
    float sc = m == 2u || m == 3u ? 2.0 : m == 4u ? 4.0 : m == 6u ? 0.5 : 1.0;
    float bi = m == 1u || m == 3u ? -128.0 / 255.0 : 0.0;
    precise vec4 r = (v + bi) * sc;
    return r;
}

// ===================== Raster operations ===================================

// GL comparison functions (NEVER 0x200 .. ALWAYS 0x207).
bool compare(uint func, uint a, uint b) {
    switch (func & 7u) {
    case 0u: return false;
    case 1u: return a < b;
    case 2u: return a == b;
    case 3u: return a <= b;
    case 4u: return a > b;
    case 5u: return a != b;
    case 6u: return a >= b;
    default: return true;
    }
}

// GL stencil operations; `ref` for REPLACE.
uint stencil_op(uint op, uint s, uint ref) {
    switch (op) {
    case NV097_SET_STENCIL_OP_V_ZERO: return 0u;
    case NV097_SET_STENCIL_OP_V_REPLACE: return ref;
    case NV097_SET_STENCIL_OP_V_INCRSAT: return min(s + 1u, 255u);
    case NV097_SET_STENCIL_OP_V_DECRSAT: return s > 0u ? s - 1u : 0u;
    case NV097_SET_STENCIL_OP_V_INVERT: return ~s & 0xFFu;
    case NV097_SET_STENCIL_OP_V_INCR: return (s + 1u) & 0xFFu;   // (wraps)
    case NV097_SET_STENCIL_OP_V_DECR: return (s - 1u) & 0xFFu;   // (wraps)
    default:      return s;   // KEEP
    }
}

// GL blend factors.
vec4 blend_factor(uint f, vec4 s, vec4 d, vec4 k) {
    switch (f) {
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ZERO: return vec4(0.0);
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE: return vec4(1.0);
    case NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_COLOR: return s;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_SRC_COLOR: return 1.0 - s;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_ALPHA: return vec4(s.a);
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_SRC_ALPHA: return vec4(1.0 - s.a);
    case NV097_SET_BLEND_FUNC_SFACTOR_V_DST_ALPHA: return vec4(d.a);
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_DST_ALPHA: return vec4(1.0 - d.a);
    case NV097_SET_BLEND_FUNC_SFACTOR_V_DST_COLOR: return d;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_DST_COLOR: return 1.0 - d;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_ALPHA_SATURATE: { float f = min(s.a, 1.0 - d.a); return vec4(f, f, f, 1.0); }
    case NV097_SET_BLEND_FUNC_SFACTOR_V_CONSTANT_COLOR: return k;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_CONSTANT_COLOR: return 1.0 - k;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_CONSTANT_ALPHA: return vec4(k.a);
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_CONSTANT_ALPHA: return vec4(1.0 - k.a);
    default:      return vec4(1.0);
    }
}

// Whether factor f is one of the four of SET_BLEND_COLOR (blend_factor()'s k).
bool blend_reads_constant(uint f) {
    return f >= NV097_SET_BLEND_FUNC_SFACTOR_V_CONSTANT_COLOR && f <= NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_CONSTANT_ALPHA;
}

// Factor f for source s, given its value f0 for a source of the same alpha:
// only the source colour factors differ.
vec4 blend_factor_of(uint f, vec4 f0, vec4 s) {
    return f == NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_COLOR ? s : f == NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_SRC_COLOR ? 1.0 - s : f0;
}

// A colour term as an 8-bit two's complement value (0x80 .. 0xFF negative).
vec4 signed_byte(vec4 v) {
    vec4 b = round(clamp(v, 0.0, 1.0) * 255.0);
    return nv_unorm8(mix(b, b - 256.0, greaterThanEqual(b, vec4(128.0))));
}
vec4 blend(uint eq, vec4 s, vec4 sf, vec4 d, vec4 df) {
    switch (eq) {
    case NV097_SET_BLEND_EQUATION_V_FUNC_SUBTRACT: return s * sf - d * df;
    case NV097_SET_BLEND_EQUATION_V_FUNC_REVERSE_SUBTRACT: return d * df - s * sf;
    case NV097_SET_BLEND_EQUATION_V_MIN: return min(s, d);
    case NV097_SET_BLEND_EQUATION_V_MAX: return max(s, d);
    // The signed equations take the source as a two's complement byte,
    // added to / subtracted from the destination, saturating (Blend_tests
    // SignedAdd: 0xC0 + 0xFF reads 0xBF, 0x40 + 0x80 reads 0x00;
    // SignedReverseSubtract: 0x40 - 0x80 reads 0xC0).  Both blend factors
    // are ignored (Blend_tests #spot_*_SADD / _SREVSUB: every source and
    // destination factor draws the same cells).
    case NV097_SET_BLEND_EQUATION_V_FUNC_REVERSE_SUBTRACT_SIGNED: return d - signed_byte(s);
    case NV097_SET_BLEND_EQUATION_V_FUNC_ADD_SIGNED: return d + signed_byte(s);
    default:      return s * sf + d * df;   // FUNC_ADD
    }
}

// The value the colour surface holds for `c` (its channel depth), kept
// expanded to 8 bits in the render target so that later reads (blending)
// see what the hardware would.  The 16-bit formats keep the top bits of
// the 8-bit colour: truncation, not rounding (Surface format R5G6B5 /
// X1R5G5B5 golden pages, DITHER_ENABLE off).  The 32-bit formats round
// to 8 bits here, not in the storage image write: on an Intel Xe (Mesa
// ANV) the write's conversion missed values whose 8-bit remainder is
// 127/255 (a blend sum such as 199 + 127/255 was stored as 199; the
// hardware and Vulkan's blender give 200: Blend_tests #spot_srcA_ADD,
// #spot_1-dstA_ADD and more).  X1A7R8G8B8 keeps a 7-bit alpha
// (nv2a_surface_a7.glsl): a blend reading the destination alpha sees it
// whether the pixel went through RAM or not (Blend_surface
// DstAlpha_XA_*: 129, not 128, over a 0x80 background).  With
// SET_DITHER_ENABLE the 16-bit fields are dithered at surface pixel sp
// (nv2a_dither.glsl); a blended colour by blend_dithered().
vec4 surface_quantize(vec4 c, uint fmt, uvec2 sp, bool dither) {
    c = clamp(c, 0.0, 1.0);
    if (fmt == 6u || fmt == 7u) return vec4(nv_unorm8(round(c.rgb * 255.0)), nv_a7_quantize(c.a));
    if (fmt > 3u) return nv_unorm8(round(c * 255.0));
    uvec3 c8 = uvec3(round(c.rgb * 255.0));
    uint gbits = fmt == 3u ? 6u : 5u;                   // R5G6B5 / X1R5G5B5
    // (A branch, not a select: the dither is not computed where it is off.)
    uvec3 f = uvec3(c8.r >> 3, c8.g >> (8u - gbits), c8.b >> 3);
    if (dither)
        f = uvec3(nv_dither_field(c8.r, 5u, 0u, sp.x, sp.y), nv_dither_field(c8.g, gbits, 1u, sp.x, sp.y),
                  nv_dither_field(c8.b, 5u, 0u, sp.x, sp.y));
    return nv_unorm8(vec4(expand5(f.r), gbits == 6u ? expand6(f.g) : expand5(f.g), expand5(f.b), 255u));
}

// The source and destination operands the blender sees on an undithered
// 16-bit surface: the 8-bit colour cut to the surface's channel depth
// (the bits below cleared, not replicated).  The blend is then rounded to
// 8 bits and truncated by surface_quantize().  Fits every pixel of the
// blended Surface format X1R5G5B5 quads (source x alpha over 0); with the
// destination operand read so, the six failing 16-bit Blend_surface
// *_Add_SrcA_* pages pass.  A DST_COLOR factor reads the destination as
// stored, its low bits replicated (Surface_format DstExpand_*: DST_COLOR,
// ZERO with source 0x80 stores 16 from 31).  32-bit surfaces blend the
// full 8-bit colour; dithered 16-bit ones blend_dithered().
vec4 blend_source(vec4 c, uint fmt) {
    if (fmt > 3u) return c;
    uvec3 c8 = uvec3(round(clamp(c.rgb, 0.0, 1.0) * 255.0));
    c8 &= fmt == 3u ? uvec3(0xF8u, 0xFCu, 0xF8u) : uvec3(0xF8u);
    return vec4(nv_unorm8(vec3(c8)), c.a);
}

// A blend on a dithered 16-bit surface: the 8-bit source with the dither
// offset of nv_dither_blend_field(), the destination field at the middle
// of its step, the source alpha weighing a / 256 (0x80 is 1/2).  Fits every
// readout of Surface_format Dither_Blend_Model (ONE / ZERO, and SRC_ALPHA /
// ONE_MINUS_SRC_ALPHA at 0x80 over 0x00 and 0xC0) and the blended rows of
// Dither_Anchor and Dither_R5G6B5_On.  An opaque source gives the
// unblended patterns.  (Hardware, Emusyne hardware research, raddad772,
// probe px_r2: a dithered ramp added to black stores the unblended
// dither.)
// Blend factors ZERO (source) and ONE (destination) with FUNC_ADD (the
// colour of a stencil-only pass): blend_dithered()'s low and high sums are
// both the destination's field middle, so every field keeps the
// destination's own (no dither step); dst_dithered_kept() returns that
// result without the eight-tap search.
bool blend_keeps_dst(uvec4 d12) {
    return d12.y == NV097_SET_BLEND_FUNC_SFACTOR_V_ZERO && d12.z == NV097_SET_BLEND_FUNC_SFACTOR_V_ONE &&
           d12.w == NV097_SET_BLEND_EQUATION_V_FUNC_ADD;
}
vec4 dst_dithered_kept(vec4 dst, uint fmt) {
    vec3 fstep = vec3(8.0, fmt == 3u ? 4.0 : 8.0, 8.0);
    uvec3 f = uvec3(floor(round(clamp(dst.rgb, 0.0, 1.0) * 255.0) / fstep));
    return nv_unorm8(vec4(expand5(f.r), fmt == 3u ? expand6(f.g) : expand5(f.g), expand5(f.b), 255u));
}

vec4 blend_dithered(uvec4 d12, vec4 c, vec4 dst, vec4 k, uint fmt, uvec2 sp) {
    vec3 fstep = vec3(8.0, fmt == 3u ? 4.0 : 8.0, 8.0);
    vec4 s0 = vec4(nv_unorm8(round(clamp(c.rgb, 0.0, 1.0) * 255.0)), c.a * (255.0 / 256.0));
    vec4 dm = vec4(nv_unorm8((floor(round(clamp(dst.rgb, 0.0, 1.0) * 255.0) / fstep) + 0.5) * fstep), dst.a);
    vec4 s1 = vec4(s0.rgb + nv_unorm8(fstep), s0.a);
    vec4 sf = blend_factor(d12.y, s0, dm, k), df = blend_factor(d12.z, s0, dm, k);
    vec3 lo = blend(d12.w, s0, sf, dm, df).rgb * 255.0;
    vec3 hi = blend(d12.w, s1, blend_factor_of(d12.y, sf, s1), dm, blend_factor_of(d12.z, df, s1)).rgb * 255.0;
    bool reads_dst = d12.z != 0u || (d12.y >= NV097_SET_BLEND_FUNC_SFACTOR_V_DST_ALPHA && d12.y <= NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_ALPHA_SATURATE);
    uint x = reads_dst ? sp.x ^ 1u : sp.x;
    uint gbits = fmt == 3u ? 6u : 5u;
    uvec3 f = uvec3(nv_dither_blend_field(lo.r, hi.r, 8.0, 5u, 0u, x, sp.y),
                    nv_dither_blend_field(lo.g, hi.g, fstep.g, gbits, 1u, x, sp.y),
                    nv_dither_blend_field(lo.b, hi.b, 8.0, 5u, 0u, x, sp.y));
    return nv_unorm8(vec4(expand5(f.r), gbits == 6u ? expand6(f.g) : expand5(f.g), expand5(f.b), 255u));
}

// Float zeta (CONTROL0 Z_FORMAT [12]): Z16 holds an unsigned float with a
// 4-bit exponent (bias 7) and a 12-bit mantissa, 0 or 2^-6 .. 511.9375;
// Z24 the upper 24 bits of a positive fp32 (8-bit exponent, 16-bit
// mantissa).  Both order as their bits.  Values are truncated (xemu's
// convert_f16_to_float / convert_f24_to_float inverted).  A value whose
// exponent field would be 0 (Z16 below 2^-6, Z24 an fp32 denormal) is
// stored as 0 (Depth_buffer DepthFmt_z16_*_FZy_M00000f: the quads at
// 2^-7 .. 2^-6 pass LESS against a cleared 0xF).
uint zeta_float_encode(float z, uint kind) {
    // (Without the sign: a -0 depth, which only a shader without the polygon
    // offset's addition can pass on, encodes as +0.)
    uint b = floatBitsToUint(max(z, 0.0)) & 0x7FFFFFFFu;
    if (kind == 1u) return z < 0.015625 ? 0u : min((b - 0x3C000000u) >> 11, 0xFFFFu);
    return b < 0x00800000u ? 0u : min(b >> 7, 0xFFFFFFu);
}

// The fragment's depth in zeta units: Z16 0..0xFFFF, Z24 0..0xFFFFFF, or
// the float encodings.  The vertex shader maps the clip range [CLIP_MIN,
// CLIP_MAX] to [0, 1]; with Z_PERSPECTIVE (w-buffering) the value is the
// interpolated w.  Polygon offset (see polygon_offset()) is added in zeta
// units.
float g_zoffset = 0.0;
// SET_CLIP_MIN and SET_CLIP_MAX (main(): read once for the offset, the range test and the depth).
vec2 g_zrange = vec2(0.0);
// The fragment's 1 / w: gl_FragCoord.w, unless CONTROL0
// TEXTURE_PERSPECTIVE_ENABLE is off (the vertex shader then draws with
// w = 1 and passes 1 / w linearly).
// The depth inputs at the sample being tested (depth_at()): gl_FragCoord.z,
// gl_FragCoord.w, v_rw, v_zlo, and v_zn; each is linear in screen space.
vec4 g_za = vec4(0.0);
float g_zna = 0.0;
// On the pixel grid: their gradients (depth_inputs(), uniform control
// flow; taken there, not at the top of main(), so that they are not live
// across the colour's registers).
vec4 g_zdx = vec4(0.0), g_zdy = vec4(0.0);
vec2 g_zndx = vec2(0.0);   // v_zn's d/dx, d/dy
// The inputs at offset o from the fragment's centre (render target pixels;
// 0: the fragment's own).
void depth_at(vec2 o) {
    bool centre = g_ms == MSAA_OFF || (o.x == 0.0 && o.y == 0.0);
    vec4 za = vec4(gl_FragCoord.z, gl_FragCoord.w, v_rw, v_zlo);
    g_za = centre ? za : za + g_zdx * o.x + g_zdy * o.y;
    g_zna = centre ? v_zn : v_zn + g_zndx.x * o.x + g_zndx.y * o.y;
}
float frag_rw(uint control0) {
    return NV_TEST(control0, NV097_SET_CONTROL0_TEXTURE_PERSPECTIVE_ENABLE) ? g_za.y : g_za.z;
}
bool g_zclamped = false;     // depth_range_test(): the clamped depth replaces it
float g_zclamp_value = 0.0;
// A float's fraction bits: the polygon offset keeps the depth's resolution
// in them (see fragment_depth()).
const int F32_FRACTION_BITS = 23;

uint fragment_depth(uint kind, uint control0) {
    float zmin = g_zrange.x, zmax = g_zrange.y;
    float z = NV_TEST(control0, NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE) ? 1.0 / frag_rw(control0)
                                          : zmin + g_za.x * (zmax - zmin);
    if (v_zok == 2.0 && (control0 & NV_PLACE(NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE)) == 0u) z = g_za.w;   // float zeta: screen z (vertex shader)
    z = g_zclamped ? g_zclamp_value : z + g_zoffset;
    if (NV_TEST(control0, NV097_SET_CONTROL0_Z_FORMAT))
        return zeta_float_encode(min(z, kind == 1u ? ZETA_F16_MAX : ZETA_F24_MAX), kind);
    float limit = kind == 1u ? 65535.0 : 16777215.0;
    // Exact depth: the reference's integer part plus the floored small
    // remainder (see the vertex shader), unless clamped or w-buffered.
    // The polygon offset is added at the depth's float resolution: its bits
    // below 2^(e - 23), e the fragment depth's exponent, are dropped
    // (floored) before it is added, not carried into the depth's fraction.
    // W_buffering
    // ZBuf24D_FloorQuad / RoofQuad / WallQuad _V1_ZB0_ZS1 (depth near 2^24:
    // whole units; slope 486.497 x 16 = 7783.96 adds 7783 to every sample)
    // and ZBuf24D_FloorQuad_V0_ZS1 (8559 on every sample); ZBuf16D_FloorQuad
    // _V0_ZB*_ZS1 (Z16 depth near 2^16: 1/256 units, 33 and 34 alternate);
    // Polygon_offset_slope PolygonOffset_Factor_Sweep (depth near 2^18:
    // 1/32 units, factor k/4 adds round-half-up(k/4) at a 0.5 fraction).
    // (With w-buffering the offset is not one whole number per triangle:
    // there it stays as it was.)
    if (v_zok != 0.0 && !g_zclamped && (control0 & NV_PLACE(NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE)) == 0u) {
        float q = exp2(float(F32_FRACTION_BITS - findMSB(uint(clamp(v_zhi + g_za.w, 1.0, limit)))));
        int zi = int(v_zhi) + int(floor(g_za.w + floor(g_zoffset * q) / q));
        return uint(clamp(zi, 0, int(limit)));
    }
    return uint(clamp(z, 0.0, limit));
}

// The raster operations proper: depth / stencil, the occlusion count,
// blending and the colour mask, on the zeta and colour targets.  Called
// inside the pixel interlock (portable build: the pixel's spinlock).
// The logic op on the colour as stored (surface_quantize()) and the
// destination, per channel at the surface's depth (nv_logic_op()).
vec4 logic_op(vec4 s, vec4 d, uint fmt) {
    uint n = vs_read(NV097_SET_LOGIC_OP) & 15u;
    uvec4 si = uvec4(round(s * 255.0)), di = uvec4(round(clamp(d, 0.0, 1.0) * 255.0));
    uint g = fmt > 3u ? 8u : fmt == 3u ? 6u : 5u, rb = fmt > 3u ? 8u : 5u;
    vec4 r = nv_unorm8(vec4(nv_logic_op(n, si.r, di.r, rb), nv_logic_op(n, si.g, di.g, g),
                            nv_logic_op(n, si.b, di.b, rb), nv_logic_op(n, si.a, di.a, 8u)));
    if (fmt == 6u || fmt == 7u) r.a = nv_a7_quantize(r.a);
    return r;
}

// The fragment's depth in zeta units for the depth test (before the
// interlock: it does not depend on the targets).
uint test_depth(uint zkind, uint control0) {
    return !g_depth_replace ? fragment_depth(zkind, control0)
         : NV_TEST(control0, NV097_SET_CONTROL0_Z_FORMAT)
             ? zeta_float_encode(clamp(g_depth_value, 0.0, zkind == 1u ? ZETA_F16_MAX : ZETA_F24_MAX), zkind)
             : uint(clamp(g_depth_value, 0.0, zkind == 1u ? 65535.0 : 16777215.0));
}

// sp: the pixel in surface samples (main(): p / scale), for the occlusion
// count and the dither, so that nothing is divided inside the interlock.
// z: test_depth(); bsrc: the blender's source colour (blend_source()), both
// computed before the interlock, which then holds less work.
void raster_ops(ivec2 p, uvec2 sp, vec4 color, vec4 bsrc, uint z, bool live, uint x, uint zkind,
                bool depth_test, bool stencil_test, uint control0, uvec4 d16) {
    if (live && (depth_test || stencil_test)) {
        uint word = imageLoad(zt, p).r;
        uint zbuf = zkind == 1u ? word & 0xFFFFu : word >> 8;
        uint sbuf = zkind == 1u ? 0u : word & 0xFFu;
        bool zpass = !depth_test || compare(d16.y, z, zbuf);
        uint snew = sbuf;
        if (stencil_test) {
            uint ref = gpu.data[x + EXT_STENCIL_FUNC + 1u] & 0xFFu;
            uint fmask = gpu.data[x + EXT_STENCIL_FUNC + 2u] & 0xFFu;
            bool spass = compare(gpu.data[x + EXT_STENCIL_FUNC], ref & fmask, sbuf & fmask);
            uint op = gpu.data[x + EXT_STENCIL_FUNC + (!spass ? 3u : !zpass ? 4u : 5u)];
            if (NV_TEST(control0, NV097_SET_CONTROL0_STENCIL_WRITE_ENABLE)) {
                uint wmask = gpu.data[x + EXT_STENCIL_MASK] & 0xFFu;
                snew = (sbuf & ~wmask) | (stencil_op(op, sbuf, ref) & wmask);
            }
            if (!spass) zpass = false;
        }
        uint znew = zpass && depth_test && d16.z != 0u ? z : zbuf;
        uint nword = zkind == 1u ? (word & 0xFFFF0000u) | znew : (znew << 8) | snew;
        if (nword != word) imageStore(zt, p, uvec4(nword));
        live = zpass;
    }
    // Occlusion query: a sample that passed the depth / stencil tests (the
    // render target's pixel of it at the top left of its scale × scale
    // block, so that it counts once whatever the render scale).
    if (rk(RK_ZPASS_COUNT) && live && (dext(g_draw, EXT_TWO_SIDE_LIGHT) & 2u) != 0u &&
        all(equal(sp * max(scale, 1u), uvec2(p))))
        atomicAdd(gpu_rw.data[(dext(g_draw, EXT_TWO_SIDE_LIGHT) & 4u) != 0u ? x + EXT_ZPASS_PASSED : CTL_ZPASS_COUNT], 1u);
    if (OPT_COST && live && all(equal(sp * max(scale, 1u), uvec2(p))))
        atomicAdd(gpu_rw.data[x + EXT_COST_PASSED], 1u);
    if (live) {
        uint mask = SC_MASK_ON ? SC_MASK : d16.w;   // SET_COLOR_MASK: A [24], R [16], G [8], B [0]
        bvec4 wm = bvec4(NV_TEST(mask, NV097_SET_COLOR_MASK_RED_WRITE_ENABLE), NV_TEST(mask, NV097_SET_COLOR_MASK_GREEN_WRITE_ENABLE),
                         NV_TEST(mask, NV097_SET_COLOR_MASK_BLUE_WRITE_ENABLE), NV_TEST(mask, NV097_SET_COLOR_MASK_ALPHA_WRITE_ENABLE));
        if (any(wm)) {
            vec4 dst = imageLoad(rt, p);
            uint sfmt = SC_SURFACE_ON ? SC_SURFACE_COLOR : g_d0[DS_SURFACE_FORMAT] & 0xFu;
            bool no_alpha = surface_drawn_flag(sfmt);
            bool a7 = sfmt == 6u || sfmt == 7u;
            if (no_alpha) dst.a = 1.0;              // (the target's alpha: the drawn mark)
            if (a7) dst.a = nv_a7_unmark(dst.a);
            vec4 src = color;
            bool dither = rk(RK_DITHER16) && vs_read(NV097_SET_DITHER_ENABLE) != 0u;
            bool logic = rk(RK_LOGIC_OP) && vs_read(NV097_SET_LOGIC_OP_ENABLE) != 0u;
            // (The snapshot's dwords 12-15: SET_BLEND_ENABLE, _FUNC_SFACTOR, _FUNC_DFACTOR, _EQUATION.)
            uvec4 d12 = (g_rk & RK_BLEND_ALPHA) != 0u
                      ? uvec4(1u, NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_ALPHA, NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_SRC_ALPHA,
                              NV097_SET_BLEND_EQUATION_V_FUNC_ADD)
                      : rk(RK_BLEND) ? ds4(DS_BLEND_ENABLE) : uvec4(0u);
            bool blending = d12.x != 0u && !logic;   // SET_BLEND_ENABLE (the logic op replaces it)
            if (blending) {
                // (SET_BLEND_COLOR: read where a factor names it.)
                vec4 k = vec4(0.0);
                if (blend_reads_constant(d12.y) || blend_reads_constant(d12.z)) k = unpack_color(gpu.data[x + EXT_BLEND_COLOR]);
                // (A keyed draw's RK_DITHER16 says which blend it takes.)
                if (g_rk != 0u ? (g_rk & RK_DITHER16) != 0u : dither && sfmt <= 3u) {
                    src = blend_keeps_dst(d12) ? dst_dithered_kept(dst, sfmt) : blend_dithered(d12, color, dst, k, sfmt, sp);
                } else {
                    color = bsrc;
                    src = blend(d12.w, color, blend_factor(d12.y, color, dst, k), blend_source(dst, sfmt), blend_factor(d12.z, color, dst, k));
                }
            }
            src = surface_quantize(src, sfmt, sp, dither && !blending);
            if (logic) src = logic_op(src, dst, sfmt);
            vec4 o = mix(dst, src, vec4(wm));
            if (no_alpha) o.a = 1.0;                // drawn
            if (a7) o.a = nv_a7_mark(o.a);
            imageStore(rt, p, o);
        }
    }
}

// Polygon offset: SET_POLYGON_OFFSET_BIAS + _SCALE_FACTOR × the depth slope
// (the larger of |dz/dx| and |dz/dy|, zeta units per surface pixel), for
// polygons whose fill mode has its SET_POLY_OFFSET_*_ENABLE set.  Filled
// triangles take the slope of their plane (v_wslope, vertex shader: zslope,
// and w_offset_slope() with w-buffering); fill modes the derivatives (with
// w-buffering that of 1/w scaled by w², as xemu).  Points and lines take no offset.  Called in uniform
// control flow (derivatives).
float polygon_offset(uint prim, uint control0) {
    bool front = gl_FrontFacing == (dext(g_draw, EXT_FRONT_FACE) == 0x901u);
    uint pmode = front ? g_e0[EXT_POLYGON_MODE] : vs_read(NV097_SET_BACK_POLYGON_MODE);        // SET_FRONT / BACK_POLYGON_MODE
    uint en = pmode == NV097_SET_FRONT_POLYGON_MODE_V_POINT ? vs_read(NV097_SET_POLYGON_OFFSET_POINT_ENABLE) : pmode == NV097_SET_FRONT_POLYGON_MODE_V_LINE ? vs_read(NV097_SET_POLYGON_OFFSET_LINE_ENABLE) : vs_read(NV097_SET_POLYGON_OFFSET_FILL_ENABLE);
    bool wbuf = NV_TEST(control0, NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE);
    float zmin = g_zrange.x, zmax = g_zrange.y;
    float v = wbuf ? frag_rw(control0) : g_za.x * (zmax - zmin);
    float slope = max(abs(dFdx(v)) * g_dscale.x, abs(dFdy(v)) * g_dscale.y) * float(max(scale, 1u));
    if (wbuf) slope /= frag_rw(control0) * frag_rw(control0);
    if (prim <= 4u || en == 0u) return 0.0;
    if (pmode == NV097_SET_FRONT_POLYGON_MODE_V_FILL && (wbuf || v_wslope >= 0.0)) slope = max(v_wslope, 0.0);   // (the triangle's, vertex shader)
    return uintBitsToFloat(vs_read(NV097_SET_POLYGON_OFFSET_BIAS)) + uintBitsToFloat(vs_read(NV097_SET_POLYGON_OFFSET_SCALE_FACTOR)) * slope;
}

// The clip range test (without Vulkan clipping at the depth range, see
// depth_unclipped): a depth (w with w-buffering, polygon offset included)
// outside [CLIP_MIN, CLIP_MAX] culls the fragment, or with
// ZMIN_MAX_CONTROL ZCLAMP_EN CLAMP [7:4] is clamped to the range; a B8
// colour target clamps whatever ZCLAMP_EN says (hardware: Emusyne hardware
// research, raddad772, probe off_title2: on B8 a title's blur, carried
// under CLIP_MIN by its offset, draws).  Returns whether the fragment
// survives.
bool depth_range_test(uint control0) {
    if (depth_unclipped == 0u || g_depth_replace) return true;
    float zmin = g_zrange.x, zmax = g_zrange.y;
    float z = (NV_TEST(control0, NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE) ? 1.0 / frag_rw(control0) : zmin + g_zna * (zmax - zmin)) + g_zoffset;
    uint zmm = g_d0[DS_ZMIN_MAX_CONTROL];
    if (z >= zmin && z <= zmax) return true;
    if (!NV_IS(zmm, NV097_SET_ZMIN_MAX_CONTROL_ZCLAMP_EN, CLAMP) && !NV_IS(g_d0[DS_SURFACE_FORMAT], NV097_SET_SURFACE_FORMAT_COLOR, LE_B8)) return false;   // ZCLAMP_EN CULL, not B8
    g_zclamped = true;
    g_zclamp_value = clamp(z, zmin, zmax);
    return true;
}

// Polygon stipple (SET_STIPPLE_CONTROL 1): pixel (x, y) is drawn where
// bit (x & 24) | (7 - (x & 7)) of SET_STIPPLE_PATTERN [31 - (y & 31)] is
// set: the rows bottom up, each byte's bits most significant first, as
// OpenGL's glPolygonStipple.  Filled polygons only; lines are not
// stippled.  (Emusyne hardware research, raddad772: probe px_r17, all 64
// rows of a 64 x 64 quad under a random pattern, and eight lines.)  The
// pixel: sp in surface samples, as window_clip_pass().
bool stipple_pass(uvec2 sp) {
    if (g_d0[DS_STIPPLE_CONTROL] == 0u) return true;
    uvec2 q = sp >> (aa_factor(g_d0[DS_SURFACE_FORMAT]) - 1u);
    uint w = vs_reg(NV097_SET_STIPPLE_PATTERN, 31u - (q.y & 31u));
    return ((w >> ((q.x & 24u) | (7u - (q.x & 7u)))) & 1u) != 0u;
}

// Window clip: SET_WINDOW_CLIP_HORIZONTAL / _VERTICAL [i] hold rectangle
// i's inclusive bounds [11:0] and [27:16] in surface pixels.  A reversed
// HORIZONTAL is refused (nv2a_method_error.glsl); a reversed VERTICAL was
// not measured and counts in either order.
// SET_WINDOW_CLIP_TYPE 0 (inclusive) draws inside any rectangle, 1
// (exclusive) only outside all of them.
// (sp: the pixel in surface samples, main(); the multisample factors are 1
// or 2, a shift.)
bool window_clip_pass(uvec2 sp) {
    uvec2 q = sp >> (aa_factor(g_d0[DS_SURFACE_FORMAT]) - 1u);
    bool inside = false;
    // (Four rectangles a read: each axis' eight registers are two quadruples.)
    for (uint j = 0u; j < 8u; j += 4u) {
        uvec4 h4 = vs_reg4(NV097_SET_WINDOW_CLIP_HORIZONTAL, j), v4 = vs_reg4(NV097_SET_WINDOW_CLIP_VERTICAL, j);
        for (uint i = 0u; i < 4u; i++) {
            uvec2 hv = uvec2(h4[i], v4[i]);
            // (both axes at once: VERTICAL's YMIN / YMAX are HORIZONTAL's XMIN / XMAX bits)
            uvec2 a = NV_GET(hv, NV097_SET_WINDOW_CLIP_HORIZONTAL_XMIN);
            uvec2 b = NV_GET(hv, NV097_SET_WINDOW_CLIP_HORIZONTAL_XMAX);
            inside = inside || all(greaterThanEqual(q, min(a, b))) && all(lessThanEqual(q, max(a, b)));
        }
    }
    return NV_TEST(vs_read(NV097_SET_WINDOW_CLIP_TYPE), NV097_SET_WINDOW_CLIP_TYPE_EXCLUSIVE) ? !inside : inside;
}

// The triangle of the polygon smoothing and the multisample-off coverage
// (v_psa, v_psc: its vertices on the 1/16 pixel grid, floor) covers point p
// (1/16 pixels), top left edge rule.
bool ps_inside(ivec2 p) {
    ivec2 a = ivec2(v_psa.xy), b = ivec2(v_psa.zw), c = ivec2(v_psc.xy);
    int area = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
    if (area < 0) { ivec2 t = b; b = c; c = t; }
    bool in_ = true;
    for (int e = 0; e < 3; e++) {
        ivec2 u = e == 0 ? a : e == 1 ? b : c, v = e == 0 ? b : e == 1 ? c : a;
        ivec2 d = v - u;
        int E = d.x * (p.y - u.y) - d.y * (p.x - u.x);
        bool tl = (d.y == 0 && d.x > 0) || d.y < 0;
        in_ = in_ && (E > 0 || (E == 0 && tl));
    }
    return in_;
}

// Polygon smoothing (SET_POLY_SMOOTH_ENABLE, multisample off): the number
// of 8 sample points of pixel pc inside the triangle, samples (2i, 6i mod
// 16) / 16 from the pixel's corner.  Fitted to the Smoothing_control NoMS
// PS row, not a verified hardware rule.
uint poly_smooth_count(ivec2 pc) {
    uint n = 0u;
    for (int i = 0; i < 8; i++) n += ps_inside(pc * 16 + ivec2(2 * i, (6 * i) % 16)) ? 1u : 0u;
    return n;
}

// SET_SMOOTHING_CONTROL (0x1D7C): sample write masks [31:16] (a nibble
// per pixel of each 2x2 pixel block, aligned to the surface's pixels:
// top left, top right, bottom left, bottom right; bit per sample: 1 for
// one sample per pixel, left 1 / right 2 for CENTER_CORNER_2, TL 1 / TR 2 /
// BL 4 / BR 8 for SQUARE_OFFSET_4), alpha to coverage [7:4] and alpha
// opaque [11:8], applied whatever the multisample enable bit [3:0]
// (Smoothing_control SampleMask*, AlphaToCoverage*, AlphaOpaque*).  Alpha
// to coverage writes round(alpha * N / 255) of a block's N samples: pixels
// in the order top left, bottom right, top right, bottom left, by sample
// groups (bottom right, bottom left, top right, top left samples; right
// then left).  Alpha opaque then makes the alpha 1 before blending.  Masks
// of 0 write nothing, the multisample enable on or off (Emusyne hardware
// research, raddad772: px_r4, modes 0-2).
void smoothing_control(uvec2 sp, inout vec4 color, inout bool live) {
    uint smc = vs_read(NV097_SET_SMOOTHING_CONTROL);
    uvec2 aaf = aa_factor(g_d0[DS_SURFACE_FORMAT]);
    uvec2 px = sp >> (aaf - 1u), sub = sp & (aaf - 1u);   // (factors 1 or 2)
    uint sbit = sub.x + sub.y * 2u;
    uint bp = (px.x & 1u) + (px.y & 1u) * 2u;
    if (((smc >> (16u + bp * 4u + sbit)) & 1u) == 0u) live = false;
    if ((smc & 0xF0u) != 0u) {
        uint n = aaf.x * aaf.y * 4u;
        uint ab = uint(round(clamp(color.a, 0.0, 1.0) * 255.0));
        uint k = (2u * ab * n + 255u) / 510u;
        uint prank = bp == 0u ? 0u : bp == 3u ? 1u : bp == 1u ? 2u : 3u;
        uint grank = n == 16u ? 3u - sbit : n == 8u ? 1u - sbit : 0u;
        if (grank * 4u + prank >= k) live = false;
    }
    if ((smc & 0xF00u) != 0u) color.a = 1.0;
}

// One general combiner stage on regs[]: its input / output control words
// as arguments (the specialised variants pass constants, see SC_COMB_ON).
void combiner_stage(uint s, uint cicw, uint cocw, uint aicw, uint aocw,
                    bool factor0_per_stage, bool factor1_per_stage, bool mux_msb) {
    regs[1] = unpack_color(ds(g_draw, DS_FACTOR0 + (factor0_per_stage ? s : 0u)));
    regs[2] = unpack_color(ds(g_draw, DS_FACTOR1 + (factor1_per_stage ? s : 0u)));
    bool mux_sel = mux_msb ? regs[12].a >= 0.5 : nv_mux_lsb(regs[12].a);

    // RGB: AB, CD, AB+CD or mux.
    vec3 A = color_input(NV_GET(cicw, NV097_SET_COMBINER_COLOR_ICW_A)).rgb, B = color_input(NV_GET(cicw, NV097_SET_COMBINER_COLOR_ICW_B)).rgb;
    vec3 C = color_input(NV_GET(cicw, NV097_SET_COMBINER_COLOR_ICW_C)).rgb, D = color_input(NV_GET(cicw, NV097_SET_COMBINER_COLOR_ICW_D)).rgb;
    precise vec3 ab = NV_TEST(cocw, NV097_SET_COMBINER_COLOR_OCW_AB_DOT_ENABLE) ? vec3(dot(A, B)) : A * B;
    precise vec3 cd = NV_TEST(cocw, NV097_SET_COMBINER_COLOR_OCW_CD_DOT_ENABLE) ? vec3(dot(C, D)) : C * D;
    precise vec3 sum = NV_TEST(cocw, NV097_SET_COMBINER_COLOR_OCW_MUX_ENABLE) ? (mux_sel ? cd : ab) : ab + cd;
    uint cmap = NV_GET(cocw, NV097_SET_COMBINER_COLOR_OCW_OP);
    ab  = q9(output_mapping(vec4(ab, 0.0), cmap).rgb);
    cd  = q9(output_mapping(vec4(cd, 0.0), cmap).rgb);
    sum = q9(output_mapping(vec4(sum, 0.0), cmap).rgb);

    // Alpha.
    float aA = alpha_input(NV_GET(aicw, NV097_SET_COMBINER_COLOR_ICW_A)), aB = alpha_input(NV_GET(aicw, NV097_SET_COMBINER_COLOR_ICW_B));
    float aC = alpha_input(NV_GET(aicw, NV097_SET_COMBINER_COLOR_ICW_C)), aD = alpha_input(NV_GET(aicw, NV097_SET_COMBINER_COLOR_ICW_D));
    precise float aab = aA * aB, acd = aC * aD;
    precise float asum = NV_TEST(aocw, NV097_SET_COMBINER_COLOR_OCW_MUX_ENABLE) ? (mux_sel ? acd : aab) : aab + acd;
    uint amap = NV_GET(aocw, NV097_SET_COMBINER_COLOR_OCW_OP);
    aab  = q9(output_mapping(vec4(aab), amap).x);
    acd  = q9(output_mapping(vec4(acd), amap).x);
    asum = q9(output_mapping(vec4(asum), amap).x);

    // Writes (register 0 = discard).  AB/CD "blue to alpha" flags.
    uint cd_dst = NV_GET(cocw, NV097_SET_COMBINER_COLOR_OCW_CD_DST), ab_dst = NV_GET(cocw, NV097_SET_COMBINER_COLOR_OCW_AB_DST), sum_dst = NV_GET(cocw, NV097_SET_COMBINER_COLOR_OCW_SUM_DST);
    // Outputs naming the same register: CD wins, also over AB + SUM
    // with CD discarded (Combiner SameDestination, hardware: every
    // quad shows CD).
    if (sum_dst != 0u) regs[sum_dst].rgb = sum;
    if (ab_dst != 0u)  regs[ab_dst].rgb = ab;
    if (cd_dst != 0u)  regs[cd_dst].rgb = cd;
    if (ab_dst != 0u && ab_dst == sum_dst) regs[ab_dst].rgb = cd;
    uint acd_dst = NV_GET(aocw, NV097_SET_COMBINER_COLOR_OCW_CD_DST), aab_dst = NV_GET(aocw, NV097_SET_COMBINER_COLOR_OCW_AB_DST), asum_dst = NV_GET(aocw, NV097_SET_COMBINER_COLOR_OCW_SUM_DST);
    if (asum_dst != 0u) regs[asum_dst].a = asum;
    if (aab_dst != 0u)  regs[aab_dst].a = aab;
    if (acd_dst != 0u)  regs[acd_dst].a = acd;
    if (aab_dst != 0u && aab_dst == asum_dst) regs[aab_dst].a = acd;
    if (NV_TEST(cocw, NV097_SET_COMBINER_COLOR_OCW_BLUETOALPHA_AB) && ab_dst != 0u) regs[ab_dst].a = ab.b;
    if (NV_TEST(cocw, NV097_SET_COMBINER_COLOR_OCW_BLUETOALPHA_CD) && cd_dst != 0u) regs[cd_dst].a = cd.b;
}

// Whether stage t's result is nv_unorm8() of a byte already, which q9() returns
// unchanged: a host image stage whose MAG and MIN both filter linearly
// (class bits 9 and 12) ends in the integer filter's rounding
// (sample_stage()), and nothing changes its result afterwards.
bool tex_is_unorm8(uint t) {
#ifdef NV2A_HOST_IMAGES
    return (TK_WORD[t] & (TK_HOST_IMAGE | TK_LINEAR)) == (TK_HOST_IMAGE | TK_LINEAR);
#else
    return false;
#endif
}

// Whether the primitive is a point sprite: a point, or a polygon in POINT
// fill mode, with SET_POINT_SMOOTH_ENABLE.
bool point_sprite() {
    uint prim = g_d0[DS_PRIMITIVE];
    uint fill = prim >= 5u ? g_e0[EXT_POLYGON_MODE] : NV097_SET_FRONT_POLYGON_MODE_V_FILL;
    return (prim == 1u || fill == NV097_SET_FRONT_POLYGON_MODE_V_POINT) && vs_read(NV097_SET_POINT_SMOOTH_ENABLE) != 0u;
}

// The depth test's inputs (main(): before the colour with an early depth
// test, else after it, as the texture stages may replace the depth).
uint g_zkind = 0u, g_control0 = 0u;   // (CONTROL0, ZETA_KIND)
uvec4 g_d16 = uvec4(0u);   // the snapshot's dwords 16-19: SET_DEPTH_TEST_ENABLE, _DEPTH_FUNC, _DEPTH_MASK, _COLOR_MASK
bool g_depth_test = false;
// Per sample (index: the NV2A sample; one on the samples' grid): its depth
// (test_depth()) and whether it passes the clip range (depth_range_test(),
// bit per sample).
uint g_zs[4] = uint[4](0u, 0u, 0u, 0u);
uint g_zlive = 0u;
// The pixel's: everything but the depth itself (in uniform control flow:
// the polygon offset's derivatives).
void depth_inputs(uint prim) {
    // (The extension record's dwords 28-31: CULL_FACE, FRONT_FACE, CONTROL0, ZETA_KIND.)
    uvec4 e28 = gpu4.v[(DRAW_EXT_DW + g_draw * DRAW_EXT_DWORDS + EXT_CULL_FACE) >> 2];
    g_zkind = e28.w;
    g_control0 = (g_rk & RK_ZFIXED) != 0u
               ? e28.z & ~(NV_PLACE(NV097_SET_CONTROL0_Z_FORMAT) | NV_PLACE(NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE)) : e28.z;
    g_d16 = ds4(DS_DEPTH_TEST);
    g_depth_test = rk(RK_DEPTH_TEST) && g_d16.x != 0u && g_zkind != 0u;
    g_zrange = vec2(uintBitsToFloat(vs_read(NV097_SET_CLIP_MIN)), uintBitsToFloat(vs_read(NV097_SET_CLIP_MAX)));
    if (g_ms != MSAA_OFF) {
        vec4 za = vec4(gl_FragCoord.z, gl_FragCoord.w, v_rw, v_zlo);
        g_zdx = dFdxFine(za); g_zdy = dFdyFine(za);
        g_zndx = vec2(dFdxFine(v_zn), dFdyFine(v_zn));
    }
    depth_at(vec2(0.0));
    if (rk(RK_POLY_OFFSET)) g_zoffset = polygon_offset(prim, g_control0);   // (a constant condition: uniform control flow)
}
// Each covered sample's (cover: bit per sample), at its position.
void depth_samples(uint cover) {
    [[unroll]] for (uint s = 0u; s < MSAA_NS; s++) {
        if (((cover >> s) & 1u) != 0u) {
            depth_at(msaa_offset(g_ms, msaa_position(g_ms, s)));
            g_zclamped = false;
            if (depth_range_test(g_control0)) g_zlive |= 1u << s;
            g_zs[s] = g_depth_test ? test_depth(g_zkind, g_control0) : 0u;
        }
    }
}

// The render target texel of sample s (the fragment's own on the samples'
// grid), and that in surface samples (divided by the render scale once, not
// at all at scale 1).
ivec2 sample_texel(uint s) {
    return g_ms == MSAA_OFF ? ivec2(gl_FragCoord.xy) : ivec2(msaa_texel(uvec2(gl_FragCoord.xy), s, g_aaf, scale));
}
uvec2 surface_sample(ivec2 p) {
    uvec2 sp = uvec2(p);
    if (scale > 1u) sp /= scale;
    return sp;
}

#ifndef NV2A_PORTABLE
// Early depth: whether some covered sample may pass the depth test, against
// the zeta target read outside the interlock (a value no lower than the one
// it meets there, nv2a_depth_never_rises()).
bool early_depth_pass(uint cover) {
    bool pass = false;
    [[unroll]] for (uint s = 0u; s < MSAA_NS; s++) {
        if (((cover & g_zlive) >> s & 1u) != 0u) {
            uint word = imageLoad(zt, sample_texel(s)).r;
            pass = pass || !g_depth_test || compare(g_d16.y, g_zs[s], g_zkind == 1u ? word & 0xFFFFu : word >> 8);
        }
    }
    return pass;
}

// Whether b holds for all four fragments of the pixel quad: the fine
// derivatives compare each with its row and column neighbours, then each
// result with its row neighbour's.  (In uniform control flow; each
// derivative is taken unconditionally: GLSL's && evaluates its right side
// in a branch, where a derivative is undefined, and IGC on Windows then
// returned true for quads with a passing fragment: Galleon's variants.)
bool quad_all(bool b) {
    float f = b ? 1.0 : 0.0;
    float fx = dFdxFine(f), fy = dFdyFine(f);
    float e = fx == 0.0 && fy == 0.0 ? 1.0 : 0.0;
    float ex = dFdxFine(e);
    return b && e == 1.0 && ex == 0.0;
}
#endif

// The fragment's colour: the texture stages, the register combiners and the
// final combiner, then a smoothed line's coverage (uncovered: none).
vec4 fragment_color(out bool uncovered) {
    uint control = SC_COMB_ON ? SC_COMB_CONTROL : ds(g_draw, DS_COMBINER_CONTROL);
    uint stages = clamp(NV_GET(control, NV097_SET_COMBINER_CONTROL_ITERATION_COUNT), 1u, 8u);
    bool factor0_per_stage = NV_TEST(control, NV097_SET_COMBINER_CONTROL_FACTOR0);
    bool factor1_per_stage = NV_TEST(control, NV097_SET_COMBINER_CONTROL_FACTOR1);
    bool mux_msb = NV_TEST(control, NV097_SET_COMBINER_CONTROL_MUX_SELECT);

    for (uint i = 0u; i < 16u; i++) regs[i] = vec4(0.0);
    // The texture stages first: little else is live while they run (the
    // state they share with the rest is read again below, so it is not kept
    // across them unless stage 3 needs the sprite test).
    // Point sprites (SET_POINT_SMOOTH_ENABLE, points): only texture
    // coordinate 3 becomes the position within the point; so are polygons
    // in POINT fill mode.  Its r is the vertex's own s (hardware, Emusyne
    // probe px_r15 by raddad772: coordinates (.25, .75) passed through read
    // r = .25 with sprites on, 0 with them off; NV30's POINT_SPRITE R_MODE_S
    // in nouveau's nv30-40_3d.xml.h), not xemu's 1.
    vec4 tc[4] = vec4[4](at_colour(v_tex0), at_colour(v_tex1), at_colour(v_tex2),
                         point_sprite() ? vec4(v_point, v_tex3.x, 1.0) : at_colour(v_tex3));
    vec4 tex[4] = vec4[4](vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0));
    texture_stages(tc, tex);
    // (After the texture stages: nothing of the colours and the fog is live
    // while they run.)
    // SET_FOG_COLOR is ABGR.
    // Fog: the factor of the interpolated distance (see fog_output() in the
    // vertex shader); a triangle with a vertex of weight 1 takes that
    // vertex's constant throughout.
    vec4 fogv = at_colour(v_fog);
    float fog = fogv.y > 0.0 ? fogv.z * 255.0 : float(fog_factor8(fogv.x));
    // (Its bytes as q8() of the unpacked colour gave them.)
    uint fogb = ds(g_draw, DS_FOG_COLOR);
    precise vec4 fogc = nv_unorm8(vec4(fogb & 0xFFu, (fogb >> 8) & 0xFFu, (fogb >> 16) & 0xFFu, 0u));
    // The fog factor is register 3's alpha in the final combiner only: the
    // general stages read 0 there (Emusyne hardware research, raddad772:
    // probe px_c8, fog off and on).
    regs[3] = vec4(fogc.rgb, 0.0);
    // Two-sided lighting: back-facing primitives take the back colours
    // (NV2A FRONT_FACE CW = 0x900, CCW = 0x901; see the cull test).
    bool front_facing = (gpu.data[DRAW_EXT_DW + g_draw * DRAW_EXT_DWORDS + EXT_FRONT_FACE] == 0x901u) == gl_FrontFacing;
    if (g_d0[DS_PRIMITIVE] <= 4u) front_facing = true;   // points and lines
    bool back_colors = rk(RK_TWO_SIDE) && (dext(g_draw, EXT_TWO_SIDE_LIGHT) & 1u) != 0u && !front_facing;
    // The second vertex's channels of 255: one step high (v_org).
    vec2 orgv = at_colour(v_org);
    uint org = orgv.y > 0.0 ? uint(round(orgv.x / orgv.y)) >> (back_colors ? 8u : 0u) : 0u;
    vec4 org0 = nv_unorm8(vec4(uvec4(org, org >> 1u, org >> 2u, org >> 3u) & 1u));
    vec4 org1 = nv_unorm8(vec4(uvec4(org >> 4u, org >> 5u, org >> 6u, org >> 7u) & 1u));
    regs[4] = q8c(at_colour(back_colors ? v_bcolor0 : v_color0) + org0);
    regs[5] = q8c(at_colour(back_colors ? v_bcolor1 : v_color1) + org1);
    for (uint t = 0u; t < NV097_TEXTURE_STAGES; t++)
        if (!tex_is_unorm8(t)) tex[t] = q9(tex[t]);   // (signed texels: n / 127)
    regs[8]  = tex[0];
    regs[9]  = tex[1];
    regs[10] = tex[2];
    regs[11] = tex[3];
    regs[12].a = regs[8].a;   // r0.a starts as t0.a (1.0 when stage 0 is NONE)

    if (SC_COMB_ON) {
        // Specialised: the combiner configuration is constant, the stages
        // unrolled (their register selects fold).
        [[unroll]] for (uint s = 0u; s < 8u; s++)
            if (s < SC_COMB_STAGES)
                combiner_stage(s, sc_cicw(s), sc_cocw(s), sc_aicw(s), sc_aocw(s),
                               factor0_per_stage, factor1_per_stage, mux_msb);
    } else {
        [[dont_unroll]] for (uint s = 0u; s < stages; s++)
            combiner_stage(s, ds(g_draw, DS_COLOR_ICW + s), ds(g_draw, DS_COLOR_OCW + s),
                           ds(g_draw, DS_ALPHA_ICW + s), ds(g_draw, DS_ALPHA_OCW + s),
                           factor0_per_stage, factor1_per_stage, mux_msb);
    }

    // Final combiner: RGB = A·B + (1 − A)·C + D, alpha = G; E·F and
    // V1 + R0 are available as registers 15 and 14.  Its constants are
    // SET_SPECULAR_FOG_FACTOR 0 / 1.
    regs[1] = unpack_color(dext(g_draw, EXT_SPEC_FOG_FACTOR));
    regs[2] = unpack_color(dext(g_draw, EXT_SPEC_FOG_FACTOR + 1u));
    regs[3].a = nv_unorm8(fog);
    uint cw0 = SC_COMB_ON ? SC_CW0 : ds(g_draw, DS_SPEC_FOG_CW0);
    uint cw1 = SC_COMB_ON ? SC_CW1 : ds(g_draw, DS_SPEC_FOG_CW1);
    vec4 e = color_input(NV_GET(cw1, NV097_SET_COMBINER_SPECULAR_FOG_CW1_E)), f = color_input(NV_GET(cw1, NV097_SET_COMBINER_SPECULAR_FOG_CW1_F));
    precise vec3 ef = e.rgb * f.rgb;
    regs[15] = vec4(q9(ef), 0.0);
    // CW1 [7]: clamp V1 + R0; [6] / [5]: complement V1 / R0 (unsigned
    // invert) in the sum.  Both terms are unsigned ([0, 1], a negative R0
    // adds 0), and unclamped the sum reaches 2 as a final combiner input
    // (Combiner SpecularR0SumFlags: 0.5 x (1 + 1) reads 254, R0 -0.3 +
    // V1 0.5 reads 0.5).
    vec3 v1 = clamp(regs[5].rgb, 0.0, 1.0), r0 = clamp(regs[12].rgb, 0.0, 1.0);
    if (NV_TEST(cw1, NV097_SET_COMBINER_SPECULAR_FOG_CW1_SPECULAR_ADD_INVERT_R5)) v1 = 1.0 - v1;
    if (NV_TEST(cw1, NV097_SET_COMBINER_SPECULAR_FOG_CW1_SPECULAR_ADD_INVERT_R12)) r0 = 1.0 - r0;
    precise vec3 vr = v1 + r0;
    regs[14] = vec4(NV_TEST(cw1, NV097_SET_COMBINER_SPECULAR_FOG_CW1_SPECULAR_CLAMP) ? min(vr, 1.0) : vr, 0.0);
    vec3 fa = color_input(NV_GET(cw0, NV097_SET_COMBINER_SPECULAR_FOG_CW0_A)).rgb, fb = color_input(NV_GET(cw0, NV097_SET_COMBINER_SPECULAR_FOG_CW0_B)).rgb;
    // The unclamped sum as A (unsigned identity): its low 8 bits
    // (nv_final_sum_as_a).
    if (NV_GET(cw0, NV097_SET_COMBINER_SPECULAR_FOG_CW0_A) == 14u && (cw1 & NV_PLACE(NV097_SET_COMBINER_SPECULAR_FOG_CW1_SPECULAR_CLAMP)) == 0u)
        fa = vec3(nv_final_sum_as_a(fa.r), nv_final_sum_as_a(fa.g), nv_final_sum_as_a(fa.b));
    vec3 fc = color_input(NV_GET(cw0, NV097_SET_COMBINER_SPECULAR_FOG_CW0_C)).rgb, fd = color_input(NV_GET(cw0, NV097_SET_COMBINER_SPECULAR_FOG_CW0_D)).rgb;
    precise vec3 rgb = fa * fb + (1.0 - fa) * fc + fd;
    float alpha = alpha_input(NV_GET(cw1, NV097_SET_COMBINER_SPECULAR_FOG_CW1_G));
    vec4 color = q8(vec4(rgb, alpha));
    if (rk(RK_CSC)) color = csc(color);
    // (RK_RGB_DEAD: 0, so that only the terms feeding the alpha remain.)
    if ((g_rk & RK_RGB_DEAD) != 0u) color.rgb = vec3(0.0);
    // Smoothed lines (see the vertex shader): alpha times the surface
    // pixel's coverage, the count n of its eight points within the half
    // width (the sample's distance moved to each along its gradient): n / 8
    // stores 32 n - 1 (hardware, Smoothed_line_coverage, raw samples of 1x1,
    // 2x1 and 2x2 surfaces).  The points are one per eighth column and row,
    // ((2i + 1) / 16, (2 (3i mod 8) + 1) / 16) in the pixel: an axis-aligned
    // line's coverage is the box filter's, and this pattern gives every
    // diagonal pixel of Line_width AntiAliasedSurfaceLS_* (all 1772
    // coverages over four widths, both diagonals and the vertical lines;
    // no other order of the rows fits, a box filter at best 320-345 of 362
    // per width); a
    // pixel of no coverage is not written (Emusyne hardware research,
    // raddad772: probe px_r18, the colour of the rows beside a smoothed
    // line stays).
    vec2 lgrad = vec2(0.0), agrad = vec2(0.0);
    if (rk(RK_LINE_SMOOTH)) {   // (a constant condition: uniform control flow for the derivatives)
        lgrad = vec2(dFdx(v_lsmooth.x), dFdy(v_lsmooth.x));
        agrad = vec2(dFdx(v_lalong), dFdy(v_lalong));
    }
    uncovered = false;
    if (rk(RK_LINE_SMOOTH) && v_lsmooth.y > 0.0) {
        float rs = float(max(scale, 1u));
        vec2 aaf = vec2(aa_factor(g_d0[DS_SURFACE_FORMAT]));
        vec2 s = gl_FragCoord.xy / rs;                     // (in samples)
        vec2 pc = (floor(s / aaf) + 0.5) * aaf;           // its pixel's centre
        float d = v_lsmooth.x + dot(lgrad, (pc - s) * rs);
        // A point on the edge is covered: a 45 degree line's points lie on
        // its edges at every width of Line_width AntiAliasedSurfaceLS_*, a
        // tie the interpolated distance misses by float rounding; 1/4096
        // pixel takes it in.  The segment's ends cut the points too, start
        // in, end out (a horizontal line there: 1/8 off its first pixel, 1/8
        // on the one past its last, where the width covers point 0).
        float a = v_lalong + dot(agrad, (pc - s) * rs);
        vec2 g = lgrad * aaf * rs, ga = agrad * aaf * rs;  // d's and a's change per pixel
        float n = 0.0, hw = v_lsmooth.y + 1.0 / 4096.0;
        for (uint i = 0u; i < 8u; i++) {
            vec2 o = vec2(float(2u * i + 1u), float(2u * ((3u * i) & 7u) + 1u)) / 16.0 - 0.5;
            float ai = a + dot(ga, o);
            n += abs(d + dot(g, o)) <= hw && ai >= 0.0 && ai < 1.0 ? 1.0 : 0.0;
        }
        uncovered = n == 0.0;
        color.a *= uncovered ? 0.0 : nv_unorm8(32.0 * n - 1.0);
    }
    return color;
}

// The samples the fragment covers (bit per NV2A sample; one fragment per
// sample on the samples' grid).  On the pixel grid with
// SET_SMOOTHING_CONTROL's multisample enable [3:0] clear, every sample
// takes the coverage of the pixel's centre (Smoothing_control
// MultisampleEdges NoMS rows; msaa_centre()), and a smoothed polygon's
// grown triangle (nv2a_draw.vert.glsl v_psc) covers the whole pixel.
// (main(): at its first use, not held across the colour.)
// The surface's samples per pixel: on the pixel grid a constant of the
// raster mode, else read where used (not held across the colour).
uvec2 surface_aa_factor() {
    return g_ms != MSAA_OFF ? g_aaf : aa_factor(g_d0[DS_SURFACE_FORMAT]);
}

uint fragment_cover() {
    if (g_ms == MSAA_OFF) return 1u;
    uint cover = msaa_nv2a_mask(g_ms, uint(gl_SampleMaskIn[0]));
    uint all_samples = (1u << msaa_samples(g_ms)) - 1u;
    if (v_psc.z > 0.0) return all_samples;
    if (!NV_TEST(vs_read(NV097_SET_SMOOTHING_CONTROL), NV097_SET_SMOOTHING_CONTROL_MULTISAMPLE_ENABLE))
        cover = ((cover >> msaa_centre(g_ms)) & 1u) != 0u ? all_samples : 0u;
    return cover;
}

void main() {
    tk_setup();
    g_draw = v_draw_idx;
    g_rk = SC_RASTER;
    g_ms = SC_MSAA;
    g_d0 = ds4(DS_SURFACE_FORMAT);
    g_e0 = gpu4.v[(DRAW_EXT_DW + g_draw * DRAW_EXT_DWORDS) >> 2];
    select_vstate_versions(g_e0[EXT_VSTATE]);
    uint prim = g_d0[DS_PRIMITIVE];
    // On the pixel grid, the raster mode fixes the factor (a constant: no
    // registers held across the colour).
    if (g_ms != MSAA_OFF) {
        g_aaf = uvec2(2u, g_ms == MSAA_SO4 ? 2u : 1u);
        g_dscale = vec2(1.0) / vec2(g_aaf);
    }
    // Early depth (RK_EARLY_DEPTH, nv2a_fs_key.hpp nv2a_early_depth_ok()):
    // the depth first; a pixel quad whose fragments all fail the depth test
    // against the zeta target as read now (or are helpers) leaves its colour
    // uncomputed (the quad: its derivatives stay whole).
    bool early = !OPT_COST && (g_rk & RK_EARLY_DEPTH) != 0u;
    bool skip = false;
    uint cover = 0u;
#ifndef NV2A_PORTABLE
    if (early) {
        cover = fragment_cover();
        depth_inputs(prim);
        depth_samples(cover);
        skip = quad_all(gl_HelperInvocation || !early_depth_pass(cover));
    }
#endif
    vec4 color = vec4(0.0);
    bool uncovered = false;
    if (!skip) color = fragment_color(uncovered);
    if (!early) cover = fragment_cover();
    // ---- Raster operations ----
    uint x = DRAW_EXT_DW + g_draw * DRAW_EXT_DWORDS;
    // (The extension record's dwords 28-31: CULL_FACE, FRONT_FACE, CONTROL0, ZETA_KIND.)
    uvec4 e28 = gpu4.v[(x + EXT_CULL_FACE) >> 2];
    // (Polygons in LINE / POINT fill mode are drawn as lines / points: the
    // vertex shader culls them and picks their colours by their facing.)
    uint fill = prim >= 5u ? g_e0[EXT_POLYGON_MODE] : NV097_SET_FRONT_POLYGON_MODE_V_FILL;
    bool fill_mode = fill == NV097_SET_FRONT_POLYGON_MODE_V_POINT || fill == NV097_SET_FRONT_POLYGON_MODE_V_LINE;
    bool live = !skip && !g_clip_kill && !uncovered && !(at_colour(v_wneg) > 0.0);
    // (A keyed variant's pipeline culls these faces in the rasteriser:
    // Nv2aFsKey::CULL, nv2a_cull_key().)
    if (g_rk == 0u && g_e0[EXT_CULL_ENABLE] != 0u && prim > 4u && !fill_mode) {   // (points and lines: never)
        // gl_FrontFacing: counter-clockwise as seen on screen (the
        // pipeline's front face is VK_FRONT_FACE_COUNTER_CLOCKWISE, whose
        // area sign accounts for y pointing down); NV2A FRONT_FACE CW =
        // 0x900, CCW = 0x901; CULL_FACE FRONT 0x404, BACK 0x405,
        // FRONT_AND_BACK 0x408.
        bool front = (e28.y == 0x901u) == gl_FrontFacing;
        uint cf = e28.x;
        if (cf == 0x408u || (cf == 0x404u && front) || (cf == 0x405u && !front)) live = false;
    }
    bool alpha_live = live;   // (OPT_COST)
    // (The extension record's dwords 12-15: ALPHA_TEST, ALPHA_FUNC, ALPHA_REF, STENCIL_TEST.)
    uvec4 e12 = rk(RK_ALPHA_TEST) || rk(RK_STENCIL) ? gpu4.v[(x + EXT_ALPHA_TEST) >> 2] : uvec4(0u);
    if (rk(RK_ALPHA_TEST) && e12.x != 0u && !compare(e12.y, uint(round(color.a * 255.0)), e12.z & 0xFFu))
        live = false;

    // The pixel (sample 0's texel) in surface samples: its pixel tests.
    ivec2 p = sample_texel(0u);
    uvec2 sp = surface_sample(p);
    if (OPT_COST && alpha_live && !live)
        [[unroll]] for (uint s = 0u; s < MSAA_NS; s++) {
            ivec2 ps = sample_texel(s);
            if (((cover >> s) & 1u) != 0u && all(equal(surface_sample(ps) * max(scale, 1u), uvec2(ps))))
                atomicAdd(gpu_rw.data[x + EXT_COST_KILLED], 1u);
        }
    if (rk(RK_WINDOW_CLIP) && !window_clip_pass(sp)) live = false;
    if (rk(RK_STIPPLE) && prim > 4u && !fill_mode && !stipple_pass(sp)) live = false;
    if (rk(RK_SMOOTHING)) {
        // The sample masks and alpha to coverage per sample; alpha opaque
        // then makes the colour's alpha 1 (the same for every sample).
        vec4 cs = color;
        [[unroll]] for (uint s = 0u; s < MSAA_NS; s++) {
            if (((cover >> s) & 1u) != 0u) {
                bool ls = true;
                cs = color;
                smoothing_control(surface_sample(sample_texel(s)), cs, ls);
                if (!ls) cover &= ~(1u << s);
            }
        }
        color = cs;
    }
    if (rk(RK_LINE) && v_psc.z < 0.0) {
        // An aliased line (nv2a_draw.vert.glsl): its pixels, in pixels as
        // polygon smoothing's below (3D_primitive *-ps: a 1-pixel line
        // covers both samples of a CENTER_CORNER_2 pixel).
        ivec2 pc = ivec2(sp >> (surface_aa_factor() - 1u));
        ivec4 e = ivec4(v_psa);
        if (!nv_line_covers(e.x, e.y, e.z, e.w, int(v_psc.x), pc.x, pc.y)) live = false;
    }
    if (rk(RK_POLY_SMOOTH) && v_psc.z > 0.0) {
        // In pixels: every sample of an anti-aliased surface's pixel alike
        // (Smoothing_control MultisampleEdges NoMS, NoMS PS rows).
        ivec2 pc = ivec2(sp >> (surface_aa_factor() - 1u));
        if (v_psc.w == 0.0) {
            uint cnt = poly_smooth_count(pc);
            // n / 8 stores 32 n - 1, as smoothed lines (Emusyne hardware
            // research, raddad772: probe px_r18 polygons 6-8: 1F 3F 5F .. FF).
            color.a *= nv_unorm8(float(32u * cnt - 1u));
            if (cnt == 0u) live = false;
        } else if (!ps_inside(pc * 16 + 8)) {
            live = false;   // multisample off: the pixel's centre
        }
    }
    if (!early) {
        depth_inputs(prim);
        depth_samples(cover);
    }
    uint zkind = g_zkind, control0 = g_control0;
    uvec4 d16 = g_d16;
    bool depth_test = g_depth_test;
    bool stencil_test = rk(RK_STENCIL) && e12.w != 0u && zkind == 2u;
    // The samples written: covered, past the pixel's tests and the clip range.
    uint lives = live ? cover & g_zlive : 0u;

    // Their surface rows are drawn (the store pass writes back only those):
    // read first, so that only the row's first fragment writes the dword.
    [[unroll]] for (uint s = 0u; s < MSAA_NS; s++) {
        uint row = surface_sample(sample_texel(s)).y % MAX_ROWS;
        if (((lives >> s) & 1u) != 0u && gpu_rw.data[ROWS_DRAWN_DW + row] == 0u) gpu_rw.data[ROWS_DRAWN_DW + row] = 1u;
    }
    uint sfmt = SC_SURFACE_ON ? SC_SURFACE_COLOR : g_d0[DS_SURFACE_FORMAT] & 0xFu;
    // (SET_BLEND_ENABLE: the snapshot's dword 12.)
    vec4 bsrc = sfmt > 3u || !rk(RK_BLEND) || ds(g_draw, DS_BLEND_ENABLE) == 0u ? color
              : blend_source(color, sfmt);
#ifndef NV2A_PORTABLE
    beginInvocationInterlockARB();
    if (MSAA_NS == 1u) {
        // (One sample: liveness as an argument, not a branch around the
        // raster operations.)
        raster_ops(p, sp, color, bsrc, g_zs[0], lives != 0u, x, zkind, depth_test, stencil_test, control0, d16);
    } else {
        [[unroll]] for (uint s = 0u; s < MSAA_NS; s++) {
            if (((lives >> s) & 1u) != 0u) {
                ivec2 ps = sample_texel(s);
                raster_ops(ps, surface_sample(ps), color, bsrc, g_zs[s], true, x, zkind, depth_test, stencil_test, control0, d16);
            }
        }
    }
    endInvocationInterlockARB();
#else
    // Only fragments still alive touch the targets, and no helper
    // invocations (their atomics are not performed and return undefined
    // values: they could spin).  The holder does its work inside the
    // iteration that took the lock (no lane waits on a lane parked at a
    // reconvergence point).  (The pixel grid: sample 0's texel locks the
    // pixel.)
    if (lives != 0u && !gl_HelperInvocation) {
        ivec2 lp = ivec2(p.x >> 5, p.y);
        uint bit = 1u << (uint(p.x) & 31u);
        for (uint spin = 0u; ; ++spin) {
            bool got = (imageAtomicOr(lk, lp, bit) & bit) == 0u;
            if (got || spin >= SPIN_LIMIT) {
                memoryBarrierImage();
                [[unroll]] for (uint s = 0u; s < MSAA_NS; s++) {
                    if (((lives >> s) & 1u) != 0u) {
                        ivec2 ps = sample_texel(s);
                        raster_ops(ps, surface_sample(ps), color, bsrc, g_zs[s], true, x, zkind, depth_test, stencil_test, control0, d16);
                    }
                }
                memoryBarrierImage();
                if (got) imageAtomicAnd(lk, lp, ~bit);
                break;
            }
        }
    }
#endif
}
