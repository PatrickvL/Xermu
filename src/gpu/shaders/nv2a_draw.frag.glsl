// ---------------------------------------------------------------------------
// nv2a_draw.frag.glsl — NV2A texture stages + register combiners
// (ubershader).
//
// Texels are fetched from guest RAM through texel() — the single texture
// decode point (formats, swizzling, DXT) — and filtered per the stage's
// filter state.  The combiner encodings follow xemu's psh.c: input byte =
// register [3:0], alpha [4], mapping [7:5]; output word = CD [3:0], AB [7:4],
// SUM [11:8], CD dot [12], AB dot [13], mux [14], scale/bias [17:15].
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#include "nv2a_common.glsl"

layout(location = 0) in  vec4 v_color0;   // oD0 (diffuse)
layout(location = 1) in  vec4 v_color1;   // oD1 (specular)
layout(location = 2) in  vec4 v_tex0;
layout(location = 3) in  vec4 v_tex1;
layout(location = 4) in  vec4 v_tex2;
layout(location = 5) in  vec4 v_tex3;
layout(location = 6) in  vec4 v_fog;
layout(location = 7) flat in uint v_draw_idx;

layout(location = 0) out vec4 o_color;

uint g_draw;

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

uint swizzle_offset(uint x, uint y, uint lw, uint lh) {
    uint off = 0u, bit = 0u;
    for (uint i = 0u; i < 12u; i++) {
        if (i < lw) { off |= ((x >> i) & 1u) << bit; bit++; }
        if (i < lh) { off |= ((y >> i) & 1u) << bit; bit++; }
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

// The texel decode point: texel (x, y) of stage `t`'s level 0.
vec4 texel(uint t, uint x, uint y, uint w, uint h) {
    uint fmt = ds(g_draw, DS_TEX_FORMAT + t);
    uint cf = (fmt >> 8) & 0xFFu;
    uint base = ds(g_draw, DS_TEX_OFFSET + t);
    if (cf == 0x0Cu || cf == 0x0Eu || cf == 0x0Fu) {
        uint block_bytes = cf == 0x0Cu ? 8u : 16u;
        uint bw = max(w / 4u, 1u);
        uint addr = base + ((y / 4u) * bw + x / 4u) * block_bytes;
        return dxt_texel(cf, addr, x & 3u, y & 3u);
    }
    uint bpp = bytes_per_texel(cf);
    uint addr;
    if (is_linear(cf)) {
        uint pitch = dext(g_draw, EXT_TEX_CONTROL1 + t) >> 16;
        addr = base + y * pitch + x * bpp;
    } else {
        addr = base + swizzle_offset(x, y, (fmt >> 20) & 0xFu, (fmt >> 24) & 0xFu) * bpp;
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

vec4 sample_stage(uint t, vec4 tc) {
    uint fmt = ds(g_draw, DS_TEX_FORMAT + t);
    uint cf = (fmt >> 8) & 0xFFu;
    uint w, h;
    vec2 uv = tc.xy;
    if (tc.w != 0.0 && tc.w != 1.0) uv /= tc.w;
    if (is_linear(cf)) {
        uint rect = ds(g_draw, DS_TEX_IMAGE_RECT + t);
        w = max(rect >> 16, 1u);
        h = max(rect & 0xFFFFu, 1u);
        uv /= vec2(w, h);        // linear textures are addressed in texels
    } else {
        w = 1u << ((fmt >> 20) & 0xFu);
        h = 1u << ((fmt >> 24) & 0xFu);
    }
    uint addr_mode = dext(g_draw, EXT_TEX_ADDRESS + t);
    uint mu = addr_mode & 0xFu, mv = (addr_mode >> 8) & 0xFu;
    // SET_TEXTURE_FILTER [27:24] magnification: 1 = nearest, 2 = linear.
    uint filt = ds(g_draw, DS_TEX_FILTER + t);
    bool linear = ((filt >> 24) & 0xFu) != 1u;
    vec2 p = uv * vec2(w, h);
    if (!linear) {
        ivec2 i = ivec2(floor(p));
        return texel(t, uint(address(i.x, int(w), mu)), uint(address(i.y, int(h), mv)), w, h);
    }
    vec2 q = p - 0.5;
    ivec2 i0 = ivec2(floor(q));
    vec2 f = q - vec2(i0);
    uint x0 = uint(address(i0.x, int(w), mu)), x1 = uint(address(i0.x + 1, int(w), mu));
    uint y0 = uint(address(i0.y, int(h), mv)), y1 = uint(address(i0.y + 1, int(h), mv));
    vec4 a = mix(texel(t, x0, y0, w, h), texel(t, x1, y0, w, h), f.x);
    vec4 b = mix(texel(t, x0, y1, w, h), texel(t, x1, y1, w, h), f.x);
    return mix(a, b, f.y);
}

// Texture stage t: SET_SHADER_STAGE_PROGRAM selects the stage mode (0 =
// none, 1 = 2D projective, 2 = 3D, 3 = cube, 4 = pass-through, others:
// dependent reads, not supported yet → 2D); CONTROL0 bit 30 enables it.
vec4 texture_stage(uint t, vec4 tc) {
    uint mode = (dext(g_draw, EXT_SHADER_STAGES) >> (t * 5u)) & 0x1Fu;
    if (mode == 0u) return vec4(0.0);
    if (mode == 4u) return clamp(tc, 0.0, 1.0);
    if ((ds(g_draw, DS_TEX_CONTROL0 + t) & 0x40000000u) == 0u) return vec4(0.0);
    return sample_stage(t, tc);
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

void main() {
    g_draw = v_draw_idx;
    uint control = ds(g_draw, DS_COMBINER_CONTROL);
    uint stages = clamp(control & 0xFFu, 1u, 8u);
    bool factor0_per_stage = (control & 0x1000u) != 0u;
    bool factor1_per_stage = (control & 0x10000u) != 0u;
    bool mux_msb = (control & 0x100u) != 0u;

    for (uint i = 0u; i < 16u; i++) regs[i] = vec4(0.0);
    regs[3] = vec4(unpack_color(ds(g_draw, DS_FOG_COLOR)).rgb, 1.0);  // fog factor: no fog yet
    regs[4] = v_color0;
    regs[5] = v_color1;
    regs[8]  = texture_stage(0u, v_tex0);
    regs[9]  = texture_stage(1u, v_tex1);
    regs[10] = texture_stage(2u, v_tex2);
    regs[11] = texture_stage(3u, v_tex3);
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
    // V1 + R0 are available as registers 15 and 14.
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
    o_color = clamp(vec4(rgb, alpha), 0.0, 1.0);
}
