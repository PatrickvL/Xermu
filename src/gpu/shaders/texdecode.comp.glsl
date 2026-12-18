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
// A job whose source a resident render target holds (dwords 12-18, see
// Nv2aTexCache::SurfaceSources) reads its RAM words rebuilt from that
// target (set 2, the surface passes' images): pixels past the target's
// extent, and the bytes beside them, from guest RAM.
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#define NV2A_TEXCACHE_DECODE
#define NV2A_TEXCACHE_SURFACE
#include "nv2a_common.glsl"
#include "nv2a_texel.glsl"
#include "nv2a_surface_a7.glsl"
#include "nv2a_surface_word.glsl"

layout(local_size_x = 64) in;
layout(push_constant) uniform PushConstants { uint job; uint pc_b, pc_c, pc_d; };
layout(set = 2, binding = 0, rgba8) uniform readonly image2D tc_rt;
layout(set = 2, binding = 1, r32ui) uniform readonly uimage2D tc_zt;

// The job's resident target: pitch, format (colour format, or 0x10 | zeta
// bytes per pixel), extent x1 (pixels; its rows end at g_surf_lo + g_surf_n).
uint g_surf_pitch = 0u, g_surf_fmt = 0u, g_surf_x1 = 0u;

// The RAM dword at a (dword aligned, inside the target's range): each
// pixel the target holds rebuilt from it, the rest from guest RAM.
uint tc_surface_read32(uint a) {
    uint off = a - g_surf_lo, y = off / g_surf_pitch, xb = off % g_surf_pitch;
    bool zeta = g_surf_fmt >= 0x10u;
    uint bpp = zeta ? g_surf_fmt & 7u : surface_color_bpp(g_surf_fmt);
    uint w = ram.d[a >> 2], m = 0xFFFFFFFFu >> (32u - bpp * 8u);
    for (uint k = 0u; k < 4u; k += bpp) {
        uint x = (xb + k) / bpp;
        if (x >= g_surf_x1) break;
        uint v = zeta ? imageLoad(tc_zt, ivec2(x, y)).r
                      : surface_color_encode(uvec4(round(clamp(imageLoad(tc_rt, ivec2(x, y)), 0.0, 1.0) * 255.0)),
                                             g_surf_fmt, bpp);
        w = (w & ~(m << (k * 8u))) | ((v & m) << (k * 8u));
    }
    return w;
}

// Groups per dispatch (the host's TC_DECODE_GROUPS): each invocation walks
// the texels at its index and every TC_DECODE_GROUPS × 64 after it.
const uint TC_DECODE_GROUPS = 4096u;

void main() {
    uint j = TC_JOB_DW + job * TC_JOB_DWORDS;
    // (Its source snapshot, if any: dwords 7-11, Nv2aTexCache::snapshot().)
    g_snap_dw = tct.d[j + 7u]; g_snap_lo = tct.d[j + 8u]; g_snap_n = tct.d[j + 9u];
    g_pal_dw = tct.d[j + 10u]; g_pal_lo = tct.d[j + 11u]; g_pal_n = g_snap_n != 0u && g_pal_lo != TC_NONE ? TC_PALETTE_BYTES : 0u;
    // (Its resident target, if any: dwords 12-18.)
    g_surf_n = tct.d[j + 12u] != TC_NONE ? tct.d[j + 14u] : 0u;
    g_surf_lo = tct.d[j + 13u]; g_surf_pitch = tct.d[j + 15u]; g_surf_fmt = tct.d[j + 16u]; g_surf_x1 = tct.d[j + 17u];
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
