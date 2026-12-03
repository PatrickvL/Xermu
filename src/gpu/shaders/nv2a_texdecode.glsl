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
    // Rotated so that its leading one comes first, 32 bits of the
    // repetition hold the 24 significant bits and the rounding bit; the
    // infinite tail always holds a one bit, so ties cannot occur.
    v &= 0xFFu;
    if (v == 0u) return 0.0f;
    if (v == 0xFFu) return 1.0f;
    uint z = 7u - uint(findMSB(v));              // zero bits before the leading one
    uint r = z == 0u ? v : (((v << z) | (v >> (8u - z))) & 0xFFu);
    uint w = r * 0x01010101u;                    // 32 bits of r repeated
    uint m = (w >> 8) + ((w >> 7) & 1u);         // 24 bits incl. the leading one, rounded
    uint e = 126u - z;                           // biased exponent of 2^-(z + 1)
    if (m == (1u << 24)) { m >>= 1; e += 1u; }
    return uintBitsToFloat((e << 23) | (m & 0x7FFFFFu));
}
vec4 nv_rgba8(uint r, uint g, uint b, uint a) { return vec4(nv_u8(r), nv_u8(g), nv_u8(b), nv_u8(a)); }

// ===================== Formats =============================================
// NV097_SET_TEXTURE_FORMAT: [1:0] DMA context, [2] cube map, [3] border
// source (0: the image carries a 4-texel border), [7:4] dimensionality,
// [15:8] colour format, [19:16] mip levels, [23:20] log2 U, [27:24] log2 V,
// [31:28] log2 P.  Linear (LIN_*) formats take their size from IMAGE_RECT
// and their pitch from CONTROL1 [31:16], and are addressed in texels.
// Format sets: bit cf % 32 of word cf / 32 (formats 0x00..0x41).
bool nv_fmt_in(uint cf, uint w0, uint w1, uint w2) {
    uint w = cf < 32u ? w0 : cf < 64u ? w1 : cf < 96u ? w2 : 0u;
    return ((w >> (cf & 31u)) & 1u) != 0u;
}
// LU_IMAGE_* / LC_IMAGE_*: A1R5G5B5 R5G6B5 A8R8G8B8 Y8 (0x14-0x16) G8B8
// (0x18) AY8 X1R5G5B5 A4R4G4B4 X8R8G8B8 A8 A8Y8, YUY2 UYVY, DEPTH X8_Y24 /
// Y16 (FIXED, FLOAT), Y16 (0x36-0x37), A8B8G8R8 B8G8R8A8 R8G8B8A8.
bool nv_fmt_linear(uint cf) { return nv_fmt_in(cf, 0xF9FF0000u, 0x80E3C031u, 0x00000003u); }
uint nv_fmt_bpp(uint cf) {
    if (nv_fmt_in(cf, 0x8A080803u, 0u, 0u)) return 1u;                    // Y8 AY8 A8 I8 (P8), LU_ Y8 AY8 A8
    if (nv_fmt_in(cf, 0x3483003Cu, 0x002733B1u, 0u)) return 2u;           // the 16-bit and 4:2:2 formats
    return 4u;
}
bool nv_fmt_dxt(uint cf) { return cf == 0x0Cu || cf == 0x0Eu || cf == 0x0Fu; }
bool nv_fmt_yuv(uint cf) { return cf == 0x24u || cf == 0x25u; }
// Depth formats: 1 = 24-bit (X8_Y24), 2 = 16-bit (Y16), 0 = colour.
uint nv_fmt_depth(uint cf) {
    if (cf == 0x2Au || cf == 0x2Bu || cf == 0x2Eu || cf == 0x2Fu) return 1u;
    if (cf == 0x2Cu || cf == 0x2Du || cf == 0x30u || cf == 0x31u) return 2u;
    return 0u;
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

