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
