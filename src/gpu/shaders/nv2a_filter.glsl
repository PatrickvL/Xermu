// ---------------------------------------------------------------------------
// nv2a_filter.glsl — the NV2A's fixed-point bilinear filter on 8-bit
// channels, for the host sampler path: the 8-bit weights, the sum
// S = sum of wx * wy * byte (wx, wy in 0..256), recovered exactly from a
// host sampler's filtered unorm value.  One source: the draw fragment
// shader, the filter self-test (filterselftest.comp.glsl) and, as C++,
// test_nv2a_filter.
// ---------------------------------------------------------------------------

// A texel coordinate wrapped into [0, size) (address mode WRAP; MIRROR
// wraps into two sizes): c mod size, the result's sign the divisor's.  A
// power-of-two size (every swizzled level) is a mask: two's complement c
// = q * 2^k + (c & (2^k - 1)).  Other sizes (linear textures) divide.
// size > 0.
int nv_wrap_coord(int c, int size) {
    if ((size & (size - 1)) == 0) return c & (size - 1);
    return ((c % size) + size) % size;
}

// The 8-bit weight of a texel-space fraction in [0, 1): truncated to k / 256.
uint nv_filter_weight(float frac) { return uint(floor(frac * 256.0f)); }

// S from a host sampler's filtered unorm value v = S / (255 * 65536) (up to
// the sampler's rounding error): round(v * 16711680), exactly as if in
// infinite precision.  v = M * 2^(e - 23) with M the 24-bit significand, so
// v * 16711680 = M * 255 * 2^(e - 7), M * 255 < 2^32: an integer product and
// a rounding shift (e <= 0: v <= 1).  (In float the product loses the bits
// that decide S: a float has 24, S needs 24 plus the error's.)  Without
// branches: the shift by sh - 1 keeps the rounding bit, (t + 1) / 2 adds it.
uint nv_unorm_sum(float v) {
    uint b = floatBitsToUint(v);
    int sh = 134 - int((b >> 23) & 0xFFu);           // 7 - e
    uint m = ((b & 0x7FFFFFu) | 0x800000u) * 255u;
    uint t = m >> uint(clamp(sh - 1, 0, 31));
    return v > 0.0f && sh <= 32 ? (t + 1u) >> 1 : 0u;   // (sh > 32: v < 2^-25, S < 1/2)
}
