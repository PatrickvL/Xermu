// test_nv2a_unorm — conformance of the push buffer parser's shared unorm
// conversion (nv_unorm_to_float, src/gpu/shaders/nv2a_common.glsl).  The
// function is integer-only, so the GPU parser (GLSL, exact integer
// operations in Vulkan) and the CPU pusher (the same source compiled as
// C++, called here) compute the same bits; this checks those bits against
// v / (2^n - 1) rounded toward zero, as the console decodes vertex bytes
// and shorts, for every n in 1..16 and every v < 2^n, plus the masking of v
// and words read on the console (Emusyne hardware research, raddad772:
// fetch, tx_current).
#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstring>
#include "gpu/nv2a_cpu_pusher.hpp"

static uint32_t bits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }
// v / mask toward zero: the double quotient's error is far below the float
// step, and v / mask (mask < 2^16) is a float only at 0 and 1.
static float trunc_div(uint32_t v, uint32_t mask) {
    const double q = double(v) / double(mask);
    float f = float(q);
    return double(f) > q ? std::nextafter(f, 0.0f) : f;
}

int main() {
    long bad = 0, tests = 0;
    auto check = [&](uint32_t v, uint32_t n, uint32_t got, uint32_t want) {
        ++tests;
        if (got != want) {
            if (bad < 20) std::printf("FAIL nv_unorm_to_float(%u, %u): %08X, want %08X\n", v, n, got, want);
            ++bad;
        }
    };
    for (uint32_t n = 1; n <= 16; ++n) {
        const uint32_t mask = (1u << n) - 1u;
        for (uint32_t v = 0; v <= mask; ++v) {
            check(v, n, bits(systems::xbox::Nv2aCpuPusher::unorm_to_float(v, n)), bits(trunc_div(v, mask)));
        }
        check(mask + 1u, n, bits(systems::xbox::Nv2aCpuPusher::unorm_to_float(mask + 1u, n)), 0u);   // masked to 0
    }
    check(0x1FF, 8, bits(systems::xbox::Nv2aCpuPusher::unorm_to_float(0x1FF, 8)), 0x3F800000u);       // masked to 255
    check(0x80, 8, bits(systems::xbox::Nv2aCpuPusher::unorm_to_float(0x80, 8)), 0x3F008080u);         // console words
    check(0x01, 8, bits(systems::xbox::Nv2aCpuPusher::unorm_to_float(0x01, 8)), 0x3B808080u);
    check(0xB3, 16, bits(systems::xbox::Nv2aCpuPusher::unorm_to_float(0xB3, 16)), 0x3B3300B3u);      // S1 -90: (2s + 1) = -179
    std::printf("%ld checks, %ld failures\n", tests, bad);
    return bad == 0 ? 0 : 1;
}
