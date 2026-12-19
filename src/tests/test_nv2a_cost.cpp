// test_nv2a_cost — the GPU time model's costs (src/gpu/shaders/nv2a_cost.glsl,
// compiled here as C++ on the GLSL prelude) against the XODK console
// measurements it is fitted to (sdk/PERFORMANCE.md, 1.6 console): within 3 %.
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "gpu/nv2a_glsl_cpp.hpp"

namespace systems::inline microsoft::xbox {
namespace glsl {
struct Cost {
#define CONST static constexpr
#include "gpu/shaders/nv2a_cost.glsl"
#undef CONST
};
} // namespace glsl
} // namespace systems::xbox

int main() {
    using C = systems::xbox::glsl::Cost;
    C c;
    int bad = 0;
    auto near = [&](const char* what, double got_ms, double want_ms) {
        const bool ok = std::fabs(got_ms - want_ms) <= want_ms * 0.03;
        std::printf("%s %s: %.2f ms, console %.2f ms\n", ok ? "ok  " : "FAIL", what, got_ms, want_ms);
        if (!ok) ++bad;
    };
    const uint32_t hd = 1280 * 720, sd = 640 * 480, quad = 4;
    // gl_color_tiles: eight full-screen passes of one texture at 720p.
    auto passes = [&](bool bpp16, bool tiled, bool blend) {
        return 8 * double(c.nv_cost_draw_ns(quad, c.nv_cost_draw_pixels(hd, 2), 1, bpp16, tiled, blend)) / 1e6;
    };
    near("720p 32-bit blended untiled", passes(false, false, true), 29.4);
    near("720p 32-bit blended tiled", passes(false, true, true), 20.6);
    near("720p 32-bit layered untiled", passes(false, false, false), 32.1);
    near("720p 32-bit layered tiled", passes(false, true, false), 23.9);
    near("720p 16-bit blended untiled", passes(true, false, true), 17.8);
    near("720p 16-bit blended tiled", passes(true, true, true), 17.1);
    near("720p 16-bit layered untiled", passes(true, false, false), 17.1);
    near("720p 16-bit layered tiled", passes(true, true, false), 16.1);
    // A second texture unit: about 1 ms more on a 720p blended pass.
    near("720p second texture unit",
         double(c.nv_cost_draw_ns(quad, hd, 2, false, true, true) - c.nv_cost_draw_ns(quad, hd, 1, false, true, true)) / 1e6, 1.0);
    // gl_depth_culling: the clear and 1 or 16 opaque layers of four textures, back to front.
    const double clear = double(c.nv_cost_clear_ns(sd, true, true)) / 1e6;
    const double layer = double(c.nv_cost_draw_ns(quad, c.nv_cost_draw_pixels(sd, 2), 4, false, true, false)) / 1e6;
    near("640x480 one layer of four textures", clear + layer, 5.0);
    near("640x480 sixteen layers back to front", clear + 16 * layer, 75.0);
    // Points and lines cover no pixels in the estimate; one triangle half the clip.
    if (c.nv_cost_draw_pixels(sd, 0) != 0 || c.nv_cost_draw_pixels(sd, 1) != sd / 2) { std::printf("FAIL pixels\n"); ++bad; }
    // No overflow at the largest surface (4096 x 4096 samples, four units, untiled 32-bit).
    const uint32_t big = c.nv_cost_draw_ns(0, 4096u * 4096u, 4, false, false, false);
    if (big < 270'000'000u || big > 290'000'000u) { std::printf("FAIL largest surface %u ns\n", big); ++bad; }
    std::printf("%s\n", bad ? "FAILED" : "all passed");
    return bad ? 1 : 0;
}
