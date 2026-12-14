// test_nv2a_convert — the pixel pipeline's fixed-point conversions
// (src/gpu/shaders/nv2a_convert.glsl, compiled here as C++ on the GLSL
// prelude), against hardware values from the Emusyne hardware probe
// (Emusyne hardware research, raddad772, CC-BY-4.0) and nxdk_pgraph_tests.
#include <cstdint>
#include <cstdio>

#include "gpu/nv2a_glsl_cpp.hpp"

namespace xbox {
namespace glsl {
struct Convert {
#include "gpu/shaders/nv2a_convert.glsl"
};
} // namespace glsl
} // namespace xbox

int main() {
    xbox::glsl::Convert c;
    int bad = 0;
    auto check = [&](const char *what, double got, double want) {
        if (got != want) {
            if (bad++ < 10) std::printf("FAIL %s: %g, not %g\n", what, got, want);
        }
    };
    // PASS_THROUGH (px_c4, px_r15): 0.25 stores 3F, 0.75 BF; 0 and 1 exact.
    check("u8(0.25)", c.nv_float_to_u8(0.25f), 0x3F);
    check("u8(0.75)", c.nv_float_to_u8(0.75f), 0xBF);
    check("u8(0)", c.nv_float_to_u8(0.0f), 0);
    check("u8(1)", c.nv_float_to_u8(1.0f), 255);
    check("u8(-1)", c.nv_float_to_u8(-1.0f), 0);
    check("u8(2)", c.nv_float_to_u8(2.0f), 255);
    // k / 255 reads k; (k + 0.75) / 255 reads k.
    for (int k = 0; k < 255; ++k) {
        check("u8((k + .75) / 255)", c.nv_float_to_u8((static_cast<float>(k) + 0.75f) / 255.0f), k);
        check("u8(k / 255)", c.nv_float_to_u8(static_cast<float>(k) / 255.0f), k);
    }
    if (bad) {
        std::printf("test_nv2a_convert: %d failures\n", bad);
        return 1;
    }
    std::printf("test_nv2a_convert: ok\n");
    return 0;
}
