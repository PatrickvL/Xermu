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
// the records { arena dword offset, kind (1 = RGBA8 bytes, 2 = the four
// floats' bits, 3 = the raw texel words, packed), face stride, levels, level
// offsets [16] (texels) }; decode
// jobs.  Binding 7: the arena of decoded texels, each level's stored size
// (borders included) in x, y, z order.
const uint TC_NONE        = 0xFFFFFFFFu;
const uint TC_SLOT_DW     = 16u;
const uint TC_MAX_DRAWS   = 1024u;
const uint TC_REC_DW      = TC_SLOT_DW + TC_MAX_DRAWS * 4u;
const uint TC_REC_DWORDS  = 20u;
const uint TC_MAX_RECORDS = 4096u;
const uint TC_JOB_DW      = TC_REC_DW + TC_MAX_RECORDS * TC_REC_DWORDS;
const uint TC_JOB_DWORDS  = 8u;
layout(set = 0, binding = 6) readonly buffer TexCacheTable { uint d[]; } tct;
#ifdef NV2A_TEXCACHE_DECODE
layout(set = 0, binding = 7) writeonly buffer TexCacheArena { uint d[]; } tca;
#else
layout(set = 0, binding = 7) readonly buffer TexCacheArena { uint d[]; } tca;
#endif

// The largest float zeta values (see zeta_float_encode()).
const float ZETA_F16_MAX = 511.9375, ZETA_F24_MAX = 1.0e30;

// ===================== Texture decode ======================================
// NV097_SET_TEXTURE_FORMAT: [1:0] DMA context, [2] cube map, [7:4]
// dimensionality, [15:8] colour format, [19:16] mip levels, [23:20] log2 U,
// [27:24] log2 V.  Linear (LIN_*) formats take their size from IMAGE_RECT
// and their pitch from CONTROL1 [31:16], and are addressed in texels.

// Colour-format sets.  A set of colour formats is a 128-bit mask (word
// cf / 32, bit cf % 32; the formats run 0x00..0x41), built from FMT() bits:
// membership is then one shift and mask per sample instead of a chain of
// compares, which glslang and the drivers do not fold into a bit test.
#define FMT(cf) (uvec4(equal(uvec4((cf) >> 5), uvec4(0u, 1u, 2u, 3u))) << ((cf) & 31u))

bool in_fmt_set(uint cf, uvec4 set) {
    bool valid = cf < 128u;
    bool member = ((set[(cf >> 5) & 3u] >> (cf & 31u)) & 1u) != 0u;
    return valid && member;
}

const uvec4 FMTS_LINEAR =                                  // LU_IMAGE_* / LC_IMAGE_*
    FMT(0x10u) | FMT(0x11u) | FMT(0x12u) | FMT(0x13u) |   // A1R5G5B5 R5G6B5 A8R8G8B8 Y8
    FMT(0x14u) | FMT(0x15u) | FMT(0x16u) | FMT(0x17u) |   // (0x14-0x16) G8B8
    FMT(0x18u) | FMT(0x1Bu) | FMT(0x1Cu) | FMT(0x1Du) |   // (0x18) AY8 X1R5G5B5 A4R4G4B4
    FMT(0x1Eu) | FMT(0x1Fu) | FMT(0x20u) |                // X8R8G8B8 A8 A8Y8
    FMT(0x24u) | FMT(0x25u) |                             // CR8YB8CB8YA8 (YUY2) YB8CR8YA8CB8 (UYVY)
    FMT(0x2Eu) | FMT(0x2Fu) | FMT(0x30u) | FMT(0x31u) |   // DEPTH X8_Y24 / Y16 (FIXED, FLOAT)
    FMT(0x35u) | FMT(0x36u) | FMT(0x37u) |                // Y16 (0x36-0x37)
    FMT(0x3Fu) | FMT(0x40u) | FMT(0x41u);                 // A8B8G8R8 B8G8R8A8 R8G8B8A8

const uvec4 FMTS_1BPP =
    FMT(0x00u) | FMT(0x01u) | FMT(0x19u) | FMT(0x0Bu) |   // SZ_ Y8 AY8 A8 I8 (P8)
    FMT(0x13u) | FMT(0x1Bu) | FMT(0x1Fu);                 // LU_ Y8 AY8 A8

const uvec4 FMTS_2BPP =
    FMT(0x02u) | FMT(0x03u) | FMT(0x04u) | FMT(0x05u) |   // SZ_ A1R5G5B5 X1R5G5B5 A4R4G4B4 R5G6B5
    FMT(0x1Au) | FMT(0x27u) | FMT(0x28u) | FMT(0x29u) |   // SZ_ A8Y8 R6G5B5 G8B8 R8B8
    FMT(0x2Cu) | FMT(0x2Du) | FMT(0x32u) |                // SZ_ DEPTH_Y16 (FIXED, FLOAT) Y16
    FMT(0x10u) | FMT(0x11u) | FMT(0x1Cu) | FMT(0x1Du) |   // LU_ A1R5G5B5 R5G6B5 X1R5G5B5 A4R4G4B4
    FMT(0x17u) | FMT(0x20u) | FMT(0x30u) | FMT(0x31u) |   // LU_ G8B8 A8Y8 DEPTH_Y16 (FIXED, FLOAT)
    FMT(0x35u) | FMT(0x24u) | FMT(0x25u);                 // LU_ Y16, LC_ YUY2 UYVY                                           // LU_ Y16

const uvec4 FMTS_DXT = FMT(0x0Cu) | FMT(0x0Eu) | FMT(0x0Fu);   // DXT1 DXT23 DXT45

bool is_linear(uint cf) { return in_fmt_set(cf, FMTS_LINEAR); }

uint bytes_per_texel(uint cf) {
    return in_fmt_set(cf, FMTS_1BPP) ? 1u : in_fmt_set(cf, FMTS_2BPP) ? 2u : 4u;
}

// Swizzled offset of texel (x, y, z): the coordinate bits interleaved
// (x, y, z order), each axis contributing log2 of its size.
uint swizzle_offset(uint x, uint y, uint z, uint lw, uint lh, uint ld) {
    uint off = 0u, bit = 0u;
    [[dont_unroll]] for (uint i = 0u; i < 12u; i++) {
        if (i < lw) { off |= ((x >> i) & 1u) << bit; bit++; }
        if (i < lh) { off |= ((y >> i) & 1u) << bit; bit++; }
        if (i < ld) { off |= ((z >> i) & 1u) << bit; bit++; }
    }
    return off;
}

vec4 rgb565(uint v) {
    return vec4(expand5(v >> 11), expand6((v >> 5) & 0x3Fu), expand5(v & 0x1Fu), 255u) / 255.0;
}

// DXT block decode: texel (x, y) of the block at `addr`.
vec4 dxt_texel(uint cf, uint addr, uint x, uint y) {
    uint color_addr = cf == 0x0Cu ? addr : addr + 8u;
    uint c0 = ram_read16(color_addr), c1 = ram_read16(color_addr + 2u);
    uint bits = ram_read32(color_addr + 4u);
    uint idx = (bits >> (2u * (y * 4u + x))) & 3u;
    vec4 a = rgb565(c0), b = rgb565(c1);
    vec4 c;
    if (cf != 0x0Cu || c0 > c1) {
        c = idx == 0u ? a : idx == 1u ? b : idx == 2u ? (2.0 * a + b) / 3.0 : (a + 2.0 * b) / 3.0;
    } else {
        c = idx == 0u ? a : idx == 1u ? b : idx == 2u ? (a + b) * 0.5 : vec4(0.0);
    }
    if (cf == 0x0Eu) {            // DXT3: explicit 4-bit alpha
        uint ab = ram_read16(addr + (y * 4u + x) / 4u * 2u);
        c.a = float(expand4((ab >> (4u * (x & 3u))) & 0xFu)) / 255.0;
    } else if (cf == 0x0Fu) {     // DXT5: interpolated alpha
        uint a0 = ram_read8(addr), a1 = ram_read8(addr + 1u);
        uint i = y * 4u + x;
        uint bitpos = 16u + 3u * i;
        uint lo = ram_read32(addr), hi = ram_read32(addr + 4u);
        uint sel = bitpos < 32u ? (lo >> bitpos) | (bitpos > 29u ? hi << (32u - bitpos) : 0u)
                                : hi >> (bitpos - 32u);
        sel &= 7u;
        float fa0 = float(a0), fa1 = float(a1), av;
        if (a0 > a1) av = sel == 0u ? fa0 : sel == 1u ? fa1 : ((8.0 - float(sel)) * fa0 + (float(sel) - 1.0) * fa1) / 7.0;
        else av = sel == 0u ? fa0 : sel == 1u ? fa1 : sel == 6u ? 0.0 : sel == 7u ? 255.0
                : ((6.0 - float(sel)) * fa0 + (float(sel) - 1.0) * fa1) / 5.0;
        c.a = av / 255.0;
    }
    return c;
}

// Depth texture formats: 1 = 24-bit (X8_Y24), 2 = 16-bit (Y16).  (The
// FLOAT variants are compared as their raw bits, which order the same way
// for non-negative depths.)
const uvec4 FMTS_DEPTH24 = FMT(0x2Au) | FMT(0x2Bu) | FMT(0x2Eu) | FMT(0x2Fu);  // SZ_, LU_
const uvec4 FMTS_DEPTH16 = FMT(0x2Cu) | FMT(0x2Du) | FMT(0x30u) | FMT(0x31u);  // SZ_, LU_

uint depth_format(uint cf) {
    return in_fmt_set(cf, FMTS_DEPTH24) ? 1u : in_fmt_set(cf, FMTS_DEPTH16) ? 2u : 0u;
}

// The sampled stage's texture (set by sample_stage()).
struct TexState {
    uint cf, bpp, base, levels, dims, pitch, palette;
    uvec3 size;            // level 0
    bool lin, dxt, cube;
    uint signed_mask;      // SET_TEXTURE_FILTER [31:28]: B, G, R, A signed
    bool shadow;           // depth format: texels are depth comparisons
    uint shadow_func;      // SET_SHADOW_DEPTH_FUNC
    float shadow_r;        // the reference depth (zeta units)
    uint ckey_mode;        // CONTROL0 [1:0]: 1 kill alpha, 2 kill colour and alpha, 3 discard
    uint ckey, ckey_mask;  // SET_COLOR_KEY_COLOR, compared as A8R8G8B8 (X formats: RGB only)
    bool ckey_hit;         // a discard-keyed texel was sampled
    bool wide16;           // Y16 / YB16YA16: 16-bit pairs filtered as 16-bit values
    bool border_tex;       // TEXTURE_FORMAT [3] = 0: the image carries a 4-texel border
    vec4 border_color;     // SET_TEXTURE_BORDER_COLOR (address mode 4)
    uint crec;             // decoded-texture cache record (TC_NONE: guest RAM)
    uint ckind, cbase, cstride;   // its kind, arena dword offset, face stride
};
TexState g_tex;

// The stage's texture from its TEXTURE_FORMAT, OFFSET, CONTROL1, PALETTE
// and IMAGE_RECT words: the fields texel() and the level layout use.
void tex_setup(uint fmt, uint offset, uint ctl1, uint palette, uint rect) {
    g_tex.cf = (fmt >> 8) & 0xFFu;
    g_tex.bpp = bytes_per_texel(g_tex.cf);
    g_tex.base = offset;
    g_tex.dims = (fmt >> 4) & 0xFu;
    g_tex.cube = (fmt & 4u) != 0u;
    g_tex.lin = is_linear(g_tex.cf);
    g_tex.wide16 = g_tex.cf == 0x32u || g_tex.cf == 0x35u || g_tex.cf == 0x33u || g_tex.cf == 0x36u;
    g_tex.dxt = in_fmt_set(g_tex.cf, FMTS_DXT);
    g_tex.levels = g_tex.lin ? 1u : max((fmt >> 16) & 0xFu, 1u);
    g_tex.pitch = ctl1 >> 16;
    g_tex.palette = palette & ~63u;
    // (Cube maps too: each face is stored bordered, its image at texel
    // offset 4; golden: Texture_border Cube_BorderTex_SZ_*.)
    g_tex.border_tex = (fmt & 8u) == 0u && !g_tex.lin;
    if (g_tex.lin)
        g_tex.size = uvec3(max(rect >> 16, 1u), max(rect & 0xFFFFu, 1u), 1u);
    else
        g_tex.size = uvec3(1u << ((fmt >> 20) & 0xFu), 1u << ((fmt >> 24) & 0xFu),
                           g_tex.dims == 3u ? 1u << (fmt >> 28) : 1u);
    g_tex.shadow = false;
    g_tex.crec = TC_NONE;
}

// The stored size of a level: with a border from the texture (BORDER_SOURCE
// TEXTURE) a level of s texels is stored as a level of the next power of
// two of s + 8, the image at texel offset 4 (in depth, too, for 3D).
uvec3 level_size(uint l) {
    uvec3 s = max(g_tex.size >> l, uvec3(1u));
    if (g_tex.border_tex) {
        uvec3 b = uvec3(1u) << (uvec3(findMSB(s + 7u)) + 1u);
        s = uvec3(b.xy, g_tex.dims == 3u ? b.z : s.z);
    }
    return s;
}

// Bytes of one level of one face.
uint level_bytes(uint l) {
    uvec3 s = level_size(l);
    if (g_tex.dxt) return max(s.x / 4u, 1u) * max(s.y / 4u, 1u) * (g_tex.cf == 0x0Cu ? 8u : 16u) * s.z;
    return s.x * s.y * s.z * g_tex.bpp;
}

// Address of a level of a face: the levels follow each other, and cube
// faces (+X, -X, +Y, -Y, +Z, -Z) each hold a whole mipmap chain, 128-byte
// aligned.
uint level_base(uint face, uint level) {
    uint off = 0u;
    for (uint l = 0u; l < level; l++) off += level_bytes(l);
    if (face != 0u) {
        uint chain = 0u;
        for (uint l = 0u; l < g_tex.levels; l++) chain += level_bytes(l);
        off += face * ((chain + 127u) & ~127u);
    }
    return g_tex.base + off;
}

#ifndef NV2A_TEXCACHE_DECODE
// A cached level's base (texels into the record's arena range).
uint cached_level_base(uint face, uint level) {
    return tct.d[g_tex.crec + 4u + level] + face * g_tex.cstride;
}
#endif

// The texel decode point: texel (x, y, z) of the level at `base`, of size `s`.
// (Cached: `base` is cached_level_base(), the texel what this function
// returned for it from guest RAM.)
// The raw texel word (non-DXT, non-YUV formats): bpp bytes at the
// texel's address, swizzled or linear.
uint texel_raw(uint base, uint x, uint y, uint z, uvec3 s) {
    uint bpp = g_tex.bpp;
    uint addr;
    if (g_tex.lin) {
        addr = base + y * g_tex.pitch + x * bpp;
    } else {
        addr = base + swizzle_offset(x, y, z, uint(findMSB(s.x)), uint(findMSB(s.y)), uint(findMSB(s.z))) * bpp;
    }
    return bpp == 4u ? ram_read32(addr) : bpp == 2u ? ram_read16(addr) : ram_read8(addr);
}

vec4 texel(uint base, uint x, uint y, uint z, uvec3 s) {
    uint cf = g_tex.cf;
    uint v;
#ifndef NV2A_TEXCACHE_DECODE
    if (g_tex.crec != TC_NONE) {
        uint i = base + (z * s.y + y) * s.x + x;
        if (g_tex.ckind == 2u) {          // four floats
            uint a = g_tex.cbase + i * 4u;
            return uintBitsToFloat(uvec4(tca.d[a], tca.d[a + 1u], tca.d[a + 2u], tca.d[a + 3u]));
        }
        if (g_tex.ckind == 1u) {          // RGBA8
            uint c = tca.d[g_tex.cbase + i];
            return vec4(c & 0xFFu, (c >> 8) & 0xFFu, (c >> 16) & 0xFFu, c >> 24) / 255.0;
        }
        // Kind 3: the raw texel words, packed (bpp bytes each).
        uint bpp = g_tex.bpp, b = i * bpp;
        uint w = tca.d[g_tex.cbase + (b >> 2)];
        v = bpp == 4u ? w : bpp == 2u ? (w >> ((b & 2u) * 8u)) & 0xFFFFu : (w >> ((b & 3u) * 8u)) & 0xFFu;
    } else
#endif
    {
        if (g_tex.dxt) {
            uint block_bytes = cf == 0x0Cu ? 8u : 16u;
            uint bw = max(s.x / 4u, 1u), bh = max(s.y / 4u, 1u);
            uint addr = base + ((z * bh + y / 4u) * bw + x / 4u) * block_bytes;
            return dxt_texel(cf, addr, x & 3u, y & 3u);
        }
        if (cf == 0x24u || cf == 0x25u) {
            // 4:2:2 YUV (linear): a pixel pair shares Cb and Cr.  The texel is
            // not converted on fetch: it reads raw R = Y, G = Cb, B = Cr (and is
            // filtered so); SET_CONTROL0 COLOR_SPACE_CONVERT converts the pixel
            // after the combiners (csc(); Color space convert YUY2_OffVsOn,
            // UYVY_OffVsOn, YUY2_FilterPreConvert, YUV_MacropixelLuma).
            uvec4 b = (uvec4(ram_read32(base + y * g_tex.pitch + (x & ~1u) * 2u)) >> uvec4(0u, 8u, 16u, 24u)) & 0xFFu;
            bool yuy2 = cf == 0x24u;
            uint luma = yuy2 ? ((x & 1u) != 0u ? b.z : b.x) : ((x & 1u) != 0u ? b.w : b.y);
            uint cb = yuy2 ? b.y : b.x, cr = yuy2 ? b.w : b.z;
            return vec4(float(luma), float(cb), float(cr), 255.0) / 255.0;
        }
        v = texel_raw(base, x, y, z, s);
    }
    switch (cf) {
    case 0x02u: case 0x10u:                                    // A1R5G5B5
        return vec4(expand5((v >> 10) & 0x1Fu), expand5((v >> 5) & 0x1Fu), expand5(v & 0x1Fu),
                    (v & 0x8000u) != 0u ? 255u : 0u) / 255.0;
    case 0x03u: case 0x1Cu:                                    // X1R5G5B5
        return vec4(expand5((v >> 10) & 0x1Fu), expand5((v >> 5) & 0x1Fu), expand5(v & 0x1Fu), 255u) / 255.0;
    case 0x04u: case 0x1Du:                                    // A4R4G4B4
        return vec4(expand4((v >> 8) & 0xFu), expand4((v >> 4) & 0xFu), expand4(v & 0xFu),
                    expand4(v >> 12)) / 255.0;
    case 0x05u: case 0x11u:                                    // R5G6B5
        return rgb565(v);
    case 0x07u: case 0x1Eu:                                    // X8R8G8B8
        return vec4((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, 255u) / 255.0;
    case 0x00u: case 0x13u:                                    // Y8 (luminance)
        return vec4(vec3(float(v) / 255.0), 1.0);
    case 0x01u: case 0x1Bu:                                    // AY8
        return vec4(float(v) / 255.0);
    case 0x19u: case 0x1Fu:                                    // A8: (1, 1, 1, A)
        return vec4(1.0, 1.0, 1.0, float(v) / 255.0);
    case 0x1Au: case 0x20u:                                    // A8Y8
        return vec4(vec3(float(v & 0xFFu)), float(v >> 8)) / 255.0;
    case 0x3Au: case 0x3Fu:                                    // A8B8G8R8
        return vec4(v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, v >> 24) / 255.0;
    case 0x3Bu: case 0x40u:                                    // B8G8R8A8
        return vec4((v >> 8) & 0xFFu, (v >> 16) & 0xFFu, v >> 24, v & 0xFFu) / 255.0;
    case 0x3Cu: case 0x41u:                                    // R8G8B8A8
        return vec4(v >> 24, (v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu) / 255.0;
    case 0x27u:                                                // R6G5B5 (L6V5U5)
        return vec4(expand6((v >> 10) & 0x3Fu), expand5((v >> 5) & 0x1Fu), expand5(v & 0x1Fu), 255u) / 255.0;
    case 0x17u: case 0x28u:                                    // G8B8 (V8U8): G high, B low
        return vec4(v & 0xFFu, v >> 8, v & 0xFFu, v >> 8) / 255.0;
    case 0x29u:                                                // R8B8: R high, B low
        return vec4(v >> 8, v & 0xFFu, v & 0xFFu, v >> 8) / 255.0;
    case 0x33u: case 0x36u:                                    // YB16YA16 (HILO16)
        // As a colour the four bytes as A8R8G8B8: R = YB low byte, G / B =
        // YA high / low byte, A = YB high byte (Texture signed component
        // tests Fmt_R16B16, BumpEnvLuminanceYB16YA16); dot_map() rebuilds
        // HI / LO for the HILO dot mappings.
        return vec4((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, v >> 24) / 255.0;
    case 0x32u: case 0x35u:                                    // Y16
        return vec4(255u, v >> 8, v & 0xFFu, 255u) / 255.0;
    case 0x2Au: case 0x2Eu:                                    // depth X8_Y24 (fixed)
        return g_tex.shadow ? vec4(float(v >> 8)) : vec4(float(v >> 8) / 16777215.0, 1.0, 0.0, 0.0);
    case 0x2Cu: case 0x30u:                                    // depth Y16 (fixed)
        return g_tex.shadow ? vec4(float(v)) : vec4(float(v) / 65535.0, 0.0, 0.0, 0.0);
    case 0x2Bu: case 0x2Fu: {                                  // depth X8_Y24 (float)
        float d = (v >> 8) == 0u ? 0.0 : uintBitsToFloat((v >> 8) << 7);
        return g_tex.shadow ? vec4(d) : vec4(d / ZETA_F24_MAX, 1.0, 0.0, 0.0);
    }
    case 0x2Du: case 0x31u: {                                  // depth Y16 (float)
        float d = v == 0u ? 0.0 : uintBitsToFloat((v << 11) + 0x3C000000u);
        return g_tex.shadow ? vec4(d) : vec4(d / ZETA_F16_MAX, 0.0, 0.0, 0.0);
    }
    case 0x0Bu: {                                              // P8: A8R8G8B8 palette
        uint e = ram_read32(g_tex.palette + v * 4u);
        return vec4((e >> 16) & 0xFFu, (e >> 8) & 0xFFu, e & 0xFFu, e >> 24) / 255.0;
    }
    default:                                                   // A8R8G8B8 and the rest
        return vec4((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, v >> 24) / 255.0;
    }
}
