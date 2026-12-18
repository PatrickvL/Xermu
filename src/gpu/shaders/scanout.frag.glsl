// ---------------------------------------------------------------------------
// scanout.frag.glsl — framebuffer scanout.
//
// Reads the latched framebuffer (Nv2aVkRenderer::latch_display: copied
// from PCRTC_START in guest RAM) in the display mode latched with it, with exact 8-bit expansion of 16-bit pixels, into
// the viewport the host's presentation gives (present_params.hpp
// present_rect()), less the overscan crop, with its scaling filter:
// nearest (Integer, and Raw: 1:1 with a viewport of the display size),
// sharp bilinear (nearest inside a source pixel, blended over the output
// pixel at its edges) or smooth (bilinear).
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

layout(push_constant) uniform PushConstants {
    uint filter_mode;   // 0 nearest, 1 sharp bilinear, 2 smooth
    uint crop_bits;     // float: fraction cropped from each edge (overscan)
    uint slot_base;     // byte offset of the latched display slot
    uint pc_pad1;
};

// Binding 1 (`ram` here) is the display buffer: per slot, a header and the
// copies of the framebuffer and the overlay image (addresses in the header
// are byte offsets in the buffer).
CONST uint DISPLAY_HDR_START   = 0u;    // framebuffer
CONST uint DISPLAY_HDR_WIDTH   = 1u;
CONST uint DISPLAY_HDR_HEIGHT  = 2u;
CONST uint DISPLAY_HDR_PITCH   = 3u;
CONST uint DISPLAY_HDR_BPP     = 4u;
CONST uint DISPLAY_HDR_FORMAT  = 5u;    // 0 X8R8G8B8, 1 R5G6B5, 2 X1R5G5B5
CONST uint DISPLAY_HDR_OVERLAY = 6u;    // [12] as Nv2aVkRenderer::set_overlay; [1] the image
CONST uint DISPLAY_HDR_GAMMA_ENABLE = 18u;
CONST uint DISPLAY_HDR_GAMMA   = 19u;   // [256] 0x00RRGGBB
CONST uint DISPLAY_HDR_LINE_SHIFT = 275u;   // 1: a field buffer, line y shows buffer line y / 2
uint hdr(uint i) { return ram.d[(slot_base >> 2) + i]; }
uint display_read32(uint addr) { return ram.d[addr >> 2]; }
uint display_read16(uint addr) { return (ram.d[addr >> 2] >> ((addr & 2u) * 8u)) & 0xFFFFu; }

// Overlay texel (x, y) as R8G8B8: 4:2:2 YCbCr, BT.601 studio range (the
// integer conversion of xemu's convert_yuy2_to_rgb).  A dword holds two
// pixels: YUY2 bytes Y0 Cb Y1 Cr, UYVY bytes Cb Y0 Cr Y1.
ivec3 overlay_texel(uint base, uint pitch, bool yuy2, uint x, uint y) {
    uint d = display_read32(base + y * pitch + (x & ~1u) * 2u);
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
    if (hdr(DISPLAY_HDR_GAMMA_ENABLE) == 0u) return c;
    return uvec3((hdr(DISPLAY_HDR_GAMMA + c.r) >> 16) & 0xFFu, (hdr(DISPLAY_HDR_GAMMA + c.g) >> 8) & 0xFFu,
                 hdr(DISPLAY_HDR_GAMMA + c.b) & 0xFFu);
}

// The framebuffer colour `c` through the DAC palette, or the overlay where
// it shows (the colour key compares the framebuffer's own value).
uvec3 composite_overlay(uint px, uint py, uvec3 c) {
    uint flags = hdr(DISPLAY_HDR_OVERLAY);
    uvec3 fb = dac_palette(c);
    if ((flags & 1u) == 0u) return fb;
    uint pos = hdr(DISPLAY_HDR_OVERLAY + 5u), size = hdr(DISPLAY_HDR_OVERLAY + 6u);
    uvec2 out_pos = uvec2(pos & 0xFFFFu, pos >> 16), out_size = uvec2(size & 0xFFFFu, size >> 16);
    if (px < out_pos.x || py < out_pos.y || px >= out_pos.x + out_size.x || py >= out_pos.y + out_size.y)
        return fb;
    if ((flags & 2u) != 0u) {
        uint key = hdr(DISPLAY_HDR_OVERLAY + 9u);
        if (c != uvec3((key >> 16) & 0xFFu, (key >> 8) & 0xFFu, key & 0xFFu)) return fb;
    }
    uint base = hdr(DISPLAY_HDR_OVERLAY + 1u), pitch = hdr(DISPLAY_HDR_OVERLAY + 2u);
    uint in_size = hdr(DISPLAY_HDR_OVERLAY + 3u), point_in = hdr(DISPLAY_HDR_OVERLAY + 4u);
    vec2 scale = vec2(overlay_scale(hdr(DISPLAY_HDR_OVERLAY + 7u), out_size.x),
                      overlay_scale(hdr(DISPLAY_HDR_OVERLAY + 8u), out_size.y));
    // An input larger than the output is cut to it (not scaled).
    vec2 in_dim = min(vec2(in_size & 0xFFFFu, in_size >> 16), floor(vec2(out_size) * scale + 0.5));
    if (in_dim.x < 1.0 || in_dim.y < 1.0 || pitch == 0u) return fb;
    vec2 in_pos = vec2(float(NV_GET(point_in, NV_PVIDEO_POINT_IN_S)) / 16.0, float(NV_GET(point_in, NV_PVIDEO_POINT_IN_T)) / 8.0);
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

struct Display { uint start, width, height, pitch, bpp; };

// Frame buffer pixel (px, py) after the DAC palette and the overlay.
uvec3 display_pixel(Display d, uint px, uint py) {
    uint addr = d.start + (py >> hdr(DISPLAY_HDR_LINE_SHIFT)) * d.pitch + px * d.bpp;
    uvec3 c;
    if (d.bpp == 4u) {                     // X8R8G8B8
        uint v = display_read32(addr);
        c = uvec3((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu);
    } else if (d.bpp == 2u && hdr(DISPLAY_HDR_FORMAT) == 2u) {  // X1R5G5B5
        uint v = display_read16(addr);
        c = uvec3(expand5((v >> 10) & 0x1Fu), expand5((v >> 5) & 0x1Fu), expand5(v & 0x1Fu));
    } else if (d.bpp == 2u) {              // R5G6B5
        uint v = display_read16(addr);
        c = uvec3(expand5(v >> 11), expand6((v >> 5) & 0x3Fu), expand5(v & 0x1Fu));
    } else {
        return uvec3(255u, 0u, 255u);      // unsupported mode: magenta
    }
    return composite_overlay(px, py, c);
}

// Bilinear between the pixel centres around `p` (pixel units, centres at
// integers), edges clamped.
vec3 display_bilinear(Display d, vec2 p) {
    vec2 i0 = floor(p), f = p - i0;
    vec2 last = vec2(float(d.width - 1u), float(d.height - 1u));
    uvec2 lo = uvec2(clamp(i0, vec2(0.0), last)), hi = uvec2(clamp(i0 + 1.0, vec2(0.0), last));
    vec3 t00 = vec3(display_pixel(d, lo.x, lo.y)), t10 = vec3(display_pixel(d, hi.x, lo.y));
    vec3 t01 = vec3(display_pixel(d, lo.x, hi.y)), t11 = vec3(display_pixel(d, hi.x, hi.y));
    return mix(mix(t00, t10, f.x), mix(t01, t11, f.x), f.y);
}

void main() {
    Display d;
    d.start  = hdr(DISPLAY_HDR_START);    // (the defaults are latch_display's)
    d.width  = hdr(DISPLAY_HDR_WIDTH);
    d.height = hdr(DISPLAY_HDR_HEIGHT);
    d.pitch  = hdr(DISPLAY_HDR_PITCH);
    d.bpp    = hdr(DISPLAY_HDR_BPP);

    float crop = uintBitsToFloat(crop_bits);
    vec2 size = vec2(float(d.width), float(d.height));
    vec2 t = (crop + v_uv * (1.0 - 2.0 * crop)) * size;   // source pixel units
    vec3 c;
    if (filter_mode == 0u) {
        uvec2 p = min(uvec2(t), uvec2(d.width - 1u, d.height - 1u));
        c = vec3(display_pixel(d, p.x, p.y));
    } else if (filter_mode == 1u) {
        // Output pixels per source pixel; the blend spans one output pixel.
        vec2 s = max(1.0 / max(fwidth(t), vec2(1e-6)), vec2(1.0));
        vec2 i = floor(t);
        vec2 sharp = i + 0.5 + clamp((t - i - 0.5) * s, -0.5, 0.5);
        c = round(display_bilinear(d, sharp - 0.5));
    } else {
        c = round(display_bilinear(d, t - 0.5));
    }
    o_color = vec4(c / 255.0, 1.0);
}
