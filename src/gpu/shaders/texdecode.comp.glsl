// ---------------------------------------------------------------------------
// texdecode.comp.glsl — the decoded-texture cache's decode pass.
//
// One dispatch per job (push constant a = job index, see
// nv2a_vk_texcache.hpp): every stored texel of the job's texture (all faces
// and levels, borders included) through texel(), the draw fragment shader's
// own decode from guest RAM (nv2a_texel.glsl), into the arena at the job's
// record.  Kind 1 stores the four bytes texel() divided by 255 (DXT, YUV),
// kind 3 the raw texel words texel() decodes (all other formats, packed at
// their own size), so a cached read returns exactly what texel() returns.
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#define NV2A_TEXCACHE_DECODE
#include "nv2a_common.glsl"
#include "nv2a_texel.glsl"

layout(local_size_x = 64) in;
layout(push_constant) uniform PushConstants { uint job; uint pc_b, pc_c, pc_d; };

// Groups per dispatch (the host's TC_DECODE_GROUPS): each invocation walks
// the texels at its index and every TC_DECODE_GROUPS × 64 after it.
const uint TC_DECODE_GROUPS = 4096u;

void main() {
    uint j = TC_JOB_DW + job * TC_JOB_DWORDS;
    // (Its source snapshot, if any: dwords 7-11, Nv2aTexCache::snapshot().)
    g_snap_dw = tct.d[j + 7u]; g_snap_lo = tct.d[j + 8u]; g_snap_n = tct.d[j + 9u];
    g_pal_dw = tct.d[j + 10u]; g_pal_lo = tct.d[j + 11u]; g_pal_n = g_snap_n != 0u && g_pal_lo != TC_NONE ? TC_PALETTE_BYTES : 0u;
    tex_setup(tct.d[j], tct.d[j + 1u], tct.d[j + 2u], tct.d[j + 3u], tct.d[j + 4u]);
    uint rec = tct.d[j + 5u], total = tct.d[j + 6u];
    uint base = tct.d[rec], kind = tct.d[rec + 1u], stride = tct.d[rec + 2u], levels = tct.d[rec + 3u];
    // Kind 3 packs 4 / bpp texels per dword: an invocation per dword.
    uint per = kind == 3u ? 4u / g_tex.d.bpp : 1u;
    uint items = kind == 3u ? (total + per - 1u) / per : total;
    for (uint w = gl_GlobalInvocationID.x; w < items; w += TC_DECODE_GROUPS * 64u) {
        uint packed = 0u;
        for (uint k = 0u; k < per; k++) {
            uint i = w * per + k;
            if (i >= total) break;
            uint face = i / stride, r = i % stride, l = 0u;
            while (l + 1u < levels && tct.d[rec + 5u + l] <= r) l++;
            uint local = r - tct.d[rec + 4u + l];
            uvec3 ss = level_size(l);
            uint x = local % ss.x, y = (local / ss.x) % ss.y, z = local / (ss.x * ss.y);
            uint lb = level_base(face, l);
            if (kind == 3u) {
                packed |= texel_raw(lb, x, y, z, ss) << (k * g_tex.d.bpp * 8u);
                continue;
            }
            // (Kind 1: every channel is n / 255, n exact from round().)
            uvec4 b = uvec4(round(texel(lb, x, y, z, ss) * 255.0));
            tca.d[base + i] = b.x | (b.y << 8) | (b.z << 16) | (b.w << 24);
        }
        if (kind == 3u) tca.d[base + w] = packed;
    }
}
