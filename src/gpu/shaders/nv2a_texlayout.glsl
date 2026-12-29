// ---------------------------------------------------------------------------
// nv2a_texlayout.glsl — a texture's layout from its registers: the format
// classes and records, NvTex / nv_tex_setup(), the levels' sizes and
// addresses, and the per-draw texture record the push buffer parser writes
// for the draw fragment shader (nv_texrec()).  No RAM reads.  One source:
// nv2a_texdecode.glsl (the texel decode) and pushbuf_parse.glsl include it,
// each also as C++.
// ---------------------------------------------------------------------------

// ===================== Formats =============================================
// NV097_SET_TEXTURE_FORMAT's fields and the linear formats: nv2a_texfmt.glsl
// (shared with the push buffer parser).
#include "nv2a_regs.h"
#include "nv2a_texfmt.glsl"
bool nv_fmt_dxt(uint cf) { return cf < 16u && ((0xD000u >> cf) & 1u) != 0u; }   // 0x0C 0x0E 0x0F
bool nv_fmt_yuv(uint cf) { return (cf | 1u) == 0x25u; }                         // 0x24 0x25
// Depth formats: 1 = 24-bit (X8_Y24), 2 = 16-bit (Y16), 0 = colour.
// 0x2A..0x31 alternate in pairs: 24 24 16 16 24 24 16 16.
uint nv_fmt_depth(uint cf) {
    uint t = cf - 0x2Au;                          // wraps to a huge value below 0x2A
    return t < 8u ? 1u + ((t >> 1) & 1u) : 0u;
}

#include "nv2a_tables.glsl"   // (CTAB: the table's accessor)

// A colour format's record (formats 0x00..0x41; [66]: every other code),
// everything nv_tex_setup() derives from the format code alone.  A word per
// channel (R, G, B, A): [4:0] the channel's field shift in the raw texel
// word, [8:5] rsh, [16:9] mask, [25:17] mul, [26] fill, for nv_texel_bytes():
// the field expanded to 8 bits by bit replication as ((field * mul) >> rsh),
// or 255 with fill.  An n-bit field times 2^n + 1 is the field twice, 2n
// bits, whose top 8 are the replication (n = 4, 5, 6, 8: rsh = 2n - 8); a
// 1-bit field times 255.  Word 0 also: [27] DXT, [28] linear (nv_fmt_dxt(),
// nv_fmt_linear()), [31:29] bytes per texel (1, 2 or 4).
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
uvec4 nv_fmt_record(uint i) { return CTAB4(NV_FMT_RECORD, CT_FMT_RECORD, i); }   // (nv2a_tables.glsl)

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

// The fields of the format code alone (the others 0 / false).
NvTex nv_tex_format(uint cf) {
    NvTex t;
    t.cf = cf;
    // The format's record: its texel size, classes and channel fields.
    uvec4 r = nv_fmt_record(t.cf < 66u ? t.cf : 66u);
    t.bpp = r.x >> 29;
    t.lin = (r.x & 0x10000000u) != 0u;
    t.dxt = (r.x & 0x08000000u) != 0u;
    t.ch_sh = r & 31u;
    t.ch_rsh = (r >> 5u) & 15u;
    t.ch_mask = (r >> 9u) & 255u;
    t.ch_mul = (r >> 17u) & 511u;
    t.ch_fill = uvec4(((r >> 26u) & 1u) * 255u);
    t.base = 0u; t.levels = 0u; t.dims = 0u; t.pitch = 0u; t.palette = 0u;
    t.sx = 0u; t.sy = 0u; t.sz = 0u;
    t.cube = false; t.border = false;
    return t;
}
NvTex nv_tex_setup(uint fmt, uint offset, uint ctl1, uint palette, uint rect) {
    NvTex t = nv_tex_format(NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_COLOR));
    t.base = offset;
    t.dims = NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_DIMENSIONALITY);
    t.cube = NV_TEST(fmt, NV097_SET_TEXTURE_FORMAT_CUBEMAP_ENABLE);
    uint levels = NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_MIPMAP_LEVELS);
    t.levels = t.lin ? 1u : levels > 1u ? levels : 1u;
    t.pitch = NV_GET(ctl1, NV097_SET_TEXTURE_CONTROL1_IMAGE_PITCH);
    t.palette = palette & ~63u;
    // (Cube maps too: each face is stored bordered, its image at texel
    // offset 4; golden: Texture_border Cube_BorderTex_SZ_*.)
    t.border = (fmt & NV_PLACE(NV097_SET_TEXTURE_FORMAT_BORDER_SOURCE)) == 0u && !t.lin;
    if (t.lin) {
        uint w = NV_GET(rect, NV097_SET_TEXTURE_IMAGE_RECT_WIDTH), h = NV_GET(rect, NV097_SET_TEXTURE_IMAGE_RECT_HEIGHT);
        t.sx = w > 1u ? w : 1u;
        t.sy = h > 1u ? h : 1u;
        t.sz = 1u;
    } else {
        t.sx = 1u << NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_U);
        t.sy = 1u << NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_V);
        t.sz = t.dims == 3u ? 1u << NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_P) : 1u;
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

// ===================== Per-draw texture records ============================
// What the draw fragment shader needs of a stage's texture per fragment,
// worked out once per draw by the parser (pushbuf_parse.glsl emit_draw(),
// for the stages whose shader stage mode is not NONE) instead of per
// fragment by nv_tex_setup() and the level loops of nv_level_base():
//   [0] cf [7:0], levels [11:8], dims [15:12], cube [16], border [17],
//       nv_fmt_wide16 [18], nv_fmt_no_alpha [19], nv_fmt_depth [21:20],
//       nv_fmt_depth_float [22]
//   [1] sx [15:0], sy [31:16]      (level 0 size; each at most 0x8000 /
//   [2] sz [15:0], pitch [31:16]    0xFFFF for a linear texture's rectangle)
//   [3] palette
//   [4] a cube face's stride: its mipmap chain's bytes, 128-byte aligned
//   [5 + l] the address of level l of face 0 (levels entries, at most 15;
//       the entries after them are not written)
// nv_texrec_tex() gives back nv_tex_setup()'s NvTex, and [5 + l] + face *
// [4] is nv_level_base() (test_nv2a_texdecode).
// (The record's size and word indices by name: TEXREC_DWORDS, TEXREC_STRIDE,
// TEXREC_LEVEL in nv2a_common.glsl.)
struct NvTexRec { uint w[20]; };
NvTexRec nv_texrec(NvTex t) {
    NvTexRec r;
    for (uint i = 0u; i < 20u; i++) r.w[i] = 0u;
    r.w[0] = t.cf | (t.levels << 8) | (t.dims << 12) | (t.cube ? 0x10000u : 0u) | (t.border ? 0x20000u : 0u) |
             (nv_fmt_wide16(t.cf) ? 0x40000u : 0u) | (nv_fmt_no_alpha(t.cf) ? 0x80000u : 0u) |
             (nv_fmt_depth(t.cf) << 20) | (nv_fmt_depth_float(t.cf) ? 0x400000u : 0u);
    r.w[1] = t.sx | (t.sy << 16);
    r.w[2] = t.sz | (t.pitch << 16);
    r.w[3] = t.palette;
    uint off = 0u;
    for (uint l = 0u; l < t.levels; l++) {
        r.w[5u + l] = t.base + off;
        off += nv_level_bytes(t, l);
    }
    r.w[4] = (off + 127u) & ~127u;
    return r;
}
// The NvTex of a record's words [0..3] and [5] (level 0's address).
NvTex nv_texrec_tex(uint w0, uint w1, uint w2, uint w3, uint base) {
    NvTex t = nv_tex_format(w0 & 0xFFu);
    t.base = base;
    t.levels = (w0 >> 8) & 0xFu;
    t.dims = (w0 >> 12) & 0xFu;
    t.cube = (w0 & 0x10000u) != 0u;
    t.border = (w0 & 0x20000u) != 0u;
    t.sx = w1 & 0xFFFFu;
    t.sy = w1 >> 16;
    t.sz = w2 & 0xFFFFu;
    t.pitch = w2 >> 16;
    t.palette = w3;
    return t;
}
