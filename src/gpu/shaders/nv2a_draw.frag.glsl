// ---------------------------------------------------------------------------
// nv2a_draw.frag.glsl — NV2A texture stages + register combiners
// (ubershader).
//
// Texels are fetched from guest RAM through texel() — the single texture
// decode point (formats, swizzling, DXT) — and filtered per the stage's
// filter state.  The combiner encodings follow xemu's psh.c: input byte =
// register [3:0], alpha [4], mapping [7:5]; output word = CD [3:0], AB [7:4],
// SUM [11:8], CD dot [12], AB dot [13], mux [14], scale/bias [17:15].
//
// Then the raster operations, in NV2A order: cull, alpha test, stencil and
// depth test against the zeta render target, blending and the colour mask
// into the colour render target.  Both are storage images updated inside an
// ordered pixel interlock (primitive order, as the hardware's ROP), so each
// draw of a batch carries its own state and the arithmetic is exact.
//
// Two builds of this file (the only shader with two): the full one above,
// and NV2A_PORTABLE for devices without VK_EXT_fragment_shader_interlock
// (its execution mode makes the module unloadable there).  The portable one
// guards the raster operations with a per-pixel spinlock (a lock bit per
// render-target pixel, image atomics) instead; the renderer then also puts
// a barrier between the draws, so only overlapping primitives of one draw
// are applied in an unspecified (but atomic) order.
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#ifndef NV2A_PORTABLE
#extension GL_ARB_fragment_shader_interlock : require
#endif
#include "nv2a_common.glsl"

#ifndef NV2A_PORTABLE
layout(pixel_interlock_ordered) in;
#else
// One lock bit per render-target pixel: bit x % 32 of word (x / 32, y).
layout(set = 0, binding = 4, r32ui) uniform coherent uimage2D lk;
// Spins before giving up on the lock (and applying the fragment unguarded)
// rather than hanging the GPU should a driver never schedule the holder.
const uint SPIN_LIMIT = 65536u;
#endif
// The state buffer, writable, for the occlusion query count only.
layout(set = 0, binding = 0) buffer StateBufferCounters { uint data[]; } gpu_rw;
layout(set = 0, binding = 2, rgba8) uniform coherent image2D rt;
layout(set = 0, binding = 3, r32ui) uniform coherent uimage2D zt;

layout(location = 0) in  vec4 v_color0;   // oD0 (diffuse)
layout(location = 1) in  vec4 v_color1;   // oD1 (specular)
layout(location = 2) in  vec4 v_tex0;
layout(location = 3) in  vec4 v_tex1;
layout(location = 4) in  vec4 v_tex2;
layout(location = 5) in  vec4 v_tex3;
layout(location = 6) in  vec4 v_fog;
layout(location = 7) flat in uint v_draw_idx;
layout(location = 8) in  vec4 v_bcolor0;  // oB0 (back diffuse)
layout(location = 9) in  vec4 v_bcolor1;  // oB1 (back specular)
layout(location = 10) in vec2 v_point;    // point sprite coordinate
layout(location = 11) noperspective in float v_zn;
layout(location = 12) flat in float v_wslope;   // w-buffer polygon offset slope (vertex shader)
layout(location = 11, component = 1) noperspective in float v_zlo;   // exact depth (vertex shader)
layout(location = 12, component = 1) flat in float v_zhi;
layout(location = 12, component = 2) flat in float v_zok;
layout(location = 13, component = 1) noperspective in vec2 v_lsmooth;   // smoothed lines (vertex shader)
layout(location = 13) noperspective in float v_rw;   // 1 / w, for TEXTURE_PERSPECTIVE_ENABLE off   // z in the clip range, 0..1 (unclamped)

layout(push_constant) uniform PushConstants {
    uint rt_width;
    uint rt_height;
    uint scale;
    uint depth_unclipped;   // no Vulkan clipping at the depth range (depthClamp)
};

uint g_draw;
const uint NV097_SET_POINT_SMOOTH_ENABLE = 0x031C;

// A8R8G8B8 → (r, g, b, a).
vec4 unpack_color(uint c) {
    return vec4((c >> 16) & 0xFFu, (c >> 8) & 0xFFu, c & 0xFFu, c >> 24) / 255.0;
}

// The largest float zeta values (see zeta_float_encode()).
const float ZETA_F16_MAX = 511.9375, ZETA_F24_MAX = 1.0e30;

// ===================== Texture decode ======================================
// NV097_SET_TEXTURE_FORMAT: [1:0] DMA context, [2] cube map, [7:4]
// dimensionality, [15:8] colour format, [19:16] mip levels, [23:20] log2 U,
// [27:24] log2 V.  Linear (LIN_*) formats take their size from IMAGE_RECT
// and their pitch from CONTROL1 [31:16], and are addressed in texels.

// Colour-format sets.  A set of colour formats is a 128-bit mask (word
// cf / 32, bit cf % 32; the formats run 0x00..0x41), built from FMT() bits:
// membership is then one shift and mask per sample instead of a chain of
// compares, which glslang and the drivers do not fold into a bit test.
#define FMT(cf) (uvec4(equal(uvec4((cf) >> 5), uvec4(0u, 1u, 2u, 3u))) << ((cf) & 31u))

bool in_fmt_set(uint cf, uvec4 set) {
    bool valid = cf < 128u;
    bool member = ((set[(cf >> 5) & 3u] >> (cf & 31u)) & 1u) != 0u;
    return valid && member;
}

const uvec4 FMTS_LINEAR =                                  // LU_IMAGE_* / LC_IMAGE_*
    FMT(0x10u) | FMT(0x11u) | FMT(0x12u) | FMT(0x13u) |   // A1R5G5B5 R5G6B5 A8R8G8B8 Y8
    FMT(0x14u) | FMT(0x15u) | FMT(0x16u) | FMT(0x17u) |   // (0x14-0x16) G8B8
    FMT(0x18u) | FMT(0x1Bu) | FMT(0x1Cu) | FMT(0x1Du) |   // (0x18) AY8 X1R5G5B5 A4R4G4B4
    FMT(0x1Eu) | FMT(0x1Fu) | FMT(0x20u) |                // X8R8G8B8 A8 A8Y8
    FMT(0x24u) | FMT(0x25u) |                             // CR8YB8CB8YA8 (YUY2) YB8CR8YA8CB8 (UYVY)
    FMT(0x2Eu) | FMT(0x2Fu) | FMT(0x30u) | FMT(0x31u) |   // DEPTH X8_Y24 / Y16 (FIXED, FLOAT)
    FMT(0x35u) | FMT(0x36u) | FMT(0x37u) |                // Y16 (0x36-0x37)
    FMT(0x3Fu) | FMT(0x40u) | FMT(0x41u);                 // A8B8G8R8 B8G8R8A8 R8G8B8A8

const uvec4 FMTS_1BPP =
    FMT(0x00u) | FMT(0x01u) | FMT(0x19u) | FMT(0x0Bu) |   // SZ_ Y8 AY8 A8 I8 (P8)
    FMT(0x13u) | FMT(0x1Bu) | FMT(0x1Fu);                 // LU_ Y8 AY8 A8

const uvec4 FMTS_2BPP =
    FMT(0x02u) | FMT(0x03u) | FMT(0x04u) | FMT(0x05u) |   // SZ_ A1R5G5B5 X1R5G5B5 A4R4G4B4 R5G6B5
    FMT(0x1Au) | FMT(0x27u) | FMT(0x28u) | FMT(0x29u) |   // SZ_ A8Y8 R6G5B5 G8B8 R8B8
    FMT(0x2Cu) | FMT(0x2Du) | FMT(0x32u) |                // SZ_ DEPTH_Y16 (FIXED, FLOAT) Y16
    FMT(0x10u) | FMT(0x11u) | FMT(0x1Cu) | FMT(0x1Du) |   // LU_ A1R5G5B5 R5G6B5 X1R5G5B5 A4R4G4B4
    FMT(0x17u) | FMT(0x20u) | FMT(0x30u) | FMT(0x31u) |   // LU_ G8B8 A8Y8 DEPTH_Y16 (FIXED, FLOAT)
    FMT(0x35u) | FMT(0x24u) | FMT(0x25u);                 // LU_ Y16, LC_ YUY2 UYVY                                           // LU_ Y16

const uvec4 FMTS_DXT = FMT(0x0Cu) | FMT(0x0Eu) | FMT(0x0Fu);   // DXT1 DXT23 DXT45

bool is_linear(uint cf) { return in_fmt_set(cf, FMTS_LINEAR); }

uint bytes_per_texel(uint cf) {
    return in_fmt_set(cf, FMTS_1BPP) ? 1u : in_fmt_set(cf, FMTS_2BPP) ? 2u : 4u;
}

// Swizzled offset of texel (x, y, z): the coordinate bits interleaved
// (x, y, z order), each axis contributing log2 of its size.
uint swizzle_offset(uint x, uint y, uint z, uint lw, uint lh, uint ld) {
    uint off = 0u, bit = 0u;
    [[dont_unroll]] for (uint i = 0u; i < 12u; i++) {
        if (i < lw) { off |= ((x >> i) & 1u) << bit; bit++; }
        if (i < lh) { off |= ((y >> i) & 1u) << bit; bit++; }
        if (i < ld) { off |= ((z >> i) & 1u) << bit; bit++; }
    }
    return off;
}

vec4 rgb565(uint v) {
    return vec4(expand5(v >> 11), expand6((v >> 5) & 0x3Fu), expand5(v & 0x1Fu), 255u) / 255.0;
}

// DXT block decode: texel (x, y) of the block at `addr`.
vec4 dxt_texel(uint cf, uint addr, uint x, uint y) {
    uint color_addr = cf == 0x0Cu ? addr : addr + 8u;
    uint c0 = ram_read16(color_addr), c1 = ram_read16(color_addr + 2u);
    uint bits = ram_read32(color_addr + 4u);
    uint idx = (bits >> (2u * (y * 4u + x))) & 3u;
    vec4 a = rgb565(c0), b = rgb565(c1);
    vec4 c;
    if (cf != 0x0Cu || c0 > c1) {
        c = idx == 0u ? a : idx == 1u ? b : idx == 2u ? (2.0 * a + b) / 3.0 : (a + 2.0 * b) / 3.0;
    } else {
        c = idx == 0u ? a : idx == 1u ? b : idx == 2u ? (a + b) * 0.5 : vec4(0.0);
    }
    if (cf == 0x0Eu) {            // DXT3: explicit 4-bit alpha
        uint ab = ram_read16(addr + (y * 4u + x) / 4u * 2u);
        c.a = float(expand4((ab >> (4u * (x & 3u))) & 0xFu)) / 255.0;
    } else if (cf == 0x0Fu) {     // DXT5: interpolated alpha
        uint a0 = ram_read8(addr), a1 = ram_read8(addr + 1u);
        uint i = y * 4u + x;
        uint bitpos = 16u + 3u * i;
        uint lo = ram_read32(addr), hi = ram_read32(addr + 4u);
        uint sel = bitpos < 32u ? (lo >> bitpos) | (bitpos > 29u ? hi << (32u - bitpos) : 0u)
                                : hi >> (bitpos - 32u);
        sel &= 7u;
        float fa0 = float(a0), fa1 = float(a1), av;
        if (a0 > a1) av = sel == 0u ? fa0 : sel == 1u ? fa1 : ((8.0 - float(sel)) * fa0 + (float(sel) - 1.0) * fa1) / 7.0;
        else av = sel == 0u ? fa0 : sel == 1u ? fa1 : sel == 6u ? 0.0 : sel == 7u ? 255.0
                : ((6.0 - float(sel)) * fa0 + (float(sel) - 1.0) * fa1) / 5.0;
        c.a = av / 255.0;
    }
    return c;
}

// Depth texture formats: 1 = 24-bit (X8_Y24), 2 = 16-bit (Y16).  (The
// FLOAT variants are compared as their raw bits, which order the same way
// for non-negative depths.)
const uvec4 FMTS_DEPTH24 = FMT(0x2Au) | FMT(0x2Bu) | FMT(0x2Eu) | FMT(0x2Fu);  // SZ_, LU_
const uvec4 FMTS_DEPTH16 = FMT(0x2Cu) | FMT(0x2Du) | FMT(0x30u) | FMT(0x31u);  // SZ_, LU_

uint depth_format(uint cf) {
    return in_fmt_set(cf, FMTS_DEPTH24) ? 1u : in_fmt_set(cf, FMTS_DEPTH16) ? 2u : 0u;
}

// Whether the stage samples at its interpolated texture coordinate (the
// y tie rule in sample_level()), and that coordinate's y change per pixel
// in level-0 texels (set by sample_stage()).
bool g_tex_tie = false;
float g_tex_tie_dy = 0.0;
// The sampled stage's texture (set by sample_stage()).
struct TexState {
    uint cf, bpp, base, levels, dims, pitch, palette;
    uvec3 size;            // level 0
    bool lin, dxt, cube;
    uint signed_mask;      // SET_TEXTURE_FILTER [31:28]: B, G, R, A signed
    bool shadow;           // depth format: texels are depth comparisons
    uint shadow_func;      // SET_SHADOW_DEPTH_FUNC
    float shadow_r;        // the reference depth (zeta units)
    uint ckey_mode;        // CONTROL0 [1:0]: 1 kill alpha, 2 kill colour and alpha, 3 discard
    uint ckey, ckey_mask;  // SET_COLOR_KEY_COLOR, compared as A8R8G8B8 (X formats: RGB only)
    bool ckey_hit;         // a discard-keyed texel was sampled
    bool wide16;           // Y16 / YB16YA16: 16-bit pairs filtered as 16-bit values
    bool border_tex;       // TEXTURE_FORMAT [3] = 0: the image carries a 4-texel border
    vec4 border_color;     // SET_TEXTURE_BORDER_COLOR (address mode 4)
};
TexState g_tex;

// The stored size of a level: with a border from the texture (BORDER_SOURCE
// TEXTURE) a level of s texels is stored as a level of the next power of
// two of s + 8, the image at texel offset 4 (in depth, too, for 3D).
uvec3 level_size(uint l) {
    uvec3 s = max(g_tex.size >> l, uvec3(1u));
    if (g_tex.border_tex) {
        uvec3 b = uvec3(1u) << (uvec3(findMSB(s + 7u)) + 1u);
        s = uvec3(b.xy, g_tex.dims == 3u ? b.z : s.z);
    }
    return s;
}

// Bytes of one level of one face.
uint level_bytes(uint l) {
    uvec3 s = level_size(l);
    if (g_tex.dxt) return max(s.x / 4u, 1u) * max(s.y / 4u, 1u) * (g_tex.cf == 0x0Cu ? 8u : 16u) * s.z;
    return s.x * s.y * s.z * g_tex.bpp;
}

// Address of a level of a face: the levels follow each other, and cube
// faces (+X, -X, +Y, -Y, +Z, -Z) each hold a whole mipmap chain, 128-byte
// aligned.
uint level_base(uint face, uint level) {
    uint off = 0u;
    for (uint l = 0u; l < level; l++) off += level_bytes(l);
    if (face != 0u) {
        uint chain = 0u;
        for (uint l = 0u; l < g_tex.levels; l++) chain += level_bytes(l);
        off += face * ((chain + 127u) & ~127u);
    }
    return g_tex.base + off;
}

// The texel decode point: texel (x, y, z) of the level at `base`, of size `s`.
vec4 texel(uint base, uint x, uint y, uint z, uvec3 s) {
    uint cf = g_tex.cf;
    if (g_tex.dxt) {
        uint block_bytes = cf == 0x0Cu ? 8u : 16u;
        uint bw = max(s.x / 4u, 1u), bh = max(s.y / 4u, 1u);
        uint addr = base + ((z * bh + y / 4u) * bw + x / 4u) * block_bytes;
        return dxt_texel(cf, addr, x & 3u, y & 3u);
    }
    uint bpp = g_tex.bpp;
    uint addr;
    if (cf == 0x24u || cf == 0x25u) {
        // 4:2:2 YUV (linear): a pixel pair shares Cb and Cr.  The texel is
        // not converted on fetch: it reads raw R = Y, G = Cb, B = Cr (and is
        // filtered so); SET_CONTROL0 COLOR_SPACE_CONVERT converts the pixel
        // after the combiners (csc(); Color space convert YUY2_OffVsOn,
        // UYVY_OffVsOn, YUY2_FilterPreConvert, YUV_MacropixelLuma).
        uvec4 b = (uvec4(ram_read32(base + y * g_tex.pitch + (x & ~1u) * 2u)) >> uvec4(0u, 8u, 16u, 24u)) & 0xFFu;
        bool yuy2 = cf == 0x24u;
        uint luma = yuy2 ? ((x & 1u) != 0u ? b.z : b.x) : ((x & 1u) != 0u ? b.w : b.y);
        uint cb = yuy2 ? b.y : b.x, cr = yuy2 ? b.w : b.z;
        return vec4(float(luma), float(cb), float(cr), 255.0) / 255.0;
    }
    if (g_tex.lin) {
        addr = base + y * g_tex.pitch + x * bpp;
    } else {
        addr = base + swizzle_offset(x, y, z, uint(findMSB(s.x)), uint(findMSB(s.y)), uint(findMSB(s.z))) * bpp;
    }
    uint v = bpp == 4u ? ram_read32(addr) : bpp == 2u ? ram_read16(addr) : ram_read8(addr);
    switch (cf) {
    case 0x02u: case 0x10u:                                    // A1R5G5B5
        return vec4(expand5((v >> 10) & 0x1Fu), expand5((v >> 5) & 0x1Fu), expand5(v & 0x1Fu),
                    (v & 0x8000u) != 0u ? 255u : 0u) / 255.0;
    case 0x03u: case 0x1Cu:                                    // X1R5G5B5
        return vec4(expand5((v >> 10) & 0x1Fu), expand5((v >> 5) & 0x1Fu), expand5(v & 0x1Fu), 255u) / 255.0;
    case 0x04u: case 0x1Du:                                    // A4R4G4B4
        return vec4(expand4((v >> 8) & 0xFu), expand4((v >> 4) & 0xFu), expand4(v & 0xFu),
                    expand4(v >> 12)) / 255.0;
    case 0x05u: case 0x11u:                                    // R5G6B5
        return rgb565(v);
    case 0x07u: case 0x1Eu:                                    // X8R8G8B8
        return vec4((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, 255u) / 255.0;
    case 0x00u: case 0x13u:                                    // Y8 (luminance)
        return vec4(vec3(float(v) / 255.0), 1.0);
    case 0x01u: case 0x1Bu:                                    // AY8
        return vec4(float(v) / 255.0);
    case 0x19u: case 0x1Fu:                                    // A8: (1, 1, 1, A)
        return vec4(1.0, 1.0, 1.0, float(v) / 255.0);
    case 0x1Au: case 0x20u:                                    // A8Y8
        return vec4(vec3(float(v & 0xFFu)), float(v >> 8)) / 255.0;
    case 0x3Au: case 0x3Fu:                                    // A8B8G8R8
        return vec4(v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, v >> 24) / 255.0;
    case 0x3Bu: case 0x40u:                                    // B8G8R8A8
        return vec4((v >> 8) & 0xFFu, (v >> 16) & 0xFFu, v >> 24, v & 0xFFu) / 255.0;
    case 0x3Cu: case 0x41u:                                    // R8G8B8A8
        return vec4(v >> 24, (v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu) / 255.0;
    case 0x27u:                                                // R6G5B5 (L6V5U5)
        return vec4(expand6((v >> 10) & 0x3Fu), expand5((v >> 5) & 0x1Fu), expand5(v & 0x1Fu), 255u) / 255.0;
    case 0x17u: case 0x28u:                                    // G8B8 (V8U8): G high, B low
        return vec4(v & 0xFFu, v >> 8, v & 0xFFu, v >> 8) / 255.0;
    case 0x29u:                                                // R8B8: R high, B low
        return vec4(v >> 8, v & 0xFFu, v & 0xFFu, v >> 8) / 255.0;
    case 0x33u: case 0x36u:                                    // YB16YA16 (HILO16)
        // As a colour the four bytes as A8R8G8B8: R = YB low byte, G / B =
        // YA high / low byte, A = YB high byte (Texture signed component
        // tests Fmt_R16B16, BumpEnvLuminanceYB16YA16); dot_map() rebuilds
        // HI / LO for the HILO dot mappings.
        return vec4((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, v >> 24) / 255.0;
    case 0x32u: case 0x35u:                                    // Y16
        return vec4(255u, v >> 8, v & 0xFFu, 255u) / 255.0;
    case 0x2Au: case 0x2Eu:                                    // depth X8_Y24 (fixed)
        return g_tex.shadow ? vec4(float(v >> 8)) : vec4(float(v >> 8) / 16777215.0, 1.0, 0.0, 0.0);
    case 0x2Cu: case 0x30u:                                    // depth Y16 (fixed)
        return g_tex.shadow ? vec4(float(v)) : vec4(float(v) / 65535.0, 0.0, 0.0, 0.0);
    case 0x2Bu: case 0x2Fu: {                                  // depth X8_Y24 (float)
        float d = (v >> 8) == 0u ? 0.0 : uintBitsToFloat((v >> 8) << 7);
        return g_tex.shadow ? vec4(d) : vec4(d / ZETA_F24_MAX, 1.0, 0.0, 0.0);
    }
    case 0x2Du: case 0x31u: {                                  // depth Y16 (float)
        float d = v == 0u ? 0.0 : uintBitsToFloat((v << 11) + 0x3C000000u);
        return g_tex.shadow ? vec4(d) : vec4(d / ZETA_F16_MAX, 0.0, 0.0, 0.0);
    }
    case 0x0Bu: {                                              // P8: A8R8G8B8 palette
        uint e = ram_read32(g_tex.palette + v * 4u);
        return vec4((e >> 16) & 0xFFu, (e >> 8) & 0xFFu, e & 0xFFu, e >> 24) / 255.0;
    }
    default:                                                   // A8R8G8B8 and the rest
        return vec4((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, v >> 24) / 255.0;
    }
}

// Two's complement 8-bit channel → [-1, 1].
float signed8(float c) {
    float x = round(c * 255.0);
    return max((x >= 128.0 ? x - 256.0 : x) / 127.0, -1.0);
}
// A signed byte as the filter sees it: -128 stays -128 / 127 until after
// filtering (Texture_filter FilterTie_A8R8G8B8_Signed: 7F|80 reads 01 at
// k = -2, 127 - 255 * 126 / 256 = 1.49 rounded).
float signed8_raw(float c) {
    float x = round(c * 255.0);
    return (x >= 128.0 ? x - 256.0 : x) / 127.0;
}

// Y16 (G:B) and YB16YA16 (YA = G:B, YB = A:R) texels as the filter sees
// them: 16-bit integers, two's complement when the high byte's channel is
// signed; wide16_bytes() splits the filtered value afterwards (Texture signed
// component tests SignedFilter_Y16 / _R16B16).  `c`: the unsigned bytes.
vec4 wide16_values(vec4 c) {
    uint sm = g_tex.signed_mask;
    uvec4 b = uvec4(round(c * 255.0));
    float ya = float((b.g << 8) | b.b), yb = float((b.a << 8) | b.r);
    if ((sm & 4u) != 0u && ya >= 32768.0) ya -= 65536.0;
    if ((sm & 1u) != 0u && yb >= 32768.0) yb -= 65536.0;
    bool hilo = g_tex.cf == 0x33u || g_tex.cf == 0x36u;
    return vec4(hilo ? 0.0 : c.r, ya, hilo ? yb : 0.0, hilo ? 0.0 : c.a);
}

// A texel as the filter sees it: signed channels (SET_TEXTURE_FILTER
// [31:28]) converted, and for depth textures the depth comparison against
// the reference (SET_SHADOW_DEPTH_FUNC: texel depth FUNC r), so that
// filtering averages the comparison results.
vec4 fetch(uint base, uint x, uint y, uint z, uvec3 s) {
    vec4 c = texel(base, x, y, z, s);
    if (g_tex.ckey_mode != 0u) {
        // Colour key (CONTROL0 [1:0]): the texel as A8R8G8B8 against the
        // stage's SET_COLOR_KEY_COLOR, before filtering.
        uvec4 k = uvec4(c * 255.0 + 0.5);
        uint argb = (k.a << 24) | (k.r << 16) | (k.g << 8) | k.b;
        if (((argb ^ g_tex.ckey) & g_tex.ckey_mask) == 0u) {
            if (g_tex.ckey_mode == 1u) c.a = 0.0;
            else if (g_tex.ckey_mode == 2u) c = vec4(0.0);
            else g_tex.ckey_hit = true;
        }
    }
    if (g_tex.shadow) {
        float d = c.r, r = g_tex.shadow_r;
        bool pass;
        switch (g_tex.shadow_func & 7u) {
        case 0u: pass = false; break;
        case 1u: pass = d < r; break;
        case 2u: pass = d == r; break;
        case 3u: pass = d <= r; break;
        case 4u: pass = d > r; break;
        case 5u: pass = d != r; break;
        case 6u: pass = d >= r; break;
        default: pass = true; break;
        }
        return vec4(pass ? 1.0 : 0.0);
    }
    uint sm = g_tex.signed_mask;
    if (g_tex.wide16) return wide16_values(c);
    // (HILO16 textures: each byte channel signed on its own, Fmt_R16B16.)
    // (R6G5B5 too: its channels expand to bytes like X1R5G5B5's, and a
    // signed channel is that byte as two's complement; Bump_map R6G5B5 and
    // Bump_env_lum R6G5B5_B match the X1R5G5B5 pages in every quadrant.)
    if (sm != 0u) {
        if ((sm & 1u) != 0u) c.a = signed8_raw(c.a);
        if ((sm & 2u) != 0u) c.r = signed8_raw(c.r);
        if ((sm & 4u) != 0u) c.g = signed8_raw(c.g);
        if ((sm & 8u) != 0u) c.b = signed8_raw(c.b);
    }
    return c;
}

// Wrap modes (SET_TEXTURE_ADDRESS, 4 bits per axis): 1 = wrap, 2 = mirror,
// 3 = clamp to edge, 4 = border, 5 = clamp.  A border texel is -1 (the
// border colour), or with the border in the texture, that border's texel:
// the result is then in the stored level, offset by 4.
int address(int c, int size, uint mode) {
    int o = g_tex.border_tex ? 4 : 0;
    if (mode == 1u) return ((c % size) + size) % size + o;
    if (mode == 2u) {
        int p = ((c % (2 * size)) + 2 * size) % (2 * size);
        return (p < size ? p : 2 * size - 1 - p) + o;
    }
    if (mode == 4u) return g_tex.border_tex ? clamp(c, -4, size + 3) + 4 : c < 0 || c >= size ? -1 : c;
    return clamp(c, 0, size - 1) + o;
}

// One level, point or (bi/tri)linear: `p` in the level's texel units.
// The filter footprint's texels go through a single fetch() call site (a
// loop over the corners), which keeps the inlined decoder count down.
// conv (CONVOLUTION_2D_LOD0 filters): 0 off, else the kernel (SET_TEXTURE_FILTER
// [15:13], 2 = GAUSSIAN_3, otherwise QUINCUNX): the texel holding the sample point
// (no fraction; an edge selects the right / lower texel) and its 3×3 neighbours,
// GAUSSIAN_3 (1 2 1, 2 4 2, 1 2 1) / 16, QUINCUNX 1/2 at the texel and 1/8 at
// (±1, 0) and (±1, +1) (Texture_filter Convolution2DKernel*, Texture signed
// component tests ConvolutionDomain).
vec4 sample_level(uint face, uint level, vec3 p, bool linear, uvec3 modes, uint conv) {
    uvec3 s = max(g_tex.size >> level, uvec3(1u));
    uint base = level_base(face, level);
    ivec3 is = ivec3(s);
    uvec3 ss = level_size(level);
    bool vol = g_tex.dims == 3u && !g_tex.shadow;
    vec3 q = linear ? p - 0.5 : p;
    // A point-sampled interpolated coordinate exactly on a texel boundary
    // in y takes the larger texel (Point_params SmoothOn_*_FF's
    // checkerboard; see doc/XEMU_NV2A_LESSONS.md "Needs hardware").  The
    // hardware's value is exact there; Vulkan's interpolation can land just
    // below, by a rounding error that scales with the coordinate's change
    // per pixel.  Values within 1/2048 of that change (at most 1/2048
    // texel: a projected coordinate's change grows without bound near
    // q = 0, Texture_projective_2D ExplicitQ_HorizontalCross_*) below the
    // boundary count as on it.  A coordinate constant over the primitive
    // has no such error and no tie (Texgen_normal_map's flat faces), nor do
    // computed coordinates (Pixel_shader BumpEnvMap).
    if (!linear && g_tex_tie) q.y += min(g_tex_tie_dy / float(1u << level), 1.0) / 2048.0;
    // Mode 5 (CLAMP_TO_EDGE_OGL) is GL_CLAMP: the coordinate clamps to the
    // level's [0, size], so a filter at the edge takes half the border colour
    // (CubemapZeroVectorAddressModes OGL column); point sampling clamps to
    // the edge texel.
    if (linear) {
        bvec3 ogl = equal(modes, uvec3(5u));
        q = mix(q, clamp(q, vec3(-0.5), vec3(s) - 0.5), ogl);
        modes = mix(modes, uvec3(4u), ogl);
    }
    ivec3 i0 = ivec3(floor(q));
    // The filter weights are 8-bit: the fraction truncated to k / 256
    // (Texture_filter Filter_Y16, whose 16-bit texels show it: 0000|0100
    // reads k itself, FF00|00FF at k = 4 reads 0xFB08 =
    // round(0xFF00 - 0xFE01 * 4 / 256)).
    vec3 f = linear ? floor((q - vec3(i0)) * 256.0) / 256.0 : vec3(0.0);
    uint corners = conv != 0u ? 9u : !linear ? 1u : vol && s.z > 1u ? 8u : 4u;
    vec4 r = vec4(0.0);
    [[dont_unroll]] for (uint c = 0u; c < corners; c++) {
        ivec3 o = conv != 0u ? ivec3(int(c % 3u) - 1, int(c / 3u) - 1, 0)
                             : ivec3(c & 1u, (c >> 1) & 1u, c >> 2);
        vec3 w3 = mix(1.0 - f, f, vec3(o));
        float w = linear ? w3.x * w3.y * (corners == 8u ? w3.z : 1.0) : 1.0;
        if (conv == 2u) w = float((2 - abs(o.x)) * (2 - abs(o.y))) / 16.0;
        else if (conv != 0u) w = o == ivec3(0) ? 0.5 : o.x != 0 && o.y >= 0 ? 0.125 : 0.0;
        if (w == 0.0) continue;
        ivec3 i = i0 + o;
        ivec3 a = ivec3(address(i.x, is.x, modes.x), address(i.y, is.y, modes.y),
                        vol ? address(i.z, is.z, modes.z) : 0);
        r += w * (any(lessThan(a, ivec3(0))) ? g_tex.border_color
                                             : fetch(base, uint(a.x), uint(a.y), uint(a.z), ss));
    }
    return r;
}

// Cube map face (+X, -X, +Y, -Y, +Z, -Z) and its [0, 1] coordinates for a
// direction (the GL / D3D convention).
uint cube_face(vec3 r, out vec2 st) {
    vec3 a = abs(r);
    uint face;
    float sc, tc, ma;
    if (a.x >= a.y && a.x >= a.z) {
        face = r.x >= 0.0 ? 0u : 1u; ma = a.x;
        sc = r.x >= 0.0 ? -r.z : r.z; tc = -r.y;
    } else if (a.y >= a.z) {
        face = r.y >= 0.0 ? 2u : 3u; ma = a.y;
        sc = r.x; tc = r.y >= 0.0 ? r.z : -r.z;
    } else {
        face = r.z >= 0.0 ? 4u : 5u; ma = a.z;
        sc = r.z >= 0.0 ? r.x : -r.x; tc = -r.y;
    }
    // A zero-length direction (also -0) samples the +X face at (0, 0), the
    // corner of texel (0, 0) (golden: Texture_cubemap CubemapZeroVector*).
    st = ma == 0.0 ? vec2(0.0) : vec2(sc, tc) / ma * 0.5 + 0.5;
    return ma == 0.0 ? 0u : face;
}

// The filtered 16-bit values of a wide16 texture back to its byte channels,
// each read with its own sign flag (Fmt_Y16, Fmt_R16B16).
float wide16_byte(uint x, uint flag) {
    return (g_tex.signed_mask & flag) != 0u ? signed8(float(x) / 255.0) : float(x) / 255.0;
}
vec4 wide16_bytes(vec4 r) {
    // Rounded to the nearest integer (Texture_filter Filter_Y16: 00FF|0100
    // steps at the middle of the bar; SignedFilter_Y16 0000|FFFF switches
    // from 0 to -1 at the middle).
    int ya = int(floor(r.g + 0.5)), yb = int(floor(r.b + 0.5));
    uint yah = uint(ya >> 8) & 0xFFu, yal = uint(ya) & 0xFFu;
    if (g_tex.cf == 0x33u || g_tex.cf == 0x36u)
        return vec4(wide16_byte(uint(yb) & 0xFFu, 2u), wide16_byte(yah, 4u), wide16_byte(yal, 8u),
                    wide16_byte(uint(yb >> 8) & 0xFFu, 1u));
    uint sm = g_tex.signed_mask;
    return vec4((sm & 2u) != 0u ? signed8(r.r) : r.r, wide16_byte(yah, 4u), wide16_byte(yal, 8u),
                (sm & 1u) != 0u ? signed8(r.a) : r.a);
}

// Stage t's texture at coordinates `tc` for the stage mode (1 = 2D
// projective, 2 = 3D projective, 3 = cube).  Mipmap level from the screen
// space derivatives, SET_TEXTURE_FILTER's LOD bias [12:0] (s4.8) and
// CONTROL0's LOD clamps (MAX [17:6], MIN [29:18], 4.8).
vec4 sample_stage(uint t, vec4 tc, uint mode) {
    uint fmt = ds(g_draw, DS_TEX_FORMAT + t);
    g_tex.cf = (fmt >> 8) & 0xFFu;
    g_tex.bpp = bytes_per_texel(g_tex.cf);
    g_tex.base = ds(g_draw, DS_TEX_OFFSET + t);
    g_tex.dims = (fmt >> 4) & 0xFu;
    g_tex.cube = (fmt & 4u) != 0u;
    g_tex.lin = is_linear(g_tex.cf);
    g_tex.wide16 = g_tex.cf == 0x32u || g_tex.cf == 0x35u || g_tex.cf == 0x33u || g_tex.cf == 0x36u;
    g_tex.dxt = in_fmt_set(g_tex.cf, FMTS_DXT);
    g_tex.levels = g_tex.lin ? 1u : max((fmt >> 16) & 0xFu, 1u);
    g_tex.pitch = dext(g_draw, EXT_TEX_CONTROL1 + t) >> 16;
    g_tex.palette = dext(g_draw, EXT_TEX_PALETTE + t) & ~63u;
    uint filt = ds(g_draw, DS_TEX_FILTER + t);
    g_tex.signed_mask = filt >> 28;
    uint dfmt = depth_format(g_tex.cf);
    g_tex.shadow = dfmt != 0u && (mode == 1u || mode == 2u);
    g_tex.shadow_func = dext(g_draw, EXT_SHADOW_FUNC);
    uint c0 = ds(g_draw, DS_TEX_CONTROL0 + t);
    g_tex.ckey_mode = c0 & 3u;
    g_tex.ckey_hit = false;
    g_tex.ckey = vs_read(0x0AE0u + t * 4u);          // SET_COLOR_KEY_COLOR
    g_tex.ckey_mask = g_tex.cf == 0x03u || g_tex.cf == 0x07u || g_tex.cf == 0x1Cu || g_tex.cf == 0x1Eu
                    ? 0x00FFFFFFu : 0xFFFFFFFFu;      // X1R5G5B5 / X8R8G8B8: no alpha
    // (Cube maps too: each face is stored bordered, its image at texel
    // offset 4; golden: Texture_border Cube_BorderTex_SZ_*.)
    g_tex.border_tex = (fmt & 8u) == 0u && !g_tex.lin;
    g_tex.border_color = unpack_color(vs_read(0x1B24u + t * 64u));
    // A signed channel reads the border colour byte excess-128, not two's
    // complement: (b - 128) / 127 (Texture signed component tests
    // BorderSigned: border 00 / 7F / 80 / FF read -1, -1/127, 0, 1).
    for (uint c = 0u; c < 4u; c++) {
        if ((g_tex.signed_mask & (1u << c)) == 0u) continue;
        uint ch = c == 0u ? 3u : c - 1u;   // mask bits: A, R, G, B
        g_tex.border_color[ch] = clamp((round(g_tex.border_color[ch] * 255.0) - 128.0) / 127.0, -1.0, 1.0);
    }
    if (g_tex.wide16) {
        // Border texels are filtered with the image's texels, so they enter
        // the filter as 16-bit values too (Texture_border_color
        // TextureBorderColorYB16YA16).  A signed byte's excess-128 read is the
        // two's complement read of the byte with bit 7 flipped, which keeps
        // the border bytes reading as above once wide16_bytes() splits them.
        uvec4 b = uvec4(round(unpack_color(vs_read(0x1B24u + t * 64u)) * 255.0));
        uvec4 flip = uvec4(notEqual(uvec4(g_tex.signed_mask) & uvec4(2u, 4u, 8u, 1u), uvec4(0u))) * 0x80u;
        g_tex.border_color = wide16_values(vec4(b ^ flip) / 255.0);
    }

    vec3 uvw;
    uint face = 0u;
    bool zero_dir = false;
    uint am = dext(g_draw, EXT_TEX_ADDRESS + t);
    uvec3 modes = uvec3(am & 0xFu, (am >> 8) & 0xFu, (am >> 16) & 0xFu);
    if (mode == 1u && g_tex.cube) {
        // A cube map in a 2D stage: (s, t) / q is a direction on the +X
        // face, (1, t, -s) (xemu's remap2DToCube).
        vec2 st = tc.w != 0.0 ? tc.xy / tc.w : tc.xy;
        tc = vec4(1.0, st.y, -st.x, 1.0);
        mode = 3u;
    }
    if (mode == 3u && !g_tex.cube) {
        // A 2D texture in a cube map mode: the face coordinates in [-1, 1]
        // of the direction's major axis address the texture (xemu's
        // remapCubeTo2D), with its own wrap modes.
        vec3 a = abs(tc.xyz);
        vec2 uv;
        if (a.x > a.y && a.x > a.z) uv = vec2(tc.x > 0.0 ? -tc.z : tc.z, tc.y) / a.x;
        else if (a.y > a.x && a.y > a.z) uv = vec2(tc.x, tc.y > 0.0 ? -tc.z : tc.z) / a.y;
        else uv = vec2(tc.z > 0.0 ? tc.x : -tc.x, tc.y) / a.z;
        uvw = vec3(uv, 0.0);
    } else if (mode == 3u) {
        vec2 st;
        face = cube_face(tc.xyz, st);
        uvw = vec3(st, 0.0);
        // The faces keep the stage's wrap modes: at a face edge the filter
        // footprint wraps, mirrors, clamps or takes the border colour within
        // the face (golden: CubemapZeroVectorAddressModes).
        zero_dir = all(equal(tc.xyz, vec3(0.0)));
    } else {
        uvw = tc.xyz;
        if (tc.w != 0.0 && tc.w != 1.0) uvw /= tc.w;
    }
    // Shadow maps: PROJECT3D compares against r / q (clamped to the depth
    // range), PROJECT2D against 0.
    bool dfloat = g_tex.cf == 0x2Bu || g_tex.cf == 0x2Fu || g_tex.cf == 0x2Du || g_tex.cf == 0x31u;
    float dmax = dfloat ? (dfmt == 1u ? ZETA_F24_MAX : ZETA_F16_MAX) : dfmt == 1u ? 16777215.0 : 65535.0;
    g_tex.shadow_r = mode == 2u ? clamp(uvw.z, 0.0, dmax) : 0.0;
    // The reference is compared at the depth format's precision: truncated
    // to an integer, or for the float formats to the stored encoding (as
    // the zeta write, zeta_float_encode()).  (Golden: Texture shadow
    // comparator 3P* / 3F* EQ / NE pages.)
    if (mode == 2u) {
        float r = g_tex.shadow_r;
        if (!dfloat) r = floor(r);
        else if (dfmt == 2u) {          // Z16 float: e4m12, bias 7
            uint b = floatBitsToUint(r);
            r = r < 0.0078125 ? 0.0 : uintBitsToFloat((((b - 0x3C000000u) >> 11) << 11) + 0x3C000000u);
        } else {                        // Z24 float: fp32 >> 7
            r = uintBitsToFloat((floatBitsToUint(r) >> 7) << 7);
        }
        g_tex.shadow_r = r;
    }
    if (mode == 1u) uvw.z = 0.0;   // a volume in a 2D stage: its first layer (r = 0)
    if (g_tex.lin) {
        uint rect = ds(g_draw, DS_TEX_IMAGE_RECT + t);
        g_tex.size = uvec3(max(rect >> 16, 1u), max(rect & 0xFFFFu, 1u), 1u);
        uvw.xy /= vec2(g_tex.size.xy);   // linear textures are addressed in texels
    } else {
        g_tex.size = uvec3(1u << ((fmt >> 20) & 0xFu), 1u << ((fmt >> 24) & 0xFu),
                           g_tex.dims == 3u ? 1u << (fmt >> 28) : 1u);
    }

    vec3 p0 = uvw * vec3(g_tex.size);
    vec3 dx = dFdx(p0), dy = dFdy(p0);
    g_tex_tie_dy = max(abs(dx.y), abs(dy.y));
    if (g_tex.dims != 3u) { dx.z = 0.0; dy.z = 0.0; }
    float rho = max(length(dx), length(dy));
    float bias = float(int(filt << 19) >> 19) / 256.0;
    // A zero cube direction has an infinite LOD (its smallest level, or the
    // MAX_LOD_CLAMP level: CubemapZeroVectorMipmap_*).
    float lod = zero_dir ? 1e30 : (rho > 0.0 ? log2(rho) : -32.0) + bias;
    // CONTROL0's LOD clamps apply before the min / mag choice: MIN_LOD_CLAMP
    // 1.0 minifies to level 1 even a magnified texture, MAX_LOD_CLAMP 0
    // magnifies (CubemapZeroVectorMipmap_* C / T / 0 rows).
    float max_clamp = float((c0 >> 6) & 0xFFFu) / 256.0;
    lod = clamp(lod, min(float((c0 >> 18) & 0xFFFu) / 256.0, max_clamp), max_clamp);
    uint minf = (filt >> 16) & 0xFFu, magf = (filt >> 24) & 0xFu;
    // CONVOLUTION_2D_LOD0 (MIN 7 / MAG 4): level 0 through the kernel.
    uint conv = (lod <= 0.0 ? magf == 4u : minf == 7u) ? max((filt >> 13) & 7u, 1u) : 0u;
    // The level(s) to sample: one, or two blended (*_MIPMAP_LINEAR).
    uint l0 = 0u, l1 = 0u, nlev = 1u;
    float lf = 0.0;
    bool linear;
    if (lod <= 0.0 || minf <= 2u || minf == 7u) {
        linear = lod <= 0.0 ? magf != 1u : minf != 1u;
    } else {
        lod = min(lod, float(g_tex.levels - 1u));
        linear = minf == 4u || minf == 6u;
        if (minf <= 4u) {                               // *_MIPMAP_NEAREST
            l0 = uint(floor(lod + 0.5));
        } else {
            l0 = uint(floor(lod)); l1 = min(l0 + 1u, g_tex.levels - 1u);
            lf = fract(lod); nlev = 2u;
        }
    }
    vec4 r = vec4(0.0);
    [[dont_unroll]] for (uint i = 0u; i < nlev; i++) {
        uint l = i == 0u ? l0 : l1;
        r += (nlev == 1u ? 1.0 : i == 0u ? 1.0 - lf : lf) *
             sample_level(face, l, p0 / float(1u << l), linear && conv == 0u, modes, conv);
    }
    if (g_tex.wide16) return wide16_bytes(r);
    if (dfmt == 0u) {
        // A filtered 8-bit channel is rounded to 8 bits, an exact half up
        // (toward positive for signed channels); signed channels clamp to
        // -1 afterwards (Texture_filter FilterTie_A8R8G8B8, _Signed).
        uint sm = g_tex.signed_mask;
        bvec4 sg = bvec4((sm & 2u) != 0u, (sm & 4u) != 0u, (sm & 8u) != 0u, (sm & 1u) != 0u);
        if (linear || nlev == 2u || conv != 0u)
            r = mix(floor(r * 255.0 + 0.5) / 255.0, floor(r * 127.0 + 0.5) / 127.0, sg);
        r = mix(r, max(r, vec4(-1.0)), sg);
    }
    return r;
}

// The texture stages.  SET_SHADER_STAGE_PROGRAM selects each stage's mode
// (5 bits per stage); CONTROL0 bit 30 enables a stage's texture.
//   0 none, 1 2D projective, 2 3D projective, 3 cube, 4 pass-through,
//   5 clip plane, 6 bump env map, 7 bump env map + luminance, 8 BRDF,
//   9 dot ST, 10 dot ZW, 11 dot reflect diffuse, 12 dot reflect specular,
//   13 dot STR 3D, 14 dot STR cube, 15 dependent AR, 16 dependent GB,
//   17 dot product, 18 dot reflect specular (constant eye).
// Dependent stages read an earlier stage's result: stage 1 reads stage 0,
// stages 2 and 3 the stage SET_SHADER_OTHER_STAGE_INPUT names ([19:16],
// [23:20]).  Dot product stages dot their texture coordinates (s, t, r)
// with that result, mapped per SET_DOT_RGBMAPPING ([3:0], [7:4], [11:8]
// for stages 1-3).
bool g_clip_kill = false;
bool g_depth_replace = false;   // DOT_ZW: the fragment's depth (0..1)
float g_depth_value = 0.0;

// SET_DOT_RGBMAPPING: 0 = zero to one, 1 = -1..1 (D3D, excess 128),
// 2 = -1..1 (GL, two's complement), 3 = -1..1 (two's complement / 127);
// the HILO modes take (HI, LO) as the texture gave them (signed per its
// filter): 4 = (HI, LO, 1), 5-7 = hemisphere, (HI, LO, sqrt(1 - HI² - LO²)).
vec3 dot_map(uint m, vec4 c, uint stage) {
    if (m == 4u) {
        // HILO_1 on a 32-bit texel takes the decoded channels as HI = A:R
        // and LO = G:B, / 65536 (Pixel_shader DotZW_HILO_*: the word
        // 0x12345678 gives z = 65535 * HI = 0x1233 as A8R8G8B8, 0xFF33 as
        // X8R8G8B8 (alpha 1), 0x7855 as B8G8R8A8; ZSprite XDK sample: a
        // D24S8 depth buffer read as A8R8G8B8, HI = z[23:8]).
        uint f = (ds(g_draw, DS_TEX_FORMAT + stage) >> 8) & 0xFFu;
        if (f == 0x06u || f == 0x07u || f == 0x12u || f == 0x1Eu || f == 0x33u || f == 0x36u ||
            (f >= 0x3Au && f <= 0x3Cu) || (f >= 0x3Fu && f <= 0x41u)) {
            // (Filtered texels keep their fractions: the byte pairs are
            // filtered as 16-bit values, Bump_map R16B16 pages.)
            // The bytes are read unsigned whatever the sign flags (Bump_map
            // R16B16 Gs / As quadrants read as Gu / Au): a signed channel's
            // x / 127 goes back to its byte.
            uint sm = ds(g_draw, DS_TEX_FILTER + stage) >> 28;   // A, R, G, B
            bvec4 sg = notEqual(uvec4(sm) & uvec4(2u, 4u, 8u, 1u), uvec4(0u));
            vec4 xs = round(c * 127.0);
            vec4 x = mix(c * 255.0, mix(xs, xs + 256.0, lessThan(xs, vec4(0.0))), sg), xr = round(x);
            vec4 b = mix(x, xr, lessThan(abs(x - xr), vec4(1.0 / 1024.0)));
            return vec3((b.a * 256.0 + b.r) / 65536.0, (b.g * 256.0 + b.b) / 65536.0, 1.0);
        }
        return vec3(c.rg, 1.0);
    }
    if (m >= 5u) {
        // HILO16 textures: HI = YB (A:R), LO = YA (G:B), two's complement
        // when the stage's R / G are signed (the bytes as the texture
        // stored them: a signed byte channel is converted back).
        uint f = (ds(g_draw, DS_TEX_FORMAT + stage) >> 8) & 0xFFu;
        if (f == 0x33u || f == 0x36u) {
            uint sm = ds(g_draw, DS_TEX_FILTER + stage) >> 28;
            vec4 b;
            for (uint i = 0u; i < 4u; i++) {
                bool sg = (sm & (i == 3u ? 1u : 2u << i)) != 0u;
                float x = sg ? round(c[i] * 127.0) : round(c[i] * 255.0);
                b[i] = sg && x < 0.0 ? x + 256.0 : x;
            }
            float hi = b.a * 256.0 + b.r, lo = b.g * 256.0 + b.b;
            bool hs = (sm & 2u) != 0u, ls = (sm & 4u) != 0u;
            vec2 hl = vec2(hs ? (hi >= 32768.0 ? hi - 65536.0 : hi) / 32767.0 : hi / 65535.0,
                           ls ? (lo >= 32768.0 ? lo - 65536.0 : lo) / 32767.0 : lo / 65535.0);
            return vec3(hl, sqrt(max(1.0 - dot(hl, hl), 0.0)));
        }
        return vec3(c.rg, sqrt(max(1.0 - dot(c.rg, c.rg), 0.0)));
    }
    // The byte mappings read the texel bytes whatever the input's sign
    // flags (Texture signed component tests DotST: the RSIGNED rows read
    // as the unsigned ones): undo the signed conversion (x / 127; 0x80
    // comes back as 0x81).
    uint sm = ds(g_draw, DS_TEX_FILTER + stage) >> 28;   // A, R, G, B
    for (uint i = 0u; i < 3u; i++) {
        if ((sm & (2u << i)) == 0u) continue;
        float x = round(c[i] * 127.0);
        c[i] = (x < 0.0 ? x + 256.0 : x) / 255.0;
    }
    if (m == 0u) return c.rgb;
    vec3 x = round(c.rgb * 255.0);
    if (m == 1u) return (x - 128.0) / 127.0;
    vec3 sx = mix(x, x - 256.0, greaterThanEqual(x, vec3(128.0)));
    if (m == 2u) return (2.0 * sx + 1.0) / 255.0;
    return sx / 127.0;
}

// A channel as a signed bump offset: the byte taken as two's complement,
// / 128, whether or not the input texture's channel is signed
// (SET_TEXTURE_FILTER); an unsigned channel is filtered as unsigned and
// wraps at 0x80 (Texture signed component tests BumpEnvDecode: with a
// 0.25 matrix 0x7F, 0x80, 0x81, 0xFF move the lookup by +63.5, -64,
// -63.5, -0.5 texels; BumpEnvFiltered).  (A signed channel arrives as
// x / 127 clamped at -1: 0x80 reads as 0x81.)
float bump_channel(uint input_stage, uint chan_bit, float c) {
    if ((ds(g_draw, DS_TEX_FILTER + input_stage) & chan_bit) != 0u) return round(c * 127.0) / 128.0;
    float x = round(c * 255.0);
    return (x >= 128.0 ? x - 256.0 : x) / 128.0;
}

bool stage_enabled(uint t) { return (ds(g_draw, DS_TEX_CONTROL0 + t) & 0x40000000u) != 0u; }

void texture_stages(vec4 tc[4], inout vec4 tex[4]) {
    uint modes = dext(g_draw, EXT_SHADER_STAGES);
    uint dotmaps = dext(g_draw, EXT_DOT_MAPPING);
    uint inputs = dext(g_draw, EXT_STAGE_INPUT);
    float dots[4] = float[4](0.0, 0.0, 0.0, 0.0);
    [[dont_unroll]] for (uint t = 0u; t < 4u; t++) {
        uint mode = (modes >> (t * 5u)) & 0x1Fu;
        uint in_stage = t == 0u ? 0u : t == 1u ? 0u : t == 2u ? (inputs >> 16) & 3u : (inputs >> 20) & 3u;
        in_stage = min(in_stage, t == 0u ? 0u : t - 1u);
        vec4 src = tex[in_stage];
        uint dmap = t == 0u ? 0u : (dotmaps >> ((t - 1u) * 4u)) & 0xFu;
        vec4 r = vec4(0.0);
        bool en = stage_enabled(t);
        // One sample_stage() call site per stage (the modes only choose its
        // coordinates and mode): inlined per mode, the shader grows past
        // what the driver's compiler handles in reasonable time.
        vec4 scoord = tc[t];
        uint smode = 0u;
        float lum = 1.0;
        switch (mode) {
        case 0u: r = vec4(0.0, 0.0, 0.0, 1.0); break;   // NONE (so r0.a starts at 1.0)
        case 1u: case 2u: case 3u:
            if (en) smode = mode;
            break;
        case 4u: r = clamp(tc[t], 0.0, 1.0); break;
        case 5u: {
            // CLIP_PLANE: the fragment dies where a coordinate is < 0, or
            // with SET_SHADER_CLIP_PLANE_MODE's bit (4·t + component) set,
            // >= 0.
            uint cmp = dext(g_draw, EXT_CLIP_PLANE_MODE) >> (t * 4u);
            for (uint c = 0u; c < 4u; c++)
                if (((cmp >> c) & 1u) != 0u ? tc[t][c] >= 0.0 : tc[t][c] < 0.0) g_clip_kill = true;
            break;
        }
        case 6u: case 7u: {
            // Bump env map: (du, dv) = the input's (B, G), through the
            // stage's 2×2 matrix, offset the stage's (s, t); the luminance
            // variant scales the result by R · scale + offset.  The matrix
            // words (BUMP_ENV_MAT +0..+12 = m00, m01, m10, m11) act as
            // s += m00·B + m11·G, t += m01·B + m10·G (Pixel_shader
            // BumpEnvMapChannels: B 40 moves x with m00, y with m01; G 40
            // moves y with m10, x with m11).
            if (t == 0u || !en) break;
            uint b = EXT_BUMP_ENV + (t - 1u) * 6u;
            mat2 m = mat2(uintBitsToFloat(dext(g_draw, b + 0u)), uintBitsToFloat(dext(g_draw, b + 1u)),
                          uintBitsToFloat(dext(g_draw, b + 3u)), uintBitsToFloat(dext(g_draw, b + 2u)));
            vec2 d = vec2(bump_channel(in_stage, 0x80000000u, src.b), bump_channel(in_stage, 0x40000000u, src.g));
            scoord = vec4(tc[t].xy + m * d, tc[t].z, 1.0);
            smode = 1u;
            // The luminance is R as an unsigned byte, also with RSIGNED set
            // (BumpEnvLuminance: the U and R rows read the same).
            if (mode == 7u) {
                float lr = src.r;
                if ((ds(g_draw, DS_TEX_FILTER + in_stage) & 0x20000000u) != 0u) {
                    float x = round(lr * 127.0);
                    lr = (x < 0.0 ? x + 256.0 : x) / 255.0;
                }
                lum = lr * uintBitsToFloat(dext(g_draw, b + 4u)) + uintBitsToFloat(dext(g_draw, b + 5u));
            }
            break;
        }
        case 9u: case 10u: case 11u: case 12u: case 13u: case 14u: case 17u: case 18u: {
            if (t == 0u) break;
            dots[t] = dot(tc[t].xyz, dot_map(dmap, src, in_stage));
            if (mode == 9u && t >= 2u && en) {                // DOT_ST
                scoord = vec4(dots[t - 1u], dots[t], 0.0, 1.0); smode = 1u;
            }
            if (mode == 10u && t >= 2u) {                     // DOT_ZW
                // The quotient is the depth in zeta units (ZSprite XDK
                // sample: (HI + LO / 65535) / (1 / D3DZ_MAX_D24S8), "Zfinal
                // ranges [0..Zmax]"), not a 0..1 fraction.
                g_depth_replace = true;
                g_depth_value = dots[t] != 0.0 ? dots[t - 1u] / dots[t] : uintBitsToFloat(0x7F800000u);
            }
            if (mode == 11u && t == 2u && en) {               // DOT_RFLCT_DIFF
                uint in3 = min((inputs >> 20) & 3u, 2u);
                uint map3 = (dotmaps >> 8) & 0xFu;
                scoord = vec4(dots[1], dots[2], dot(tc[3].xyz, dot_map(map3, tex[in3], in3)), 1.0);
                smode = 3u;
            }
            if ((mode == 12u || mode == 18u) && t == 3u && en) {   // DOT_RFLCT_SPEC(_CONST)
                vec3 n = vec3(dots[1], dots[2], dots[3]);
                vec3 e = mode == 12u ? vec3(tc[1].w, tc[2].w, tc[3].w)
                       : vec3(uintBitsToFloat(dext(g_draw, EXT_EYE_VECTOR)),
                              uintBitsToFloat(dext(g_draw, EXT_EYE_VECTOR + 1u)),
                              uintBitsToFloat(dext(g_draw, EXT_EYE_VECTOR + 2u)));
                float nn = dot(n, n);
                scoord = vec4(nn != 0.0 ? 2.0 * n * dot(n, e) / nn - e : -e, 1.0);
                smode = 3u;
            }
            if ((mode == 13u || mode == 14u) && t == 3u && en) {   // DOT_STR_3D / CUBE
                scoord = vec4(dots[1], dots[2], dots[3], 1.0);
                smode = mode == 13u ? 2u : 3u;
            }
            break;
        }
        case 15u:                                             // DPNDNT_AR
            if (t != 0u && en) { scoord = vec4(src.a, src.r, 0.0, 1.0); smode = 1u; }
            break;
        case 16u:                                             // DPNDNT_GB
            if (t != 0u && en) { scoord = vec4(src.g, src.b, 0.0, 1.0); smode = 1u; }
            break;
        default:                                              // BRDF: not modelled
            break;
        }
        if (smode != 0u) {
            // (BUMPENVMAP_LUM scales the colour only: Bump_env_lum's
            // checker alpha 0x7F blends 0.5 whatever the luminance.)
            g_tex_tie = mode <= 3u;
            r = sample_stage(t, scoord, smode);
            r.rgb *= lum;
            if (g_tex.ckey_hit) g_clip_kill = true;   // colour key mode 3: discard
        }
        // Alpha kill (CONTROL0 bit 2): a fetched texel with alpha 0 kills
        // the fragment.
        if (en && mode != 0u && mode != 4u && mode != 5u && mode != 10u && mode != 17u &&
            (ds(g_draw, DS_TEX_CONTROL0 + t) & 4u) != 0u && r.a == 0.0)
            g_clip_kill = true;
        tex[t] = r;
    }
}

// SET_CONTROL0 COLOR_SPACE_CONVERT [31:28]: the final combiner's colour,
// read as R = Y, G = Cb, B = Cr, converted to RGB after fog and before the
// framebuffer blend; alpha passes unchanged (Color space convert
// Diffuse_OffVsOn, PipelineOrder_FogBlendAlpha, Stage1_YUV_WithStage0_RGB).
// 1 = CRYCB_TO_RGB, BT.601 studio swing; 2 = FULL_RANGE_CRYCB_TO_RGB, full
// range with chroma centred at 128 (FullRangeCrYCb).
vec4 csc(vec4 c) {
    uint mode = gpu.data[DRAW_EXT_DW + g_draw * DRAW_EXT_DWORDS + EXT_CONTROL0] >> 28;
    if (mode != 1u && mode != 2u) return c;
    ivec3 k = ivec3(round(clamp(c.rgb, 0.0, 1.0) * 255.0));
    int u = k.y - 128, v = k.z - 128;
    ivec3 rgb;
    if (mode == 1u) {
        int luma = 298 * (k.x - 16);
        rgb = ivec3((luma + 409 * v + 128) >> 8, (luma - 100 * u - 208 * v + 128) >> 8, (luma + 516 * u + 128) >> 8);
    } else {
        int luma = 256 * k.x;
        rgb = ivec3((luma + 359 * v + 128) >> 8, (luma - 88 * u - 183 * v + 128) >> 8, (luma + 454 * u + 128) >> 8);
    }
    return vec4(vec3(clamp(rgb, 0, 255)) / 255.0, c.a);
}

// ===================== Register combiners ==================================
// Precision: the combiner registers hold 9-bit signed values, sign and 8
// bits of magnitude in steps of 1/255 over [-1, 1] (unsigned colours,
// n / 255, are exact in it).  The inputs are loaded into that format and
// each stage's outputs are rounded to it when written; the mappings,
// products, sums and scale / bias are evaluated exactly in between.  The
// final combiner's result is an 8-bit unsigned colour.

vec4 regs[16];

vec4  q9(vec4 v)  { return clamp(round(v * 255.0), -255.0, 255.0) / 255.0; }
vec3  q9(vec3 v)  { return clamp(round(v * 255.0), -255.0, 255.0) / 255.0; }
float q9(float v) { return clamp(round(v * 255.0), -255.0, 255.0) / 255.0; }
vec4  q8(vec4 v)  { return round(clamp(v, 0.0, 1.0) * 255.0) / 255.0; }


vec4 apply_mapping(vec4 v, uint mapping) {
    switch (mapping) {
    case 0u: return clamp(v, 0.0, 1.0);                     // UNSIGNED_IDENTITY
    case 1u: return 1.0 - clamp(v, 0.0, 1.0);               // UNSIGNED_INVERT
    case 2u: return 2.0 * max(v, 0.0) - 1.0;                // EXPAND_NORMAL
    case 3u: return -2.0 * max(v, 0.0) + 1.0;               // EXPAND_NEGATE
    case 4u: return max(v, 0.0) - 0.5;                      // HALFBIAS_NORMAL
    case 5u: return -max(v, 0.0) + 0.5;                     // HALFBIAS_NEGATE
    case 6u: return v;                                      // SIGNED_IDENTITY
    default: return -v;                                     // SIGNED_NEGATE
    }
}

// Input byte → value.  For the RGB portion the alpha flag replicates alpha;
// for the alpha portion it selects alpha (else blue).
vec4 color_input(uint b) {
    vec4 v = regs[b & 0xFu];
    if ((b & 0x10u) != 0u) v = vec4(v.a);
    return apply_mapping(v, (b >> 5) & 7u);
}
float alpha_input(uint b) {
    vec4 v = regs[b & 0xFu];
    return apply_mapping(vec4((b & 0x10u) != 0u ? v.a : v.b), (b >> 5) & 7u).x;
}

vec4 output_mapping(vec4 v, uint m) {
    switch (m) {
    case 1u: return v - 0.5;                 // BIAS_BY_NEGATIVE_ONE_HALF
    case 2u: return v * 2.0;                 // SHIFTLEFT_BY_1
    case 3u: return (v - 0.5) * 2.0;         // SHIFTLEFT_BY_1_BIAS
    case 4u: return v * 4.0;                 // SHIFTLEFT_BY_2
    case 6u: return v * 0.5;                 // SHIFTRIGHT_BY_1
    default: return v;
    }
}

// ===================== Raster operations ===================================

// GL comparison functions (NEVER 0x200 .. ALWAYS 0x207).
bool compare(uint func, uint a, uint b) {
    switch (func & 7u) {
    case 0u: return false;
    case 1u: return a < b;
    case 2u: return a == b;
    case 3u: return a <= b;
    case 4u: return a > b;
    case 5u: return a != b;
    case 6u: return a >= b;
    default: return true;
    }
}

// GL stencil operations; `ref` for REPLACE.
uint stencil_op(uint op, uint s, uint ref) {
    switch (op) {
    case 0x0000u: return 0u;                          // ZERO
    case 0x1E01u: return ref;                         // REPLACE
    case 0x1E02u: return min(s + 1u, 255u);           // INCR (saturate)
    case 0x1E03u: return s > 0u ? s - 1u : 0u;        // DECR (saturate)
    case 0x150Au: return ~s & 0xFFu;                  // INVERT
    case 0x8507u: return (s + 1u) & 0xFFu;            // INCR_WRAP
    case 0x8508u: return (s - 1u) & 0xFFu;            // DECR_WRAP
    default:      return s;                           // KEEP (0x1E00)
    }
}

// GL blend factors.
vec4 blend_factor(uint f, vec4 s, vec4 d, vec4 k) {
    switch (f) {
    case 0x0000u: return vec4(0.0);
    case 0x0001u: return vec4(1.0);
    case 0x0300u: return s;
    case 0x0301u: return 1.0 - s;
    case 0x0302u: return vec4(s.a);
    case 0x0303u: return vec4(1.0 - s.a);
    case 0x0304u: return vec4(d.a);
    case 0x0305u: return vec4(1.0 - d.a);
    case 0x0306u: return d;
    case 0x0307u: return 1.0 - d;
    case 0x0308u: { float f = min(s.a, 1.0 - d.a); return vec4(f, f, f, 1.0); }
    case 0x8001u: return k;
    case 0x8002u: return 1.0 - k;
    case 0x8003u: return vec4(k.a);
    case 0x8004u: return vec4(1.0 - k.a);
    default:      return vec4(1.0);
    }
}

// A colour term as an 8-bit two's complement value (0x80 .. 0xFF negative).
vec4 signed_byte(vec4 v) {
    vec4 b = round(clamp(v, 0.0, 1.0) * 255.0);
    return mix(b, b - 256.0, greaterThanEqual(b, vec4(128.0))) / 255.0;
}
vec4 blend(uint eq, vec4 s, vec4 sf, vec4 d, vec4 df) {
    switch (eq) {
    case 0x800Au: return s * sf - d * df;             // SUBTRACT
    case 0x800Bu: return d * df - s * sf;             // REVERSE_SUBTRACT
    case 0x8007u: return min(s, d);                   // MIN
    case 0x8008u: return max(s, d);                   // MAX
    // The signed equations take the source term as a two's complement
    // byte, added to / subtracted from the destination term, saturating
    // (Blend_tests SignedAdd: 0xC0 + 0xFF reads 0xBF, 0x40 + 0x80 reads
    // 0x00; SignedReverseSubtract: 0x40 - 0x80 reads 0xC0).
    case 0xF005u: return d * df - signed_byte(s * sf);   // REVERSE_SUBTRACT_SIGNED
    case 0xF006u: return d * df + signed_byte(s * sf);   // ADD_SIGNED
    default:      return s * sf + d * df;             // ADD (0x8006)
    }
}

// The value the colour surface holds for `c` (its channel depth), kept
// expanded to 8 bits in the render target so that later reads (blending)
// see what the hardware would.  The 16-bit formats keep the top bits of
// the 8-bit colour: truncation, not rounding (Surface format R5G6B5 /
// X1R5G5B5 golden pages, DITHER_ENABLE off).
vec4 surface_quantize(vec4 c, uint fmt) {
    c = clamp(c, 0.0, 1.0);
    if (fmt > 3u) return c;
    uvec3 c8 = uvec3(round(c.rgb * 255.0));
    if (fmt == 3u)                                      // R5G6B5
        return vec4(expand5(c8.r >> 3), expand6(c8.g >> 2), expand5(c8.b >> 3), 255u) / 255.0;
    // X1R5G5B5
    return vec4(expand5(c8.r >> 3), expand5(c8.g >> 3), expand5(c8.b >> 3), 255u) / 255.0;
}

// The source colour the blender sees on a 16-bit surface: the 8-bit
// colour with the bits below the surface's channel depth cleared (not
// replicated).  The blend is then rounded to 8 bits and truncated by
// surface_quantize().  Fits every pixel of the blended Surface format
// X1R5G5B5 quads (source x alpha over 0); 32-bit surfaces blend the full
// 8-bit colour.
vec4 blend_source(vec4 c, uint fmt) {
    if (fmt > 3u) return c;
    uvec3 c8 = uvec3(round(clamp(c.rgb, 0.0, 1.0) * 255.0));
    c8 &= fmt == 3u ? uvec3(0xF8u, 0xFCu, 0xF8u) : uvec3(0xF8u);
    return vec4(vec3(c8) / 255.0, c.a);
}

// Float zeta (CONTROL0 Z_FORMAT [12]): Z16 holds an unsigned float with a
// 4-bit exponent (bias 7) and a 12-bit mantissa, 0 or 2^-6 .. 511.9375;
// Z24 the upper 24 bits of a positive fp32 (8-bit exponent, 16-bit
// mantissa).  Both order as their bits.  Values are truncated (xemu's
// convert_f16_to_float / convert_f24_to_float inverted).  A value whose
// exponent field would be 0 (Z16 below 2^-6, Z24 an fp32 denormal) is
// stored as 0 (Depth_buffer DepthFmt_z16_*_FZy_M00000f: the quads at
// 2^-7 .. 2^-6 pass LESS against a cleared 0xF).
uint zeta_float_encode(float z, uint kind) {
    uint b = floatBitsToUint(max(z, 0.0));
    if (kind == 1u) return z < 0.015625 ? 0u : min((b - 0x3C000000u) >> 11, 0xFFFFu);
    return b < 0x00800000u ? 0u : min(b >> 7, 0xFFFFFFu);
}

// The fragment's depth in zeta units: Z16 0..0xFFFF, Z24 0..0xFFFFFF, or
// the float encodings.  The vertex shader maps the clip range [CLIP_MIN,
// CLIP_MAX] to [0, 1]; with Z_PERSPECTIVE (w-buffering) the value is the
// interpolated w.  Polygon offset (see polygon_offset()) is added in zeta
// units.
float g_zoffset = 0.0;
// The fragment's 1 / w: gl_FragCoord.w, unless CONTROL0
// TEXTURE_PERSPECTIVE_ENABLE is off (the vertex shader then draws with
// w = 1 and passes 1 / w linearly).
float frag_rw() {
    return (vs_read(0x0290u) & 0x100000u) != 0u ? gl_FragCoord.w : v_rw;
}
bool g_zclamped = false;     // depth_range_test(): the clamped depth replaces it
float g_zclamp_value = 0.0;
uint fragment_depth(uint kind, uint control0) {
    float zmin = uintBitsToFloat(vs_read(0x0394u)), zmax = uintBitsToFloat(vs_read(0x0398u));
    float z = (control0 & 0x10000u) != 0u ? 1.0 / frag_rw()
                                          : zmin + gl_FragCoord.z * (zmax - zmin);
    if (v_zok == 2.0 && (control0 & 0x10000u) == 0u) z = v_zlo;   // float zeta: screen z (vertex shader)
    z = g_zclamped ? g_zclamp_value : z + g_zoffset;
    if ((control0 & 0x1000u) != 0u)
        return zeta_float_encode(min(z, kind == 1u ? ZETA_F16_MAX : ZETA_F24_MAX), kind);
    float limit = kind == 1u ? 65535.0 : 16777215.0;
    // Exact depth: the reference's integer part plus the floored small
    // remainder (see the vertex shader), unless clamped or w-buffered.
    if (v_zok != 0.0 && !g_zclamped && (control0 & 0x10000u) == 0u) {
        int zi = int(v_zhi) + int(floor(v_zlo + g_zoffset));
        return uint(clamp(zi, 0, int(limit)));
    }
    return uint(clamp(z, 0.0, limit));
}

// The raster operations proper: depth / stencil, the occlusion count,
// blending and the colour mask, on the zeta and colour targets.  Called
// inside the pixel interlock (portable build: the pixel's spinlock).
void raster_ops(ivec2 p, vec4 color, bool live, uint x, uint zkind, bool depth_test,
                bool stencil_test, uint control0) {
    if (live && (depth_test || stencil_test)) {
        uint word = imageLoad(zt, p).r;
        uint zbuf = zkind == 1u ? word & 0xFFFFu : word >> 8;
        uint sbuf = zkind == 1u ? 0u : word & 0xFFu;
        uint z = !g_depth_replace ? fragment_depth(zkind, control0)
               : (control0 & 0x1000u) != 0u
                   ? zeta_float_encode(clamp(g_depth_value, 0.0, zkind == 1u ? ZETA_F16_MAX : ZETA_F24_MAX), zkind)
                   : uint(clamp(g_depth_value, 0.0, zkind == 1u ? 65535.0 : 16777215.0));
        bool zpass = !depth_test || compare(ds(g_draw, 17u), z, zbuf);
        uint snew = sbuf;
        if (stencil_test) {
            uint ref = gpu.data[x + EXT_STENCIL_FUNC + 1u] & 0xFFu;
            uint fmask = gpu.data[x + EXT_STENCIL_FUNC + 2u] & 0xFFu;
            bool spass = compare(gpu.data[x + EXT_STENCIL_FUNC], ref & fmask, sbuf & fmask);
            uint op = !spass ? gpu.data[x + EXT_STENCIL_FUNC + 3u]
                    : !zpass ? gpu.data[x + EXT_STENCIL_FUNC + 4u]
                             : gpu.data[x + EXT_STENCIL_FUNC + 5u];
            if ((control0 & 1u) != 0u) {            // STENCIL_WRITE_ENABLE
                uint wmask = gpu.data[x + EXT_STENCIL_MASK] & 0xFFu;
                snew = (sbuf & ~wmask) | (stencil_op(op, sbuf, ref) & wmask);
            }
            if (!spass) zpass = false;
        }
        uint znew = zpass && depth_test && ds(g_draw, 18u) != 0u ? z : zbuf;
        uint nword = zkind == 1u ? (word & 0xFFFF0000u) | znew : (znew << 8) | snew;
        if (nword != word) imageStore(zt, p, uvec4(nword));
        live = zpass;
    }
    // Occlusion query: a sample that passed the depth / stencil tests (the
    // render target's pixel of it at the top left of its scale × scale
    // block, so that it counts once whatever the render scale).
    if (live && (dext(g_draw, EXT_TWO_SIDE_LIGHT) & 2u) != 0u &&
        p.x % int(max(scale, 1u)) == 0 && p.y % int(max(scale, 1u)) == 0)
        atomicAdd(gpu_rw.data[CTL_ZPASS_COUNT], 1u);
    if (live) {
        uint mask = ds(g_draw, 19u);   // SET_COLOR_MASK: A [24], R [16], G [8], B [0]
        bvec4 wm = bvec4((mask & 0x10000u) != 0u, (mask & 0x100u) != 0u,
                         (mask & 1u) != 0u, (mask & 0x1000000u) != 0u);
        if (any(wm)) {
            vec4 dst = imageLoad(rt, p);
            uint sfmt = ds(g_draw, DS_SURFACE_FORMAT) & 0xFu;
            bool no_alpha = surface_drawn_flag(sfmt);
            if (no_alpha) dst.a = 1.0;              // (the target's alpha: the drawn mark)
            vec4 src = color;
            if (ds(g_draw, 12u) != 0u) {            // SET_BLEND_ENABLE
                color = blend_source(color, sfmt);
                vec4 k = unpack_color(gpu.data[x + EXT_BLEND_COLOR]);
                src = blend(ds(g_draw, 15u), color, blend_factor(ds(g_draw, 13u), color, dst, k),
                            dst, blend_factor(ds(g_draw, 14u), color, dst, k));
            }
            src = surface_quantize(src, sfmt);
            vec4 o = mix(dst, src, vec4(wm));
            if (no_alpha) o.a = 1.0;                // drawn
            imageStore(rt, p, o);
        }
    }
}

// Polygon offset: SET_POLYGON_OFFSET_BIAS + _SCALE_FACTOR × the depth slope
// (the larger of |dz/dx| and |dz/dy|, zeta units per surface pixel), for
// polygons whose fill mode has its SET_POLY_OFFSET_*_ENABLE set.  With
// w-buffering the slope is constant per triangle (v_wslope, see
// w_offset_slope() in the vertex shader; fill modes: that of 1/w scaled
// by w², as xemu).  Points and lines take no offset.  Called in uniform
// control flow (derivatives).
float polygon_offset(uint prim, uint control0) {
    bool front = gl_FrontFacing == (dext(g_draw, EXT_FRONT_FACE) == 0x901u);
    uint pmode = vs_read(front ? 0x038Cu : 0x0390u);        // SET_FRONT / BACK_POLYGON_MODE
    uint en = vs_read(pmode == 0x1B00u ? 0x0330u : pmode == 0x1B01u ? 0x0334u : 0x0338u);
    bool wbuf = (control0 & 0x10000u) != 0u;
    float zmin = uintBitsToFloat(vs_read(0x0394u)), zmax = uintBitsToFloat(vs_read(0x0398u));
    float v = wbuf ? frag_rw() : gl_FragCoord.z * (zmax - zmin);
    float slope = max(abs(dFdx(v)), abs(dFdy(v))) * float(max(scale, 1u));
    if (wbuf) slope /= frag_rw() * frag_rw();
    if (prim <= 4u || en == 0u) return 0.0;
    if (wbuf && pmode == 0x1B02u) slope = v_wslope;
    return uintBitsToFloat(vs_read(0x0388u)) + uintBitsToFloat(vs_read(0x0384u)) * slope;
}

// The clip range test (without Vulkan clipping at the depth range, see
// depth_unclipped): a depth (w with w-buffering, polygon offset included)
// outside [CLIP_MIN, CLIP_MAX] culls the fragment, or with
// ZMIN_MAX_CONTROL ZCLAMP_EN CLAMP [7:4] is clamped to the range.  Returns
// whether the fragment survives.
bool depth_range_test(uint control0) {
    if (depth_unclipped == 0u || g_depth_replace) return true;
    float zmin = uintBitsToFloat(vs_read(0x0394u)), zmax = uintBitsToFloat(vs_read(0x0398u));
    float z = ((control0 & 0x10000u) != 0u ? 1.0 / frag_rw() : zmin + v_zn * (zmax - zmin)) + g_zoffset;
    if (z >= zmin && z <= zmax) return true;
    if (((vs_read(0x1D78u) >> 4) & 0xFu) != 1u) return false;   // ZCLAMP_EN CULL
    g_zclamped = true;
    g_zclamp_value = clamp(z, zmin, zmax);
    return true;
}

// Window clip: SET_WINDOW_CLIP_HORIZONTAL / _VERTICAL [i] hold rectangle
// i's inclusive minimum [11:0] and maximum [27:16] in surface pixels.
// SET_WINDOW_CLIP_TYPE 0 (inclusive) draws inside any rectangle, 1
// (exclusive) only outside all of them.
bool window_clip_pass(ivec2 p) {
    uvec2 f = aa_factor(ds(g_draw, DS_SURFACE_FORMAT)) * max(scale, 1u);
    uvec2 q = uvec2(p) / f;
    bool inside = false;
    for (uint i = 0u; i < 8u; i++) {
        uint h = vs_read(0x02C0u + i * 4u), v = vs_read(0x02E0u + i * 4u);
        inside = inside || (q.x >= (h & 0xFFFu) && q.x <= ((h >> 16) & 0xFFFu) &&
                            q.y >= (v & 0xFFFu) && q.y <= ((v >> 16) & 0xFFFu));
    }
    return (vs_read(0x02B4u) & 1u) != 0u ? !inside : inside;
}

// SET_SMOOTHING_CONTROL (0x1D7C): sample write masks [31:16] (a nibble
// per pixel of each 2x2 pixel block, aligned to the surface's pixels:
// top left, top right, bottom left, bottom right; bit per sample: 1 for
// one sample per pixel, left 1 / right 2 for CENTER_CORNER_2, TL 1 / TR 2 /
// BL 4 / BR 8 for SQUARE_OFFSET_4), alpha to coverage [7:4] and alpha
// opaque [11:8], applied whatever the multisample enable bit [3:0]
// (Smoothing_control SampleMask*, AlphaToCoverage*, AlphaOpaque*).  Alpha
// to coverage writes round(alpha * N / 255) of a block's N samples: pixels
// in the order top left, bottom right, top right, bottom left, by sample
// groups (bottom right, bottom left, top right, top left samples; right
// then left).  Alpha opaque then makes the alpha 1 before blending.  (0,
// as before any SET_SMOOTHING_CONTROL, is left out: pbkit and D3D set it.)
void smoothing_control(ivec2 p, inout vec4 color, inout bool live) {
    uint smc = vs_read(0x1D7Cu);
    if (smc == 0u) return;
    uvec2 aaf = aa_factor(ds(g_draw, DS_SURFACE_FORMAT));
    uvec2 sp = uvec2(p) / max(scale, 1u);
    uvec2 px = sp / aaf, sub = sp % aaf;
    uint sbit = sub.x + sub.y * 2u;
    uint bp = (px.x & 1u) + (px.y & 1u) * 2u;
    if (((smc >> (16u + bp * 4u + sbit)) & 1u) == 0u) live = false;
    if ((smc & 0xF0u) != 0u) {
        uint n = aaf.x * aaf.y * 4u;
        uint ab = uint(round(clamp(color.a, 0.0, 1.0) * 255.0));
        uint k = (2u * ab * n + 255u) / 510u;
        uint prank = bp == 0u ? 0u : bp == 3u ? 1u : bp == 1u ? 2u : 3u;
        uint grank = n == 16u ? 3u - sbit : n == 8u ? 1u - sbit : 0u;
        if (grank * 4u + prank >= k) live = false;
    }
    if ((smc & 0xF00u) != 0u) color.a = 1.0;
}

void main() {
    g_draw = v_draw_idx;
    select_vstate(g_draw);
    uint control = ds(g_draw, DS_COMBINER_CONTROL);
    uint stages = clamp(control & 0xFFu, 1u, 8u);
    bool factor0_per_stage = (control & 0x1000u) != 0u;
    bool factor1_per_stage = (control & 0x10000u) != 0u;
    bool mux_msb = (control & 0x100u) != 0u;

    for (uint i = 0u; i < 16u; i++) regs[i] = vec4(0.0);
    // SET_FOG_COLOR is ABGR.
    // Fog: the factor of the interpolated distance (see fog_output() in the
    // vertex shader), clamped to [0, 1] (before the mix: an infinite
    // factor, as EXP gives for a large t, would make it NaN).
    float fog = mix(clamp(fog_curve(v_fog.x), 0.0, 1.0), v_fog.z, v_fog.y);
    // The fog factor is truncated to 8 bits (fog_exceptional_value
    // FogQuant-linear, hardware: (k + 0.75) / 255 reads k).
    regs[3] = vec4(q8(vec4(unpack_color(ds(g_draw, DS_FOG_COLOR)).bgr, 0.0)).rgb, floor(fog * 255.0 + 0.001) / 255.0);
    // Two-sided lighting: back-facing primitives take the back colours
    // (NV2A FRONT_FACE CW = 0x900, CCW = 0x901; see the cull test).
    bool front_facing = (gpu.data[DRAW_EXT_DW + g_draw * DRAW_EXT_DWORDS + EXT_FRONT_FACE] == 0x901u) == gl_FrontFacing;
    if (ds(g_draw, DS_PRIMITIVE) <= 4u) front_facing = true;   // points and lines
    bool back_colors = (dext(g_draw, EXT_TWO_SIDE_LIGHT) & 1u) != 0u && !front_facing;
    regs[4] = q8(back_colors ? v_bcolor0 : v_color0);
    regs[5] = q8(back_colors ? v_bcolor1 : v_color1);
    // Point sprites (SET_POINT_SMOOTH_ENABLE, points): only texture
    // coordinate 3 becomes the position within the point, (s, t, 1, 1), as
    // xemu's psh.c; so are polygons in POINT fill mode.
    uint prim = ds(g_draw, DS_PRIMITIVE);
    // Polygons in LINE / POINT fill mode are drawn as lines / points (the
    // vertex shader culls them and picks their colours by their facing).
    uint fill = prim >= 5u ? vs_read(0x038Cu) : 0x1B02u;
    bool fill_mode = fill == 0x1B00u || fill == 0x1B01u;
    bool sprite = (prim == 1u || fill == 0x1B00u) && vs_read(NV097_SET_POINT_SMOOTH_ENABLE) != 0u;
    vec4 tc[4] = vec4[4](v_tex0, v_tex1, v_tex2, sprite ? vec4(v_point, 1.0, 1.0) : v_tex3);
    vec4 tex[4] = vec4[4](vec4(0.0), vec4(0.0), vec4(0.0), vec4(0.0));
    texture_stages(tc, tex);
    for (uint t = 0u; t < 4u; t++) tex[t] = q9(tex[t]);   // (signed texels: n / 127)
    regs[8]  = tex[0];
    regs[9]  = tex[1];
    regs[10] = tex[2];
    regs[11] = tex[3];
    regs[12].a = regs[8].a;   // r0.a starts as t0.a (1.0 when stage 0 is NONE)

    [[dont_unroll]] for (uint s = 0u; s < stages; s++) {
        regs[1] = unpack_color(ds(g_draw, DS_FACTOR0 + (factor0_per_stage ? s : 0u)));
        regs[2] = unpack_color(ds(g_draw, DS_FACTOR1 + (factor1_per_stage ? s : 0u)));
        uint cicw = ds(g_draw, DS_COLOR_ICW + s), cocw = ds(g_draw, DS_COLOR_OCW + s);
        uint aicw = ds(g_draw, DS_ALPHA_ICW + s), aocw = ds(g_draw, DS_ALPHA_OCW + s);
        bool mux_sel = mux_msb ? regs[12].a >= 0.5 : (uint(regs[12].a * 255.0 + 0.5) & 1u) != 0u;

        // RGB: AB, CD, AB+CD or mux.
        vec3 A = color_input(cicw >> 24).rgb, B = color_input((cicw >> 16) & 0xFFu).rgb;
        vec3 C = color_input((cicw >> 8) & 0xFFu).rgb, D = color_input(cicw & 0xFFu).rgb;
        vec3 ab = (cocw & 0x2000u) != 0u ? vec3(dot(A, B)) : A * B;
        vec3 cd = (cocw & 0x1000u) != 0u ? vec3(dot(C, D)) : C * D;
        vec3 sum = (cocw & 0x4000u) != 0u ? (mux_sel ? cd : ab) : ab + cd;
        uint cmap = (cocw >> 15) & 7u;
        ab  = q9(output_mapping(vec4(ab, 0.0), cmap).rgb);
        cd  = q9(output_mapping(vec4(cd, 0.0), cmap).rgb);
        sum = q9(output_mapping(vec4(sum, 0.0), cmap).rgb);

        // Alpha.
        float aA = alpha_input(aicw >> 24), aB = alpha_input((aicw >> 16) & 0xFFu);
        float aC = alpha_input((aicw >> 8) & 0xFFu), aD = alpha_input(aicw & 0xFFu);
        float aab = aA * aB, acd = aC * aD;
        float asum = (aocw & 0x4000u) != 0u ? (mux_sel ? acd : aab) : aab + acd;
        uint amap = (aocw >> 15) & 7u;
        aab  = q9(output_mapping(vec4(aab), amap).x);
        acd  = q9(output_mapping(vec4(acd), amap).x);
        asum = q9(output_mapping(vec4(asum), amap).x);

        // Writes (register 0 = discard).  AB/CD "blue to alpha" flags.
        uint cd_dst = cocw & 0xFu, ab_dst = (cocw >> 4) & 0xFu, sum_dst = (cocw >> 8) & 0xFu;
        // Outputs naming the same register: CD wins, also over AB + SUM
        // with CD discarded (Combiner SameDestination, hardware: every
        // quad shows CD).
        if (sum_dst != 0u) regs[sum_dst].rgb = sum;
        if (ab_dst != 0u)  regs[ab_dst].rgb = ab;
        if (cd_dst != 0u)  regs[cd_dst].rgb = cd;
        if (ab_dst != 0u && ab_dst == sum_dst) regs[ab_dst].rgb = cd;
        uint acd_dst = aocw & 0xFu, aab_dst = (aocw >> 4) & 0xFu, asum_dst = (aocw >> 8) & 0xFu;
        if (asum_dst != 0u) regs[asum_dst].a = asum;
        if (aab_dst != 0u)  regs[aab_dst].a = aab;
        if (acd_dst != 0u)  regs[acd_dst].a = acd;
        if (aab_dst != 0u && aab_dst == asum_dst) regs[aab_dst].a = acd;
        if ((cocw & 0x80000u) != 0u && ab_dst != 0u) regs[ab_dst].a = ab.b;
        if ((cocw & 0x40000u) != 0u && cd_dst != 0u) regs[cd_dst].a = cd.b;
    }

    // Final combiner: RGB = A·B + (1 − A)·C + D, alpha = G; E·F and
    // V1 + R0 are available as registers 15 and 14.  Its constants are
    // SET_SPECULAR_FOG_FACTOR 0 / 1.
    regs[1] = unpack_color(dext(g_draw, EXT_SPEC_FOG_FACTOR));
    regs[2] = unpack_color(dext(g_draw, EXT_SPEC_FOG_FACTOR + 1u));
    uint cw0 = ds(g_draw, DS_SPEC_FOG_CW0), cw1 = ds(g_draw, DS_SPEC_FOG_CW1);
    vec4 e = color_input(cw1 >> 24), f = color_input((cw1 >> 16) & 0xFFu);
    regs[15] = vec4(q9(e.rgb * f.rgb), 0.0);
    // CW1 [7]: clamp V1 + R0; [6] / [5]: complement V1 / R0 (unsigned
    // invert) in the sum.
    vec3 v1 = (cw1 & 0x40u) != 0u ? 1.0 - clamp(regs[5].rgb, 0.0, 1.0) : regs[5].rgb;
    vec3 r0 = (cw1 & 0x20u) != 0u ? 1.0 - clamp(regs[12].rgb, 0.0, 1.0) : regs[12].rgb;
    vec3 vr = v1 + r0;
    regs[14] = vec4((cw1 & 0x80u) != 0u ? clamp(vr, 0.0, 1.0) : vr, 0.0);
    vec3 fa = color_input(cw0 >> 24).rgb, fb = color_input((cw0 >> 16) & 0xFFu).rgb;
    vec3 fc = color_input((cw0 >> 8) & 0xFFu).rgb, fd = color_input(cw0 & 0xFFu).rgb;
    vec3 rgb = fa * fb + (1.0 - fa) * fc + fd;
    float alpha = alpha_input((cw1 >> 8) & 0xFFu);
    vec4 color = csc(q8(vec4(rgb, alpha)));
    // Smoothed lines (see the vertex shader): alpha times the coverage.
    if (v_lsmooth.y > 0.0) color.a *= clamp(v_lsmooth.y - abs(v_lsmooth.x), 0.0, 1.0);

    // ---- Raster operations ----
    uint x = DRAW_EXT_DW + g_draw * DRAW_EXT_DWORDS;
    bool live = !g_clip_kill;
    if (gpu.data[x + EXT_CULL_ENABLE] != 0u && prim > 4u && !fill_mode) {   // (points and lines: never)
        // gl_FrontFacing: counter-clockwise as seen on screen (the
        // pipeline's front face is VK_FRONT_FACE_COUNTER_CLOCKWISE, whose
        // area sign accounts for y pointing down); NV2A FRONT_FACE CW =
        // 0x900, CCW = 0x901; CULL_FACE FRONT 0x404, BACK 0x405,
        // FRONT_AND_BACK 0x408.
        bool front = (gpu.data[x + EXT_FRONT_FACE] == 0x901u) == gl_FrontFacing;
        uint cf = gpu.data[x + EXT_CULL_FACE];
        if (cf == 0x408u || (cf == 0x404u && front) || (cf == 0x405u && !front)) live = false;
    }
    if (gpu.data[x + EXT_ALPHA_TEST] != 0u &&
        !compare(gpu.data[x + EXT_ALPHA_FUNC], uint(round(color.a * 255.0)),
                 gpu.data[x + EXT_ALPHA_REF] & 0xFFu))
        live = false;

    ivec2 p = ivec2(gl_FragCoord.xy);
    if (!window_clip_pass(p)) live = false;
    smoothing_control(p, color, live);
    uint zkind = gpu.data[x + EXT_ZETA_KIND];
    bool depth_test = ds(g_draw, 16u) != 0u && zkind != 0u;
    bool stencil_test = gpu.data[x + EXT_STENCIL_TEST] != 0u && zkind == 2u;
    uint control0 = gpu.data[x + EXT_CONTROL0];
    g_zoffset = polygon_offset(prim, control0);
    if (!depth_range_test(control0)) live = false;

#ifndef NV2A_PORTABLE
    beginInvocationInterlockARB();
    raster_ops(p, color, live, x, zkind, depth_test, stencil_test, control0);
    endInvocationInterlockARB();
#else
    // Only fragments still alive touch the targets, and no helper
    // invocations (their atomics are not performed and return undefined
    // values: they could spin).  The holder does its work inside the
    // iteration that took the lock (no lane waits on a lane parked at a
    // reconvergence point).
    if (live && !gl_HelperInvocation) {
        ivec2 lp = ivec2(p.x >> 5, p.y);
        uint bit = 1u << (uint(p.x) & 31u);
        for (uint spin = 0u; ; ++spin) {
            bool got = (imageAtomicOr(lk, lp, bit) & bit) == 0u;
            if (got || spin >= SPIN_LIMIT) {
                memoryBarrierImage();
                raster_ops(p, color, live, x, zkind, depth_test, stencil_test, control0);
                memoryBarrierImage();
                if (got) imageAtomicAnd(lk, lp, ~bit);
                break;
            }
        }
    }
#endif
}
