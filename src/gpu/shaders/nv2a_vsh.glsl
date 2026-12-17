// ---------------------------------------------------------------------------
// nv2a_vsh.glsl — interpreter of the NV2A transform program encoding (as in
// xemu's vsh.c), shared by the draw vertex shader and the GPU pusher (state
// shaders, LAUNCH_TRANSFORM_PROGRAM).
//
// The includer defines the constant memory access:
//   vec4 vsh_const(uint i);                          // c[i], i in 0..191
//   void vsh_const_write(uint i, vec4 v, uint mask); // constant output (orb 0)
// ---------------------------------------------------------------------------

vec4 r_regs[13];   // r0..r11, r12 = oPos alias
vec4 o_regs[16];
vec4 v_regs[16];
int a0;

uint fld(uvec4 w, uint word, uint bit, uint len) {
    return (w[word] >> bit) & ((1u << len) - 1u);
}

// A NaN result is the canonical 0x7FFFFFFF, whatever the operands' NaN
// (Vertex_shader_exceptional_*: qNaN · 1.5, 1.5 + sNaN, inf - inf, RCP of
// any NaN all give 0x7FFFFFFF).
float canon_nan(float v) { return (floatBitsToUint(v) & 0x7FFFFFFFu) > 0x7F800000u ? uintBitsToFloat(0x7FFFFFFFu) : v; }
vec4 canon_nan(vec4 v) { return vec4(canon_nan(v.x), canon_nan(v.y), canon_nan(v.z), canon_nan(v.w)); }

// The reciprocal and reciprocal square root as the NV2A computes them, with
// the cases spelt out rather than left to the host's or the GPU's division
// (the RCP / RSQ records of abaire/nv2a_vsh_cpu's exceptional-value tests):
// a denormal operand counts as zero of its sign, 1/±0 is ±inf, 1/±inf is ±0
// and a denormal result flushes to zero of its sign.  NaN operands reach the
// NaN canonicalisation after the switch.
//
// A power of two gives the exact result.  Otherwise the result is two
// Newton-Raphson steps from a 7-bit estimate, each computed exactly and then
// truncated: y0 (2 - x y0) for RCP and y0 (3 - x y0^2) / 2 for RSQ, the first
// step kept to 13 bits and the second to 24.  The estimate is picked by the
// top 6 fraction bits (and for RSQ the exponent's parity): the reciprocal
// (square root) of that interval's midpoint, rounded to 7 bits and at most
// 127/128.  Both steps land below the exact value, so the results are mostly
// one ulp below the exact value truncated (RCP(1 + 2^-23) = 0x3F7FFFFD).
//
// This structure is fitted, not a documented design: it reproduces every
// RCP, RCC and RSQ value of nxdk_low_level_nv2a_tests' vsh rounding probes
// and of the ILU tables of the Emusyne hardware research (raddad772).
//
// The mantissa m (24 bits, x = m 2^-23 in [1, 2)), the estimate q 2^-7:
// t = floor(q (2^31 - m q) / 2^24) is the first step's 2^13 y, e = 2^36 - m t
// (>= 0, < 2^26), and the second step's 2^24 y = t 2^11 + floor(t e / 2^25).
uint hw_rcp_mant(uint m) {
    uint q = (32768u / (129u + ((m >> 16) & 0x7Eu)) + 1u) >> 1;   // 128 / the midpoint, to nearest
    uint d = 0x80000000u - m * q;
    uint t = (q * (d >> 7) + ((q * (d & 0x7Fu)) >> 7)) >> 17;
    uint e = 0u - m * t;                            // 2^36 - m t (mod 2^32)
    // t e / 2^25 as (t eh 2^12 + t el) / 2^25, eh and el e's halves.
    return (t << 11) + ((t * (e >> 12) + ((t * (e & 0xFFFu)) >> 12)) >> 13);
}
float hw_rcp1(float x) {
    uint b = floatBitsToUint(x), ab = b & 0x7FFFFFFFu, s = b & 0x80000000u;
    if (ab < 0x00800000u) return uintBitsToFloat(s | 0x7F800000u);                 // ±0, denormal
    if (ab == 0x7F800000u) return uintBitsToFloat(s);                               // ±inf
    if (ab > 0x7F800000u) return x;                                                 // NaN (canonicalised later)
    uint e = ab >> 23, f = ab & 0x7FFFFFu;
    int re = (f == 0u ? 254 : 253) - int(e);                                        // the result's biased exponent
    if (re <= 0) return uintBitsToFloat(s);                                         // denormal result
    return uintBitsToFloat(s | (uint(re) << 23) | (f == 0u ? 0u : hw_rcp_mant(f | 0x800000u) & 0x7FFFFFu));
}
// m 2^-23 in [1, 4) (an odd exponent's mantissa doubled), c / 128 its
// interval's midpoint.  The estimate q 2^-7 is 1 / sqrt(c / 128) to nearest:
// the largest q with (2 q - 1)^2 c <= 2^23, which stays within 64..127.
// t = floor(q (3 2^37 - m q^2) / 2^32) is the first step's 2^13 y,
// r = 2^49 - m t^2 (>= 0), and the second step's 2^24 y = t 2^11 +
// floor(t r / 2^39).
uint hw_rsq_mant(uint m) {
    uint odd = m >> 24;
    uint c = (129u + ((m >> (16u + odd)) & 0x7Eu)) << odd;
    uint q = 64u;
    for (uint b = 32u; b != 0u; b >>= 1) {
        uint u = 2u * (q + b) - 1u;
        if (u * u * c <= 0x800000u) q += b;
    }
    uint hi, lo, ph, pl;
    umulExtended(m, q * q, hi, lo);
    umulExtended(q, 0u - lo, ph, pl);
    uint t = q * (96u - hi - (lo != 0u ? 1u : 0u)) + ph;
    umulExtended(m, t * t, hi, lo);
    umulExtended(t, 0u - lo, ph, pl);
    return (t << 11) + ((ph + t * (0x20000u - hi - (lo != 0u ? 1u : 0u))) >> 7);
}
float hw_rsq1(float x) {
    uint ab = floatBitsToUint(x) & 0x7FFFFFFFu;
    if (ab < 0x00800000u) return uintBitsToFloat(0x7F800000u);                      // ±0, denormal: +inf
    if (ab == 0x7F800000u) return 0.0f;                                             // +inf
    if (ab > 0x7F800000u) return x;                                                 // NaN (canonicalised later)
    int ee = int(ab >> 23) - 127, odd = ee & 1;
    uint f = ab & 0x7FFFFFu;
    if (f == 0u && odd == 0) return uintBitsToFloat(uint(127 - ee / 2) << 23);      // 2^-(ee / 2) exactly
    return uintBitsToFloat(uint(126 - (ee - odd) / 2) << 23 | (hw_rsq_mant((f | 0x800000u) << uint(odd)) & 0x7FFFFFu));
}

// A float's bits as a signed integer in sign-magnitude order (negative
// values flipped below zero, -0 just below +0).
ivec4 order_key(vec4 v) {
    ivec4 b = floatBitsToInt(v);
    return mix(b, b ^ ivec4(0x7FFFFFFF), lessThan(b, ivec4(0)));
}

// Operand: mux 1 = temp, 2 = input, 3 = constant.
vec4 operand(uint mux, uint r, uint v, uint c, bool rel, uint neg, uint swz) {
    vec4 x;
    if (mux == 1u)      x = r_regs[min(r, 12u)];
    else if (mux == 2u) x = v_regs[v];
    // A0 from an infinite, NaN or huge ARL operand reads zero (see ARL), and
    // so does an index below c0 (Emusyne hardware research, raddad772: arl,
    // c[a0.x + 60] with a0.x -61 to -71).
    else if (rel && (abs(a0) > 0x10000 || int(c) + a0 < 0)) x = vec4(0.0f);
    else                x = vsh_const(uint(int(c) + (rel ? a0 : 0)));
    x = vec4(x[(swz >> 6) & 3u], x[(swz >> 4) & 3u], x[(swz >> 2) & 3u], x[swz & 3u]);
    // Negation flips the sign bit only: denormals and NaN payloads survive
    // (Vertex_shader_exceptional_MOV MOV_neg_*: -den = 0x80400000,
    // -0x7F800001 = 0xFF800001); a float negate may flush them.
    return neg != 0u ? uintBitsToFloat(floatBitsToUint(x) ^ uvec4(0x80000000u)) : x;
}

// The NV2A's MAC unit rounds toward zero (xqemu #78,
// vertex_shader_rounding_tests OpRounding_*): a product is the exact
// product truncated to 24 bits; a sum aligns its terms to the largest one,
// truncating each to a multiple of 2^-28 of the largest one's leading bit
// (no sticky bit), adds them exactly and truncates the result.  DP3 / DP4 /
// DPH add their (truncated) products that way in one step; MAD truncates
// the product, then the sum.  Infinities, NaNs and denormals take the
// IEEE path.  Anything times zero is zero, also infinity and NaN (D3D
// vertex programs rely on it, e.g. 0 · inf lighting terms).
// The product for any operands, from the full 48-bit product.
float hw_mul_wide(float a, float b) {
    if (a == 0.0f || b == 0.0f) return 0.0f;
    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);
    uint ea = (ua >> 23) & 0xFFu, eb = (ub >> 23) & 0xFFu;
    // Denormal operands count as zero (MAD den·inf + 1.5 = 1.5).
    if (ea == 0u || eb == 0u) return 0.0f;
    if (ea == 0xFFu || eb == 0xFFu) return canon_nan(a * b);
    uint hi, lo;
    umulExtended((ua & 0x7FFFFFu) | 0x800000u, (ub & 0x7FFFFFu) | 0x800000u, hi, lo);
    // The 48-bit product's top 24 bits (bit 47 is hi bit 15).
    bool top = (hi & 0x8000u) != 0u;
    uint m = top ? (hi << 8) | (lo >> 24) : (hi << 9) | (lo >> 23);
    int e = int(ea + eb) - 127 + (top ? 1 : 0);
    uint sign = (ua ^ ub) & 0x80000000u;
    // No infinity or denormal from finite operands: overflow saturates at
    // ±MAX, underflow gives a signed zero (MUL MAX·2 = MAX, -2^-126·0.5 = -0).
    if (e >= 255) return uintBitsToFloat(sign | 0x7F7FFFFFu);
    if (e <= 0) return uintBitsToFloat(sign);
    return uintBitsToFloat(sign | (uint(e) << 23) | (m & 0x7FFFFFu));
}
float hw_mul1(float a, float b) {
    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);
    uint ea = (ua >> 23) & 0xFFu, eb = (ub >> 23) & 0xFFu;
    int e = int(ea + eb) - 127;   // the product's exponent is e or e + 1
    if (ea == 0u || eb == 0u || ea == 0xFFu || eb == 0xFFu || e < 1 || e > 253) return hw_mul_wide(a, b);
    // Normal operands and product: a · b rounded to nearest is the
    // truncated product or one unit above it, above when the exact
    // product's low 32 bits fall short of the rounded mantissa's (shifted
    // by s, 23 to 25: the product's 48 bits against the result's 24).
    precise float p = a * b;
    uint up = floatBitsToUint(p);
    uint s = ((up >> 23) & 0xFFu) - uint(e) + 23u;
    uint lo = ((ua & 0x7FFFFFu) | 0x800000u) * ((ub & 0x7FFFFFu) | 0x800000u);
    return int(lo - (((up & 0x7FFFFFu) | 0x800000u) << s)) < 0 ? uintBitsToFloat(up - 1u) : p;
}
vec4 hw_mul(vec4 a, vec4 b) {
    return vec4(hw_mul1(a.x, b.x), hw_mul1(a.y, b.y), hw_mul1(a.z, b.z), hw_mul1(a.w, b.w));
}
// Sum of the terms t (unused ones 0).
float hw_sum(vec4 t) {
    uvec4 u = floatBitsToUint(t);
    uvec4 e = (u >> 23) & 0xFFu;
    if (any(equal(e, uvec4(0xFFu)))) return canon_nan(t.x + t.y + t.z + t.w);
    // (denormals count as zero)
    uint emax = max(max(e.x, e.y), max(e.z, e.w));
    if (emax == 0u) return 0.0f;
    int s = 0;
    for (uint i = 0u; i < 4u; i++) {
        uint d = emax - e[i];
        if (e[i] == 0u || d > 28u) continue;
        // In units of 2^-28 of the largest term's leading bit: < 2^29 each.
        int m = int((((u[i] & 0x7FFFFFu) | 0x800000u) << 5) >> d);
        s += (u[i] >> 31) != 0u ? -m : m;
    }
    if (s == 0) return 0.0f;
    uint a = uint(abs(s));
    int msb = findMSB(a);
    if (msb > 23) a &= ~((1u << uint(msb - 23)) - 1u);   // truncate to 24 bits
    // The result's exponent: overflow saturates at ±MAX (ADD MAX + MAX),
    // a denormal result flushes to zero (1.5·2^-126 - 2^-126).
    int re = int(emax) - 155 + msb + 127;
    if (re >= 255) return uintBitsToFloat((s < 0 ? 0x80000000u : 0u) | 0x7F7FFFFFu);
    if (re <= 0) return 0.0f;
    float r = ldexp(float(a), int(emax) - 155);
    return s < 0 ? -r : r;
}
float hw_add1(float a, float b) { return hw_sum(vec4(a, b, 0.0f, 0.0f)); }
vec4 hw_add(vec4 a, vec4 b) {
    return vec4(hw_add1(a.x, b.x), hw_add1(a.y, b.y), hw_add1(a.z, b.z), hw_add1(a.w, b.w));
}
float hw_dot3(vec3 a, vec3 b) { return hw_sum(vec4(XYZ(hw_mul(vec4(a, 0.0f), vec4(b, 0.0f))), 0.0f)); }
float hw_dot4(vec4 a, vec4 b) { return hw_sum(hw_mul(a, b)); }
// Composites of the units above, for the fixed function: a / b is a times
// RCP(b), a b + c the truncated product then the truncated sum (MAD).
float hw_div1(float a, float b) { return hw_mul1(a, hw_rcp1(b)); }
float hw_mad1(float a, float b, float c) { return hw_add1(hw_mul1(a, b), c); }
vec3 hw_scale3(vec3 v, float k) { return vec3(hw_mul1(v.x, k), hw_mul1(v.y, k), hw_mul1(v.z, k)); }

// The ILU's reduced-precision EXP / LOG / LIT z (Vertex_shader_ILU_precision,
// hardware values from the nxdk_pgraph_tests golden images).
// EXP.z's table: the 23-bit mantissa fraction of 2^(j / 32), j = 0..32
// (hardware values, Vertex_shader_ILU_precision EXPP_Z).
uint ilu_expp_table(uint j) {
    switch (j) {
    case 0u: return 0x000000u;
    case 1u: return 0x02CE00u;
    case 2u: return 0x05AA00u;
    case 3u: return 0x089800u;
    case 4u: return 0x0B9600u;
    case 5u: return 0x0EA400u;
    case 6u: return 0x11C400u;
    case 7u: return 0x14F600u;
    case 8u: return 0x183800u;
    case 9u: return 0x1B8E00u;
    case 10u: return 0x1EF600u;
    case 11u: return 0x227000u;
    case 12u: return 0x25FE00u;
    case 13u: return 0x29A200u;
    case 14u: return 0x2D5800u;
    case 15u: return 0x312400u;
    case 16u: return 0x350600u;
    case 17u: return 0x38FC00u;
    case 18u: return 0x3D0800u;
    case 19u: return 0x412C00u;
    case 20u: return 0x456800u;
    case 21u: return 0x49BA00u;
    case 22u: return 0x4E2400u;
    case 23u: return 0x52A800u;
    case 24u: return 0x574600u;
    case 25u: return 0x5BFC00u;
    case 26u: return 0x60CE00u;
    case 27u: return 0x65B800u;
    case 28u: return 0x6AC200u;
    case 29u: return 0x6FE400u;
    case 30u: return 0x752600u;
    case 31u: return 0x7A8800u;
    case 32u: return 0x7FFE00u;
    default: return 0u;
    }
}
// LOG.z's table: log2(1 + j / 32) * 2^18, j = 0..32 (hardware values,
// Vertex_shader_ILU_precision LOGP_Z).
uint ilu_logp_table(uint j) {
    switch (j) {
    case 0u: return 0x00000u;
    case 1u: return 0x02DB6u;
    case 2u: return 0x059BDu;
    case 3u: return 0x08493u;
    case 4u: return 0x0AE2Du;
    case 5u: return 0x0D6A6u;
    case 6u: return 0x0FE20u;
    case 7u: return 0x12468u;
    case 8u: return 0x149CEu;
    case 9u: return 0x16E47u;
    case 10u: return 0x191DFu;
    case 11u: return 0x1B4A1u;
    case 12u: return 0x1D696u;
    case 13u: return 0x1F7C9u;
    case 14u: return 0x2183Fu;
    case 15u: return 0x23804u;
    case 16u: return 0x2571Eu;
    case 17u: return 0x27592u;
    case 18u: return 0x2936Bu;
    case 19u: return 0x2B0ABu;
    case 20u: return 0x2CD5Au;
    case 21u: return 0x2E97Cu;
    case 22u: return 0x3051Au;
    case 23u: return 0x32035u;
    case 24u: return 0x33AD3u;
    case 25u: return 0x354F7u;
    case 26u: return 0x36EA9u;
    case 27u: return 0x387E9u;
    case 28u: return 0x3A0BDu;
    case 29u: return 0x3B928u;
    case 30u: return 0x3D12Bu;
    case 31u: return 0x3E8D5u;
    case 32u: return 0x3FFFFu;
    default: return 0u;
    }
}
// 2^f's mantissa fraction (23 bits) for f in [0, 1): f truncated to 13
// bits, the table interpolated linearly between its 32 entries.
uint ilu_expp_frac(float f) {
    uint F = min(uint(f * 8192.0f), 8191u), j = F >> 8u, r = F & 255u;
    uint a = ilu_expp_table(j), b = ilu_expp_table(j + 1u);
    return a + (((b - a) * r) >> 8u);
}
// LOG.z of a normal float: e + the table's log2 of the mantissa (its
// fraction truncated to 13 bits, interpolated), computed exactly in units
// of 2^-26 and truncated toward zero to a float.
float ilu_logp_z(uint a) {
    int e = int(a >> 23u) - 127;
    uint F = (a & 0x7FFFFFu) >> 10u, j = F >> 8u, r = F & 255u;
    uint la = ilu_logp_table(j), lb = ilu_logp_table(j + 1u);
    uint N = la * 256u + (lb - la) * r;                     // log2(m) * 2^26
    if (e == 0) {
        if (N == 0u) return 0.0f;
        int m = findMSB(N);
        uint top = m > 23 ? N >> uint(m - 23) : N << uint(23 - m);
        return uintBitsToFloat(uint(m - 26 + 127) << 23u | (top & 0x7FFFFFu));
    }
    // |e * 2^26 + N| as hi:lo (34 bits at most).
    uint ae = uint(e < 0 ? -e : e), hi, lo;
    if (e > 0) { hi = ae >> 6u; lo = ((ae & 63u) << 26u) | N; }
    else if (N == 0u) { hi = ae >> 6u; lo = (ae & 63u) << 26u; }
    else { hi = (ae - 1u) >> 6u; lo = (((ae - 1u) & 63u) << 26u) | (0x4000000u - N); }
    int m = hi != 0u ? 32 + findMSB(hi) : findMSB(lo);
    uint top;   // the 24 leading bits, truncated
    if (m >= 32 + 23) top = hi >> uint(m - 32 - 23);
    else if (m > 23) top = (hi << uint(32 - (m - 23))) | (lo >> uint(m - 23));
    else top = lo << uint(23 - m);
    return uintBitsToFloat((e < 0 ? 0x80000000u : 0u) | uint(m - 26 + 127) << 23u | (top & 0x7FFFFFu));
}
// EXP.z's 2^p (for LIT's power too): 2^floor(p) times the table's 2^frac.
float ilu_exp2_z(float p) {
    float fv = floor(p);
    if (fv < -126.0f) return 0.0f;
    if (fv > 127.0f) return uintBitsToFloat(0x7F800000u);
    return uintBitsToFloat(uint(int(fv) + 127) << 23u | ilu_expp_frac(p - fv));
}

void write_masked(INOUT(vec4) dst, vec4 v, uint mask) {
    if ((mask & 8u) != 0u) dst.x = v.x;
    if ((mask & 4u) != 0u) dst.y = v.y;
    if ((mask & 2u) != 0u) dst.z = v.z;
    if ((mask & 1u) != 0u) dst.w = v.w;
}

void run_program(uint start) { PROF_COUNT(prog_runs++);
    [[dont_unroll]] for (uint slot = start; slot < 136u; slot++) {
        uint b = VS_PROGRAM_DW + slot * 4u;
        uvec4 w = uvec4(gpu.data[b], gpu.data[b + 1u], gpu.data[b + 2u], gpu.data[b + 3u]);
        uint ilu = fld(w, 1u, 25u, 3u), mac = fld(w, 1u, 21u, 4u);
        uint cidx = fld(w, 1u, 13u, 8u), vidx = fld(w, 1u, 9u, 4u);
        bool rel = fld(w, 3u, 1u, 1u) != 0u;
        uint a_swz = fld(w, 1u, 0u, 8u);
        uint b_swz = fld(w, 2u, 17u, 8u);
        uint c_swz = fld(w, 2u, 2u, 8u);
        vec4 A = operand(fld(w, 2u, 26u, 2u), fld(w, 2u, 28u, 4u), vidx, cidx, rel, fld(w, 1u, 8u, 1u), a_swz);
        vec4 B = operand(fld(w, 2u, 11u, 2u), fld(w, 2u, 13u, 4u), vidx, cidx, rel, fld(w, 2u, 25u, 1u), b_swz);
        uint c_r = (fld(w, 2u, 0u, 2u) << 2) | fld(w, 3u, 30u, 2u);
        vec4 C = operand(fld(w, 3u, 28u, 2u), c_r, vidx, cidx, rel, fld(w, 2u, 10u, 1u), c_swz);

        vec4 m = vec4(0.0f);
        switch (mac) {
        case 1u:  m = A; break;                                     // MOV
        case 2u:  m = hw_mul(A, B); break;                          // MUL
        case 3u:  m = hw_add(A, C); break;                          // ADD
        case 4u:  m = hw_add(hw_mul(A, B), C); break;               // MAD
        case 5u:  m = vec4(hw_dot3(XYZ(A), XYZ(B))); break;           // DP3
        case 6u:                                                    // DPH
            m = vec4(hw_sum(vec4(XYZ(hw_mul(vec4(XYZ(A), 1.0f), B)), B.w)));
            break;
        case 7u:  m = vec4(hw_dot4(A, B)); break;                   // DP4
        case 8u:  m = vec4(1.0f, hw_mul(YYYY(A), YYYY(B)).y, A.z, B.w); break; // DST
        // MIN / MAX select an operand in the same sign-magnitude order
        // (MAX(1.5, NaN) = NaN, MIN(1.5, -qNaN) = -qNaN, MAX(-0, +0) = +0).
        case 9u:  m = mix(A, B, lessThan(order_key(B), order_key(A))); break;   // MIN
        case 10u: m = mix(A, B, greaterThan(order_key(B), order_key(A))); break; // MAX
        // SLT / SGE compare the operands' bits in sign-magnitude order, a
        // total order: -0 < +0 < denormals, and a NaN equals the same NaN
        // (Vertex_shader_exceptional_* comparator rows: SGE(NaN, NaN) = 1,
        // SGE(-0, +0) = 0, SGE(+0, denormal) = 0).
        case 11u: m = vec4(lessThan(order_key(A), order_key(B))); break;          // SLT
        case 12u: m = vec4(greaterThanEqual(order_key(A), order_key(B))); break;  // SGE
        case 13u:                                                   // ARL
            // A plain floor, no bias (Emusyne hardware research, raddad772:
            // arl, 192 of 192 words; arl_s1, the index of an S1 or UB
            // attribute times a constant).  Infinite, NaN and huge operands
            // make A0-relative constant reads return zero
            // (Vertex_shader_exceptional_ILU ARL page: inf, NaN, ±MAX);
            // int() of them is undefined in GLSL.  A denormal is zero
            // (xemu-tests exceptional values: ARL of -denormal reads c[0]).
            a0 = (floatBitsToUint(A.x) & 0x7FFFFFFFu) >= 0x4B000000u ? 0x40000000
               : (floatBitsToUint(A.x) & 0x7F800000u) == 0u ? 0 : int(floor(A.x));
            break;
        default: break;
        }
        vec4 il = vec4(0.0f);
        switch (ilu) {
        case 1u: il = C; break;                                     // MOV
        case 2u: il = vec4(hw_rcp1(C.x)); break;                    // RCP
        case 3u: {                                                  // RCC
            float v = hw_rcp1(C.x);
            // |1/x| clamped to [2^-64, 2^64] (xemu's 1.884467e19 is a
            // typo of 2^64 = 1.8446744e19: W_param rcc_w_zero_inf_z+-2 / 4
            // put 1/(2^-65) at exactly 2^64).  The sign is the operand's
            // (1/-inf = -2^-64; a GPU's 1/-inf may lose the -0).
            float av = clamp(abs(v), uintBitsToFloat(0x1F800000u), uintBitsToFloat(0x5F800000u));
            il = vec4((floatBitsToUint(C.x) >> 31) != 0u ? -av : av);
            if ((floatBitsToUint(C.x) & 0x7FFFFFFFu) > 0x7F800000u) il = vec4(C.x);   // NaN stays NaN
            break;
        }
        case 4u: il = vec4(hw_rsq1(C.x)); break;                    // RSQ
        // EXP / LOG / LIT follow the hardware log of
        // Vertex_shader_exceptional_ILU (nxdk_pgraph_tests): NaNs pass
        // through unchanged where noted, zero and denormal operands count as
        // zero, results below 2^-126 flush to zero.  The z approximations
        // (EXP 2^f, LOG log2 m, LIT's power) are the hardware's 33-entry
        // tables, interpolated (ilu_expp_frac(), ilu_logp_z()).
        case 5u: {                                                  // EXP
            uint cb = floatBitsToUint(C.x), ex = (cb >> 23) & 0xFFu;
            float inf = uintBitsToFloat(0x7F800000u);
            if ((cb & 0x7FFFFFFFu) > 0x7F800000u) {
                // NaN: x = +inf, y = the operand's NaN, z = canonical NaN.
                il = vec4(inf, C.x, uintBitsToFloat(0x7FFFFFFFu), 1.0f);
            } else if (ex == 0xFFu) {
                il = (cb >> 31) != 0u ? vec4(0.0f, 0.0f, 0.0f, 1.0f) : vec4(inf, 0.0f, inf, 1.0f);
            } else if (ex == 0u) {
                il = vec4(1.0f, 0.0f, 1.0f, 1.0f);
            } else {
                int fl; float fr, ft;
                if ((cb >> 31) == 0u) {
                    float fv = floor(C.x);
                    fl = int(min(fv, 128.0f));
                    fr = C.x - fv;   // exact: 2^-24 gives y = 2^-24
                    ft = fr;
                } else {
                    // A negative operand goes through fixed point with 23
                    // fractional bits, its magnitude rounded up (-0.50000006
                    // gives y = 0.5 - 2^-23); magnitudes below 2^-23 are
                    // dropped, which leaves x = 1, y = 1, z = 1 (-2^-24).
                    int e = int(ex) - 127;
                    uint M = (cb & 0x7FFFFFu) | 0x800000u, ip, fb;
                    if (e >= 0) {
                        ip = e > 23 ? 0x40000000u : M >> uint(23 - e);
                        fb = e > 23 ? 0u : (M << uint(e)) & 0x7FFFFFu;
                    } else if (e <= -24) {
                        ip = 0u; fb = 0u;
                    } else {
                        uint mag = (M >> uint(-e)) + ((M & ((1u << uint(-e)) - 1u)) != 0u ? 1u : 0u);
                        ip = mag >> 23; fb = mag & 0x7FFFFFu;
                    }
                    fl = -int(min(ip, 0x40000000u)) - (fb != 0u ? 1 : 0);
                    // y = 1 - the fraction: 0 for a negative integer (EXP
                    // of -2 / -1 give y = 0, Vertex_shader_ILU_precision
                    // Known), 1.0 for a dropped magnitude below 2^-23.
                    uint fu = 0x800000u - fb;
                    if (fb == 0u && e > -24) fu = 0u;
                    fr = float(fu) * (1.0f / 8388608.0f);
                    ft = float(fu & 0x7FFFFFu) * (1.0f / 8388608.0f);
                }
                float x = fl < -126 ? 0.0f : exp2(float(fl));
                float z = fl < -126 ? 0.0f : fl > 127 ? uintBitsToFloat(0x7F800000u)
                        : uintBitsToFloat(uint(fl + 127) << 23u | ilu_expp_frac(ft));
                il = vec4(x, fr, z, 1.0f);
            }
            break;
        }
        case 6u: {                                                  // LOG
            uint cb = floatBitsToUint(C.x), a = cb & 0x7FFFFFFFu;
            float inf = uintBitsToFloat(0x7F800000u);
            if (a > 0x7F800000u) il = vec4(C.x, C.x, C.x, 1.0f);     // NaN passes through
            else if (a == 0x7F800000u) il = vec4(inf, 1.0f, inf, 1.0f);
            else if ((a >> 23) == 0u) il = vec4(-inf, 1.0f, -inf, 1.0f); // zero, denormal
            else {
                float e = float(int(a >> 23) - 127);
                float m = uintBitsToFloat((a & 0x7FFFFFu) | 0x3F800000u);
                il = vec4(e, m, ilu_logp_z(a), 1.0f);
            }
            break;
        }
        case 7u: {                                                  // LIT
            uint xb = floatBitsToUint(C.x), yb = floatBitsToUint(C.y), wb = floatBitsToUint(C.w);
            float inf = uintBitsToFloat(0x7F800000u), cnan = uintBitsToFloat(0x7FFFFFFFu);
            // y: the operand's x when its sign is clear (+NaN and denormals
            // too), else 0.
            float d = (xb >> 31) != 0u ? 0.0f : C.x;
            float s;
            if ((xb >> 31) != 0u || ((xb >> 23) & 0xFFu) == 0u) s = 0.0f;   // x <= 0
            else if (((wb >> 23) & 0xFFu) == 0u) s = 1.0f;                   // power 0
            else if ((wb & 0x7FFFFFFFu) > 0x7F800000u || (yb & 0x7FFFFFFFu) > 0x7F800000u) s = cnan;
            else if ((yb >> 31) != 0u || ((yb >> 23) & 0xFFu) == 0u) s = (wb >> 31) != 0u ? inf : 0.0f;
            else if (yb == 0x7F800000u) s = (wb >> 31) != 0u ? 0.0f : inf;
            else {
                // The power is clamped to [-128, 128) (2^(0.5 * 200) gives
                // the same as 2^(0.5 * 128); 0.5^-inf = inf, 2^128 does not).
                // LIT.z = EXP.z of w times LOG.z of y (Vertex_shader_ILU_precision
                // LIT_Z), the power in fixed point: floored to a multiple of
                // 2^-13, and 0 below 2^-13 in size (fitted to the LIT tables of
                // the Emusyne hardware research, raddad772: 252 of 252 results,
                // and nxdk_low_level_nv2a_tests' sqrt(2) power-clamp cases).
                float w = clamp(C.w, -128.0f, uintBitsToFloat(0x42FFFFFFu));
                w = abs(w) < 1.220703125e-4f ? 0.0f : floor(w * 8192.0f) * 1.220703125e-4f;
                float p = ilu_logp_z(yb) * w;
                s = p >= 128.0f ? inf : ilu_exp2_z(p);
            }
            il = vec4(1.0f, d, s, 1.0f);
            break;
        }
        default: break;
        }
        // RCP / RCC / RSQ results are canonical NaNs; EXP / LOG / LIT keep
        // their operands' NaNs where the hardware does.
        if (ilu >= 2u && ilu <= 4u) il = canon_nan(il);

        uint mac_mask = fld(w, 3u, 24u, 4u), ilu_mask = fld(w, 3u, 16u, 4u);
        uint out_r = fld(w, 3u, 20u, 4u);
        // Temporary r12 is oPos: writing it writes the position output.
        bool mac_writes = mac != 0u && mac != 13u;
        if (mac_writes && mac_mask != 0u && out_r <= 12u) {
            write_masked(r_regs[out_r], m, mac_mask);
            if (out_r == 12u) o_regs[0] = r_regs[12];
        }
        if (ilu != 0u && ilu_mask != 0u) {
            // When the MAC unit is busy too (any MAC op, even one that only
            // writes an output register), the ILU's temp destination is r1.
            uint ir = mac != 0u ? 1u : out_r;
            if (ir <= 12u) {
                write_masked(r_regs[ir], il, ilu_mask);
                if (ir == 12u) o_regs[0] = r_regs[12];
            }
        }
        uint o_mask = fld(w, 3u, 12u, 4u);
        if (o_mask != 0u) {
            vec4 val = fld(w, 3u, 2u, 1u) == 0u ? m : il;
            uint addr = fld(w, 3u, 3u, 8u);
            if (fld(w, 3u, 11u, 1u) != 0u) {
                if ((addr & 0xFu) == 5u) {
                    // oFog is a scalar: any write mask writes its x.
                    o_regs[5].x = val.x;
                } else {
                    write_masked(o_regs[addr & 0xFu], val, o_mask);
                }
                if ((addr & 0xFu) == 0u) r_regs[12] = o_regs[0];
            } else {
                // Constant memory (state shaders), relative with A0X.
                vsh_const_write(uint(max(int(addr) + (rel ? a0 : 0), 0)), val, o_mask);
            }
        }
        if (fld(w, 3u, 0u, 1u) != 0u) break;   // final
    }
}
