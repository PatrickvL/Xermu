// ---------------------------------------------------------------------------
// scanout.frag.glsl — framebuffer scanout.
//
// Reads the framebuffer at PCRTC_START from guest RAM in the display mode
// the CPU side reports, nearest-pixel: with a viewport of the display size
// the output is 1:1, with exact 8-bit expansion of 16-bit pixels.
//
// The PVIDEO video overlay (YUY2 / UYVY in guest RAM, scaled into its
// output rectangle) is composited over the framebuffer, where the
// framebuffer pixel has the colour key when keying is on.
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#include "nv2a_common.glsl"

layout(location = 0) in  vec2 v_uv;
layout(location = 0) out vec4 o_color;

// Overlay texel (x, y) as R8G8B8: 4:2:2 YCbCr, BT.601 studio range (the
// integer conversion of xemu's convert_yuy2_to_rgb).  A dword holds two
// pixels: YUY2 bytes Y0 Cb Y1 Cr, UYVY bytes Cb Y0 Cr Y1.
ivec3 overlay_texel(uint base, uint pitch, bool yuy2, uint x, uint y) {
    uint d = ram_read32(base + y * pitch + (x & ~1u) * 2u);
    uvec4 b = uvec4(d & 0xFFu, (d >> 8) & 0xFFu, (d >> 16) & 0xFFu, d >> 24);
    uint luma = yuy2 ? ((x & 1u) != 0u ? b.z : b.x) : ((x & 1u) != 0u ? b.w : b.y);
    int c = int(luma) - 16;
    int u = int(yuy2 ? b.y : b.x) - 128;
    int v = int(yuy2 ? b.w : b.z) - 128;
    return clamp(ivec3((298 * c + 409 * v + 128) >> 8,
                       (298 * c - 100 * u - 208 * v + 128) >> 8,
                       (298 * c + 516 * u + 128) >> 8), 0, 255);
}

// Input step per output pixel from DS_DX / DT_DY (1 << 20 = 1:1), as xemu.
float overlay_scale(uint din_dout, uint out_size) {
    if (din_dout == 0x100000u || out_size == 0u) return 1.0;
    float in_last = floor(float(din_dout) * float(out_size - 1u) / 1048576.0 + 0.5);
    return (in_last + 1.0) / float(out_size);
}

// The overlay over framebuffer pixel (px, py) of colour `c`.
// The DAC palette (gamma ramp): each channel indexes its own column.
uvec3 dac_palette(uvec3 c) {
    if (gpu.data[CTL_GAMMA_ENABLE] == 0u) return c;
    return uvec3((gpu.data[CTL_GAMMA + c.r] >> 16) & 0xFFu, (gpu.data[CTL_GAMMA + c.g] >> 8) & 0xFFu,
                 gpu.data[CTL_GAMMA + c.b] & 0xFFu);
}

// The framebuffer colour `c` through the DAC palette, or the overlay where
// it shows (the colour key compares the framebuffer's own value).
uvec3 composite_overlay(uint px, uint py, uvec3 c) {
    uint flags = gpu.data[CTL_OVERLAY];
    uvec3 fb = dac_palette(c);
    if ((flags & 1u) == 0u) return fb;
    uint pos = gpu.data[CTL_OVERLAY + 5u], size = gpu.data[CTL_OVERLAY + 6u];
    uvec2 out_pos = uvec2(pos & 0xFFFFu, pos >> 16), out_size = uvec2(size & 0xFFFFu, size >> 16);
    if (px < out_pos.x || py < out_pos.y || px >= out_pos.x + out_size.x || py >= out_pos.y + out_size.y)
        return fb;
    if ((flags & 2u) != 0u) {
        uint key = gpu.data[CTL_OVERLAY + 9u];
        if (c != uvec3((key >> 16) & 0xFFu, (key >> 8) & 0xFFu, key & 0xFFu)) return fb;
    }
    uint base = gpu.data[CTL_OVERLAY + 1u], pitch = gpu.data[CTL_OVERLAY + 2u];
    uint in_size = gpu.data[CTL_OVERLAY + 3u], point_in = gpu.data[CTL_OVERLAY + 4u];
    vec2 scale = vec2(overlay_scale(gpu.data[CTL_OVERLAY + 7u], out_size.x),
                      overlay_scale(gpu.data[CTL_OVERLAY + 8u], out_size.y));
    // An input larger than the output is cut to it (not scaled).
    vec2 in_dim = min(vec2(in_size & 0xFFFFu, in_size >> 16), floor(vec2(out_size) * scale + 0.5));
    if (in_dim.x < 1.0 || in_dim.y < 1.0 || pitch == 0u) return fb;
    vec2 in_pos = vec2(float(point_in & 0x7FFFu) / 16.0, float(point_in >> 17) / 8.0);
    // Bilinear between the input pixel centres.
    vec2 src = in_pos + (vec2(px, py) + 0.5 - vec2(out_pos)) * scale - 0.5;
    vec2 i0 = floor(src), f = src - i0;
    uvec2 lo = uvec2(clamp(i0, vec2(0.0), in_dim - 1.0));
    uvec2 hi = uvec2(clamp(i0 + 1.0, vec2(0.0), in_dim - 1.0));
    bool yuy2 = (flags & 4u) != 0u;
    vec3 t00 = vec3(overlay_texel(base, pitch, yuy2, lo.x, lo.y));
    vec3 t10 = vec3(overlay_texel(base, pitch, yuy2, hi.x, lo.y));
    vec3 t01 = vec3(overlay_texel(base, pitch, yuy2, lo.x, hi.y));
    vec3 t11 = vec3(overlay_texel(base, pitch, yuy2, hi.x, hi.y));
    return uvec3(round(mix(mix(t00, t10, f.x), mix(t01, t11, f.x), f.y)));
}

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
    c = composite_overlay(px, py, c);
    o_color = vec4(vec3(c) / 255.0, 1.0);
}
