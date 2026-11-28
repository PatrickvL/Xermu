// ---------------------------------------------------------------------------
// scanout.frag.glsl — framebuffer scanout.
//
// Reads the framebuffer at PCRTC_START from guest RAM in the display mode
// the CPU side reports, nearest-pixel: with a viewport of the display size
// the output is 1:1, with exact 8-bit expansion of 16-bit pixels.
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#include "nv2a_common.glsl"

layout(location = 0) in  vec2 v_uv;
layout(location = 0) out vec4 o_color;

void main() {
    uint fb_start = gpu.data[CTL_PCRTC_START];
    uint width    = gpu.data[CTL_DISPLAY_WIDTH];
    uint height   = gpu.data[CTL_DISPLAY_HEIGHT];
    uint pitch    = gpu.data[CTL_DISPLAY_PITCH];
    uint bpp      = gpu.data[CTL_DISPLAY_BPP];
    if (width  == 0u) width  = 640u;
    if (height == 0u) height = 480u;
    if (bpp    == 0u) bpp    = 4u;
    if (pitch  == 0u) pitch  = width * bpp;

    uint px = min(uint(v_uv.x * float(width)),  width  - 1u);
    uint py = min(uint(v_uv.y * float(height)), height - 1u);
    uint addr = fb_start + py * pitch + px * bpp;

    uvec3 c;
    if (bpp == 4u) {                       // X8R8G8B8
        uint v = ram_read32(addr);
        c = uvec3((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu);
    } else if (bpp == 2u && gpu.data[CTL_DISPLAY_FORMAT] == 2u) {  // X1R5G5B5
        uint v = ram_read16(addr);
        c = uvec3(expand5((v >> 10) & 0x1Fu), expand5((v >> 5) & 0x1Fu), expand5(v & 0x1Fu));
    } else if (bpp == 2u) {                // R5G6B5
        uint v = ram_read16(addr);
        c = uvec3(expand5(v >> 11), expand6((v >> 5) & 0x3Fu), expand5(v & 0x1Fu));
    } else {
        c = uvec3(255u, 0u, 255u);         // unsupported mode: magenta
    }
    o_color = vec4(vec3(c) / 255.0, 1.0);
}
