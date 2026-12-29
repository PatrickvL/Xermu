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

// A NaN result is the canonical 0x7FFFFFFF, whatever the operands' NaN
// (Vertex_shader_exceptional_*: qNaN · 1.5, 1.5 + sNaN, inf - inf, RCP of
// any NaN all give 0x7FFFFFFF).
float canon_nan(float v) { return (floatBitsToUint(v) & 0x7FFFFFFFu) > 0x7F800000u ? uintBitsToFloat(0x7FFFFFFFu) : v; }
vec4 canon_nan(vec4 v) { return vec4(canon_nan(v.x), canon_nan(v.y), canon_nan(v.z), canon_nan(v.w)); }

#include "nv2a_tables.glsl"   // (CTAB: the table's accessor)

// RCP: hw_rcp1() (nv2a_common.glsl, shared with the texture unit); RSQ
// follows the same structure.
// m 2^-23 in [1, 4) (an odd exponent's mantissa doubled), c / 128 its
// interval's midpoint.  The estimate q 2^-7 is 1 / sqrt(c / 128) to nearest:
// the largest q with (2 q - 1)^2 c <= 2^23, which stays within 64..127.
// t = floor(q (3 2^37 - m q^2) / 2^32) is the first step's 2^13 y,
// r = 2^49 - m t^2 (>= 0), and the second step's 2^24 y = t 2^11 +
// floor(t r / 2^39).
// The estimates q, a byte each: entry i = parity * 64 + the mantissa's top 6
// fraction bits is byte i & 3 of word i >> 2 (the search above, tabulated).
CONST_ARRAY(uint, HW_RSQ_EST, 32)
    0x7D7E7F7Fu, 0x797A7B7Cu, 0x76777778u, 0x73747475u, 0x70717172u, 0x6D6E6F6Fu, 0x6B6C6C6Du, 0x69696A6Au,
    0x67676868u, 0x65656666u, 0x63636464u, 0x61616262u, 0x5F606061u, 0x5E5E5E5Fu, 0x5C5D5D5Du, 0x5B5B5B5Cu,
    0x5859595Au, 0x56565757u, 0x53545455u, 0x51525253u, 0x4F505051u, 0x4D4E4E4Fu, 0x4C4C4D4Du, 0x4A4A4B4Bu,
    0x4949494Au, 0x47484848u, 0x46464647u, 0x45454546u, 0x43444444u, 0x42434343u, 0x41414242u, 0x40404141u
CONST_ARRAY_END;
uint hw_rsq_est(uint i) { return CTAB(HW_RSQ_EST, CT_RSQ_EST, i); }   // (nv2a_tables.glsl)
uint hw_rsq_mant(uint m) {
    uint odd = m >> 24;
    uint i = (odd << 6) | ((m >> (17u + odd)) & 0x3Fu);
    uint q = (hw_rsq_est(i >> 2) >> ((i & 3u) * 8u)) & 0xFFu;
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
    else if (mux == NV_VSH_MUX_V) x = v_regs[v];
    // A0 from an infinite, NaN or huge ARL operand reads zero (see ARL), and
    // so does an index below c0 (Emusyne hardware research, raddad772: arl,
    // c[a0.x + 60] with a0.x -61 to -71).
    else if (rel && (abs(a0) > 0x10000 || int(c) + a0 < 0)) x = vec4(0.0f);
    else                x = vsh_const(uint(int(c) + (rel ? a0 : 0)));
    if (swz != NV_VSH_SWZ_XYZW)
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
// (Selects, not branches: one path for every lane of the driver's SIMD.)
float hw_mul_wide(float a, float b) {
    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);
    uint ea = (ua >> 23) & 0xFFu, eb = (ub >> 23) & 0xFFu;
    uint hi, lo;
    umulExtended((ua & 0x7FFFFFu) | 0x800000u, (ub & 0x7FFFFFu) | 0x800000u, hi, lo);
    // The 48-bit product's top 24 bits (bit 47 is hi bit 15).
    bool top = (hi & 0x8000u) != 0u;
    uint m = top ? (hi << 8) | (lo >> 24) : (hi << 9) | (lo >> 23);
    int e = int(ea + eb) - 127 + (top ? 1 : 0);
    uint sign = (ua ^ ub) & 0x80000000u;
    // No infinity or denormal from finite operands: overflow saturates at
    // ±MAX, underflow gives a signed zero (MUL MAX·2 = MAX, -2^-126·0.5 = -0).
    float r = uintBitsToFloat(e >= 255 ? sign | 0x7F7FFFFFu : e <= 0 ? sign : sign | (uint(e) << 23) | (m & 0x7FFFFFu));
    r = ea == 0xFFu || eb == 0xFFu ? canon_nan(a * b) : r;
    // Zero and denormal operands count as zero (MAD den·inf + 1.5 = 1.5).
    return ea == 0u || eb == 0u ? 0.0f : r;
}
float hw_mul1(float a, float b) {
    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);
    uint ea = (ua >> 23) & 0xFFu, eb = (ub >> 23) & 0xFFu;
    int e = int(ea + eb) - 127;   // the product's exponent is e or e + 1
    bool zero = ea == 0u || eb == 0u;   // (a zero or denormal operand, as hw_mul_wide() has it)
    // Normal operands and product: a · b rounded to nearest is the
    // truncated product or one unit above it, above when the exact
    // product's low 32 bits fall short of the rounded mantissa's (shifted
    // by s, 23 to 25: the product's 48 bits against the result's 24).
    // Worked out for every operand; the rare other ones take the one branch:
    // a rounded exponent ep in 2..253 means finite operands and e in 1..253
    // (ep is e or e + 1), the rest (some of them normal) go the wide way.
    precise float p = a * b;
    uint up = floatBitsToUint(p);
    uint ep = (up >> 23) & 0xFFu;
    uint s = ep - uint(e) + 23u;
    uint lo = ((ua & 0x7FFFFFu) | 0x800000u) * ((ub & 0x7FFFFFu) | 0x800000u);
    float r = int(lo - (((up & 0x7FFFFFu) | 0x800000u) << (s & 31u))) < 0 ? uintBitsToFloat(up - 1u) : p;
    if (!zero && ep - 2u > 251u) r = hw_mul_wide(a, b);
    return zero ? 0.0f : r;
}
vec4 hw_mul(vec4 a, vec4 b) {
    return vec4(hw_mul1(a.x, b.x), hw_mul1(a.y, b.y), hw_mul1(a.z, b.z), hw_mul1(a.w, b.w));
}
// A sum's result from s, the terms' sum in units of 2^-28 of the largest
// term's leading bit (exponent field emax), truncated to 24 bits.
// Overflow saturates at ±MAX (ADD MAX + MAX), a denormal result flushes to
// zero (1.5·2^-126 - 2^-126).
float hw_sum_result(int s, uint emax) {
    uint a = uint(abs(s)), sign = s < 0 ? 0x80000000u : 0u;
    int msb = findMSB(a), re = int(emax) + msb - 28;   // (s = 0: msb -1, the shifts stay in range)
    uint m = (a << uint(max(23 - msb, 0))) >> uint(max(msb - 23, 0));
    return s == 0 || re <= 0 ? 0.0f : uintBitsToFloat(sign | (re >= 255 ? 0x7F7FFFFFu : (uint(re) << 23) | (m & 0x7FFFFFu)));
}
// Sum of the terms t (unused ones 0).  A term in those units is below 2^29
// (0 when 2^29 or more below the largest; denormals count as zero).
float hw_sum(vec4 t) {
    uvec4 u = floatBitsToUint(t);
    uvec4 e = (u >> 23) & 0xFFu;
    uint emax = max(max(e.x, e.y), max(e.z, e.w));
    ivec4 m = ivec4((((u & 0x7FFFFFu) | 0x800000u) << uvec4(5u)) >> min(uvec4(emax) - e, uvec4(29u)));
    m = mix(m, ivec4(0), equal(e, uvec4(0u)));
    m = mix(m, ivec4(-m), lessThan(floatBitsToInt(t), ivec4(0)));
    return any(equal(e, uvec4(0xFFu))) ? canon_nan(t.x + t.y + t.z + t.w) : hw_sum_result(m.x + m.y + m.z + m.w, emax);
}
float hw_add1(float a, float b) {
    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);
    uint ea = (ua >> 23) & 0xFFu, eb = (ub >> 23) & 0xFFu;
    uint emax = max(ea, eb);
    int ma = ea == 0u ? 0 : int((((ua & 0x7FFFFFu) | 0x800000u) << 5) >> min(emax - ea, 29u));
    int mb = eb == 0u ? 0 : int((((ub & 0x7FFFFFu) | 0x800000u) << 5) >> min(emax - eb, 29u));
    float r = hw_sum_result(((ua >> 31) != 0u ? -ma : ma) + ((ub >> 31) != 0u ? -mb : mb), emax);
    return ea == 0xFFu || eb == 0xFFu ? canon_nan(a + b) : r;
}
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
CONST_ARRAY(uint, ILU_EXPP, 33)
    0x000000u, 0x02CE00u, 0x05AA00u, 0x089800u, 0x0B9600u, 0x0EA400u, 0x11C400u, 0x14F600u,
    0x183800u, 0x1B8E00u, 0x1EF600u, 0x227000u, 0x25FE00u, 0x29A200u, 0x2D5800u, 0x312400u,
    0x350600u, 0x38FC00u, 0x3D0800u, 0x412C00u, 0x456800u, 0x49BA00u, 0x4E2400u, 0x52A800u,
    0x574600u, 0x5BFC00u, 0x60CE00u, 0x65B800u, 0x6AC200u, 0x6FE400u, 0x752600u, 0x7A8800u,
    0x7FFE00u
CONST_ARRAY_END;
// LOG.z's table: log2(1 + j / 32) * 2^18, j = 0..32 (hardware values,
// Vertex_shader_ILU_precision LOGP_Z).
CONST_ARRAY(uint, ILU_LOGP, 33)
    0x00000u, 0x02DB6u, 0x059BDu, 0x08493u, 0x0AE2Du, 0x0D6A6u, 0x0FE20u, 0x12468u,
    0x149CEu, 0x16E47u, 0x191DFu, 0x1B4A1u, 0x1D696u, 0x1F7C9u, 0x2183Fu, 0x23804u,
    0x2571Eu, 0x27592u, 0x2936Bu, 0x2B0ABu, 0x2CD5Au, 0x2E97Cu, 0x3051Au, 0x32035u,
    0x33AD3u, 0x354F7u, 0x36EA9u, 0x387E9u, 0x3A0BDu, 0x3B928u, 0x3D12Bu, 0x3E8D5u,
    0x3FFFFu
CONST_ARRAY_END;
uint ilu_expp(uint i) { return CTAB(ILU_EXPP, CT_ILU_EXPP, i); }   // (nv2a_tables.glsl)
uint ilu_logp(uint i) { return CTAB(ILU_LOGP, CT_ILU_LOGP, i); }
// 2^f's mantissa fraction (23 bits) for f in [0, 1): f truncated to 13
// bits, the table interpolated linearly between its 32 entries.
uint ilu_expp_frac(float f) {
    uint F = min(uint(f * 8192.0f), 8191u), j = F >> 8u, r = F & 255u;
    uint a = ilu_expp(j), b = ilu_expp(j + 1u);
    return a + (((b - a) * r) >> 8u);
}
// LOG.z of a normal float: e + the table's log2 of the mantissa (its
// fraction truncated to 13 bits, interpolated), computed exactly in units
// of 2^-26 and truncated toward zero to a float.
float ilu_logp_z(uint a) {
    int e = int(a >> 23u) - 127;
    uint F = (a & 0x7FFFFFu) >> 10u, j = F >> 8u, r = F & 255u;
    uint la = ilu_logp(j), lb = ilu_logp(j + 1u);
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

void write_masked(INOUT(vec4) dst, vec4 v, uint mask) {
    if ((mask & 8u) != 0u) dst.x = v.x;
    if ((mask & 4u) != 0u) dst.y = v.y;
    if ((mask & 2u) != 0u) dst.z = v.z;
    if ((mask & 1u) != 0u) dst.w = v.w;
}

// One instruction, its words w[1..3] (w[0] unused): run_program()'s step;
// the vertex pre-transform pass also runs it on specialised words.
void vsh_step(uvec4 w) {
    uint ilu = NV_GET(w[1u], NV_VSH_W1_ILU), mac = NV_GET(w[1u], NV_VSH_W1_MAC);
    uint cidx = NV_GET(w[1u], NV_VSH_W1_CONST), vidx = NV_GET(w[1u], NV_VSH_W1_V);
    bool rel = NV_GET(w[3u], NV_VSH_W3_A0X) != 0u;
    uint a_swz = NV_GET(w[1u], NV_VSH_W1_A_SWZ);
    uint b_swz = NV_GET(w[2u], NV_VSH_W2_B_SWZ);
    uint c_swz = NV_GET(w[2u], NV_VSH_W2_C_SWZ);
    // Only the operands the instruction's operations read (the ILU's is C).
    vec4 A = vec4(0.0f), B = vec4(0.0f), C = vec4(0.0f);
    if (((NV_VSH_MAC_READS_A >> mac) & 1u) != 0u)
        A = operand(NV_GET(w[2u], NV_VSH_W2_A_MUX), NV_GET(w[2u], NV_VSH_W2_A_R), vidx, cidx, rel, NV_GET(w[1u], NV_VSH_W1_A_NEG), a_swz);
    if (((NV_VSH_MAC_READS_B >> mac) & 1u) != 0u)
        B = operand(NV_GET(w[2u], NV_VSH_W2_B_MUX), NV_GET(w[2u], NV_VSH_W2_B_R), vidx, cidx, rel, NV_GET(w[2u], NV_VSH_W2_B_NEG), b_swz);
    if (((NV_VSH_MAC_READS_C >> mac) & 1u) != 0u || ilu != 0u) {
        uint c_r = (NV_GET(w[2u], NV_VSH_W2_C_R_HIGH) << 2) | NV_GET(w[3u], NV_VSH_W3_C_R_LOW);
        C = operand(NV_GET(w[3u], NV_VSH_W3_C_MUX), c_r, vidx, cidx, rel, NV_GET(w[2u], NV_VSH_W2_C_NEG), c_swz);
    }

    // The product and sum units, each used once whatever the operation:
    // MUL / MAD / DPx / DST take the product, ADD / MAD the per-lane sum,
    // DP3 / DPH / DP4 the product lanes' sum (DPH adds B.w itself).
    vec4 m = vec4(0.0f);
    vec4 P = vec4(0.0f);
    if (mac == NV_VSH_MAC_MUL || (mac >= NV_VSH_MAC_MAD && mac <= NV_VSH_MAC_DST)) {
        // Only the lanes the operation reads (DP3 / DPH: xyz, DST: y): a
        // zero operand leaves hw_mul1() at once, with 0 whatever the other.
        vec4 Ap = A;
        if (mac == NV_VSH_MAC_DP3 || mac == NV_VSH_MAC_DPH) Ap.w = 0.0f;
        else if (mac == NV_VSH_MAC_DST) Ap = vec4(0.0f, A.y, 0.0f, 0.0f);
        P = hw_mul(Ap, B);
    }
    if (mac == NV_VSH_MAC_ADD || mac == NV_VSH_MAC_MAD) m = hw_add(mac == NV_VSH_MAC_MAD ? P : A, C);
    if (mac >= NV_VSH_MAC_DP3 && mac <= NV_VSH_MAC_DP4)
        m = vec4(hw_sum(vec4(XYZ(P), mac == NV_VSH_MAC_DP4 ? P.w : mac == NV_VSH_MAC_DPH ? B.w : 0.0f)));
    // MIN / MAX / SLT / SGE: one sign-magnitude comparison, both ways.
    bvec4 lt = bvec4(false), gt = bvec4(false);
    if (mac >= NV_VSH_MAC_MIN && mac <= NV_VSH_MAC_SGE) {
        ivec4 kA = order_key(A), kB = order_key(B);
        lt = lessThan(kA, kB);
        gt = lessThan(kB, kA);
    }
    switch (mac) {
    case NV_VSH_MAC_MOV: m = A; break;
    case NV_VSH_MAC_MUL: m = P; break;
    case NV_VSH_MAC_DST: m = vec4(1.0f, P.y, A.z, B.w); break;
    // MIN / MAX select an operand in the same sign-magnitude order
    // (MAX(1.5, NaN) = NaN, MIN(1.5, -qNaN) = -qNaN, MAX(-0, +0) = +0).
    case NV_VSH_MAC_MIN: m = mix(A, B, gt); break;
    case NV_VSH_MAC_MAX: m = mix(A, B, lt); break;
    // SLT / SGE compare the operands' bits in sign-magnitude order, a
    // total order: -0 < +0 < denormals, and a NaN equals the same NaN
    // (Vertex_shader_exceptional_* comparator rows: SGE(NaN, NaN) = 1,
    // SGE(-0, +0) = 0, SGE(+0, denormal) = 0).
    case NV_VSH_MAC_SLT: m = vec4(lt); break;
    case NV_VSH_MAC_SGE: m = vec4(1.0f) - vec4(lt); break;
    case NV_VSH_MAC_ARL:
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
    float rc = 0.0f;   // (RCP / RCC: the one reciprocal unit)
    // The ILU's two tables, one lookup each (below the switch): log2 for
    // LOG.z and LIT's log2(y) (log_in), 2^frac for EXP.z and LIT's power
    // (exp_e, exp_f); LIT takes both, the power w its multiplier.
    bool log_z = false, exp_z = false;
    uint log_in = 0u;
    int exp_e = 0;
    float exp_f = 0.0f, lit_w = 0.0f;
    if (ilu == NV_VSH_ILU_RCP || ilu == NV_VSH_ILU_RCC) rc = hw_rcp1(C.x);
    switch (ilu) {
    case NV_VSH_ILU_MOV: il = C; break;
    case NV_VSH_ILU_RCP: il = vec4(rc); break;
    case NV_VSH_ILU_RCC: {
        float v = rc;
        // |1/x| clamped to [2^-64, 2^64] (xemu's 1.884467e19 is a
        // typo of 2^64 = 1.8446744e19: W_param rcc_w_zero_inf_z+-2 / 4
        // put 1/(2^-65) at exactly 2^64).  The sign is the operand's
        // (1/-inf = -2^-64; a GPU's 1/-inf may lose the -0).
        float av = clamp(abs(v), uintBitsToFloat(0x1F800000u), uintBitsToFloat(0x5F800000u));
        il = vec4((floatBitsToUint(C.x) >> 31) != 0u ? -av : av);
        if ((floatBitsToUint(C.x) & 0x7FFFFFFFu) > 0x7F800000u) il = vec4(C.x);   // NaN stays NaN
        break;
    }
    case NV_VSH_ILU_RSQ: il = vec4(hw_rsq1(C.x)); break;
    // EXP / LOG / LIT follow the hardware log of
    // Vertex_shader_exceptional_ILU (nxdk_pgraph_tests): NaNs pass
    // through unchanged where noted, zero and denormal operands count as
    // zero, results below 2^-126 flush to zero.  The z approximations
    // (EXP 2^f, LOG log2 m, LIT's power) are the hardware's 33-entry
    // tables, interpolated (ilu_expp_frac(), ilu_logp_z()).
    case NV_VSH_ILU_EXP: {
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
            // x = 2^fl from its bits (exp2() is neither exact nor cheap on
            // a GPU); z the same exponent with the table's fraction.
            float x = uintBitsToFloat(uint(clamp(fl, -127, 128) + 127) << 23u);   // 0 below 2^-126, +inf above 2^127
            il = vec4(x, fr, x, 1.0f);
            exp_z = fl >= -126 && fl <= 127;
            exp_e = fl;
            exp_f = ft;
        }
        break;
    }
    case NV_VSH_ILU_LOG: {
        uint cb = floatBitsToUint(C.x), a = cb & 0x7FFFFFFFu;
        float inf = uintBitsToFloat(0x7F800000u);
        if (a > 0x7F800000u) il = vec4(C.x, C.x, C.x, 1.0f);     // NaN passes through
        else if (a == 0x7F800000u) il = vec4(inf, 1.0f, inf, 1.0f);
        else if ((a >> 23) == 0u) il = vec4(-inf, 1.0f, -inf, 1.0f); // zero, denormal
        else {
            float e = float(int(a >> 23) - 127);
            float m = uintBitsToFloat((a & 0x7FFFFFu) | 0x3F800000u);
            il = vec4(e, m, 0.0f, 1.0f);
            log_z = true;
            log_in = a;
        }
        break;
    }
    case NV_VSH_ILU_LIT: {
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
            lit_w = abs(w) < 1.220703125e-4f ? 0.0f : floor(w * 8192.0f) * 1.220703125e-4f;
            log_z = true;
            log_in = yb;
            s = 0.0f;   // (below)
        }
        il = vec4(1.0f, d, s, 1.0f);
        break;
    }
    default: break;
    }
    if (log_z) {
        float lz = ilu_logp_z(log_in);
        if (ilu == NV_VSH_ILU_LOG) il.z = lz;
        else {
            // LIT: 2^p, 2^floor(p) times the table's 2^frac.
            float p = lz * lit_w, fv = floor(p);
            il.z = p >= 128.0f || fv > 127.0f ? uintBitsToFloat(0x7F800000u) : 0.0f;
            exp_z = p < 128.0f && fv >= -126.0f && fv <= 127.0f;
            exp_e = int(fv);
            exp_f = p - fv;
        }
    }
    if (exp_z) il.z = uintBitsToFloat(uint(exp_e + 127) << 23u | ilu_expp_frac(exp_f));
    // RCP / RCC / RSQ results are canonical NaNs (one scalar, replicated);
    // EXP / LOG / LIT keep their operands' NaNs where the hardware does.
    if (ilu >= NV_VSH_ILU_RCP && ilu <= NV_VSH_ILU_RSQ) il = vec4(canon_nan(il.x));

    uint mac_mask = NV_GET(w[3u], NV_VSH_W3_OUT_MAC_MASK), ilu_mask = NV_GET(w[3u], NV_VSH_W3_OUT_ILU_MASK);
    uint out_r = NV_GET(w[3u], NV_VSH_W3_OUT_R);
    // Temporary r12 is oPos: writing it writes the position output.
    bool mac_writes = mac != NV_VSH_MAC_NOP && mac != NV_VSH_MAC_ARL;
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
    uint o_mask = NV_GET(w[3u], NV_VSH_W3_OUT_O_MASK);
    if (o_mask != 0u) {
        vec4 val = NV_GET(w[3u], NV_VSH_W3_OUT_MUX) == 0u ? m : il;
        uint addr = NV_GET(w[3u], NV_VSH_W3_OUT_ADDRESS);
        if (NV_GET(w[3u], NV_VSH_W3_OUT_ORB) != 0u) {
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
}

void run_program(uint start) { PROF_COUNT(prog_runs++);
    [[dont_unroll]] for (uint slot = start; slot < 136u; slot++) {
        uint b = g_vsh_program + slot * 4u;
        uvec4 w = uvec4(0u, gpu.data[b + 1u], gpu.data[b + 2u], gpu.data[b + 3u]);   // (w[0] is unused)
        vsh_step(w);
        if (NV_GET(w[3u], NV_VSH_W3_FINAL) != 0u) break;   // final
    }
}
