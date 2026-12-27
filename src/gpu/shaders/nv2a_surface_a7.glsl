// ---------------------------------------------------------------------------
// nv2a_surface_a7.glsl — the alpha of the X1A7R8G8B8 colour surfaces
// (SET_SURFACE_FORMAT colour 6 / 7): 7 bits in RAM, bit 31 the X bit.  The
// render target keeps 8-bit RGBA; these keep its alpha on the values the
// surface can hold, so that a draw's blend reads the same destination
// alpha whether the previous draw's pixel went through RAM (a surface
// store and load, at a dispatch end) or not.  One source: the draw
// fragment shader, the surface passes and, as C++, test_nv2a_surface_a7.
// (nv_unorm8(): nv2a_convert.glsl, which every includer takes before this file.)
// ---------------------------------------------------------------------------

// Store: the top 7 bits of the 8-bit alpha (truncated).
uint nv_a7_store(uint a8) { return (a8 >> 1) & 0x7Fu; }

// Load: the 7-bit alpha expanded to 8 bits by bit replication.
uint nv_a7_load(uint a7) { return ((a7 & 0x7Fu) << 1) | ((a7 >> 6) & 1u); }

// The render target's alpha for an 8-bit alpha in [0, 1]: what a store and
// load of it give.
float nv_a7_quantize(float a) {
    uint a8 = uint(round(clamp(a, 0.0f, 1.0f) * 255.0f));
    return nv_unorm8(float(nv_a7_load(nv_a7_store(a8))));
}

// The drawn mark: a quantized alpha has bit 0 equal to bit 7, so bit 0
// is free to mark the pixels a draw wrote (bit 0 != bit 7).  The store
// writes exactly those pixels, which then get the X bit even where their
// colour is unchanged (Surface alpha LogicOp_XA_*: NOOP).  nv_a7_unmark
// gives the alpha the blender reads; both ignore the mark's state.
float nv_a7_mark(float a) {
    uint a8 = uint(round(a * 255.0f));
    return nv_unorm8(float((a8 & 0xFEu) | ((a8 >> 7) ^ 1u)));
}
float nv_a7_unmark(float a) {
    uint a8 = uint(round(a * 255.0f));
    return nv_unorm8(float((a8 & 0xFEu) | (a8 >> 7)));
}
bool nv_a7_marked(uint a8) { return ((a8 ^ (a8 >> 7)) & 1u) != 0u; }
