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
