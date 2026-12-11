// ---------------------------------------------------------------------------
// nv2a_texdecode.glsl — the NV2A texel decode: texture layout (levels,
// borders, cube faces), swizzling, the colour formats, P8 palettes, 4:2:2
// YUV, DXT1/3/5 blocks.  One source: the draw fragment shader's texel() and
// the texture cache's decode pass (nv2a_texel.glsl), and as C++ (the
// nv2a_glsl_cpp.hpp prelude, nv2a_texdecode_cpp.hpp) the texture cache's
// host layout and test_nv2a_texdecode.  Not the filtering, addressing or
// the per-stage logic (signed channels, colour key, shadow compare): those
// stay in nv2a_draw.frag.glsl.  Uses ram_read32(addr) (nv2a_common.glsl;
// C++: the includer's).
//
// Values (guest visible through the filter): every decoded channel is an
// 8-bit value v (n-bit channels expanded by bit replication, DXT
// interpolants rounded to 8 bits) read as nv_u8(v) = v / 255, IEEE.  Depth
// formats are not decoded here (their value depends on the stage mode:
// nv2a_texel.glsl); nv_texel_raw() fetches their words.
// ---------------------------------------------------------------------------

uint nv_ram8(uint a) { return (ram_read32(a) >> ((a & 3u) * 8u)) & 0xFFu; }
uint nv_ram16(uint a) { return (ram_read32(a) >> ((a & 2u) * 8u)) & 0xFFFFu; }

// Exact unorm expansions (bit replication): 0 -> 0, max -> 255.
uint nv_expand5(uint v) { return (v << 3) | (v >> 2); }
uint nv_expand6(uint v) { return (v << 2) | (v >> 4); }
uint nv_expand4(uint v) { return (v << 4) | v; }
float nv_u8(uint v) {
    // v / 255 rounded to nearest even, integers only (no device float mode
    // matters): v / 255 = 0.vvvv... in binary (v repeated every 8 bits).
    // 32 bits of the repetition shifted so the leading one is bit 31 still
    // hold 25 valid bits (24 significant + rounding bit); the infinite tail
    // always holds a one bit, so ties cannot occur.
    v &= 0xFFu;
    if (v == 0u) return 0.0f;                    // (findMSB(0) is -1)
    int  p = findMSB(v);                         // 0..7
    uint w = (v * 0x01010101u) << (7 - p);       // leading one at bit 31
    // The mantissa's leading one (bit 23) is added into the exponent field,
    // hence 118 = 127 - 8 - 1.  A rounding carry (only v = 255) bumps the
    // exponent the same way, giving exactly 1.0.
    return uintBitsToFloat((uint(118 + p) << 23) + (w >> 8) + ((w >> 7) & 1u));
}
vec4 nv_rgba8(uint r, uint g, uint b, uint a) { return vec4(nv_u8(r), nv_u8(g), nv_u8(b), nv_u8(a)); }

// ===================== Formats =============================================
// NV097_SET_TEXTURE_FORMAT's fields and the linear formats: nv2a_texfmt.glsl
// (shared with the push buffer parser).
#include "nv2a_texfmt.glsl"
uint nv_fmt_bpp(uint cf) {
    // Two disjoint bit planes: "one" = Y8 AY8 A8 I8 (P8), LU_ Y8 AY8 A8;
    // "two" = the 16-bit and 4:2:2 formats.  Neither set: 4 bytes.
    uint i   = cf & 31u;
    uint one = cf < 32u ? (0x8A080803u >> i) & 1u : 0u;
    uint two = ((cf < 32u ? 0x3483003Cu : cf < 64u ? 0x002733B1u : 0u) >> i) & 1u;
    return 4u >> (one * 2u + two);                // 4 >> 2 = 1, 4 >> 1 = 2, 4 >> 0 = 4
}
bool nv_fmt_dxt(uint cf) { return cf < 16u && ((0xD000u >> cf) & 1u) != 0u; }   // 0x0C 0x0E 0x0F
bool nv_fmt_yuv(uint cf) { return (cf | 1u) == 0x25u; }                         // 0x24 0x25
// Depth formats: 1 = 24-bit (X8_Y24), 2 = 16-bit (Y16), 0 = colour.
// 0x2A..0x31 alternate in pairs: 24 24 16 16 24 24 16 16.
uint nv_fmt_depth(uint cf) {
    uint t = cf - 0x2Au;                          // wraps to a huge value below 0x2A
    return t < 8u ? 1u + ((t >> 1) & 1u) : 0u;
}

// A stage's texture: its layout from TEXTURE_FORMAT, OFFSET, CONTROL1,
// PALETTE and IMAGE_RECT.
struct NvTex {
    uint cf;
    uint bpp;
    uint base;
    uint levels;
    uint dims;
    uint pitch;
    uint palette;
    uint sx;            // level 0 size
    uint sy;
    uint sz;
    bool lin;
    bool dxt;
    bool cube;
    bool border;        // TEXTURE_FORMAT [3] = 0: the image carries a 4-texel border
};

NvTex nv_tex_setup(uint fmt, uint offset, uint ctl1, uint palette, uint rect) {
    NvTex t;
    t.cf = (fmt >> 8) & 0xFFu;
    t.bpp = nv_fmt_bpp(t.cf);
    t.base = offset;
    t.dims = (fmt >> 4) & 0xFu;
    t.cube = (fmt & 4u) != 0u;
    t.lin = nv_fmt_linear(t.cf);
    t.dxt = nv_fmt_dxt(t.cf);
    t.levels = t.lin ? 1u : ((fmt >> 16) & 0xFu) > 1u ? (fmt >> 16) & 0xFu : 1u;
    t.pitch = ctl1 >> 16;
    t.palette = palette & ~63u;
    // (Cube maps too: each face is stored bordered, its image at texel
    // offset 4; golden: Texture_border Cube_BorderTex_SZ_*.)
    t.border = (fmt & 8u) == 0u && !t.lin;
    if (t.lin) {
        t.sx = (rect >> 16) > 1u ? rect >> 16 : 1u;
        t.sy = (rect & 0xFFFFu) > 1u ? rect & 0xFFFFu : 1u;
        t.sz = 1u;
    } else {
        t.sx = 1u << ((fmt >> 20) & 0xFu);
        t.sy = 1u << ((fmt >> 24) & 0xFu);
        t.sz = t.dims == 3u ? 1u << (fmt >> 28) : 1u;
    }
    return t;
}

// The stored size of a level (x, y, z): with a border from the texture a
// level of s texels is stored as a level of the next power of two of s + 8,
// the image at texel offset 4 (in depth, too, for 3D).
uint nv_level_dim(uint s, uint l, bool bordered) {
    uint v = (s >> l) > 1u ? s >> l : 1u;
    return bordered ? 1u << uint(findMSB(v + 7u) + 1) : v;
}
uvec4 nv_level_size(NvTex t, uint l) {
    return uvec4(nv_level_dim(t.sx, l, t.border), nv_level_dim(t.sy, l, t.border),
                 nv_level_dim(t.sz, l, t.border && t.dims == 3u), 0u);
}

// Bytes of one level of one face.
uint nv_level_bytes(NvTex t, uint l) {
    uvec4 s = nv_level_size(t, l);
    if (t.dxt) {
        uint bw = s.x / 4u > 1u ? s.x / 4u : 1u, bh = s.y / 4u > 1u ? s.y / 4u : 1u;
        return bw * bh * (t.cf == 0x0Cu ? 8u : 16u) * s.z;
    }
    return s.x * s.y * s.z * t.bpp;
}

// Bytes of a face's mipmap chain (all levels).
uint nv_chain_bytes(NvTex t) {
    uint chain = 0u;
    for (uint l = 0u; l < t.levels; l++) chain += nv_level_bytes(t, l);
    return chain;
}

// Address of a level of a face: the levels follow each other, and cube
// faces (+X, -X, +Y, -Y, +Z, -Z) each hold a whole mipmap chain, 128-byte
// aligned.
uint nv_level_base(NvTex t, uint face, uint level) {
    uint off = 0u;
    for (uint l = 0u; l < level; l++) off += nv_level_bytes(t, l);
    if (face != 0u) off += face * ((nv_chain_bytes(t) + 127u) & ~127u);
    return t.base + off;
}

// Swizzled offset of texel (x, y, z): the coordinate bits interleaved
// (x, y, z order), each axis contributing log2 of its size.
uint nv_swizzle_offset(uint x, uint y, uint z, uint lw, uint lh, uint ld) {
    uint off = 0u, bit = 0u;
    [[dont_unroll]] for (uint i = 0u; i < 12u; i++) {
        if (i < lw) { off |= ((x >> i) & 1u) << bit; bit++; }
        if (i < lh) { off |= ((y >> i) & 1u) << bit; bit++; }
        if (i < ld) { off |= ((z >> i) & 1u) << bit; bit++; }
    }
    return off;
}

// ===================== Texels ==============================================

// The raw texel word (not DXT, not YUV): bpp bytes at texel (x, y, z) of the
// level at `base`, of stored size `s`.
uint nv_texel_raw(NvTex t, uint base, uint x, uint y, uint z, uvec4 s) {
    uint addr;
    if (t.lin) addr = base + y * t.pitch + x * t.bpp;
    else addr = base + nv_swizzle_offset(x, y, z, uint(findMSB(s.x)), uint(findMSB(s.y)), uint(findMSB(s.z))) * t.bpp;
    return t.bpp == 4u ? ram_read32(addr) : t.bpp == 2u ? nv_ram16(addr) : nv_ram8(addr);
}

// A colour format's texel from its raw word (not DXT, YUV or depth).
uvec4 nv_texel_bytes(NvTex t, uint v) {
    uint cf = t.cf;
    if (cf == 0x02u || cf == 0x10u)                                       // A1R5G5B5
        return uvec4(nv_expand5((v >> 10) & 0x1Fu), nv_expand5((v >> 5) & 0x1Fu), nv_expand5(v & 0x1Fu),
                        (v & 0x8000u) != 0u ? 255u : 0u);
    if (cf == 0x03u || cf == 0x1Cu)                                       // X1R5G5B5
        return uvec4(nv_expand5((v >> 10) & 0x1Fu), nv_expand5((v >> 5) & 0x1Fu), nv_expand5(v & 0x1Fu), 255u);
    if (cf == 0x04u || cf == 0x1Du)                                       // A4R4G4B4
        return uvec4(nv_expand4((v >> 8) & 0xFu), nv_expand4((v >> 4) & 0xFu), nv_expand4(v & 0xFu),
                        nv_expand4((v >> 12) & 0xFu));
    if (cf == 0x05u || cf == 0x11u)                                       // R5G6B5
        return uvec4(nv_expand5((v >> 11) & 0x1Fu), nv_expand6((v >> 5) & 0x3Fu), nv_expand5(v & 0x1Fu), 255u);
    if (cf == 0x07u || cf == 0x1Eu)                                       // X8R8G8B8
        return uvec4((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, 255u);
    if (cf == 0x00u || cf == 0x13u)                                       // Y8 (luminance)
        return uvec4(v & 0xFFu, v & 0xFFu, v & 0xFFu, 255u);
    if (cf == 0x01u || cf == 0x1Bu)                                       // AY8
        return uvec4(v & 0xFFu, v & 0xFFu, v & 0xFFu, v & 0xFFu);
    if (cf == 0x19u || cf == 0x1Fu)                                       // A8: (1, 1, 1, A)
        return uvec4(255u, 255u, 255u, v & 0xFFu);
    if (cf == 0x1Au || cf == 0x20u)                                       // A8Y8
        return uvec4(v & 0xFFu, v & 0xFFu, v & 0xFFu, (v >> 8) & 0xFFu);
    if (cf == 0x3Au || cf == 0x3Fu)                                       // A8B8G8R8
        return uvec4(v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, v >> 24);
    if (cf == 0x3Bu || cf == 0x40u)                                       // B8G8R8A8
        return uvec4((v >> 8) & 0xFFu, (v >> 16) & 0xFFu, v >> 24, v & 0xFFu);
    if (cf == 0x3Cu || cf == 0x41u)                                       // R8G8B8A8
        return uvec4(v >> 24, (v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu);
    if (cf == 0x27u)                                                      // R6G5B5 (L6V5U5)
        return uvec4(nv_expand6((v >> 10) & 0x3Fu), nv_expand5((v >> 5) & 0x1Fu), nv_expand5(v & 0x1Fu), 255u);
    if (cf == 0x17u || cf == 0x28u)                                       // G8B8 (V8U8): G high, B low
        return uvec4(v & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, (v >> 8) & 0xFFu);
    if (cf == 0x29u)                                                      // R8B8: R high, B low
        return uvec4((v >> 8) & 0xFFu, v & 0xFFu, v & 0xFFu, (v >> 8) & 0xFFu);
    // YB16YA16 (HILO16): as a colour the four bytes as A8R8G8B8: R = YB low
    // byte, G / B = YA high / low byte, A = YB high byte (Texture signed
    // component tests Fmt_R16B16, BumpEnvLuminanceYB16YA16); the fragment
    // shader rebuilds HI / LO for the HILO dot mappings.  (The default case
    // below.)
    if (cf == 0x32u || cf == 0x35u)                                       // Y16
        return uvec4(255u, (v >> 8) & 0xFFu, v & 0xFFu, 255u);
    if (cf == 0x0Bu)                                                      // P8: A8R8G8B8 palette
        v = ram_read32(t.palette + (v & 0xFFu) * 4u);
    return uvec4((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, v >> 24);   // A8R8G8B8 and the rest
}

vec4 nv_texel_value(NvTex t, uint v) {
    uvec4 c = nv_texel_bytes(t, v);
    return nv_rgba8(c.x, c.y, c.z, c.w);
}

// DXT1 / DXT3 / DXT5 block decode: texel (x, y) of the block at `addr`.
// The interpolated colours and DXT5 alphas are rounded to 8 bits:
// (2a + b + 1) / 3, (a + b + 1) / 2 on the bit-replicated 8-bit endpoints,
// alpha (w0 a0 + w1 a1 + 3) / 7 and (w0 a0 + w1 a1 + 2) / 5.  (Golden
// captures: as good as the fractional decode everywhere, better on
// Texture_DXT MIPDXT3 / MIPDXT5_64x256_bands; truncation is worse.)  So
// every DXT texel is n / 255.
uint nv_dxt_mix(uint a, uint b, uint idx, bool four) {
    if (!four) return (a + b + 1u) / 2u;
    return idx == 2u ? (2u * a + b + 1u) / 3u : (a + 2u * b + 1u) / 3u;
}
uvec4 nv_dxt_bytes(uint cf, uint addr, uint x, uint y) {
    uint color_addr = cf == 0x0Cu ? addr : addr + 8u;
    uint c0 = nv_ram16(color_addr), c1 = nv_ram16(color_addr + 2u);
    uint bits = ram_read32(color_addr + 4u);
    uint idx = (bits >> (2u * (y * 4u + x))) & 3u;
    uint ar = nv_expand5(c0 >> 11), ag = nv_expand6((c0 >> 5) & 0x3Fu), ab = nv_expand5(c0 & 0x1Fu);
    uint br = nv_expand5(c1 >> 11), bg = nv_expand6((c1 >> 5) & 0x3Fu), bb = nv_expand5(c1 & 0x1Fu);
    bool four = cf != 0x0Cu || c0 > c1;
    uint r, g, b, a = 255u;
    if (idx == 0u) { r = ar; g = ag; b = ab; }
    else if (idx == 1u) { r = br; g = bg; b = bb; }
    else if (!four && idx == 3u) { r = 0u; g = 0u; b = 0u; a = 0u; }   // DXT1 transparent black
    else { r = nv_dxt_mix(ar, br, idx, four); g = nv_dxt_mix(ag, bg, idx, four); b = nv_dxt_mix(ab, bb, idx, four); }
    if (cf == 0x0Eu) {            // DXT3: explicit 4-bit alpha
        uint abits = nv_ram16(addr + (y * 4u + x) / 4u * 2u);
        a = nv_expand4((abits >> (4u * (x & 3u))) & 0xFu);
    } else if (cf == 0x0Fu) {     // DXT5: interpolated alpha
        uint a0 = nv_ram8(addr), a1 = nv_ram8(addr + 1u);
        uint bitpos = 16u + 3u * (y * 4u + x);
        uint lo = ram_read32(addr), hi = ram_read32(addr + 4u);
        uint sel = bitpos < 32u ? (lo >> bitpos) | (bitpos > 29u ? hi << (32u - bitpos) : 0u) : hi >> (bitpos - 32u);
        sel &= 7u;
        if (sel == 0u) a = a0;
        else if (sel == 1u) a = a1;
        else if (a0 > a1) a = ((8u - sel) * a0 + (sel - 1u) * a1 + 3u) / 7u;
        else if (sel == 6u) a = 0u;
        else if (sel == 7u) a = 255u;
        else a = ((6u - sel) * a0 + (sel - 1u) * a1 + 2u) / 5u;
    }
    return uvec4(r, g, b, a);
}

vec4 nv_dxt_texel(uint cf, uint addr, uint x, uint y) {
    uvec4 c = nv_dxt_bytes(cf, addr, x, y);
    return nv_rgba8(c.x, c.y, c.z, c.w);
}

// 4:2:2 YUV (linear): a pixel pair shares Cb and Cr.  Not converted on
// fetch: the texel reads raw R = Y, G = Cb, B = Cr; SET_CONTROL0
// COLOR_SPACE_CONVERT converts the pixel after the combiners (csc(),
// nv2a_draw.frag.glsl).
uvec4 nv_yuv_bytes(NvTex t, uint base, uint x, uint y) {
    uint w = ram_read32(base + y * t.pitch + (x & ~1u) * 2u);
    uint b0 = w & 0xFFu, b1 = (w >> 8) & 0xFFu, b2 = (w >> 16) & 0xFFu, b3 = w >> 24;
    bool yuy2 = t.cf == 0x24u;
    uint luma = yuy2 ? ((x & 1u) != 0u ? b2 : b0) : ((x & 1u) != 0u ? b3 : b1);
    return uvec4(luma, yuy2 ? b1 : b0, yuy2 ? b3 : b2, 255u);
}

vec4 nv_yuv_texel(NvTex t, uint base, uint x, uint y) {
    uvec4 c = nv_yuv_bytes(t, base, x, y);
    return nv_rgba8(c.x, c.y, c.z, c.w);
}

// Texel (x, y, z) of the level at `base` (nv_level_base), of stored size
// `s` (nv_level_size), for a colour, YUV or DXT format.
// The DXT and YUV texels' bytes (decoded from their blocks / pixel pairs;
// the other formats: nv_texel_bytes() of nv_texel_raw()).
uvec4 nv_texel_packed_bytes(NvTex t, uint base, uint x, uint y, uint z, uvec4 s) {
    if (t.dxt) {
        uint block_bytes = t.cf == 0x0Cu ? 8u : 16u;
        uint bw = s.x / 4u > 1u ? s.x / 4u : 1u, bh = s.y / 4u > 1u ? s.y / 4u : 1u;
        return nv_dxt_bytes(t.cf, base + ((z * bh + y / 4u) * bw + x / 4u) * block_bytes, x & 3u, y & 3u);
    }
    return nv_yuv_bytes(t, base, x, y);
}

vec4 nv_texel(NvTex t, uint base, uint x, uint y, uint z, uvec4 s) {
    uvec4 c = t.dxt || nv_fmt_yuv(t.cf) ? nv_texel_packed_bytes(t, base, x, y, z, s)
                                        : nv_texel_bytes(t, nv_texel_raw(t, base, x, y, z, s));
    return nv_rgba8(c.x, c.y, c.z, c.w);
}

