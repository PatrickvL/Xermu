// ---------------------------------------------------------------------------
// nv2a_surface_a7.glsl — the alpha of the X1A7R8G8B8 colour surfaces
// (SET_SURFACE_FORMAT colour 6 / 7): 7 bits in RAM, bit 31 the X bit.  The
// render target keeps 8-bit RGBA; these keep its alpha on the values the
// surface can hold, so that a draw's blend reads the same destination
// alpha whether the previous draw's pixel went through RAM (a surface
// store and load, at a dispatch end) or not.  One source: the draw
// fragment shader, the surface passes and, as C++, test_nv2a_surface_a7.
// ---------------------------------------------------------------------------

// Store: the top 7 bits of the 8-bit alpha (truncated).
uint nv_a7_store(uint a8) { return (a8 >> 1) & 0x7Fu; }

// Load: the 7-bit alpha expanded to 8 bits by bit replication.
uint nv_a7_load(uint a7) { return ((a7 & 0x7Fu) << 1) | ((a7 >> 6) & 1u); }

// The render target's alpha for an 8-bit alpha in [0, 1]: what a store and
// load of it give.
float nv_a7_quantize(float a) {
    uint a8 = uint(round(clamp(a, 0.0f, 1.0f) * 255.0f));
    return float(nv_a7_load(nv_a7_store(a8))) / 255.0f;
}
