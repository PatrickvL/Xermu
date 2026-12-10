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
