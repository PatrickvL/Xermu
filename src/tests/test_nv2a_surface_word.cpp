// test_nv2a_surface_word — a colour surface pixel's RAM bits <-> the render
// target's RGBA (src/gpu/shaders/nv2a_surface_word.glsl, compiled here as
// C++ on the GLSL prelude): for the formats surface_color_exact() names,
// every pixel value round-trips (encode(decode(v)) == v), as a resident
// target's rebuilt RAM words need; the X formats force their X bits.
#include <cstdint>
#include <cstdio>

#include "gpu/nv2a_glsl_cpp.hpp"
#include "gpu/shaders/nv2a_regs.h"

namespace systems::inline microsoft::xbox {
namespace glsl {
struct SurfaceWord {
    uint expand5(uint v) { return (v << 3) | (v >> 2); }   // (nv2a_common.glsl)
    uint expand6(uint v) { return (v << 2) | (v >> 4); }
#include "gpu/shaders/nv2a_convert.glsl"
#include "gpu/shaders/nv2a_surface_a7.glsl"
#include "gpu/shaders/nv2a_surface_word.glsl"
};
} // namespace glsl
} // namespace systems::xbox

int main() {
    systems::xbox::glsl::SurfaceWord s;
    int bad = 0;
    for (uint32_t fmt = 1; fmt <= 0xA; ++fmt) {
        const uint32_t bpp = fmt <= 3u || fmt == 0xAu ? 2u : fmt == 9u ? 1u : 4u;
        const bool exact = fmt == 3u || fmt == 8u || fmt == 9u || fmt == 0xAu;
        if (s.surface_color_exact(fmt) != exact && bad++ < 10) std::printf("FAIL exact %u\n", fmt);
        // (32 bpp: every channel byte through its lane, the others varied.)
        const uint64_t n = bpp == 4u ? 1u << 16 : 1u << (bpp * 8u);
        for (uint64_t i = 0; i < n; ++i) {
            const uint32_t v = bpp == 4u ? uint32_t(i * 0x9E3779B1u) ^ uint32_t(i << 16) : uint32_t(i);
            const uint32_t w = s.surface_color_encode(s.surface_color_decode(v, fmt, bpp), fmt, bpp);
            uint32_t want = v;
            if (fmt == 1u) want &= 0x7FFFu;
            if (fmt == 2u) want |= 0x8000u;
            if (fmt == 4u) want &= 0x00FFFFFFu;
            if (fmt == 5u) want |= 0xFF000000u;
            if (fmt == 6u || fmt == 7u) continue;   // (A7: quantised, test_nv2a_surface_a7)
            if (w != want && bad++ < 10) std::printf("FAIL fmt %u: %08x -> %08x\n", fmt, v, w);
        }
    }
    if (bad) return 1;
    std::printf("test_nv2a_surface_word: OK\n");
    return 0;
}
