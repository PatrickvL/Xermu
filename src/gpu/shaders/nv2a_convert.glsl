// ---------------------------------------------------------------------------
// nv2a_convert.glsl — fixed-point conversions of the pixel pipeline that the
// hardware does differently from round-to-nearest, and nv_u8().  One source: the draw
// shaders, the texel decode (nv2a_texel.glsl) and, as C++, the texel decode's
// mirror and test_nv2a_convert.
//
// Hardware results: the Emusyne hardware probe (Emusyne hardware research,
// raddad772, CC-BY-4.0; github.com/raddad772/emusyne-hw-research, xbox/
// reference/*.txt and HARDWARE_NOTES.md).
// ---------------------------------------------------------------------------

// A byte v as the float v / 255 (the texel decode's channels, nv2a_texdecode.glsl,
// and the conversions below).
float nv_u8(uint v) {
    // v / 255 rounded to nearest even, integers only (no device float mode
    // matters): v / 255 = 0.vvvv... in binary (v repeated every 8 bits).
    // 32 bits of the repetition shifted so the leading one is bit 31 still
    // hold 25 valid bits (24 significant + rounding bit); the infinite tail
    // always holds a one bit, so ties cannot occur.
    v &= 0xFFu;
    // (No early return for 0: findMSB(0) is -1, the shift 8, and the bits
    // computed for it are not used.)
    int  p = findMSB(v);                         // 0..7
    uint w = (v * 0x01010101u) << (7 - p);       // leading one at bit 31
    // The mantissa's leading one (bit 23) is added into the exponent field,
    // hence 118 = 127 - 8 - 1.  A rounding carry (only v = 255) bumps the
    // exponent the same way, giving exactly 1.0.
    return uintBitsToFloat(v == 0u ? 0u : (uint(118 + p) << 23) + (w >> 8) + ((w >> 7) & 1u));
}

// A PASS_THROUGH texture coordinate in [0, 1] becomes an 8-bit channel as
// floor(255 x + 63/1024), not round(255 x): 0.25 stores 3F, 0.75 BF (probe
// px_c4, px_r15; HARDWARE_NOTES "PASS_THROUGH outputs floor(255 x +
// 63/1024)", tx_coords).  (The notes give the linear fog output the same
// rule, tx_fog; the fog factor does not use it yet: with it the probe's
// linear rows match but nxdk_pgraph_tests Fog_gen / Fog_param move
// further from their golden images.)
float nv_float_to_u8(float x) {
    return floor(clamp(x, 0.0f, 1.0f) * 255.0f + 63.0f / 1024.0f);
}

// The final combiner's V1 + R0 sum (register 14) without CW1's clamp bit is
// a 9-bit value (n / 255, n up to 510).  As input A (the one that also
// gives 1 - A) it reads the sum's low 8 bits: 256 / 255 reads 0, 257 / 255
// reads 1 / 255 (probe px_c1_final f.sum/2.00, f.sum/2.20, f.sum/2.40: A =
// the sum, B = 1/2).  As B it keeps the full sum (nxdk_pgraph_tests
// Combiner SpecularR0SumFlags: 0.5 x (1 + 1) reads 254), and as D the
// output saturates (px_c1_final f.sum.00).
// (nv_u8(): the low byte, exactly n / 255.)
float nv_final_sum_as_a(float s) {
    return nv_u8(uint(floor(clamp(s, 0.0f, 2.0f) * 255.0f + 0.5f)));
}

// MUX_SELECT_LSB: bit 0 of R0's alpha byte, a negative alpha as its two's
// complement byte: -k / 255 selects as k does (probe px_c5 "mux lsb rgb
// -texel" / "alpha -texel": AB and CD alternate with the texel's bit 0).
bool nv_mux_lsb(float a) {
    int n = int(floor(abs(a) * 255.0f + 0.5f));
    return (n & 1) != 0;
}

// A vertex colour channel in [0, 1] becomes 8 bits truncated to 16
// fraction bits, then rounded half up: (100.5 / 255 in fp32) reads 100,
// (100 + 9/16) / 255 reads 101, an exact half (k / 4096 with 255 k / 4096
// on a half) rounds up (probe px_r2, px_r2_32).
float nv_colour8(float x) {
    uint t = uint(clamp(x, 0.0f, 1.0f) * 65536.0f);   // (truncates)
    return float((t * 255u + 32768u) >> 16);
}

// SET_LOGIC_OP (n = op - 0x1500, GL order: CLEAR, AND, AND_REVERSE, COPY,
// ... SET) on one channel of `bits` bits (5, 6 or 8): s and d are its 8-bit
// values as stored (a 5- or 6-bit field expanded), the op is applied to the
// fields, bit by bit, and the result expanded again.  Bit k of n is the
// result for (s, d) = (1, 1), (1, 0), (0, 1), (0, 0).  It replaces the blend
// (probe px_r16: source 33CCCCCC over 0FAAAAAA gives each op's truth table
// per nibble, the same with blending on; on R5G6B5 the packed word's bits).
uint nv_logic_op(uint n, uint s, uint d, uint bits) {
    uint sh = 8u - bits;
    s >>= sh;
    d >>= sh;
    uint r = ((n & 1u) != 0u ? s & d : 0u) | ((n & 2u) != 0u ? s & ~d : 0u) |
             ((n & 4u) != 0u ? ~s & d : 0u) | ((n & 8u) != 0u ? ~s & ~d : 0u);
    r &= (1u << bits) - 1u;
    return (r << sh) | (r >> (bits - sh));
}

// 1 / q rounded toward zero (fp32): the largest |x| with |x q| <= 1.  The
// shadow reference is r times it, so r = 3000, q = 3 gives 999.99994,
// floored 999, not 1000 (Emusyne hardware research, raddad772: probe
// tx_shadow "1000 by 1/16 q 3": EQUAL passes from 1000 + 1/16 to 1001).
// In integers: |q| = m 2^(e - 150) (m its 24-bit significand, e its biased
// exponent), so 1 / |q| = (2^47 / m) 2^(103 - e), and floor(2^47 / m) is
// the result's significand (24 bits; 2^24 for m = 2^23, the carry going
// into the exponent).  (The division is only within a few ulps on Vulkan:
// it only estimates the quotient, 8 below, and the remainder 2^47 - n m,
// under 2^28 and so exact modulo 2^32, gives the rest: any estimate from 7
// under to 8 over gives the same result.)
float nv_rcp_rz(float q) {
    float aq = abs(q);
    if (!(aq >= 1.0e-30f && aq <= 1.0e30f)) return 1.0f / q;       // (0, NaN too)
    uint  b = floatBitsToUint(aq), m = (b & 0x7FFFFFu) | 0x800000u;
    uint  n = uint(140737488355328.0f / float(m)) - 8u;            // 2^47 / m
    uint  rem = 0u - n * m;                                        // 2^47 - n m
    if (rem >= 8u * m) { rem -= 8u * m; n += 8u; }
    if (rem >= 4u * m) { rem -= 4u * m; n += 4u; }
    if (rem >= 2u * m) { rem -= 2u * m; n += 2u; }
    if (rem >= m) n += 1u;
    return uintBitsToFloat((floatBitsToUint(q) & 0x80000000u) | (((253u - (b >> 23)) << 23) + (n - 0x800000u)));
}

// a times b rounded toward zero (fp32).  The product rounded to nearest, p,
// is stepped one ulp toward zero when that rounding went up: when p's
// significand, shifted to the exact product's scale (k = 23..25 bits),
// exceeds the 48-bit product of a's and b's.  The two differ by less than
// 2^24, so their difference modulo 2^32 (the low words only) has its sign.
float nv_mul_rz(float a, float b) {
    float p = a * b, ap = abs(p);
    if (!(ap >= 1.0e-30f && ap <= 1.0e30f && abs(a) >= 1.0e-30f && abs(b) >= 1.0e-30f)) return p;
    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b), up = floatBitsToUint(p);
    uint ma = (ua & 0x7FFFFFu) | 0x800000u, mb = (ub & 0x7FFFFFu) | 0x800000u, mp = (up & 0x7FFFFFu) | 0x800000u;
    uint k = ((up >> 23) & 0xFFu) + 150u - ((ua >> 23) & 0xFFu) - ((ub >> 23) & 0xFFu);
    return int((mp << k) - ma * mb) > 0 ? uintBitsToFloat(up - 1u) : p;
}

// HILO_HEMISPHERE's third component for the halves h, l (16-bit two's
// complement, whatever the sign flags; HI and LO themselves read h / 32767):
// Z = (floor(sqrt(2^30 - h^2 - l^2)) - 1) / 32768, 0 where that is negative.
// Fitted, not derived: it gives the DOT_ZW depths of nxdk_pgraph_tests
// Pixel_shader DotZW_HILOHemi_* (1234/5678: 0x3252 and 0xEF0C, which an
// exact sqrt(1 - HI^2 - LO^2) misses by 1-4 units) and the Z rows of
// Texture_signed_component_tests DotSTHiLoHemi (7FFF/0000 reads about 2/256).
float nv_hilo_hemi_z(int h, int l) {
    uint s = uint(h * h) + uint(l * l);                  // <= 2^31
    if (s >= 0x40000000u) return 0.0f;
    uint d = 0x40000000u - s, q = uint(sqrt(float(d)));   // (float(d) may round)
    if (q * q > d) q -= 1u;
    if ((q + 1u) * (q + 1u) <= d) q += 1u;
    return float(max(q, 1u) - 1u) / 32768.0f;
}
