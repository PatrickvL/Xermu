// test_nv2a_convert — the pixel pipeline's fixed-point conversions
// (src/gpu/shaders/nv2a_convert.glsl, compiled here as C++ on the GLSL
// prelude), against hardware values from the Emusyne hardware probe
// (Emusyne hardware research, raddad772, CC-BY-4.0) and nxdk_pgraph_tests.
#include <cstdint>
#include <cmath>
#include <cstdio>

#include "gpu/nv2a_glsl_cpp.hpp"

namespace systems::inline microsoft::xbox {
namespace glsl {
struct Convert {
#include "gpu/shaders/nv2a_convert.glsl"
};
} // namespace glsl
} // namespace systems::xbox

int main() {
    systems::xbox::glsl::Convert c;
    int bad = 0;
    auto check = [&](const char *what, float got, float want) {
        if (got != want) {
            if (bad++ < 10)
                std::printf("FAIL %s: %g, not %g\n", what, static_cast<double>(got), static_cast<double>(want));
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
        check("u8((k + .75) / 255)", c.nv_float_to_u8((static_cast<float>(k) + 0.75f) / 255.0f), static_cast<float>(k));
        check("u8(k / 255)", c.nv_float_to_u8(static_cast<float>(k) / 255.0f), static_cast<float>(k));
    }
    // HILO_HEMISPHERE Z (Pixel_shader DotZW_HILOHemi_*, Texture_signed_component_tests DotSTHiLoHemi):
    // 1234/5678 gives 23706 / 32768 (floor(sqrt) 23707, less 1), 4000/C000 23169, 8000/8000 0.
    check("hemi_z(1234, 5678)", c.nv_hilo_hemi_z(0x1234, 0x5678), 23706.0f / 32768.0f);
    check("hemi_z(4000, C000)", c.nv_hilo_hemi_z(0x4000, -0x4000), 23169.0f / 32768.0f);
    check("hemi_z(0, 0)", c.nv_hilo_hemi_z(0, 0), 32767.0f / 32768.0f);
    check("hemi_z(8000, 8000)", c.nv_hilo_hemi_z(-0x8000, -0x8000), 0.0f);
    check("hemi_z(7FFF, 0)", c.nv_hilo_hemi_z(0x7FFF, 0), 254.0f / 32768.0f);
    for (int h = -32768; h < 32768; h += 7) {   // floor(sqrt) exact against the double root
        const int l = h / 3;
        const double d = 1073741824.0 - static_cast<double>(h) * h - static_cast<double>(l) * l;
        const float want = d < 1 ? 0.0f : static_cast<float>(std::floor(std::sqrt(d)) - 1.0) / 32768.0f;
        if (c.nv_hilo_hemi_z(h, l) != want && bad++ < 10) std::printf("FAIL hemi_z(%d, %d)\n", h, l);
    }
    // The final combiner's unclamped sum as A (px_c1_final f.sum/2.00): n
    // up to 255 reads n, 256 reads 0, 257 reads 1, 510 reads 254.
    for (int n = 0; n <= 510; ++n) {
        float s = static_cast<float>(n) / 255.0f;
        double want = (n >= 256 ? n - 256 : n) / 255.0;
        check("sum as A", c.nv_final_sum_as_a(s), static_cast<float>(want));
    }
    // MUX_SELECT_LSB (px_c5): bit 0 of the alpha byte, -k / 255 as k.
    for (int k = 0; k < 256; ++k) {
        float a = static_cast<float>(k) / 255.0f;
        if (c.nv_mux_lsb(a) != ((k & 1) != 0)) check("mux lsb", static_cast<float>(k), -1.0f);
        if (c.nv_mux_lsb(-a) != ((k & 1) != 0)) check("mux lsb of -k", static_cast<float>(k), -1.0f);
    }
    // Vertex colours (px_r2, px_r2_32): fp32 (100 + k/16) / 255 reads 100
    // up to k = 8 (100.5), 101 from k = 9 and at k = 24 (101.5); k / 4096
    // rounds an exact half up; k / 255 reads k.
    for (int k = 0; k < 32; ++k) {
        float x = (100.0f + static_cast<float>(k) / 16.0f) / 255.0f;
        check("colour8 (100 + k/16)", c.nv_colour8(x), k <= 8 ? 100.0f : k <= 24 ? 101.0f : 102.0f);
    }
    for (int k = 0; k <= 4096; ++k) {
        float want = std::floor(255.0f * static_cast<float>(k) / 4096.0f + 0.5f);   // (exact: k / 4096 in float)
        check("colour8 k/4096", c.nv_colour8(static_cast<float>(k) / 4096.0f), want);
    }
    for (int k = 0; k < 256; ++k) check("colour8 k/255", c.nv_colour8(static_cast<float>(k) / 255.0f), static_cast<float>(k));
    // nv_rcp_rz: 1 / q rounded toward zero, against the double quotient.
    {
        uint32_t seed = 12345u, wrong = 0;
        for (int k = 0; k < 200000; ++k) {
            seed = seed * 1664525u + 1013904223u;
            const float q = (k < 1000) ? static_cast<float>(k + 1) : std::ldexp(1.0f + static_cast<float>(seed >> 9) / 8388608.0f, static_cast<int>(seed % 40u) - 20) * ((seed & 1u) ? -1.0f : 1.0f);
            const double exact = 1.0 / static_cast<double>(q);
            float want = static_cast<float>(exact);                       // nearest
            if (std::fabs(static_cast<double>(want)) > std::fabs(exact)) want = std::nextafter(want, 0.0f);
            if (c.nv_rcp_rz(q) != want) ++wrong;
        }
        check("rcp_rz mismatches", static_cast<float>(wrong), 0.0f);
        // tx_shadow: r = 3000, q = 3 -> 999.99994 (floored 999)
        check("3000 * rcp_rz(3) < 1000", 3000.0f * c.nv_rcp_rz(3.0f) < 1000.0f ? 1.0f : 0.0f, 1.0f);
    }
    // nv_mul_rz: a b rounded toward zero, against the double product (exact for fp32 inputs).
    {
        uint32_t seed = 777u, wrong = 0;
        for (int k = 0; k < 200000; ++k) {
            seed = seed * 1664525u + 1013904223u;
            const float a = std::ldexp(1.0f + static_cast<float>(seed >> 9) / 8388608.0f, static_cast<int>(seed % 30u) - 15) * ((seed & 1u) ? -1.0f : 1.0f);
            seed = seed * 1664525u + 1013904223u;
            const float b = std::ldexp(1.0f + static_cast<float>(seed >> 9) / 8388608.0f, static_cast<int>(seed % 30u) - 15);
            const double exact = static_cast<double>(a) * static_cast<double>(b);
            float want = static_cast<float>(exact);
            if (std::fabs(static_cast<double>(want)) > std::fabs(exact)) want = std::nextafter(want, 0.0f);
            if (c.nv_mul_rz(a, b) != want) ++wrong;
        }
        check("mul_rz mismatches", static_cast<float>(wrong), 0.0f);
        // Texgen_normal_map ShiftHMinus: t = q / q reads just below 1.
        static const float qs[4] = {0.3f, 0.37f, 0.4999f, 3.0f};
        for (float q : qs) check("q * rcp_rz(q) < 1", c.nv_mul_rz(q, c.nv_rcp_rz(q)) < 1.0f ? 1.0f : 0.0f, 1.0f);
    }
    // Logic ops (probe px_r16): source 33CCCCCC over 0FAAAAAA on A8R8G8B8,
    // CE79 over A514 on R5G6B5, ops 1500-150F.
    {
        static const uint32_t w32[16] = {0x00000000, 0x03888888, 0x30444444, 0x33CCCCCC, 0x0C222222, 0x0FAAAAAA,
                                         0x3C666666, 0x3FEEEEEE, 0xC0111111, 0xC3999999, 0xF0555555, 0xF3DDDDDD,
                                         0xCC333333, 0xCFBBBBBB, 0xFC777777, 0xFFFFFFFF};
        static const uint32_t w16[16] = {0x0000, 0x8410, 0x4A69, 0xCE79, 0x2104, 0xA514, 0x6B6D, 0xEF7D,
                                         0x1082, 0x9492, 0x5AEB, 0xDEFB, 0x3186, 0xB596, 0x7BEF, 0xFFFF};
        auto ex = [](uint32_t f, uint32_t b) { return (f << (8 - b)) | (f >> (2 * b - 8)); };
        const uint32_t sh[3] = {11, 5, 0}, bits[3] = {5, 6, 5};
        for (uint32_t n = 0; n < 16; ++n) {
            uint32_t r32 = 0, r16 = 0;
            for (uint32_t k = 0; k < 4; ++k) r32 |= c.nv_logic_op(n, (0x33CCCCCCu >> (8 * k)) & 255u, (0x0FAAAAAAu >> (8 * k)) & 255u, 8u) << (8 * k);
            for (uint32_t k = 0; k < 3; ++k) {
                const uint32_t m = (1u << bits[k]) - 1u;
                uint32_t v = c.nv_logic_op(n, ex((0xCE79u >> sh[k]) & m, bits[k]), ex((0xA514u >> sh[k]) & m, bits[k]), bits[k]);
                r16 |= (v >> (8 - bits[k])) << sh[k];
            }
            // (integers: a 32-bit word does not fit check()'s float)
            if ((r32 != w32[n] || r16 != w16[n]) && bad++ < 10)
                std::printf("FAIL logic op %X: %08X / %04X, not %08X / %04X\n", n, r32, r16, w32[n], w16[n]);
        }
    }
    if (bad) {
        std::printf("test_nv2a_convert: %d failures\n", bad);
        return 1;
    }
    std::printf("test_nv2a_convert: ok\n");
    return 0;
}
