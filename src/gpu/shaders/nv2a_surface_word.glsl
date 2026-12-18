// ---------------------------------------------------------------------------
// nv2a_surface_word.glsl — a colour surface pixel's RAM bits ↔ the render
// target's 8-bit RGBA (the surface format conversion of surface.comp.glsl:
// its load decodes, its store encodes).  The texture decode rebuilds a
// resident surface's RAM words with the encoding (texdecode.comp.glsl).
// R5G6B5, A8R8G8B8, B8 and G8B8 round-trip (encode(decode(v)) == v); the
// X formats lose their X bits and the A7 formats quantise.  Needs
// expand5 / expand6 and nv_a7_load / nv_a7_store (nv2a_common.glsl,
// nv2a_surface_a7.glsl).  Compiles as C++ (test_nv2a_surface_word).
// ---------------------------------------------------------------------------

// Pixel bits v (bpp bytes) of colour format fmt as the target holds them.
uvec4 surface_color_decode(uint v, uint fmt, uint bpp) {
    if (bpp == 1u) return uvec4(0u, 0u, v & 0xFFu, 255u);                       // B8
    if (bpp == 2u) {
        if (fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_G8B8) return uvec4(0u, (v >> 8) & 0xFFu, v & 0xFFu, 255u);
        if (fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_R5G6B5)
            return uvec4(expand5((v >> 11) & 0x1Fu), expand6((v >> 5) & 0x3Fu), expand5(v & 0x1Fu), 255u);
        return uvec4(expand5((v >> 10) & 0x1Fu), expand5((v >> 5) & 0x1Fu), expand5(v & 0x1Fu), 255u);
    }
    uint a = v >> 24;
    if (fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_X8R8G8B8_Z8R8G8B8 ||
        fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_X8R8G8B8_O8R8G8B8) a = 255u;      // X8: reads as one
    else if (fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_X1A7R8G8B8_Z1A7R8G8B8 ||
             fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_X1A7R8G8B8_O1A7R8G8B8) a = nv_a7_load(a);
    return uvec4((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, a);
}

// The pixel bits the store writes for target colour c (RGBA in x-w, 0-255).
uint surface_color_encode(uvec4 c, uint fmt, uint bpp) {
    if (bpp == 1u) return c.z;                                                  // B8: blue
    if (bpp == 2u) {
        if (fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_G8B8) return (c.y << 8) | c.z;   // green high, blue low
        if (fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_R5G6B5) return ((c.x >> 3) << 11) | ((c.y >> 2) << 5) | (c.z >> 3);
        uint x = fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_X1R5G5B5_O1R5G5B5 ? 1u : 0u;
        return (x << 15) | ((c.x >> 3) << 10) | ((c.y >> 3) << 5) | (c.z >> 3);
    }
    uint a = c.w;
    if (fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_X8R8G8B8_Z8R8G8B8) a = 0u;          // X8 written as zero
    else if (fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_X8R8G8B8_O8R8G8B8) a = 255u;   // X8 written as one
    else if (fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_X1A7R8G8B8_Z1A7R8G8B8) a = nv_a7_store(c.w);
    else if (fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_X1A7R8G8B8_O1A7R8G8B8) a = 0x80u | nv_a7_store(c.w);
    return (a << 24) | (c.x << 16) | (c.y << 8) | c.z;
}

// Whether every pixel value of format fmt round-trips (a resident target
// then rebuilds its RAM exactly).
bool surface_color_exact(uint fmt) {
    return fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_R5G6B5 || fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_A8R8G8B8 ||
           fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_B8 || fmt == NV097_SET_SURFACE_FORMAT_COLOR_LE_G8B8;
}
