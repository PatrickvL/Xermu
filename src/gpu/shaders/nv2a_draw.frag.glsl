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
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_ARB_fragment_shader_interlock : require
#include "nv2a_common.glsl"

layout(pixel_interlock_ordered) in;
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

layout(push_constant) uniform PushConstants {
    uint rt_width;
    uint rt_height;
    uint scale;
    uint pc_pad0;
};

uint g_draw;
const uint NV097_SET_POINT_SMOOTH_ENABLE = 0x031C;

// ===================== Texture decode ======================================
// NV097_SET_TEXTURE_FORMAT: [1:0] DMA context, [2] cube map, [7:4]
// dimensionality, [15:8] colour format, [19:16] mip levels, [23:20] log2 U,
// [27:24] log2 V.  Linear (LIN_*) formats take their size from IMAGE_RECT
// and their pitch from CONTROL1 [31:16], and are addressed in texels.

bool is_linear(uint cf) {
    return (cf >= 0x10u && cf <= 0x18u) || (cf >= 0x1Bu && cf <= 0x20u) ||
           cf == 0x2Eu || cf == 0x30u || cf == 0x31u || (cf >= 0x35u && cf <= 0x37u) ||
           cf == 0x3Fu || cf == 0x40u || cf == 0x41u;
}

uint bytes_per_texel(uint cf) {
    switch (cf) {
    case 0x00u: case 0x01u: case 0x13u: case 0x19u: case 0x1Bu: case 0x1Fu:
    case 0x0Bu:                                   // Y8, AY8, A8, P8
        return 1u;
    case 0x02u: case 0x03u: case 0x04u: case 0x05u: case 0x10u: case 0x11u:
    case 0x1Au: case 0x1Cu: case 0x1Du: case 0x20u: case 0x27u: case 0x28u:
        return 2u;
    default:
        return 4u;
    }
}

// Swizzled offset of texel (x, y, z): the coordinate bits interleaved
// (x, y, z order), each axis contributing log2 of its size.
uint swizzle_offset(uint x, uint y, uint z, uint lw, uint lh, uint ld) {
    uint off = 0u, bit = 0u;
    for (uint i = 0u; i < 12u; i++) {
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

// The sampled stage's texture (set by sample_stage()).
struct TexState {
    uint cf, bpp, base, levels, dims, pitch, palette;
    uvec3 size;            // level 0
    bool lin, dxt, cube;
};
TexState g_tex;

// Bytes of one level of one face.
uint level_bytes(uint l) {
    uvec3 s = max(g_tex.size >> l, uvec3(1u));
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
    case 0x19u: case 0x1Fu:                                    // A8
        return vec4(0.0, 0.0, 0.0, float(v) / 255.0);
    case 0x1Au: case 0x20u:                                    // A8Y8
        return vec4(vec3(float(v & 0xFFu)), float(v >> 8)) / 255.0;
    case 0x3Au: case 0x3Fu:                                    // A8B8G8R8
        return vec4(v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, v >> 24) / 255.0;
    case 0x0Bu: {                                              // P8: A8R8G8B8 palette
        uint e = ram_read32(g_tex.palette + v * 4u);
        return vec4((e >> 16) & 0xFFu, (e >> 8) & 0xFFu, e & 0xFFu, e >> 24) / 255.0;
    }
    default:                                                   // A8R8G8B8 and the rest
        return vec4((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, v >> 24) / 255.0;
    }
}

// Wrap modes (SET_TEXTURE_ADDRESS, 4 bits per axis): 1 = wrap, 2 = mirror,
// 3 = clamp to edge, 4 = border, 5 = clamp.
int address(int c, int size, uint mode) {
    if (mode == 1u) return ((c % size) + size) % size;
    if (mode == 2u) {
        int p = ((c % (2 * size)) + 2 * size) % (2 * size);
        return p < size ? p : 2 * size - 1 - p;
    }
    return clamp(c, 0, size - 1);
}

// One level, point or (bi/tri)linear: `p` in the level's texel units.
vec4 sample_level(uint face, uint level, vec3 p, bool linear, uvec3 modes) {
    uvec3 s = max(g_tex.size >> level, uvec3(1u));
    uint base = level_base(face, level);
    ivec3 is = ivec3(s);
    bool vol = g_tex.dims == 3u;
    if (!linear) {
        ivec3 i = ivec3(floor(p));
        return texel(base, uint(address(i.x, is.x, modes.x)), uint(address(i.y, is.y, modes.y)),
                     vol ? uint(address(i.z, is.z, modes.z)) : 0u, s);
    }
    vec3 q = p - 0.5;
    ivec3 i0 = ivec3(floor(q));
    vec3 f = q - vec3(i0);
    uint x0 = uint(address(i0.x, is.x, modes.x)), x1 = uint(address(i0.x + 1, is.x, modes.x));
    uint y0 = uint(address(i0.y, is.y, modes.y)), y1 = uint(address(i0.y + 1, is.y, modes.y));
    uint z0 = vol ? uint(address(i0.z, is.z, modes.z)) : 0u;
    vec4 r = mix(mix(texel(base, x0, y0, z0, s), texel(base, x1, y0, z0, s), f.x),
                 mix(texel(base, x0, y1, z0, s), texel(base, x1, y1, z0, s), f.x), f.y);
    if (vol && s.z > 1u) {
        uint z1 = uint(address(i0.z + 1, is.z, modes.z));
        vec4 r1 = mix(mix(texel(base, x0, y0, z1, s), texel(base, x1, y0, z1, s), f.x),
                      mix(texel(base, x0, y1, z1, s), texel(base, x1, y1, z1, s), f.x), f.y);
        r = mix(r, r1, f.z);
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
    ma = max(ma, 1e-30);
    st = vec2(sc, tc) / ma * 0.5 + 0.5;
    return face;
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
    g_tex.dxt = g_tex.cf == 0x0Cu || g_tex.cf == 0x0Eu || g_tex.cf == 0x0Fu;
    g_tex.levels = g_tex.lin ? 1u : max((fmt >> 16) & 0xFu, 1u);
    g_tex.pitch = dext(g_draw, EXT_TEX_CONTROL1 + t) >> 16;
    g_tex.palette = dext(g_draw, EXT_TEX_PALETTE + t) & ~63u;

    vec3 uvw;
    uint face = 0u;
    if (mode == 3u) {
        vec2 st;
        face = cube_face(tc.xyz, st);
        uvw = vec3(st, 0.0);
    } else {
        uvw = tc.xyz;
        if (tc.w != 0.0 && tc.w != 1.0) uvw /= tc.w;
    }
    if (g_tex.lin) {
        uint rect = ds(g_draw, DS_TEX_IMAGE_RECT + t);
        g_tex.size = uvec3(max(rect >> 16, 1u), max(rect & 0xFFFFu, 1u), 1u);
        uvw.xy /= vec2(g_tex.size.xy);   // linear textures are addressed in texels
    } else {
        g_tex.size = uvec3(1u << ((fmt >> 20) & 0xFu), 1u << ((fmt >> 24) & 0xFu),
                           g_tex.dims == 3u ? 1u << (fmt >> 28) : 1u);
    }
    uint am = dext(g_draw, EXT_TEX_ADDRESS + t);
    uvec3 modes = mode == 3u ? uvec3(3u) : uvec3(am & 0xFu, (am >> 8) & 0xFu, (am >> 16) & 0xFu);

    vec3 p0 = uvw * vec3(g_tex.size);
    vec3 dx = dFdx(p0), dy = dFdy(p0);
    if (g_tex.dims != 3u) { dx.z = 0.0; dy.z = 0.0; }
    float rho = max(length(dx), length(dy));
    uint filt = ds(g_draw, DS_TEX_FILTER + t);
    uint c0 = ds(g_draw, DS_TEX_CONTROL0 + t);
    float bias = float(int(filt << 19) >> 19) / 256.0;
    float lod = (rho > 0.0 ? log2(rho) : -32.0) + bias;
    uint minf = (filt >> 16) & 0xFFu, magf = (filt >> 24) & 0xFu;
    if (lod <= 0.0 || minf <= 2u || minf == 7u) {
        bool linear = lod <= 0.0 ? magf != 1u : minf != 1u;
        return sample_level(face, 0u, p0, linear, modes);
    }
    float max_lod = min(float((c0 >> 6) & 0xFFFu) / 256.0, float(g_tex.levels - 1u));
    float min_lod = float((c0 >> 18) & 0xFFFu) / 256.0;
    lod = clamp(lod, min(min_lod, max_lod), max_lod);
    bool linear = minf == 4u || minf == 6u;
    if (minf <= 4u) {                                   // *_MIPMAP_NEAREST
        uint l = uint(floor(lod + 0.5));
        return sample_level(face, l, p0 / float(1u << l), linear, modes);
    }
    uint l0 = uint(floor(lod)), l1 = min(l0 + 1u, g_tex.levels - 1u);
    vec4 a = sample_level(face, l0, p0 / float(1u << l0), linear, modes);
    vec4 b = sample_level(face, l1, p0 / float(1u << l1), linear, modes);
    return mix(a, b, fract(lod));
}

// Texture stage t: SET_SHADER_STAGE_PROGRAM selects the stage mode (0 =
// none, 1 = 2D projective, 2 = 3D projective, 3 = cube, 4 = pass-through,
// 5 = clip plane,
// others: dependent reads, not supported yet → 2D); CONTROL0 bit 30
// enables it.
bool g_clip_kill = false;

vec4 texture_stage(uint t, vec4 tc) {
    uint mode = (dext(g_draw, EXT_SHADER_STAGES) >> (t * 5u)) & 0x1Fu;
    if (mode == 0u) return vec4(0.0);
    if (mode == 4u) return clamp(tc, 0.0, 1.0);
    if (mode == 5u) {
        // CLIP_PLANE: the fragment dies where a coordinate is < 0, or with
        // SET_SHADER_CLIP_PLANE_MODE's bit (4·t + component) set, >= 0.
        uint cmp = dext(g_draw, EXT_CLIP_PLANE_MODE) >> (t * 4u);
        for (uint c = 0u; c < 4u; c++)
            if (((cmp >> c) & 1u) != 0u ? tc[c] >= 0.0 : tc[c] < 0.0) g_clip_kill = true;
        return vec4(0.0);
    }
    if ((ds(g_draw, DS_TEX_CONTROL0 + t) & 0x40000000u) == 0u) return vec4(0.0);
    return sample_stage(t, tc, mode == 2u || mode == 3u ? mode : 1u);
}

// ===================== Register combiners ==================================

vec4 regs[16];

vec4 unpack_color(uint c) {
    return vec4((c >> 16) & 0xFFu, (c >> 8) & 0xFFu, c & 0xFFu, c >> 24) / 255.0;
}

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

vec4 blend(uint eq, vec4 s, vec4 sf, vec4 d, vec4 df) {
    switch (eq) {
    case 0x800Au: return s * sf - d * df;             // SUBTRACT
    case 0x800Bu: return d * df - s * sf;             // REVERSE_SUBTRACT
    case 0x8007u: return min(s, d);                   // MIN
    case 0x8008u: return max(s, d);                   // MAX
    case 0xF005u: return d * df - s * sf + 0.5;       // REVERSE_SUBTRACT_SIGNED
    case 0xF006u: return s * sf + d * df - 0.5;       // ADD_SIGNED
    default:      return s * sf + d * df;             // ADD (0x8006)
    }
}

// The value the colour surface holds for `c` (its channel depth), kept
// expanded to 8 bits in the render target so that later reads (blending)
// see what the hardware would.
vec4 surface_quantize(vec4 c, uint fmt) {
    c = clamp(c, 0.0, 1.0);
    if (fmt == 3u) {                                    // R5G6B5
        uvec3 q = uvec3(round(c.rgb * vec3(31.0, 63.0, 31.0)));
        return vec4(expand5(q.r), expand6(q.g), expand5(q.b), 255u) / 255.0;
    }
    if (fmt <= 2u) {                                    // X1R5G5B5
        uvec3 q = uvec3(round(c.rgb * 31.0));
        return vec4(expand5(q.r), expand5(q.g), expand5(q.b), 255u) / 255.0;
    }
    return c;
}

// The fragment's depth in zeta units: Z16 0..0xFFFF, Z24 0..0xFFFFFF.
// The vertex shader maps the clip range [CLIP_MIN, CLIP_MAX] to [0, 1];
// with Z_PERSPECTIVE (w-buffering) the value is the interpolated w.
uint fragment_depth(uint kind, uint control0) {
    float zmin = uintBitsToFloat(vs_read(0x0394u)), zmax = uintBitsToFloat(vs_read(0x0398u));
    float z = (control0 & 0x10000u) != 0u ? 1.0 / gl_FragCoord.w
                                          : zmin + gl_FragCoord.z * (zmax - zmin);
    float limit = kind == 1u ? 65535.0 : 16777215.0;
    return uint(clamp(z, 0.0, limit));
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
    regs[3] = vec4(unpack_color(ds(g_draw, DS_FOG_COLOR)).bgr, clamp(v_fog.x, 0.0, 1.0));
    // Two-sided lighting: back-facing primitives take the back colours
    // (NV2A FRONT_FACE CW = 0x900, CCW = 0x901; see the cull test).
    bool front_facing = (gpu.data[DRAW_EXT_DW + g_draw * DRAW_EXT_DWORDS + EXT_FRONT_FACE] == 0x901u) == gl_FrontFacing;
    if (ds(g_draw, DS_PRIMITIVE) <= 4u) front_facing = true;   // points and lines
    bool back_colors = dext(g_draw, EXT_TWO_SIDE_LIGHT) != 0u && !front_facing;
    regs[4] = back_colors ? v_bcolor0 : v_color0;
    regs[5] = back_colors ? v_bcolor1 : v_color1;
    // Point sprites (SET_POINT_SMOOTH_ENABLE): the texture coordinates are
    // the position within the point.
    uint prim = ds(g_draw, DS_PRIMITIVE);
    bool sprite = prim == 1u && vs_read(NV097_SET_POINT_SMOOTH_ENABLE) != 0u;
    vec4 sprite_tc = vec4(v_point, 0.0, 1.0);
    regs[8]  = texture_stage(0u, sprite ? sprite_tc : v_tex0);
    regs[9]  = texture_stage(1u, sprite ? sprite_tc : v_tex1);
    regs[10] = texture_stage(2u, sprite ? sprite_tc : v_tex2);
    regs[11] = texture_stage(3u, sprite ? sprite_tc : v_tex3);
    regs[12].a = regs[8].a;   // r0.a starts as t0.a

    for (uint s = 0u; s < stages; s++) {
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
        ab  = clamp(output_mapping(vec4(ab, 0.0), cmap).rgb, -1.0, 1.0);
        cd  = clamp(output_mapping(vec4(cd, 0.0), cmap).rgb, -1.0, 1.0);
        sum = clamp(output_mapping(vec4(sum, 0.0), cmap).rgb, -1.0, 1.0);

        // Alpha.
        float aA = alpha_input(aicw >> 24), aB = alpha_input((aicw >> 16) & 0xFFu);
        float aC = alpha_input((aicw >> 8) & 0xFFu), aD = alpha_input(aicw & 0xFFu);
        float aab = aA * aB, acd = aC * aD;
        float asum = (aocw & 0x4000u) != 0u ? (mux_sel ? acd : aab) : aab + acd;
        uint amap = (aocw >> 15) & 7u;
        aab  = clamp(output_mapping(vec4(aab), amap).x, -1.0, 1.0);
        acd  = clamp(output_mapping(vec4(acd), amap).x, -1.0, 1.0);
        asum = clamp(output_mapping(vec4(asum), amap).x, -1.0, 1.0);

        // Writes (register 0 = discard).  AB/CD "blue to alpha" flags.
        uint cd_dst = cocw & 0xFu, ab_dst = (cocw >> 4) & 0xFu, sum_dst = (cocw >> 8) & 0xFu;
        if (cd_dst != 0u)  regs[cd_dst].rgb = cd;
        if (ab_dst != 0u)  regs[ab_dst].rgb = ab;
        if (sum_dst != 0u) regs[sum_dst].rgb = sum;
        uint acd_dst = aocw & 0xFu, aab_dst = (aocw >> 4) & 0xFu, asum_dst = (aocw >> 8) & 0xFu;
        if (acd_dst != 0u)  regs[acd_dst].a = acd;
        if (aab_dst != 0u)  regs[aab_dst].a = aab;
        if (asum_dst != 0u) regs[asum_dst].a = asum;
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
    regs[15] = vec4(e.rgb * f.rgb, 0.0);
    // CW1 [7]: clamp V1 + R0.
    vec3 vr = regs[5].rgb + regs[12].rgb;
    regs[14] = vec4((cw1 & 0x80u) != 0u ? clamp(vr, 0.0, 1.0) : vr, 0.0);
    vec3 fa = color_input(cw0 >> 24).rgb, fb = color_input((cw0 >> 16) & 0xFFu).rgb;
    vec3 fc = color_input((cw0 >> 8) & 0xFFu).rgb, fd = color_input(cw0 & 0xFFu).rgb;
    vec3 rgb = fa * fb + (1.0 - fa) * fc + fd;
    float alpha = alpha_input((cw1 >> 8) & 0xFFu);
    vec4 color = clamp(vec4(rgb, alpha), 0.0, 1.0);

    // ---- Raster operations ----
    uint x = DRAW_EXT_DW + g_draw * DRAW_EXT_DWORDS;
    bool live = !g_clip_kill;
    if (gpu.data[x + EXT_CULL_ENABLE] != 0u && prim > 4u) {   // (points and lines: never)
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
    uint zkind = gpu.data[x + EXT_ZETA_KIND];
    bool depth_test = ds(g_draw, 16u) != 0u && zkind != 0u;
    bool stencil_test = gpu.data[x + EXT_STENCIL_TEST] != 0u && zkind == 2u;
    uint control0 = gpu.data[x + EXT_CONTROL0];

    beginInvocationInterlockARB();
    if (live && (depth_test || stencil_test)) {
        uint word = imageLoad(zt, p).r;
        uint zbuf = zkind == 1u ? word & 0xFFFFu : word >> 8;
        uint sbuf = zkind == 1u ? 0u : word & 0xFFu;
        uint z = fragment_depth(zkind, control0);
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
    if (live) {
        uint mask = ds(g_draw, 19u);   // SET_COLOR_MASK: A [24], R [16], G [8], B [0]
        bvec4 wm = bvec4((mask & 0x10000u) != 0u, (mask & 0x100u) != 0u,
                         (mask & 1u) != 0u, (mask & 0x1000000u) != 0u);
        if (any(wm)) {
            vec4 dst = imageLoad(rt, p);
            vec4 src = color;
            if (ds(g_draw, 12u) != 0u) {            // SET_BLEND_ENABLE
                vec4 k = unpack_color(gpu.data[x + EXT_BLEND_COLOR]);
                src = blend(ds(g_draw, 15u), color, blend_factor(ds(g_draw, 13u), color, dst, k),
                            dst, blend_factor(ds(g_draw, 14u), color, dst, k));
            }
            src = surface_quantize(src, ds(g_draw, DS_SURFACE_FORMAT) & 0xFu);
            imageStore(rt, p, mix(dst, src, vec4(wm)));
        }
    }
    endInvocationInterlockARB();
}
