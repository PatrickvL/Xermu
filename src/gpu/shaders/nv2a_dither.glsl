// ---------------------------------------------------------------------------
// nv2a_dither.glsl — SET_DITHER_ENABLE on the 16-bit colour surfaces: which
// pixels store one more than the truncated field.  One source: the draw
// fragment shader and, as C++, test_nv2a_dither.
//
// Hardware (nxdk_pgraph_tests Surface_format Dither_* goldens): a field that
// drops n of 8 fraction steps (the 3 bits below a 5-bit field, or the 2 bits
// below R5G6B5's 6-bit green, as 2n) is incremented on exactly n/8 of each
// 4 × 4 tile's pixels, never past the field's maximum.  The patterns repeat
// every 16 pixels in x and y, anchored to the surface origin (Dither_Anchor),
// depend only on the dropped bits (Dither_Opaque_Ranges: greys 0x00-0x07
// and 0x80-0x87 store the same pattern) and are not nested from one level to
// the next.  Red and blue share a pattern; green, also X1R5G5B5's 5-bit
// green, has its own.  The table is those goldens' masks.
// ---------------------------------------------------------------------------

#include "nv2a_tables.glsl"   // (CTAB: the table's accessor)

// [set (0 red / blue, 1 green)][n - 1][row pair]: rows 2k (bits 15:0) and
// 2k + 1 (bits 31:16), bit x = pixel column x.
CONST_ARRAY(uint, NV_DITHER_MASK, 112)
    0x14410000u, 0x41140000u, 0x14110000u, 0x41440000u, 0x44110000u, 0x11440000u, 0x44440000u, 0x11110000u,   // red / blue, 1/8
    0x0550A00Au, 0x0550A00Au, 0x0500A0AAu, 0x0500A0AAu, 0x550000AAu, 0x550000AAu, 0x55550000u, 0x55550000u,   // red / blue, 2/8
    0x55552882u, 0x55558228u, 0x55552822u, 0x55558288u, 0x55558822u, 0x55552288u, 0x55558888u, 0x55552222u,   // red / blue, 3/8
    0x5555AAAAu, 0x5555AAAAu, 0x5555AAAAu, 0x5555AAAAu, 0x5555AAAAu, 0x5555AAAAu, 0x5555AAAAu, 0x5555AAAAu,   // red / blue, 4/8
    0x7DD7AAAAu, 0xD77DAAAAu, 0x7D77AAAAu, 0xD7DDAAAAu, 0xDD77AAAAu, 0x77DDAAAAu, 0xDDDDAAAAu, 0x7777AAAAu,   // red / blue, 5/8
    0x5FF5FAAFu, 0x5FF5FAAFu, 0x5F55FAFFu, 0x5F55FAFFu, 0xFF55AAFFu, 0xFF55AAFFu, 0xFFFFAAAAu, 0xFFFFAAAAu,   // red / blue, 6/8
    0xFFFFBEEBu, 0xFFFFEBBEu, 0xFFFFBEBBu, 0xFFFFEBEEu, 0xFFFFEEBBu, 0xFFFFBBEEu, 0xFFFFEEEEu, 0xFFFFBBBBu,   // red / blue, 7/8
    0x41140000u, 0x14410000u, 0x41440000u, 0x14110000u, 0x11440000u, 0x44110000u, 0x11110000u, 0x44440000u,   // green, 1/8
    0x50050AA0u, 0x50050AA0u, 0x50550A00u, 0x50550A00u, 0x0055AA00u, 0x0055AA00u, 0x0000AAAAu, 0x0000AAAAu,   // green, 2/8
    0x55558228u, 0x55552882u, 0x55558288u, 0x55552822u, 0x55552288u, 0x55558822u, 0x55552222u, 0x55558888u,   // green, 3/8
    0x5555AAAAu, 0x5555AAAAu, 0x5555AAAAu, 0x5555AAAAu, 0x5555AAAAu, 0x5555AAAAu, 0x5555AAAAu, 0x5555AAAAu,   // green, 4/8
    0xD77DAAAAu, 0x7DD7AAAAu, 0xD7DDAAAAu, 0x7D77AAAAu, 0x77DDAAAAu, 0xDD77AAAAu, 0x7777AAAAu, 0xDDDDAAAAu,   // green, 5/8
    0xF55FAFFAu, 0xF55FAFFAu, 0xF5FFAFAAu, 0xF5FFAFAAu, 0x55FFFFAAu, 0x55FFFFAAu, 0x5555FFFFu, 0x5555FFFFu,   // green, 6/8
    0xFFFFEBBEu, 0xFFFFBEEBu, 0xFFFFEBEEu, 0xFFFFBEBBu, 0xFFFFBBEEu, 0xFFFFEEBBu, 0xFFFFBBBBu, 0xFFFFEEEEu    // green, 7/8
CONST_ARRAY_END;
uint nv_dither_mask(uint i) { return CTAB(NV_DITHER_MASK, CT_DITHER_MASK, i); }   // (nv2a_tables.glsl)

// Whether surface pixel (x, y) stores one more than the truncated field,
// for n eighths dropped (0..7) in pattern set `set`.
bool nv_dither_inc(uint set, uint n, uint x, uint y) {
    if (n == 0u) return false;
    uint w = nv_dither_mask((set * 7u + n - 1u) * 8u + ((y >> 1) & 7u));
    return ((w >> (((y & 1u) << 4) + (x & 15u))) & 1u) != 0u;
}

// An 8-bit channel value stored in a field of `bits` (5 or 6) bits, dithered
// at surface pixel (x, y).
uint nv_dither_field(uint c8, uint bits, uint set, uint x, uint y) {
    uint sh = 8u - bits;
    uint f = c8 >> sh;
    uint n = (c8 & ((1u << sh) - 1u)) << (3u - sh);   // in eighths
    return min(f + (nv_dither_inc(set, n, x, y) ? 1u : 0u), (1u << bits) - 1u);
}

// A dithered blend's field (SET_DITHER_ENABLE with blending on).  The
// blender takes the source plus a dither offset of (k + 1/2) / 8 field
// steps, k = 0..7; lo and hi are the blend results (8-bit scale) for the
// source as is and one field step up, so offset k gives lo + (hi - lo) ·
// (k + 1/2) / 8.  The field is the lowest of those 8 results' fields, plus
// one on as many eighths of the pattern as results carry past it.  A blend
// that reads the destination takes the pattern at x ^ 1 (Surface_format
// Dither_Blend_Model / Dither_Anchor / Dither_R5G6B5_On: the blended
// blocks' masks are the opaque ones with each pixel pair swapped; the
// ONE / ZERO row's are not).
uint nv_dither_blend_field(float lo, float hi, float fstep, uint bits, uint set, uint x, uint y) {
    float m = floor(min(lo + (hi - lo) * 0.0625f, lo + (hi - lo) * 0.9375f) / fstep);
    uint n = 0u;
    for (uint k = 0u; k < 8u; k++)
        n += floor((lo + (hi - lo) * (float(k) + 0.5f) / 8.0f) / fstep) > m ? 1u : 0u;
    float v = m + (nv_dither_inc(set, n, x, y) ? 1.0f : 0.0f);
    return uint(clamp(v, 0.0f, float((1u << bits) - 1u)));
}
