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

// ===================== Formats and layout ==================================
// The format classes and records, NvTex / nv_tex_setup() and the level
// layout: nv2a_texlayout.glsl (shared with the push buffer parser).
#include "nv2a_texlayout.glsl"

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
uint nv_spread11x3(uint v) {            // bit i of an 11-bit value to bit 3i
    v &= 0x7FFu;                        // (bit 11 would land on bit 33)
    v = (v | (v << 16)) & 0x070000FFu;
    v = (v | (v << 8)) & 0x0700F00Fu;
    v = (v | (v << 4)) & 0x430C30C3u;
    return (v | (v << 2)) & 0x49249249u;
}
uint nv_swizzle_offset(uint x, uint y, uint z, uint lw, uint lh, uint ld) {
    uint w = lw < 12u ? lw : 12u, h = lh < 12u ? lh : 12u;
    uint xm = x & ((1u << w) - 1u), ym = y & ((1u << h) - 1u);
    if (ld == 0u) {
        uint m = w < h ? w : h, lo = (1u << m) - 1u;
        return nv_spread12(xm & lo) | (nv_spread12(ym & lo) << 1) | (((xm >> m) | (ym >> m)) << (2u * m));
    }
    // 3D: the low m = min(lw, lh, ld) bits of all three interleave; at most
    // two axes then have bits left, and those follow as in 2D (the earlier
    // axis on the even bits, then the longer one's remainder).
    // (Bits past 31 drop: lw + lh + ld above 32 only from garbage registers;
    // a shift by 32 or more is undefined in GLSL and C++.)
    uint d = ld < 12u ? ld : 12u, zm = z & ((1u << d) - 1u);
    uint m = w < h ? w : h;
    m = m < d ? m : d;
    uint lo = (1u << m) - 1u;
    uint off = nv_spread11x3(xm & lo) | (nv_spread11x3(ym & lo) << 1) | (nv_spread11x3(zm & lo) << 2);
    uint p, q, lp, lq;
    if (w == m)      { p = ym >> m; lp = h - m; q = zm >> m; lq = d - m; }
    else if (h == m) { p = xm >> m; lp = w - m; q = zm >> m; lq = d - m; }
    else             { p = xm >> m; lp = w - m; q = ym >> m; lq = h - m; }
    uint m2 = lp < lq ? lp : lq, lo2 = (1u << m2) - 1u;
    uint rest = nv_spread12(p & lo2) | (nv_spread12(q & lo2) << 1) | (((p >> m2) | (q >> m2)) << (2u * m2));
    return off | (3u * m < 32u ? rest << (3u * m) : 0u);
}

// ===================== Texels ==============================================

// The raw texel word (not DXT, not YUV): bpp bytes at texel (x, y, z) of the
// level at `base`, of stored size `s`.
uint nv_texel_raw(NvTex t, uint base, uint x, uint y, uint z, uvec4 s) {
    uint addr;
    if (t.lin) addr = base + y * t.pitch + x * t.bpp;
    else addr = base + nv_swizzle_offset(x, y, z, uint(findMSB(s.x)), uint(findMSB(s.y)), uint(findMSB(s.z))) * t.bpp;
    // One fetch: the word, then the texel's bytes of it (as nv_ram16 / nv_ram8).
    uint am = t.bpp == 4u ? 0u : t.bpp == 2u ? 2u : 3u;
    return (ram_read32(addr) >> ((addr & am) * 8u)) & (0xFFFFFFFFu >> (am * 8u));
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
// every DXT texel is n / 255.  DXT1 then dithers (nv_dxt1_dither()).

// DXT1's colours are dithered by texel position: of the values in the one
// source step below e + step / 2 (e the exact colour, step 8 for red and
// blue, 4 for green), the one whose low bits are the texel's in a fixed 4x4
// pattern; blue's is red's upside down.  Red and blue under 11 read 0 and
// over 250 read 255; green under 5 and over 252 (green 253 untested; 5
// reads 5: tx_volume's DXT1 8x8x8).
// Endpoints too; DXT3 and DXT5 colours round.  Hardware behaviour
// cross-checked against Emusyne hardware research, raddad772: tx_dxt_dither,
// tx_dxt.  `num` / `den` is e, `p` the texel's pattern value.
uint nv_dxt1_dither(uint num, uint den, uint p, bool green) {
    int s = green ? 4 : 8;
    int m = int((2u * num + uint(s - 1) * den) / (2u * den));
    m -= (m + s - int(p)) & (s - 1);
    return m < (green ? 5 : 11) ? 0u : m > (green ? 252 : 250) ? 255u : uint(m);
}
uvec4 nv_dxt_bytes(uint cf, uint addr, uint x, uint y) {
    bool dxt1 = cf == 0x0Cu;
    uint color_addr = dxt1 ? addr : addr + 8u;
    // Two fetches for the colour block: c0 / c1 are nv_ram16(color_addr) /
    // nv_ram16(color_addr + 2) taken from the two words (also at an address
    // that is 2 mod 4, where c1 is in the second).
    uint cw = ram_read32(color_addr), bits = ram_read32(color_addr + 4u);
    bool odd = (color_addr & 2u) != 0u;
    uint c0 = odd ? cw >> 16 : cw & 0xFFFFu, c1 = odd ? bits & 0xFFFFu : cw >> 16;
    uint pos = y * 4u + x;
    uint idx = (bits >> (2u * pos)) & 3u;
    uint ar = nv_expand5(c0 >> 11), ag = nv_expand6((c0 >> 5) & 0x3Fu), ab = nv_expand5(c0 & 0x1Fu);
    uint br = nv_expand5(c1 >> 11), bg = nv_expand6((c1 >> 5) & 0x3Fu), bb = nv_expand5(c1 & 0x1Fu);
    bool four = !dxt1 || c0 > c1;
    // The exact colour in sixths: weights 6:0, 0:6, 4:2, 2:4 (four colours),
    // 3:3 (three), so every division below is by a constant.
    uint wa = ((four ? 0x2406u : 0x0306u) >> (4u * idx)) & 7u, wb = 6u - wa;
    uint r = wa * ar + wb * br, g = wa * ag + wb * bg, b = wa * ab + wb * bb, a = 255u;
    if (dxt1) {
        if (!four && idx == 3u) return uvec4(0u, 0u, 0u, 0u);          // DXT1 transparent black
        uint bpos = (3u - y) * 4u + x;
        uint rp = ((pos < 8u ? 0x26150473u : 0x51623740u) >> (4u * (pos & 7u))) & 7u;
        uint bp = ((bpos < 8u ? 0x26150473u : 0x51623740u) >> (4u * (bpos & 7u))) & 7u;
        r = nv_dxt1_dither(r, 6u, rp, false);
        g = nv_dxt1_dither(g, 6u, (0x8DD22778u >> (2u * pos)) & 3u, true);
        b = nv_dxt1_dither(b, 6u, bp, false);
        return uvec4(r, g, b, a);
    }
    // (4a + 2b + 2) / 6 = (2a + b + 1) / 3, (6a + 2) / 6 = a.
    r = (r + 2u) / 6u; g = (g + 2u) / 6u; b = (b + 2u) / 6u;
    if (cf == 0x0Eu) {            // DXT3: explicit 4-bit alpha
        uint abits = nv_ram16(addr + y * 2u);
        a = nv_expand4((abits >> (4u * x)) & 0xFu);
    } else if (cf == 0x0Fu) {     // DXT5: interpolated alpha
        // a0 / a1 are nv_ram8(addr) / nv_ram8(addr + 1), from the words the
        // selectors need anyway.
        uint lo = ram_read32(addr), hi = ram_read32(addr + 4u);
        uint a0 = (lo >> ((addr & 3u) * 8u)) & 0xFFu;
        uint a1 = (((addr & 3u) == 3u ? hi : lo) >> (((addr + 1u) & 3u) * 8u)) & 0xFFu;
        uint bitpos = 16u + 3u * pos;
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
        // A volume's blocks go by slabs of up to 4 slices: block (x, y) of
        // each of the slab's slices in turn, then the next block (Emusyne
        // hardware research, raddad772: tx_volume, DXT1 / DXT3 8x8x8 and
        // 8x8x2; xemu s3tc_decompress_3d() the same).
        uint block_bytes = t.cf == 0x0Cu ? 8u : 16u;
        uint bw = s.x / 4u > 1u ? s.x / 4u : 1u, bh = s.y / 4u > 1u ? s.y / 4u : 1u;
        uint z0 = z & ~3u, slab = min(max(s.z, 1u) - z0, 4u);
        uint block = z0 * bh * bw + ((y / 4u) * bw + x / 4u) * slab + (z & 3u);
        return nv_dxt_bytes(t.cf, base + block * block_bytes, x & 3u, y & 3u);
    }
    return nv_yuv_bytes(t, base, x, y);
}

vec4 nv_texel(NvTex t, uint base, uint x, uint y, uint z, uvec4 s) {
    uvec4 c = t.dxt || nv_fmt_yuv(t.cf) ? nv_texel_packed_bytes(t, base, x, y, z, s)
                                        : nv_texel_bytes(t, nv_texel_raw(t, base, x, y, z, s));
    return nv_rgba8(c.x, c.y, c.z, c.w);
}
