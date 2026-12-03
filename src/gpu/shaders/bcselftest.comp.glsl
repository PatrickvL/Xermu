// ---------------------------------------------------------------------------
// bcselftest.comp.glsl — the decoded-texture cache's BC self-test.
//
// Whether this device's BC1 / BC2 / BC3 decode (texelFetch from a BC image)
// returns exactly what the draw fragment shader's DXT1 / DXT3 / DXT5 decode
// (nv_dxt_texel(), nv2a_texdecode.glsl) returns for the same blocks: only then may
// the cache keep DXT textures as BC images.  Binding 1: the test blocks,
// three regions of 4096 bytes (DXT1, DXT3, DXT5), 16 x 16 blocks each, row
// by row; 9 / 10 / 11: the same blocks as 64 x 64 BC1 / BC2 / BC3 images.
// Binding 7: per texel (format f, texel t: index f * 4096 + t) the four
// float bits of nv_dxt_texel(), then the four of texelFetch().
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#define NV2A_TEXCACHE_DECODE
#define NV2A_CACHED_RAM_MASK
#include "nv2a_common.glsl"
#include "nv2a_texel.glsl"

layout(local_size_x = 64) in;
layout(set = 0, binding = 9) uniform sampler2D bc1;
layout(set = 0, binding = 10) uniform sampler2D bc2;
layout(set = 0, binding = 11) uniform sampler2D bc3;

void main() {
    g_ram_mask = 0x3FFFu;
    uint i = gl_GlobalInvocationID.x;
    if (i >= 3u * 4096u) return;
    uint f = i / 4096u, t = i % 4096u, x = t % 64u, y = t / 64u;
    uint cf = f == 0u ? 0x0Cu : f == 1u ? 0x0Eu : 0x0Fu;
    uint bb = f == 0u ? 8u : 16u;
    vec4 ref = nv_dxt_texel(cf, f * 4096u + ((y / 4u) * 16u + x / 4u) * bb, x & 3u, y & 3u);
    ivec2 p = ivec2(x, y);
    vec4 hw = f == 0u ? texelFetch(bc1, p, 0) : f == 1u ? texelFetch(bc2, p, 0) : texelFetch(bc3, p, 0);
    uvec4 a = floatBitsToUint(ref), b = floatBitsToUint(hw);
    for (uint k = 0u; k < 4u; k++) { tca.d[i * 8u + k] = a[k]; tca.d[i * 8u + 4u + k] = b[k]; }
}
