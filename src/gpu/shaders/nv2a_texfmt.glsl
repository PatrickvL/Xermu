// ---------------------------------------------------------------------------
// nv2a_texfmt.glsl — the texture format sets that both the texel decode
// (nv2a_texdecode.glsl) and the push buffer parser (pushbuf_parse.glsl:
// a texture's RAM extent) use.  One source, also compiled as C++ inside
// either includer.
// ---------------------------------------------------------------------------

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
// Y16 and YB16YA16 (0x32, 0x33, 0x35, 0x36): the 16-bit pairs.
bool nv_fmt_wide16(uint cf) { return cf - 0x32u < 5u && cf != 0x34u; }
// X1R5G5B5 and X8R8G8B8 (0x03, 0x07, 0x1C, 0x1E): no alpha in the texel.
bool nv_fmt_no_alpha(uint cf) { return cf < 32u && ((0x50000088u >> cf) & 1u) != 0u; }
// The float depth formats (0x2B, 0x2D, 0x2F, 0x31): the odd ones of 0x2B..0x31.
bool nv_fmt_depth_float(uint cf) { return cf - 0x2Bu < 7u && (cf & 1u) != 0u; }
// The four-byte colour formats the HILO dot mappings split into 16-bit
// pairs: A8R8G8B8 X8R8G8B8 (0x06 0x07 0x12 0x1E), A8B8G8R8 B8G8R8A8
// R8G8B8A8 (0x3A-0x3C, 0x3F-0x41).
bool nv_fmt_bytes4(uint cf) { return nv_fmt_in(cf, 0x400400C0u, 0x9C000000u, 0x00000003u); }
