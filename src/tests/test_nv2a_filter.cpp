// test_nv2a_filter — the NV2A fixed-point filter helpers
// (src/gpu/shaders/nv2a_filter.glsl, compiled here as C++ on the GLSL
// prelude): nv_unorm_sum() recovers S = round(v * 255 * 65536) exactly (as
// a double computes it) for every S's nearest float and the floats up to 16
// ulps either side (a host sampler's rounding error), and for every float in
// [0, 1] above 2^-26 at a stride; nv_filter_weight() truncates to k / 256.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "gpu/nv2a_glsl_cpp.hpp"

namespace xbox {
namespace glsl {
struct Filter {
#include "gpu/shaders/nv2a_filter.glsl"
};
} // namespace glsl
} // namespace xbox

int main() {
    xbox::glsl::Filter f;
    long bad = 0, tests = 0;
    auto check = [&](float v) {
        const uint32_t want = uint32_t(std::llround(double(v) * 16711680.0));
        const uint32_t got = f.nv_unorm_sum(v);
        ++tests;
        if (got != want) {
            if (bad < 20) std::printf("FAIL nv_unorm_sum(%.9g = %08X): %u, expected %u\n", double(v), xbox::glsl::floatBitsToUint(v), got, want);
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
    std::printf("%ld tests, %ld failures\n", tests, bad);
    return bad == 0 ? 0 : 1;
}
