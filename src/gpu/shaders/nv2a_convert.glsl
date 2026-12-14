// ---------------------------------------------------------------------------
// nv2a_convert.glsl — fixed-point conversions of the pixel pipeline that the
// hardware does differently from round-to-nearest.  One source: the draw
// fragment shader and, as C++, test_nv2a_convert.
//
// Hardware results: the Emusyne hardware probe (Emusyne hardware research,
// raddad772, CC-BY-4.0; github.com/raddad772/emusyne-hw-research, xbox/
// reference/*.txt and HARDWARE_NOTES.md).
// ---------------------------------------------------------------------------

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
float nv_final_sum_as_a(float s) {
    float n = floor(clamp(s, 0.0f, 2.0f) * 255.0f + 0.5f);
    return (n >= 256.0f ? n - 256.0f : n) / 255.0f;
}

// MUX_SELECT_LSB: bit 0 of R0's alpha byte, a negative alpha as its two's
// complement byte: -k / 255 selects as k does (probe px_c5 "mux lsb rgb
// -texel" / "alpha -texel": AB and CD alternate with the texel's bit 0).
bool nv_mux_lsb(float a) {
    int n = int(floor(abs(a) * 255.0f + 0.5f));
    return (n & 1) != 0;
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

// The sign of a b - 1, exactly (Dekker's product: a b = p + err with both
// floats; the halves are 12 bits, their products exact).  For a b near 1.
float nv_prod_minus_1(float a, float b) {
    precise float ca = 4097.0f * a, ah = ca - (ca - a), al = a - ah;
    precise float cb = 4097.0f * b, bh = cb - (cb - b), bl = b - bh;
    precise float p = a * b;
    precise float err = ((ah * bh - p) + ah * bl + al * bh) + al * bl;
    precise float d = (p - 1.0f) + err;
    return d;
}

// 1 / q rounded toward zero (fp32): the largest |x| with |x q| <= 1.  The
// shadow reference is r times it, so r = 3000, q = 3 gives 999.99994,
// floored 999, not 1000 (Emusyne hardware research, raddad772: probe
// tx_shadow "1000 by 1/16 q 3": EQUAL passes from 1000 + 1/16 to 1001).
// (The division is only within a few ulps on Vulkan: corrected both ways.)
float nv_rcp_rz(float q) {
    float aq = abs(q);
    if (aq == 0.0f || aq > 1.0e30f || aq < 1.0e-30f) return 1.0f / q;
    float r = 1.0f / aq;
    for (int i = 0; i < 4 && nv_prod_minus_1(r, aq) > 0.0f; ++i) r = uintBitsToFloat(floatBitsToUint(r) - 1u);
    for (int i = 0; i < 4 && nv_prod_minus_1(uintBitsToFloat(floatBitsToUint(r) + 1u), aq) <= 0.0f; ++i)
        r = uintBitsToFloat(floatBitsToUint(r) + 1u);
    return q < 0.0f ? -r : r;
}
