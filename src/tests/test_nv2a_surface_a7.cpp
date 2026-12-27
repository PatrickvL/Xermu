// test_nv2a_surface_a7 — the X1A7R8G8B8 alpha helpers
// (src/gpu/shaders/nv2a_surface_a7.glsl, compiled here as C++ on the GLSL
// prelude): for every 8-bit alpha, the render target's quantized alpha is
// what a surface store and load give, it is a fixed point (a second store
// and load keep it), the drawn mark sets and clears without changing what
// is stored, and every 7-bit value loads to the 8-bit value it stores back as.
#include <cstdint>
#include <cstdio>

#include "gpu/nv2a_glsl_cpp.hpp"

namespace systems::inline microsoft::xbox {
namespace glsl {
struct SurfaceA7 {
#include "gpu/shaders/nv2a_convert.glsl"
#include "gpu/shaders/nv2a_surface_a7.glsl"
};
} // namespace glsl
} // namespace systems::xbox

int main() {
    systems::xbox::glsl::SurfaceA7 s;
    int bad = 0;
    for (uint32_t a8 = 0; a8 < 256; ++a8) {
        const float q = s.nv_a7_quantize(float(a8) / 255.0f);
        const uint32_t q8 = uint32_t(q * 255.0f + 0.5f);
        const uint32_t via_ram = s.nv_a7_load(s.nv_a7_store(a8));
        if (q8 != via_ram || s.nv_a7_load(s.nv_a7_store(q8)) != q8) {
            if (bad++ < 10) std::printf("FAIL alpha %u: quantized %u, store/load %u\n", a8, q8, via_ram);
        }
        // The drawn mark: set and cleared without changing what the store writes.
        const uint32_t m8 = uint32_t(s.nv_a7_mark(q) * 255.0f + 0.5f);
        if (s.nv_a7_marked(q8) || !s.nv_a7_marked(m8) || s.nv_a7_store(m8) != s.nv_a7_store(q8) ||
            uint32_t(s.nv_a7_unmark(float(m8) / 255.0f) * 255.0f + 0.5f) != q8) {
            if (bad++ < 10) std::printf("FAIL mark %u\n", q8);
        }
    }
    for (uint32_t a7 = 0; a7 < 128; ++a7)
        if (s.nv_a7_store(s.nv_a7_load(a7)) != a7 && bad++ < 10) std::printf("FAIL a7 %u\n", a7);
    // The golden values: a 0x80 background reads back as 129, 0xB3 (0.7) as 179.
    if (s.nv_a7_load(s.nv_a7_store(0x80)) != 129 || s.nv_a7_load(s.nv_a7_store(0xB3)) != 179) {
        std::printf("FAIL golden values\n");
        ++bad;
    }
    std::printf("%s\n", bad ? "FAILED" : "all passed");
    return bad ? 1 : 0;
}
