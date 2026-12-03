// test_nv2a_unorm — conformance of the push buffer parser's shared unorm
// conversion (nv_unorm_to_float, src/gpu/shaders/nv2a_common.glsl).  The
// function is integer-only, so the GPU parser (GLSL, exact integer
// operations in Vulkan) and the CPU pusher (the same source compiled as
// C++, called here) compute the same bits; this checks those bits against
// IEEE division of the exact operands, v / (2^n - 1), for every n in 1..16
// and every v < 2^n, plus the masking of v.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "gpu/nv2a_cpu_pusher.hpp"

static uint32_t bits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

int main() {
    long bad = 0, tests = 0;
    auto check = [&](uint32_t v, uint32_t n, uint32_t got, uint32_t want) {
        ++tests;
        if (got != want) {
            if (bad < 20) std::printf("FAIL nv_unorm_to_float(%u, %u): %08X, IEEE division %08X\n", v, n, got, want);
            ++bad;
        }
    };
    for (uint32_t n = 1; n <= 16; ++n) {
        const uint32_t mask = (1u << n) - 1u;
        for (uint32_t v = 0; v <= mask; ++v) {
            volatile float num = float(v), den = float(mask);   // (one IEEE division, at run time)
            check(v, n, bits(xbox::Nv2aCpuPusher::unorm_to_float(v, n)), bits(num / den));
        }
        check(mask + 1u, n, bits(xbox::Nv2aCpuPusher::unorm_to_float(mask + 1u, n)), 0u);   // masked to 0
    }
    check(0x1FF, 8, bits(xbox::Nv2aCpuPusher::unorm_to_float(0x1FF, 8)), 0x3F800000u);       // masked to 255
    std::printf("%ld checks, %ld failures\n", tests, bad);
    return bad == 0 ? 0 : 1;
}
