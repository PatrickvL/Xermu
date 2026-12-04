// ---------------------------------------------------------------------------
// filterselftest.comp.glsl — the host sampler filter self-test.
//
// Whether this device's bilinear filter on an RGBA8 image gives the NV2A's
// fixed-point filter (nv2a_filter.glsl) when the shader snaps the coordinate
// to its 8-bit weight: per level, i0 + nv_filter_weight(fraction) / 256 is
// exact in float and is that weight under any sub-texel rounding of 8 bits
// or more, so the device's filter must return S / (255 * 65536) closely
// enough that nv_unorm_sum() gives S back.  Checked: wrap, mirror and clamp
// to edge (bindings 1-3, one 4096 x 16 image with 3 levels: the largest
// NV2A texture width, and sizes down to 4), every level,
// random positions and exact weight boundaries and their float neighbours,
// beyond the edges.  Binding 0: per sample, the device's S (4 channels),
// then the reference S.  Only an exact match everywhere lets the texture
// cache sample its images with the device's filter.
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#include "nv2a_filter.glsl"

layout(local_size_x = 64) in;
layout(set = 0, binding = 0) writeonly buffer Out { uint d[]; } o;
layout(set = 0, binding = 1) uniform sampler2D img_wrap;
layout(set = 0, binding = 2) uniform sampler2D img_mirror;
layout(set = 0, binding = 3) uniform sampler2D img_clamp;

const uint POSITIONS = 8192u;   // per address mode and level

uint hash(uint x) {
    x ^= x >> 16; x *= 0x7FEB352Du; x ^= x >> 15; x *= 0x846CA68Bu; x ^= x >> 16;
    return x;
}

// The NV2A's addressing (nv2a_draw.frag.glsl address(), no border texels).
int addr(int c, int size, uint mode) {
    if (mode == 0u) return ((c % size) + size) % size;
    if (mode == 1u) {
        int p = ((c % (2 * size)) + 2 * size) % (2 * size);
        return p < size ? p : 2 * size - 1 - p;
    }
    return clamp(c, 0, size - 1);
}

vec4 sample_mode(uint mode, vec2 uv, float lod) {
    return mode == 0u ? textureLod(img_wrap, uv, lod) : mode == 1u ? textureLod(img_mirror, uv, lod)
                                                       : textureLod(img_clamp, uv, lod);
}

uvec4 texel(uint mode, ivec2 c, ivec2 size, int level) {
    ivec2 a = ivec2(addr(c.x, size.x, mode), addr(c.y, size.y, mode));
    vec4 t = mode == 0u ? texelFetch(img_wrap, a, level) : mode == 1u ? texelFetch(img_mirror, a, level)
                                                           : texelFetch(img_clamp, a, level);
    return uvec4(round(t * 255.0));
}

void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= 9u * POSITIONS) return;
    uint mode = i / (3u * POSITIONS), level = (i / POSITIONS) % 3u;
    ivec2 size = ivec2(4096, 16) >> int(level);
    // The position in texel space (texel centres at n + 0.5, the filter's
    // q = p - 0.5): random, or an exact weight boundary, or its neighbours,
    // and up to 3 texels beyond the edges.  The shader's one-period
    // reduction of i0 (nv2a_draw.frag.glsl sample_host_level()) as well.
    uint h = hash(i * 2654435761u + 12345u), h2 = hash(h);
    vec2 q;
    uint kind = i & 3u;
    if (kind == 0u) {
        q = (vec2(h & 0xFFFFu, h >> 16) / 65536.0) * vec2(size + 6) - 3.0;
    } else {
        vec2 b = vec2(float(int(h2 % uint(size.x + 6)) - 3), float(int((h2 >> 16) % uint(size.y + 6)) - 3)) +
                 vec2(float(h & 255u), float((h >> 8) & 255u)) / 256.0;
        uvec2 bb = floatBitsToUint(b);
        q = kind == 1u ? b : uintBitsToFloat(kind == 2u ? bb + 1u : bb - 1u);
        if (b.x == 0.0) q.x = kind == 3u ? -1.0e-30 : kind == 2u ? 1.0e-30 : 0.0;
        if (b.y == 0.0) q.y = kind == 3u ? -1.0e-30 : kind == 2u ? 1.0e-30 : 0.0;
    }
    ivec2 i0 = ivec2(floor(q));
    uvec2 w = uvec2(nv_filter_weight(q.x - float(i0.x)), nv_filter_weight(q.y - float(i0.y)));
    // The device: the snapped coordinate in one period, one filtered sample.
    ivec2 per = mode == 1u ? 2 * size : size;
    ivec2 r = mode == 2u ? clamp(i0, ivec2(-1), size - 1) : i0 & (per - 1);
    vec2 qs = vec2(r) + vec2(w) / 256.0;
    vec4 hw = sample_mode(mode, (qs + 0.5) / vec2(size), float(level));
    uvec4 shw = uvec4(nv_unorm_sum(hw.x), nv_unorm_sum(hw.y), nv_unorm_sum(hw.z), nv_unorm_sum(hw.w));
    // The reference: the integer sum.
    uvec4 sref = (256u - w.x) * (256u - w.y) * texel(mode, i0, size, int(level)) +
                 w.x * (256u - w.y) * texel(mode, i0 + ivec2(1, 0), size, int(level)) +
                 (256u - w.x) * w.y * texel(mode, i0 + ivec2(0, 1), size, int(level)) +
                 w.x * w.y * texel(mode, i0 + ivec2(1, 1), size, int(level));
    for (uint c = 0u; c < 4u; c++) {
        o.d[i * 8u + c] = shw[c];
        o.d[i * 8u + 4u + c] = sref[c];
    }
}
