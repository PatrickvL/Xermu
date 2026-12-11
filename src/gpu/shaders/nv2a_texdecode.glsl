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
    // (No early return for 0: findMSB(0) is -1, the shift 8, and the bits
    // computed for it are not used.)
    int  p = findMSB(v);                         // 0..7
    uint w = (v * 0x01010101u) << (7 - p);       // leading one at bit 31
    // The mantissa's leading one (bit 23) is added into the exponent field,
    // hence 118 = 127 - 8 - 1.  A rounding carry (only v = 255) bumps the
    // exponent the same way, giving exactly 1.0.
    return uintBitsToFloat(v == 0u ? 0u : (uint(118 + p) << 23) + (w >> 8) + ((w >> 7) & 1u));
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

// A colour format's record (formats 0x00..0x41; [66]: every other code),
// everything nv_tex_setup() derives from the format code alone.  A word per
// channel (R, G, B, A): [4:0] the channel's field shift in the raw texel
// word, [8:5] rsh, [16:9] mask, [25:17] mul, [26] fill, for nv_texel_bytes():
// the field expanded to 8 bits by bit replication as ((field * mul) >> rsh),
// or 255 with fill.  An n-bit field times 2^n + 1 is the field twice, 2n
// bits, whose top 8 are the replication (n = 4, 5, 6, 8: rsh = 2n - 8); a
// 1-bit field times 255.  Word 0 also: [27] DXT, [28] linear (nv_fmt_dxt(),
// nv_fmt_linear()), [31:29] bytes per texel (nv_fmt_bpp()).
// Generated: test_nv2a_texdecode --fmt-records prints this table from the
// formats' channel layouts and those functions, and checks it against them.
CONST_ARRAY(uvec4, NV_FMT_RECORD, 67)
    uvec4(0x2203FF00u, 0x0203FF00u, 0x0203FF00u, 0x040A0600u),   // 0x00
    uvec4(0x2203FF00u, 0x0203FF00u, 0x0203FF00u, 0x0203FF00u),   // 0x01
    uvec4(0x40423E4Au, 0x00423E45u, 0x00423E40u, 0x01FE020Fu),   // 0x02
    uvec4(0x40423E4Au, 0x00423E45u, 0x00423E40u, 0x040A0600u),   // 0x03
    uvec4(0x40221E08u, 0x00221E04u, 0x00221E00u, 0x00221E0Cu),   // 0x04
    uvec4(0x40423E4Bu, 0x00827E85u, 0x00423E40u, 0x040A0600u),   // 0x05
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x06
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x040A0600u),   // 0x07
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x08
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x09
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x0A
    uvec4(0x2203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x0B
    uvec4(0x8A03FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x0C
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x0D
    uvec4(0x8A03FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x0E
    uvec4(0x8A03FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x0F
    uvec4(0x50423E4Au, 0x00423E45u, 0x00423E40u, 0x01FE020Fu),   // 0x10
    uvec4(0x50423E4Bu, 0x00827E85u, 0x00423E40u, 0x040A0600u),   // 0x11
    uvec4(0x9203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x12
    uvec4(0x3203FF00u, 0x0203FF00u, 0x0203FF00u, 0x040A0600u),   // 0x13
    uvec4(0x9203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x14
    uvec4(0x9203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x15
    uvec4(0x9203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x16
    uvec4(0x5203FF00u, 0x0203FF08u, 0x0203FF00u, 0x0203FF08u),   // 0x17
    uvec4(0x9203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x18
    uvec4(0x240A0600u, 0x040A0600u, 0x040A0600u, 0x0203FF00u),   // 0x19
    uvec4(0x4203FF00u, 0x0203FF00u, 0x0203FF00u, 0x0203FF08u),   // 0x1A
    uvec4(0x3203FF00u, 0x0203FF00u, 0x0203FF00u, 0x0203FF00u),   // 0x1B
    uvec4(0x50423E4Au, 0x00423E45u, 0x00423E40u, 0x040A0600u),   // 0x1C
    uvec4(0x50221E08u, 0x00221E04u, 0x00221E00u, 0x00221E0Cu),   // 0x1D
    uvec4(0x9203FF10u, 0x0203FF08u, 0x0203FF00u, 0x040A0600u),   // 0x1E
    uvec4(0x340A0600u, 0x040A0600u, 0x040A0600u, 0x0203FF00u),   // 0x1F
    uvec4(0x5203FF00u, 0x0203FF00u, 0x0203FF00u, 0x0203FF08u),   // 0x20
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x21
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x22
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x23
    uvec4(0x5203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x24
    uvec4(0x5203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x25
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x26
    uvec4(0x40827E8Au, 0x00423E45u, 0x00423E40u, 0x040A0600u),   // 0x27
    uvec4(0x4203FF00u, 0x0203FF08u, 0x0203FF00u, 0x0203FF08u),   // 0x28
    uvec4(0x4203FF08u, 0x0203FF00u, 0x0203FF00u, 0x0203FF08u),   // 0x29
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x2A
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x2B
    uvec4(0x4203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x2C
    uvec4(0x4203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x2D
    uvec4(0x9203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x2E
    uvec4(0x9203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x2F
    uvec4(0x5203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x30
    uvec4(0x5203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x31
    uvec4(0x440A0600u, 0x0203FF08u, 0x0203FF00u, 0x040A0600u),   // 0x32
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x33
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x34
    uvec4(0x540A0600u, 0x0203FF08u, 0x0203FF00u, 0x040A0600u),   // 0x35
    uvec4(0x9203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x36
    uvec4(0x9203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x37
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x38
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x39
    uvec4(0x8203FF00u, 0x0203FF08u, 0x0203FF10u, 0x0203FF18u),   // 0x3A
    uvec4(0x8203FF08u, 0x0203FF10u, 0x0203FF18u, 0x0203FF00u),   // 0x3B
    uvec4(0x8203FF18u, 0x0203FF10u, 0x0203FF08u, 0x0203FF00u),   // 0x3C
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x3D
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u),   // 0x3E
    uvec4(0x9203FF00u, 0x0203FF08u, 0x0203FF10u, 0x0203FF18u),   // 0x3F
    uvec4(0x9203FF08u, 0x0203FF10u, 0x0203FF18u, 0x0203FF00u),   // 0x40
    uvec4(0x9203FF18u, 0x0203FF10u, 0x0203FF08u, 0x0203FF00u),   // 0x41
    uvec4(0x8203FF10u, 0x0203FF08u, 0x0203FF00u, 0x0203FF18u)    // the rest: A8R8G8B8
CONST_ARRAY_END;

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
    uvec4 ch_sh;        // the colour channels' fields (NV_FMT_RECORD)
    uvec4 ch_mask;
    uvec4 ch_mul;
    uvec4 ch_rsh;
    uvec4 ch_fill;
};

NvTex nv_tex_setup(uint fmt, uint offset, uint ctl1, uint palette, uint rect) {
    NvTex t;
    t.cf = (fmt >> 8) & 0xFFu;
    // The format's record: its texel size, classes and channel fields.
    uvec4 r = NV_FMT_RECORD[t.cf < 66u ? t.cf : 66u];
    t.bpp = r.x >> 29;
    t.lin = (r.x & 0x10000000u) != 0u;
    t.dxt = (r.x & 0x08000000u) != 0u;
    t.ch_sh = r & 31u;
    t.ch_rsh = (r >> 5u) & 15u;
    t.ch_mask = (r >> 9u) & 255u;
    t.ch_mul = (r >> 17u) & 511u;
    t.ch_fill = uvec4(((r >> 26u) & 1u) * 255u);
    t.base = offset;
    t.dims = (fmt >> 4) & 0xFu;
    t.cube = (fmt & 4u) != 0u;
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
// (x, y, z order), each axis contributing log2 of its size (12 bits at
// most).
// 2D (ld = 0): the low min(lw, lh) bits of x and y interleave (x on the
// even bits), and the longer axis' remaining bits follow in order.
uint nv_spread12(uint v) {              // bit i of a 12-bit value to bit 2i
    v = (v | (v << 8)) & 0x00FF00FFu;
    v = (v | (v << 4)) & 0x0F0F0F0Fu;
    v = (v | (v << 2)) & 0x33333333u;
    return (v | (v << 1)) & 0x55555555u;
}
uint nv_swizzle_offset(uint x, uint y, uint z, uint lw, uint lh, uint ld) {
    if (ld == 0u) {
        uint w = lw < 12u ? lw : 12u, h = lh < 12u ? lh : 12u, m = w < h ? w : h;
        uint xm = x & ((1u << w) - 1u), ym = y & ((1u << h) - 1u), lo = (1u << m) - 1u;
        return nv_spread12(xm & lo) | (nv_spread12(ym & lo) << 1) | (((xm >> m) | (ym >> m)) << (2u * m));
    }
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

// A colour format's texel from its raw word (not DXT, YUV or depth): each
// channel its field of the word expanded to 8 bits, or 255 (the format's
// layout: NV_FMT_CHANNELS).  P8 reads its A8R8G8B8 palette entry first.
// YB16YA16 (HILO16): as a colour the four bytes as A8R8G8B8: R = YB low
// byte, G / B = YA high / low byte, A = YB high byte (Texture signed
// component tests Fmt_R16B16, BumpEnvLuminanceYB16YA16); the fragment
// shader rebuilds HI / LO for the HILO dot mappings.
uvec4 nv_texel_bytes(NvTex t, uint v) {
    if (t.cf == 0x0Bu) v = ram_read32(t.palette + (v & 0xFFu) * 4u);       // P8: A8R8G8B8 palette
    return uvec4(((((uvec4(v) >> t.ch_sh) & t.ch_mask) * t.ch_mul) >> t.ch_rsh) | t.ch_fill);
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

