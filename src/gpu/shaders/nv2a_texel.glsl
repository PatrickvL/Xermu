// ---------------------------------------------------------------------------
// nv2a_texel.glsl — the NV2A texel decode (formats, swizzling, DXT,
// palettes, YUV) and the decoded-texture cache's layout.  Shared by the draw
// fragment shader (nv2a_draw.frag.glsl) and the cache's decode pass
// (texdecode.comp.glsl), so that a cached texel is exactly what texel()
// returns from guest RAM.  Include after nv2a_common.glsl.
// ---------------------------------------------------------------------------

// ===================== Decoded-texture cache ===============================
// (nv2a_vk_texcache.hpp, which mirrors these offsets.)  Binding 6: the host's
// table (CPU-written): [0] nonzero while the slots hold this batch's records;
// per draw slot and stage a record's dword index (TC_NONE: decode from RAM);
// the records { arena dword offset, kind (1 = RGBA8 bytes, 3 = the raw
// texel words, packed, 4 = RGBA8 bytes read through binding 8), face
// stride, levels, level offsets [16] (texels), host image (TC_NONE: none),
// 3 spare }; decode jobs.  Binding 7:
// the arena of decoded texels, each level's stored size
// (borders included) in x, y, z order.
const uint TC_NONE        = 0xFFFFFFFFu;
const uint TC_PALETTE_BYTES = 1024u;   // a P8 palette: 256 A8R8G8B8 entries
// Specialization constant 7: the cache is on (the renderer sets it).  Off,
// the driver drops the cached paths and the shader is the one without the
// cache.
layout(constant_id = 16) const bool TC_ON = true;
const uint TC_SLOT_DW     = 16u;
const uint TC_MAX_DRAWS   = 1024u;
const uint TC_REC_DW      = TC_SLOT_DW + TC_MAX_DRAWS * 4u;
const uint TC_REC_DWORDS  = 24u;
const uint TC_REC_IMAGE    = 20u;   // the record's host image index
const uint TC_MAX_RECORDS = 4096u;
const uint TC_JOB_DW      = TC_REC_DW + TC_MAX_RECORDS * TC_REC_DWORDS;
const uint TC_JOB_DWORDS  = 20u;
layout(set = 0, binding = 6) readonly buffer TexCacheTable { uint d[]; } tct;
#ifdef NV2A_TEXCACHE_DECODE
layout(set = 0, binding = 7) writeonly buffer TexCacheArena { uint d[]; } tca;
#else
layout(set = 0, binding = 7) readonly buffer TexCacheArena { uint d[]; } tca;
// Binding 8: the arena as R8G8B8A8_UNORM texels (kind 4: RGBA8 entries
// read through the texture unit; the host's self-test found its fetch equal
// to nv_u8() for every byte).
layout(set = 0, binding = 8) uniform samplerBuffer tcb;
#ifdef NV2A_HOST_IMAGES
// Set 1, bindings 0-3: texture stage t's host image (the cache's RGBA8
// image of an entry's levels; texel()'s bytes) with the sampler of its
// address modes (linear, mip level nearest; wrap, mirror, clamp to edge).
// The renderer binds the draw's set (Nv2aVkRenderer::stage_set_for()).
// Class bit 9 (nv2a_tex_key.glsl) samples them.  One binding per stage and
// no array: every sample's descriptor is a constant.  (Indexed per draw
// from an array of images, the sampler message's descriptor is a register;
// Mesa 22.3.6 ANV on an Intel Xe counts that one-register scalar as two in
// a SIMD16 shader's bank-conflict pass and, when it is allocated r127,
// writes out of bounds: fs_visitor::opt_bank_conflicts() segfaults.)
// (Array images: layer 0, or a cube map's face.)
layout(set = 1, binding = 0) uniform sampler2DArray tc_stage0;
layout(set = 1, binding = 1) uniform sampler2DArray tc_stage1;
layout(set = 1, binding = 2) uniform sampler2DArray tc_stage2;
layout(set = 1, binding = 3) uniform sampler2DArray tc_stage3;
// Bindings 4-7: stage t's host image of a 3D texture (class bit 30), read
// by texelFetch() only (sample_host_vol()).
layout(set = 1, binding = 4) uniform sampler3D tc_vol0;
layout(set = 1, binding = 5) uniform sampler3D tc_vol1;
layout(set = 1, binding = 6) uniform sampler3D tc_vol2;
layout(set = 1, binding = 7) uniform sampler3D tc_vol3;
#endif
#endif

// The largest float zeta values (see zeta_float_encode()).
const float ZETA_F16_MAX = 511.9375, ZETA_F24_MAX = 1.0e30;

// ===================== Texture decode ======================================
// The layout and the colour / DXT / YUV decode: nv2a_texdecode.glsl (also
// compiled as C++: the texture cache's host layout, test_nv2a_texdecode).  Here: the stage state, the depth
// formats and the cache's arena reads.
#include "nv2a_convert.glsl"   // (nv_u8())
#include "nv2a_texdecode.glsl"

// ===================== Stage classes =======================================
// Specialization constants 17-20: each stage's class word (nv2a_tex_key.glsl;
// 0 = generic, the default).  The TK_HAS_* flags say whether any stage can
// reach a part of the sample path: one stage loop body, so a part is in when
// any stage's class needs it.  (Stages of mode class 1, 4 and 5 sample
// nothing: their format and filter fields are 7 and 1, which need no code.)  tk_setup()
// derives them at run time from a copy of the constants: the driver folds
// them once the constants are specialised.  Rule: no constant expressions
// over specialization constants (OpSpecConstantOp; nv2a_common.glsl): ANV
// fails the pipeline with -13 on them.
#include "nv2a_tex_key.glsl"
#ifndef NV2A_TEXCACHE_DECODE
layout(constant_id = 17) const uint TK_STAGE0 = 0u;
layout(constant_id = 18) const uint TK_STAGE1 = 0u;
layout(constant_id = 19) const uint TK_STAGE2 = 0u;
layout(constant_id = 20) const uint TK_STAGE3 = 0u;
// Specialization constant 23: the lean pipeline (the renderer's
// XERMU_VK_LEAN): the generic shader (stage words 0) without the parts
// nv_tex_lean_ok() names, for the draws whose stages need none of them.
layout(constant_id = 23) const bool OPT_LEAN = false;
#endif
// Mode classes: generic (the dependent and dot product modes), cube map,
// any sample.  Format classes (generic: all of them).  Filter classes:
// generic (convolution, 3D filtering), more than one texel, two levels.
bool TK_HAS_MODE_GENERIC = true, TK_HAS_CUBE = true, TK_HAS_SAMPLE = true;
bool TK_HAS_FMT_GENERIC = true, TK_HAS_BYTES = true, TK_HAS_WIDE16 = true, TK_HAS_PACKED = true,
     TK_HAS_DEPTH = true, TK_HAS_CKEY = true, TK_HAS_SIGNED = true;
bool TK_HAS_FILT_GENERIC = true, TK_HAS_LINEAR = true, TK_HAS_LEVELS2 = true;
// Some sampling stage can point-sample (not all have bit 12).
bool TK_HAS_POINT = true;
// Some stage filters anisotropically (bit 13).
bool TK_HAS_ANISO = true;
// Some stage's alpha kill is on (bit 17).
bool TK_HAS_AKILL = true;
// Host images (bit 9): some stage samples its host image / some sampling
// stage does not (the generic sample path).  TK_WORD: the stages' words.
bool TK_HAS_HOST = false, TK_HAS_NONHOST = true;
uint TK_WORD[4] = uint[4](0u, 0u, 0u, 0u);
#ifndef NV2A_TEXCACHE_DECODE
// The flags for the stage words w (tk_setup(): the draw's four; tk_stage():
// one stage's, the others off).
void tk_set(uint w[4]) {
    TK_WORD = w;
    uint modes = 0u, fmts = 0u, filts = 0u, flags = 0u;
    bool host = false, nonhost = false, point = false;
    [[unroll]] for (uint t = 0u; t < NV097_TEXTURE_STAGES; t++) {
#ifdef NV2A_HOST_IMAGES
        bool h = (w[t] & TK_HOST_IMAGE) != 0u;
#else
        bool h = false;
        w[t] &= ~TK_HOST_IMAGE;
#endif
        host = host || h;
        bool samples = (w[t] & 7u) != TK_MODE_OFF && (w[t] & 7u) < TK_MODE_NONE &&
                       ((w[t] >> TK_FMT_SHIFT) & 15u) != TK_FMT_NONE;
        nonhost = nonhost || (!h && samples);
        point = point || (samples && (w[t] & TK_LINEAR) == 0u);
        // (A host image stage needs none of the texel decode's format
        // parts: its filter class stays, sample_stage() reads it.)
        if (h) w[t] = (w[t] & ~(15u << TK_FMT_SHIFT)) | (TK_FMT_NONE << TK_FMT_SHIFT);
        // (A 3D host image stage: sample_host_vol(), not the generic filter.)
        if (h && (w[t] & TK_VOL) != 0u) w[t] = (w[t] & ~(3u << TK_FILT_SHIFT)) | (TK_FILT_LEVELS2 << TK_FILT_SHIFT);
        // A generic class stage with its mode in the word (texture_stage()
        // takes that mode): one that samples nothing needs no sample path, one
        // that samples a 2D texture at computed (s, t) the projective one's.
        uint mc = w[t] & 7u;
        if (mc == TK_MODE_GENERIC && ((w[t] >> TK_GMODE_SHIFT) & 0x1Fu) != 0u)
            mc = !samples ? TK_MODE_OFF : (w[t] & TK_DEP2D) != 0u ? TK_MODE_PROJ : TK_MODE_GENERIC;
        modes |= 1u << mc;
        fmts |= 1u << ((w[t] >> TK_FMT_SHIFT) & 15u);
        filts |= 1u << ((w[t] >> TK_FILT_SHIFT) & 3u);
        flags |= w[t];
    }
    TK_HAS_MODE_GENERIC = (modes & 1u) != 0u;
    TK_HAS_CUBE         = (modes & 9u) != 0u;
    TK_HAS_SAMPLE       = (modes & 13u) != 0u;
    TK_HAS_FMT_GENERIC  = (fmts & 1u) != 0u;
    TK_HAS_BYTES        = (fmts & 0x17u) != 0u;   // 0, 1, 2, 4
    TK_HAS_WIDE16       = (fmts & 0x05u) != 0u;
    TK_HAS_PACKED       = (fmts & 0x29u) != 0u;   // DXT, YUV
    TK_HAS_DEPTH        = (fmts & 0x41u) != 0u;
    TK_HAS_CKEY         = TK_HAS_FMT_GENERIC || (flags & TK_CKEY) != 0u;
    TK_HAS_SIGNED       = TK_HAS_FMT_GENERIC || (flags & TK_SIGNED) != 0u;
    TK_HAS_ANISO        = TK_HAS_FMT_GENERIC || (flags & TK_ANISO) != 0u;
    TK_HAS_AKILL        = TK_HAS_FMT_GENERIC || (flags & TK_AKILL) != 0u;
    TK_HAS_FILT_GENERIC = (filts & 1u) != 0u;
    TK_HAS_LINEAR       = (filts & 13u) != 0u;
    TK_HAS_LEVELS2      = (filts & 9u) != 0u;
    TK_HAS_HOST         = host;
    TK_HAS_NONHOST      = nonhost;
    TK_HAS_POINT        = point;
    if (OPT_LEAN) {   // (see nv_tex_lean_ok(): what its stages cannot reach)
        TK_HAS_MODE_GENERIC = false;
        TK_HAS_FILT_GENERIC = false;
        TK_HAS_DEPTH        = false;
        TK_HAS_WIDE16       = false;
        TK_HAS_ANISO        = false;
    }
}
void tk_setup() { tk_set(uint[4](TK_STAGE0, TK_STAGE1, TK_STAGE2, TK_STAGE3)); }
// Stage t's own class: the stages of a specialised shader unrolled, each
// compiles only the parts its word needs (fewer live registers than one
// loop body that takes every stage's parts).
CONST uint TK_WORD_OFF = TK_MODE_OFF | (TK_FMT_NONE << TK_FMT_SHIFT) | (TK_FILT_POINT << TK_FILT_SHIFT);
void tk_stage(uint t) {
    uint w[4] = uint[4](TK_WORD_OFF, TK_WORD_OFF, TK_WORD_OFF, TK_WORD_OFF);
    w[t] = uint[4](TK_STAGE0, TK_STAGE1, TK_STAGE2, TK_STAGE3)[t];
    tk_set(w);
}
#endif

// The sampled stage's texture (set by sample_stage()).
struct TexState {
    NvTex d;               // layout and format (nv_tex_setup())
    uvec3 size;            // level 0 (d.sx, d.sy, d.sz)
    uint signed_mask;      // SET_TEXTURE_FILTER [31:28]: B, G, R, A signed
    bool shadow;           // depth format: texels are depth comparisons
    uint shadow_func;      // SET_SHADOW_DEPTH_FUNC
    float shadow_r;        // the reference depth (zeta units)
    uint ckey_mode;        // CONTROL0 [1:0]: 1 kill alpha, 2 kill colour and alpha, 3 discard
    uint ckey, ckey_mask;  // SET_COLOR_KEY_COLOR, compared as A8R8G8B8 (X formats: RGB only)
    bool ckey_hit;         // a discard-keyed texel was sampled
    bool wide16;           // Y16 / YB16YA16: 16-bit pairs filtered as 16-bit values
    uint dfmt;             // nv_fmt_depth(d.cf): 0 colour, 1 / 2 the depth formats
    vec4 border_color;     // SET_TEXTURE_BORDER_COLOR (address mode 4)
    uvec4 border_bytes;    // its bytes (R, G, B, A), for the integer filter
    uint crec;             // decoded-texture cache record (TC_NONE: guest RAM)
    uint ckind, cbase, cstride;   // its kind, arena dword offset, face stride
};
TexState g_tex;

// The stage's texture from its TEXTURE_FORMAT, OFFSET, CONTROL1, PALETTE
// and IMAGE_RECT words: the fields texel() and the level layout use.
void tex_setup(uint fmt, uint offset, uint ctl1, uint palette, uint rect) {
    g_tex.d = nv_tex_setup(fmt, offset, ctl1, palette, rect);
    g_tex.size = uvec3(g_tex.d.sx, g_tex.d.sy, g_tex.d.sz);
    uint cf = g_tex.d.cf;
    g_tex.wide16 = nv_fmt_wide16(cf);
    g_tex.dfmt = nv_fmt_depth(cf);
    g_tex.shadow = false;
    g_tex.crec = TC_NONE;
}

uvec3 level_size(uint l) { return nv_level_size(g_tex.d, l).xyz; }
uint level_base(uint face, uint level) { return nv_level_base(g_tex.d, face, level); }
uint depth_format(uint cf) { return nv_fmt_depth(cf); }

#ifndef NV2A_TEXCACHE_DECODE
// A cached level's base (texels into the record's arena range).
uint cached_level_base(uint face, uint level) {
    return tct.d[g_tex.crec + 4u + level] + face * g_tex.cstride;
}
#endif

// The raw texel word (non-DXT, non-YUV formats).
uint texel_raw(uint base, uint x, uint y, uint z, uvec3 s) {
    return nv_texel_raw(g_tex.d, base, x, y, z, uvec4(s, 0u));
}

// The texel decode point: texel (x, y, z) of the level at `base`, of size `s`.
// (Cached: `base` is cached_level_base(), the texel what this function
// returned for it from guest RAM.)
// texel_core(): true with the texel's four bytes in `c` (its value is
// nv_rgba8(c)), or false with its value in `f` (the texture unit's unorm8
// fetch, the depth formats).
bool texel_core(uint base, uint x, uint y, uint z, uvec3 s, out uvec4 c, out vec4 f) {
    uint cf = g_tex.d.cf;
    uint v = 0u;
    uint dfmt = g_tex.dfmt;
    c = uvec4(0u);
    f = vec4(0.0);
    bool bytes = false;                   // c: the texel's 8-bit channels
#ifndef NV2A_TEXCACHE_DECODE
    if (TC_ON && g_tex.crec != TC_NONE) {
        uint i = base + (z * s.y + y) * s.x + x;
        if (g_tex.ckind == 4u) {          // RGBA8, the texture unit's exact unorm8
            f = texelFetch(tcb, int(g_tex.cbase + i));
            return false;
        }
        if (g_tex.ckind == 1u) {          // RGBA8
            c = (uvec4(tca.d[g_tex.cbase + i]) >> uvec4(0u, 8u, 16u, 24u)) & 0xFFu;
            bytes = true;
        } else {
            // Kind 3: the raw texel words, packed (bpp bytes each).
            uint bpp = g_tex.d.bpp, b = i * bpp;
            uint w = tca.d[g_tex.cbase + (b >> 2)];
            v = bpp == 4u ? w : bpp == 2u ? (w >> ((b & 2u) * 8u)) & 0xFFFFu : (w >> ((b & 3u) * 8u)) & 0xFFu;
        }
    } else
#endif
    if (TK_HAS_PACKED && (g_tex.d.dxt || nv_fmt_yuv(cf))) {
        c = nv_texel_packed_bytes(g_tex.d, base, x, y, z, uvec4(s, 0u));
        bytes = true;
    } else {
        v = texel_raw(base, x, y, z, s);
    }
    // (One value decode and one conversion for every path: the shader holds
    // one copy of each.)
    if (TK_HAS_BYTES && !bytes && dfmt == 0u) {
        c = nv_texel_bytes(g_tex.d, v);
        bytes = true;
    }
    if (bytes || !TK_HAS_DEPTH) return true;
    switch (cf) {
    case 0x2Au: case 0x2Eu:                                    // depth X8_Y24 (fixed)
        f = g_tex.shadow ? vec4(float(v >> 8)) : vec4(float(v >> 8) / 16777215.0, 1.0, 0.0, 0.0);
        break;
    case 0x2Cu: case 0x30u:                                    // depth Y16 (fixed)
        f = g_tex.shadow ? vec4(float(v)) : vec4(float(v) / 65535.0, 0.0, 0.0, 0.0);
        break;
    case 0x2Bu: case 0x2Fu: {                                  // depth X8_Y24 (float)
        float d = (v >> 8) == 0u ? 0.0 : uintBitsToFloat((v >> 8) << 7);
        f = g_tex.shadow ? vec4(d) : vec4(d / ZETA_F24_MAX, 1.0, 0.0, 0.0);
        break;
    }
    default: {                                                 // depth Y16 (float)
        float d = v == 0u ? 0.0 : uintBitsToFloat((v << 11) + 0x3C000000u);
        f = g_tex.shadow ? vec4(d) : vec4(d / ZETA_F16_MAX, 0.0, 0.0, 0.0);
        break;
    }
    }
    return false;
}
vec4 texel(uint base, uint x, uint y, uint z, uvec3 s) {
    uvec4 c;
    vec4 f;
    return texel_core(base, x, y, z, s, c, f) ? nv_rgba8(c.x, c.y, c.z, c.w) : f;
}
