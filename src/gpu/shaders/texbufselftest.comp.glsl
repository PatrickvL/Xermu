// ---------------------------------------------------------------------------
// texbufselftest.comp.glsl — the decoded-texture cache's texel-buffer
// self-test.
//
// Whether this device's R8G8B8A8_UNORM uniform texel buffer fetch returns
// exactly nv_u8() (v / 255 rounded to nearest, nv2a_texdecode.glsl) for every
// byte value in every channel: only then may the draw shader read the
// cache's RGBA8 entries through the texture unit.  Binding 10: 256 texels,
// texel v = (v, v ^ 0x55, v ^ 0xAA, 255 - v); binding 11: per texel, a bit
// per channel that differs (0: exact).
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#define NV2A_TEXCACHE_DECODE
#define NV2A_CACHED_RAM_MASK
#include "nv2a_common.glsl"
#include "nv2a_texel.glsl"

layout(local_size_x = 64) in;
layout(set = 0, binding = 10) uniform samplerBuffer tb;
layout(set = 0, binding = 11) writeonly buffer Result { uint d[]; } res;

void main() {
    uint v = gl_GlobalInvocationID.x;
    if (v >= 256u) return;
    vec4 hw = texelFetch(tb, int(v));
    vec4 ref = nv_rgba8(v, v ^ 0x55u, v ^ 0xAAu, 255u - v);
    uvec4 a = floatBitsToUint(hw), b = floatBitsToUint(ref);
    uint m = 0u;
    for (uint k = 0u; k < 4u; k++) if (a[k] != b[k]) m |= 1u << k;
    res.d[v] = m;
}
