// test_nv2a_dither — the 16-bit surface dither (src/gpu/shaders/nv2a_dither.glsl,
// compiled here as C++ on the GLSL prelude), against the hardware properties
// the Surface_format Dither_* goldens show: n/8 of every 4 x 4 tile
// incremented at n eighths dropped, a one-pixel checkerboard at 4/8 shared
// by both pattern sets, red / blue and green different elsewhere, and
// R5G6B5's 6-bit green at level k using green's pattern at level 2k.
#include <cstdint>
#include <cstdio>

#include "gpu/nv2a_glsl_cpp.hpp"

#define CONST_ARRAY(T, name, n) static constexpr T name[n] = {
#define CONST_ARRAY_END }

namespace systems::inline microsoft::xbox {
namespace glsl {
struct Dither {
#include "gpu/shaders/nv2a_dither.glsl"
};
} // namespace glsl
} // namespace systems::xbox

int main() {
    systems::xbox::glsl::Dither d;
    int bad = 0;
    auto fail = [&](const char *what, unsigned a, unsigned b) {
        if (bad++ < 10) std::printf("FAIL %s (%u, %u)\n", what, a, b);
    };
    for (uint32_t set = 0; set < 2; ++set)
        for (uint32_t n = 0; n < 8; ++n)
            for (uint32_t ty = 0; ty < 16; ty += 4)
                for (uint32_t tx = 0; tx < 16; tx += 4) {
                    uint32_t count = 0;
                    for (uint32_t y = ty; y < ty + 4; ++y)
                        for (uint32_t x = tx; x < tx + 4; ++x) {
                            count += d.nv_dither_inc(set, n, x, y) ? 1 : 0;
                            if (d.nv_dither_inc(set, n, x, y) != d.nv_dither_inc(set, n, x + 16, y + 32))
                                fail("period 16", x, y);
                        }
                    if (count != 2 * n) fail("tile rate", set * 8 + n, count);
                }
    bool differ = false;
    for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 16; ++x) {
            for (uint32_t set = 0; set < 2; ++set)
                if (d.nv_dither_inc(set, 4, x, y) != (((x + y) & 1) != 0)) fail("checkerboard", x, y);
            for (uint32_t n = 1; n < 8; ++n) differ |= d.nv_dither_inc(0, n, x, y) != d.nv_dither_inc(1, n, x, y);
            // R5G6B5 green: low bits k of the 8-bit value are level 2k.
            for (uint32_t k = 0; k < 4; ++k)
                if (d.nv_dither_field(0x40 | k, 6, 1, x, y) != 16 + (d.nv_dither_inc(1, 2 * k, x, y) ? 1u : 0u))
                    fail("6-bit green", x, y);
            // Saturation: never past the field's maximum.
            if (d.nv_dither_field(0xFF, 5, 0, x, y) != 31 || d.nv_dither_field(0xFF, 6, 1, x, y) != 63)
                fail("saturation", x, y);
        }
    if (!differ) fail("red / blue and green patterns identical", 0, 0);
    // A blended field: ONE / ZERO (hi = lo + one step) is the unblended
    // dither; SRC_ALPHA 0x80 over a 0 field (middle 2 of a step of 4) at
    // grey 0x83 increments green on 2/8 (Dither_Blend_Model: 16/64).
    for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 16; ++x)
            for (uint32_t c = 0; c < 256; c += 3)
                if (d.nv_dither_blend_field(float(c), float(c + 8), 8.0f, 5, 0, x, y) != d.nv_dither_field(c, 5, 0, x, y))
                    fail("blend ONE", c, x);
    for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 16; ++x)
            if (d.nv_dither_blend_field(66.5f, 68.5f, 4.0f, 6, 1, x, y) != 16 + (d.nv_dither_inc(1, 2, x, y) ? 1u : 0u))
                fail("blend a80", x, y);
    // Golden spot values (Dither_R5G6B5_On): grey 0x41's red at (0, 1) is
    // incremented, at (0, 0) not.
    if (!d.nv_dither_inc(0, 1, 0, 1) || d.nv_dither_inc(0, 1, 0, 0)) fail("golden 0x41", 0, 1);
    std::printf("%s\n", bad ? "FAILED" : "all passed");
    return bad ? 1 : 0;
}
