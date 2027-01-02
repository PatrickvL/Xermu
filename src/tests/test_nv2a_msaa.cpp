// test_nv2a_msaa — the anti-aliased surfaces' pixel grid arithmetic
// (nv2a_common.glsl MSAA_*, msaa_*: the draw shaders' and the parsers'
// source, called here as the CPU pusher's C++ build of it).  The NV2A
// sample positions sit on VK_EXT_sample_locations' 1/16 grid; CENTER_CORNER_2
// at the standard 2x positions with the geometry shifted by +1/4 pixel puts
// each NV2A sample on a Vulkan sample, its mask bit mapped to it; every
// render target texel of the sample-resolution layout is exactly one
// sample of one grid pixel, at every render scale; the raster mode follows
// the surface's anti-aliasing for filled polygons only.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "gpu/nv2a_cpu_pusher.hpp"
#include "gpu/shaders/nv2a_regs.h"

using P = systems::xbox::Nv2aCpuPusher;

static int g_bad = 0;
static void check(bool ok, const char* what, int a = 0, int b = 0) {
    if (!ok && g_bad++ < 20) std::printf("FAIL %s (%d, %d)\n", what, a, b);
}

int main() {
    // NV2A positions (9ce961c8: CC2 (0, 0) and (1/2, 1/2); SO4 the four
    // corners of a half-pixel square), on the 1/16 grid within [0, 15/16].
    const float want[2][4][2] = { { {0, 0}, {0.5f, 0.5f} }, { {0, 0}, {0.5f, 0}, {0, 0.5f}, {0.5f, 0.5f} } };
    for (uint32_t m = P::MSAA_CC2; m <= P::MSAA_SO4; ++m)
        for (uint32_t i = 0; i < (m == P::MSAA_SO4 ? 4u : 2u); ++i) {
            float x, y;
            P::msaa_position(m, i, x, y);
            check(x == want[m - 1][i][0] && y == want[m - 1][i][1], "position", int(m), int(i));
            check(x * 16 == std::floor(x * 16) && x <= 0.9375f && y * 16 == std::floor(y * 16) && y <= 0.9375f, "grid", int(m), int(i));
        }
    // The standard 2x positions (Vulkan sample 0 (3/4, 3/4), 1 (1/4, 1/4)):
    // NV2A sample i is Vulkan sample k whose mask bit maps to bit i, at
    // offset (its position - 1/2) from the fragment's centre.
    const float std2[2] = { 0.75f, 0.25f };
    for (uint32_t k = 0; k < 2; ++k) {
        const uint32_t nv = P::msaa_nv2a_mask(P::MSAA_CC2_STD, 1u << k);
        check(nv == 1u || nv == 2u, "standard mask", int(k), int(nv));
        float qx, qy, ox, oy;
        P::msaa_position(P::MSAA_CC2, nv == 1u ? 0u : 1u, qx, qy);
        P::msaa_offset(P::MSAA_CC2_STD, qx, qy, ox, oy);
        check(ox == std2[k] - 0.5f && oy == std2[k] - 0.5f, "standard offset", int(k));
    }
    // The pixel centre's colour: offset 0 at the NV2A positions, +1/4 at the standard ones.
    float ox, oy;
    P::msaa_offset(P::MSAA_CC2, 0.5f, 0.5f, ox, oy);
    check(ox == 0 && oy == 0, "centre");
    P::msaa_offset(P::MSAA_CC2_STD, 0.5f, 0.5f, ox, oy);
    check(ox == 0.25f && oy == 0.25f, "standard centre");
    check(P::msaa_nv2a_mask(P::MSAA_SO4, 0xFFu) == 0xFu && P::msaa_nv2a_mask(P::MSAA_CC2, 0xFFu) == 3u, "mask width");
    // Texels: a bijection onto the sample-resolution target, each texel in
    // its sample's s x s block.
    for (uint32_t m = P::MSAA_CC2; m <= P::MSAA_SO4; ++m)
        for (uint32_t s = 1; s <= 4; ++s) {
            const uint32_t ax = 2, ay = m == P::MSAA_SO4 ? 2u : 1u, W = 5, H = 3, n = ax * ay;
            std::vector<int> hit(W * ax * s * H * ay * s, 0);
            for (uint32_t gy = 0; gy < H * s; ++gy)
                for (uint32_t gx = 0; gx < W * s; ++gx)
                    for (uint32_t i = 0; i < n; ++i) {
                        uint32_t tx, ty;
                        P::msaa_texel(gx, gy, i, ax, ay, s, tx, ty);
                        check(tx < W * ax * s && ty < H * ay * s, "texel range", int(tx), int(ty));
                        if (tx >= W * ax * s || ty >= H * ay * s) continue;
                        ++hit[ty * W * ax * s + tx];
                        check(tx / s == gx / s * ax + (i & 1u) && ty / s == gy / s * ay + (i >> 1), "texel sample", int(gx), int(i));
                    }
            for (int h : hit) check(h == 1, "texel once", int(m), int(s));
        }
    // The raster mode: filled polygons on a surface whose mode the renderer draws on the grid.
    const uint32_t cc2 = NV_FIELD(NV097_SET_SURFACE_FORMAT_ANTI_ALIASING, NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_CENTER_CORNER_2);
    const uint32_t so4 = NV_FIELD(NV097_SET_SURFACE_FORMAT_ANTI_ALIASING, NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_SQUARE_OFFSET_4);
    const uint32_t fill = NV097_SET_FRONT_POLYGON_MODE_V_FILL, tri = NV097_SET_BEGIN_END_OP_TRIANGLES, all = 6u;
    check(P::msaa_raster_mode(cc2, tri, fill, all) == P::MSAA_CC2, "cc2");
    check(P::msaa_raster_mode(so4, NV097_SET_BEGIN_END_OP_POLYGON, fill, all) == P::MSAA_SO4, "so4");
    check(P::msaa_raster_mode(so4, tri, fill, 2u) == 0u, "so4 unsupported");
    check(P::msaa_raster_mode(0u, tri, fill, all) == 0u, "centre 1");
    check(P::msaa_raster_mode(cc2, NV097_SET_BEGIN_END_OP_LINE_STRIP, fill, all) == 0u, "lines");
    check(P::msaa_raster_mode(cc2, NV097_SET_BEGIN_END_OP_POINTS, fill, all) == 0u, "points");
    check(P::msaa_raster_mode(cc2, tri, NV097_SET_FRONT_POLYGON_MODE_V_LINE, all) == 0u, "fill mode line");
    if (g_bad) return 1;
    std::printf("test_nv2a_msaa: OK\n");
    return 0;
}
