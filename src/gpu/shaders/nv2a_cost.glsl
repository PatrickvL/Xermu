// ---------------------------------------------------------------------------
// nv2a_cost.glsl — modelled GPU time of a draw or a clear (XERMU_GPU_MODEL=
// cost, pushbuf_parse.glsl cost_add).  One source: the parser and, as C++,
// test_nv2a_cost.  Integer only, so the model gives the same time on every
// host.  Costs per pixel are in 1/1024 ns (q10).
//
// Fitted to XODK's console measurements (sdk/PERFORMANCE.md, 1.6 console):
//   - gl_color_tiles, 1280 x 720, eight full-screen passes of one 256 x 256
//     trilinear texture: 32-bit blended 29.4 ms untiled, 20.6 tiled; layered
//     (depth tested, opaque) 30.5-33.7 untiled, 22.2-25.6 tiled; 16-bit
//     blended 17.8 / 17.1, layered 17.1 / 16.1.  Per pixel and pass: 3.99,
//     2.79, ~4.35, ~3.24, 2.41, 2.32, 2.32, 2.18 ns.
//   - "+~1 ms per extra texture unit" on a 720p blended full-screen pass:
//     +1.09 ns a pixel from the first unit to the second.
//   - gl_depth_culling, 640 x 480, 32-bit tiled colour and depth, sixteen
//     opaque layers of four such textures: 75 ms back to front, 5 ms for
//     one layer with its clear: 4.67 ms (15.19 ns a pixel) a layer, 0.33 ms
//     (1.07 ns a pixel) the colour and depth clear.
// The split of a pass between texturing and the ROP is not measured: one
// trilinear unit is taken as 1.5 ns a pixel, the rest of each pass is the
// ROP's; three units lie halfway between two and four (not measured).
// Not modelled (0 until measured on a console): per-draw set-up, the
// vertex program's length, texture formats and sizes, tile and Z-cull
// effects beyond the counts; depth-test rejection only where the renderer
// counts the pixels (GPU_COST_COUNTS, Nv2aVkRenderer::cost_price: a pixel
// failing the depth test is neither textured nor written).
// ---------------------------------------------------------------------------

// A vertex: the NV2A's two vertex units at 233 MHz, four clocks a vertex.
// Assumed, not measured: a vertex-throughput test in the low-level NV2A
// test repo is to measure it on a console.
CONST uint NV_COST_VERTEX_Q10 = 8790u;   // 8.58 ns

// The ROP's part of a pixel: colour 16- or 32-bit, in a tile region or not,
// blended (colour read and written, no depth test in the fit) or opaque
// (colour written, depth read and written).
uint nv_cost_rop_q10(bool bpp16, bool tiled, bool blend) {
    if (bpp16) return blend ? (tiled ? 840u : 932u) : (tiled ? 696u : 840u);    // 0.82 / 0.91, 0.68 / 0.82 ns
    return blend ? (tiled ? 1321u : 2550u) : (tiled ? 1782u : 2918u);           // 1.29 / 2.49, 1.74 / 2.85 ns
}

// Texturing, by the units the draw samples.
uint nv_cost_tex_q10(uint units) {
    return units == 0u ? 0u : units == 1u ? 1536u : units == 2u ? 2652u : units == 3u ? 8213u : 13773u;   // 0, 1.5, 2.59, 8.02, 13.45 ns
}

// `pixels` at `q10` a pixel, in whole nanoseconds (below 2^32 up to 256 ns
// a pixel over the largest surface clip, 4096 x 4096).
uint nv_cost_ns(uint pixels, uint q10) {
    uint hi, lo;
    umulExtended(pixels, q10, hi, lo);
    return (hi << 22) | (lo >> 10);
}

// A draw of `vertices` stream vertices covering `pixels`.
uint nv_cost_draw_ns(uint vertices, uint pixels, uint units, bool bpp16, bool tiled, bool blend) {
    return nv_cost_ns(vertices, NV_COST_VERTEX_Q10) +
           nv_cost_ns(pixels, nv_cost_rop_q10(bpp16, tiled, blend) + nv_cost_tex_q10(units));
}

// A clear of `pixels`: colour and depth together 1.07 ns a pixel (the fit
// above), each alone half of it (not measured).
uint nv_cost_clear_ns(uint pixels, bool color, bool zeta) {
    return nv_cost_ns(pixels, (color ? 548u : 0u) + (zeta ? 548u : 0u));
}

// The pixels a draw covers, first estimate (GPU_COST_ESTIMATE): the surface clip's `area` for
// two triangles or more (full-screen passes), half of it for one, none for
// points and lines (no geometry is known to the parser).
uint nv_cost_draw_pixels(uint area, uint triangles) {
    return triangles >= 2u ? area : triangles == 1u ? area / 2u : 0u;
}
