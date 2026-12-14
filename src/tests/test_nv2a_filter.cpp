// test_nv2a_filter — the NV2A fixed-point filter helpers
// (src/gpu/shaders/nv2a_filter.glsl, compiled here as C++ on the GLSL
// prelude): nv_unorm_sum() recovers S = round(v * 255 * 65536) exactly (as
// a double computes it) for every S's nearest float and the floats up to 16
// ulps either side (a host sampler's rounding error), and for every float in
// [0, 1] above 2^-26 at a stride; nv_filter_weight() truncates to k / 256.
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "gpu/nv2a_glsl_cpp.hpp"

namespace systems::inline microsoft::xbox {
namespace glsl {
struct Filter {
#include "gpu/shaders/nv2a_filter.glsl"
};
} // namespace glsl
} // namespace systems::xbox

int main() {
    systems::xbox::glsl::Filter f;
    long bad = 0, tests = 0;
    auto check = [&](float v) {
        const uint32_t want = uint32_t(std::llround(double(v) * 16711680.0));
        const uint32_t got = f.nv_unorm_sum(v);
        ++tests;
        if (got != want) {
            if (bad < 20) std::printf("FAIL nv_unorm_sum(%.9g = %08X): %u, expected %u\n", double(v), systems::xbox::glsl::floatBitsToUint(v), got, want);
            ++bad;
        }
    };
    for (uint32_t s = 0; s <= 16711680u; ++s) {
        const float v = float(double(s) / 16711680.0);
        uint32_t b;
        std::memcpy(&b, &v, 4);
        for (int k = -16; k <= 16; ++k) {
            if (int64_t(b) + k < 0) continue;
            const uint32_t bk = uint32_t(int64_t(b) + k);
            float vk;
            std::memcpy(&vk, &bk, 4);
            if (vk > 1.0f) continue;
            check(vk);
        }
    }
    for (uint32_t b = 0x32800000u; b <= 0x3F800000u; b += 7) {   // 2^-26 .. 1
        float v;
        std::memcpy(&v, &b, 4);
        check(v);
    }
    check(0.0f);
    for (uint32_t k = 0; k < 256; ++k) {
        ++tests;
        const float fr = float(k) / 256.0f;
        if (f.nv_filter_weight(fr) != k || f.nv_filter_weight(std::nextafter(fr + 1.0f / 256.0f, 0.0f)) != k) {
            std::printf("FAIL nv_filter_weight(k = %u)\n", k);
            ++bad;
        }
    }
    // nv_wrap_coord against the floored modulo (64-bit) and the expression
    // it replaced: every size 1..4097 and larger powers of two (also 2 x
    // size, the mirror period), coordinates around 0, around multiples of
    // the size, at the int limits and random.
    {
        uint32_t lcg = 12345u;
        auto wrap = [&](int c, int size) {
            const int64_t m = ((int64_t(c) % size) + size) % size;
            const int old = ((c % size) + size) % size;
            const int got = f.nv_wrap_coord(c, size);
            ++tests;
            if (got != int(m) || got != old) {
                if (bad < 20) std::printf("FAIL nv_wrap_coord(%d, %d): %d, expected %d (old %d)\n", c, size, got, int(m), old);
                ++bad;
            }
        };
        auto size_cases = [&](int size) {
            for (int c = -300; c <= 300; ++c) wrap(c, size);
            for (int k = -3; k <= 3; ++k)
                for (int d = -2; d <= 2; ++d) wrap(int(int64_t(k) * (size >> 2) * 4 + d), size);
            for (int c : {INT32_MIN, INT32_MIN + 1, INT32_MAX, INT32_MAX - 1, -65536, 65535, 1 << 24, -(1 << 24)}) wrap(c, size);
            for (int k = 0; k < 2000; ++k) { lcg = lcg * 1664525u + 1013904223u; wrap(int(lcg), size); wrap(int(lcg) >> 16, size); }
        };
        for (int size = 1; size <= 4097; ++size) { size_cases(size); size_cases(2 * size); }
        for (int k = 13; k <= 29; ++k) { size_cases(1 << k); size_cases((1 << k) + 1); size_cases((1 << k) - 1); }
    }
    // The draw fragment shader's pixel arithmetic (nv2a_draw.frag.glsl,
    // main(): not shared source, the expressions restated here): the pixel
    // in surface samples sp = p / scale (scale > 1, else p), then the
    // multisample factor a (1 or 2) as a shift / mask, against the divisions
    // they replaced: p / (a * max(scale, 1)), (p / max(scale, 1)) / a and
    // % a, and the signed p / int(max(scale, 1)).  Every pixel coordinate
    // 0..16383, scale 0..16.
    for (uint32_t scale = 0; scale <= 16u; ++scale)
        for (uint32_t a = 1; a <= 2u; ++a)
            for (uint32_t p = 0; p < 16384u; ++p) {
                const uint32_t ms = scale > 1u ? scale : 1u;
                uint32_t sp = p;
                if (scale > 1u) sp /= scale;
                ++tests;
                if (sp >> (a - 1u) != p / (a * ms) || sp >> (a - 1u) != (p / ms) / a || (sp & (a - 1u)) != (p / ms) % a ||
                    int(sp) != int(p) / int(ms) || sp != p / ms) {
                    if (bad < 20) std::printf("FAIL pixel arithmetic p %u scale %u a %u\n", p, scale, a);
                    ++bad;
                }
            }
    std::printf("%ld tests, %ld failures\n", tests, bad);
    return bad == 0 ? 0 : 1;
}
