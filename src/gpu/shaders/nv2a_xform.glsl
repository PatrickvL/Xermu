// ---------------------------------------------------------------------------
// nv2a_xform.glsl -- one stream vertex through the NV2A transform: attribute
// fetch (nv2a_fetch.glsl), the vertex program (nv2a_vsh.glsl) or the fixed
// function, the specular outputs and the point size.  Shared by the draw
// vertex shader and compiled as C++ (test_nv2a_xform).
//
// The includer defines, before including nv2a_vsh.glsl / nv2a_fetch.glsl /
// this file: vsh_const(i), vsh_const_write(i, v, mask) (see nv2a_vsh.glsl) and
// current_attribute(i) (see nv2a_fetch.glsl).
// ---------------------------------------------------------------------------


bool bits_isinf(float x) { return (floatBitsToUint(x) & 0x7FFFFFFFu) == 0x7F800000u; }
bool bits_isnan(float x) { return (floatBitsToUint(x) & 0x7FFFFFFFu) > 0x7F800000u; }

// w is clamped away from 0 and infinity, keeping its sign, to
// ±[2^-64, 2^64] (xemu f54b207812; -0 counts as negative).  NaN: 1.
float clamp_away_zero_inf(float t) {
    if (bits_isnan(t)) return 1.0;
    uint b = floatBitsToUint(t);
    return (b >> 31) == 0u ? clamp(t, uintBitsToFloat(0x1F800000u), uintBitsToFloat(0x5F800000u))
                           : clamp(t, uintBitsToFloat(0xDF800000u), uintBitsToFloat(0x9F800000u));
}

// ===================== Transform classes ===================================
// A draw's transform class: bit 0, it runs a vertex program (the
// interpreter, nv2a_vsh.glsl); bit 1, it uses the fixed function (the
// transform, texture coordinate generation and fog of a draw without a
// program, and the lighting of any draw with LIGHTING_ENABLE, a program's
// too).  So: 1 a vertex program without lighting, 2 the fixed function, 3 a
// lit vertex program.  A pipeline compiles in the parts XF_HAS_PROGRAM /
// XF_HAS_FIXED name (specialization constants 3 and 4 of the vertex and
// the pre-transform compute stage, copied by xf_setup(); the default is
// both) and transforms the draws whose class needs no other part: for
// those, xf_program() and xf_lighting() give what they give with both parts
// in, and the rest of the transform is the same code (test_nv2a_xform).
// The renderer's nv2a_xf_class() is xf_draw_class().
CONST uint XF_CLASS_PROGRAM = 1u, XF_CLASS_FIXED = 2u;
bool XF_HAS_PROGRAM = true, XF_HAS_FIXED = true;
#ifndef NV2A_CPP
layout(constant_id = 3) const bool XF_PROGRAM = true;
layout(constant_id = 4) const bool XF_FIXED = true;
// (Copies, not expressions of the constants: nv2a_common.glsl's rule.)
void xf_setup() {
    XF_HAS_PROGRAM = XF_PROGRAM;
    XF_HAS_FIXED = XF_FIXED;
}
#endif
// The draw runs a vertex program (SET_TRANSFORM_EXECUTION_MODE [1:0] = 2).
bool xf_program(uint draw) {
    return XF_HAS_PROGRAM && (!XF_HAS_FIXED || (dext(draw, EXT_TRANSFORM_MODE) & 3u) == 2u);
}
// LIGHTING_ENABLE of the selected vertex state (select_vstate()).
bool xf_lighting() { return XF_HAS_FIXED && vs_read(NV097_SET_LIGHTING_ENABLE) != 0u; }
uint xf_draw_class(uint draw) {
    if ((dext(draw, EXT_TRANSFORM_MODE) & 3u) != 2u) return XF_CLASS_FIXED;
    select_vstate(draw);
    return vs_read(NV097_SET_LIGHTING_ENABLE) != 0u ? XF_CLASS_PROGRAM | XF_CLASS_FIXED : XF_CLASS_PROGRAM;
}

// ===================== Fixed-function lighting =============================
// PGRAPH state, read from the method registers (the parser ends a batch
// before any of it changes).  Light i's block is LIGHT_SLOT_STRIDE slots
// from light 0's; its registers, in slots from the block's start:

// LIGHT_HALF_ATTENUATION: INFINITE_HALF_VECTOR and LOCAL_ATTENUATION share
// it, the last written (pushbuf_parse.glsl kelvin_method()).
CONST uint LIGHT_AMBIENT = 0u, LIGHT_DIFFUSE = 3u, LIGHT_SPECULAR = 6u,
           LIGHT_DIRECTION = 13u, LIGHT_SPOT_FALLOFF = 16u,
           LIGHT_SPOT_DIRECTION = 19u, LIGHT_POSITION = 23u, LIGHT_HALF_ATTENUATION = 26u;

#define pg_float(m) uintBitsToFloat(vs_at(m##_VS))
// Vectors of consecutive vertex state words (matrix rows, light and
// material parameters, planes): the vector's first slot, its words
// follow each other.  Only for methods the vertex state holds, the
// whole vector in one run (test_nv2a_xform checks every vector read here).
vec3 vs_vec3(uint s) {
    uint i = g_vstate_regs + s;
    return vec3(uintBitsToFloat(gpu.data[i]), uintBitsToFloat(gpu.data[i + 1u]), uintBitsToFloat(gpu.data[i + 2u]));
}
vec4 vs_vec4(uint s) {
    uint i = g_vstate_regs + s;
    return vec4(uintBitsToFloat(gpu.data[i]), uintBitsToFloat(gpu.data[i + 1u]), uintBitsToFloat(gpu.data[i + 2u]),
                uintBitsToFloat(gpu.data[i + 3u]));
}

#define pg_vec3(m) vs_vec3(m##_VS)
#define pg_vec4(m) vs_vec4(m##_VS)

// Row j of matrix n (16 slots each) from the one named (out[j] = dot(v, row j)).
#define pg_row(m, n, j) vs_vec4(m##_VS + (n) * 16u + (j) * 4u)

// Material colour source (SET_COLOR_MATERIAL, 2 bits each: emission [1:0],
// ambient [3:2], diffuse [5:4], specular [7:6]): 0 = material, 1 = vertex
// diffuse, 2 = vertex specular.
vec4 material_source(uint src, vec4 material, vec4 diffuse, vec4 specular) {
    return src == 1u ? diffuse : src == 2u ? specular : material;
}

// Eye space position and normal: model-view 0, or with SET_SKIN_MODE the
// weighted sum over model-view 0..3 (weights in attribute 1; the *G modes
// generate the last weight as 1 − the others).
// Both take one dot product per register row.  Drivers send the inverse
// model-view untransposed (the model-view transposed), so the normal row
// dots make its inverse transpose (XODK, MIT: emitter.cpp "the NV2A
// transforms normals with its transpose"; xemu's vsh-ff does the same).
// Computed once per vertex by eye_space().
vec4 g_eye_pos;
vec3 g_eye_normal;

// The lit colours' arithmetic (hardware: Lighting_accumulation
// ColorPrecision-Threshold, the lowest input giving each colour byte for
// 14 sources).  Each input is rounded to 13 mantissa bits, halves up,
// with the carry passing through the low 8 of them only: a value whose low
// 8 bits there are all ones is truncated instead (just below 0.5 stays
// below).  The terms add up in order, from the scene ambient colour on;
// each step's result is truncated to 13 mantissa bits (nv_trunc13), a
// product (a light's colour times its factor) is added exact.
float lit_in(float x) {
    uint b = floatBitsToUint(x);
    if ((b & 0x7F800000u) == 0x7F800000u) return x;
    if ((b & 0x200u) != 0u && (b & 0x3FC00u) != 0x3FC00u) b += 0x400u;
    return uintBitsToFloat(b & 0xFFFFFC00u);
}
vec3 lit_in3(vec3 v) { return vec3(lit_in(v.x), lit_in(v.y), lit_in(v.z)); }

// acc + a b truncated to 13 mantissa bits, of the exact sum (a, b, acc: 13
// mantissa bits each; exact while the terms have one sign).  a b is the
// sum of two exact products (a's top 10 and low 4 significant bits times
// b), added with error-free sums: acc + a b = s + e exactly.  Only an s on
// the 13-bit grid can truncate wrong, when e takes the sum below it.
// Infinities, NaNs and huge or tiny terms take hw_mul1() (0 times infinity
// is 0) and are truncated as they come.
float lit_mad(float acc, float a, float b) {
    float m = max(max(abs(a), abs(b)), abs(acc));
    float n = min(abs(a), abs(b));
    if (!(m < 1.0e15f) || !(n > 1.0e-15f)) return nv_trunc13(acc + hw_mul1(a, b));
    float ah = uintBitsToFloat(floatBitsToUint(a) & 0xFFFFC000u);
    precise float p1 = ah * b;
    precise float p2 = (a - ah) * b;
    precise float t = p1 + p2;
    precise float tb = t - p1;
    precise float e1 = (p1 - (t - tb)) + (p2 - tb);
    precise float s = acc + t;
    precise float sb = s - acc;
    precise float e2 = (acc - (s - sb)) + (t - sb);
    precise float e = e1 + e2;
    float r = nv_trunc13(s);
    bool below = s > 0.0f ? e < 0.0f : e > 0.0f;
    return r == s && s != 0.0f && below ? uintBitsToFloat(floatBitsToUint(r) - 0x400u) : r;
}
vec3 lit_mad3(vec3 acc, vec3 a, vec3 b) { return vec3(lit_mad(acc.x, a.x, b.x), lit_mad(acc.y, a.y, b.y), lit_mad(acc.z, a.z, b.z)); }

// The specular and spot curves' divide: the quotient rounded to 13
// mantissa bits (lit_in), then times 1 - 2^-13, truncated: two 13-bit
// steps lower, one where that crosses a power of two (hardware,
// ColorPrecision-Threshold: N.H through the curve (0, 0, 1) times a
// specular colour of 1 or 0.8; an exact 0.5 reads 7Fh; also probes tx_spec2,
// tx_spec spot rows, tx_lights (Emusyne hardware research, raddad772): a
// curve value of 1/16 times a light colour of 8 reads 7Fh, 64 / 127 80h).
float hw_curve(float a, float b) {
    float q = lit_in(hw_div1(a, b));
    uint u = floatBitsToUint(q);
    if (q == 0.0f || (u & 0x7F800000u) == 0x7F800000u) return q;
    return uintBitsToFloat(u - ((u & 0x7FFC00u) == 0u ? 0x400u : 0x800u));
}

void eye_space(vec4 position, vec3 normal, vec4 weights) {
    uint skin = vs_read(NV097_SET_SKIN_MODE);
    // 1 = 2G, 2 = 2, 3 = 3G, 4 = 3, 5 = 4G, 6 = 4 matrices.
    uint count = skin == 0u ? 1u : skin <= 2u ? 2u : skin <= 4u ? 3u : 4u;
    bool generated = (skin & 1u) != 0u;
    vec4 ep = vec4(0.0);
    vec3 n = vec3(0.0);
    float sum = 0.0;
    for (uint m = 0u; m < count; m++) {
        float w = count == 1u ? 1.0f : generated && m == count - 1u ? 1.0f - sum : weights[m];
        sum += w;
        vec4 p;
        vec3 q;
        for (uint j = 0u; j < 4u; j++) p[j] = dot(position, pg_row(NV097_SET_MODEL_VIEW_MATRIX0, m, j));
        for (uint j = 0u; j < 3u; j++) q[j] = dot(normal, XYZ(pg_row(NV097_SET_INVERSE_MODEL_VIEW_MATRIX0, m, j)));
        ep += w * p;
        n += w * q;
    }
    if (vs_read(NV097_SET_NORMALIZATION_ENABLE) != 0u && dot(n, n) > 0.0f) n = hw_scale3(n, hw_rsq1(hw_dot3(n, n)));
    g_eye_pos = ep;
    g_eye_normal = n;
}
vec4 eye_position(vec4 position) { return g_eye_pos; }
vec3 eye_normal(vec3 normal) { return g_eye_normal; }

// The NV2A light model, as xemu's vsh-ff.c (D3D premultiplies the light
// colours by the material; SCENE_AMBIENT_COLOR is the global ambient ·
// material ambient + emission).  back: the back-side colours of two-sided
// lighting (the normal negated; SET_BACK_SCENE_AMBIENT_COLOR,
// SET_BACK_MATERIAL_*, SET_SPECULAR_PARAMS_BACK, the lights' back colours
// at 0x0C00 + i·64).
CONST uint LIGHT_LOCAL_RANGE = 9u;
void fixed_function_lighting(vec4 position, vec3 normal, vec4 diffuse, vec4 specular, bool back,
                             OUT(vec4) d0, OUT(vec4) d1) {
    // The back side's sources are SET_COLOR_MATERIAL [15:8] (from the
    // front vertex colours; Lighting_Two_Sided BackMaterialSource*).
    uint cm = vs_read(NV097_SET_COLOR_MATERIAL) >> (back ? 8u : 0u);
    uint emission_src = cm & 3u, ambient_src = (cm >> 2) & 3u;
    uint diffuse_src = (cm >> 4) & 3u, specular_src = (cm >> 6) & 3u;
    vec3 scene = vs_vec3(back ? NV097_SET_BACK_SCENE_AMBIENT_COLOR_VS : NV097_SET_SCENE_AMBIENT_COLOR_VS);
    vec3 emission = vs_vec3(back ? NV097_SET_BACK_MATERIAL_EMISSION_VS : NV097_SET_MATERIAL_EMISSION_VS);
    float alpha = diffuse_src == 0u ? (back ? pg_float(NV097_SET_BACK_MATERIAL_ALPHA) : pg_float(NV097_SET_MATERIAL_ALPHA))
                : diffuse_src == 2u ? specular.w : diffuse.w;
    // Specular power factor (x + L) / (M·x + N) (patent US6417851).
    // SET_SPECULAR_PARAMS holds two triplets: the second approximates half
    // the power of the first (D3D: "the second triplet of power 2p is the
    // first of power p").  An infinite light under an infinite viewer
    // takes the first on x = N·H, H its INFINITE_HALF_VECTOR, a negative
    // N·H too; a half vector the light unit builds per vertex (a local
    // light, or LOCALEYE) the second on x = (N·H)², 0 for N·H < 0
    // (Lighting_accumulation Point-*, SpecParams_FF at low powers).  The
    // factor is 0 where the numerator is not positive and on the unlit
    // side (N·L < 0; N·L = 0 is lit), not clamped to 1 (hardware, abaire's
    // console runs, nxdk_pgraph_tests #464: Specular SpecParams_FF,
    // Limits).  A negative denominator gives a negative factor, which
    // takes light off the sum: #464's pages read it as 0 (one light,
    // SEPARATE_SPECULAR: the colour clamps), but Lighting_control's pages
    // without SEPARATE_SPECULAR darken the diffuse it is added to, and
    // SpecParams_FF InvMechAssault / Specular_back's point light loses
    // what the other light's negative factor takes off.
    uint spm = back ? NV097_SET_SPECULAR_PARAMS_BACK_VS : NV097_SET_SPECULAR_PARAMS_VS;
    vec3 sp = vs_vec3(spm), sp2 = vs_vec3(spm + 3u);

    vec4 ep = eye_position(position);
    vec3 p = XYZ(ep) / ep.w;
    vec3 n = back ? -eye_normal(normal) : eye_normal(normal);
    bool local_eye = NV_TEST(vs_read(NV097_SET_LIGHT_CONTROL), NV097_SET_LIGHT_CONTROL_LOCALEYE);
    // The eye direction of a local light's half vector: towards the eye
    // with LOCALEYE, else SET_EYE_DIRECTION as given (hardware, #464:
    // Specular Limits, Point rows).
    vec3 vp_eye = pg_vec3(NV097_SET_EYE_DIRECTION);
    if (local_eye) {
        vec4 eye = pg_vec4(NV097_SET_EYE_POSITION);
        vp_eye = normalize(XYZ(eye) / eye.w - p);
    }

    // Emission and ambient: from the scene ambient colour unless both come
    // from vertex colours; then it is rebuilt from them.
    vec3 emission_col = XYZ(material_source(emission_src, vec4(0.0), diffuse, specular));
    vec3 ambient_col = XYZ(material_source(ambient_src, vec4(0.0), diffuse, specular));
    vec3 c0 = lit_in3(emission_src == 0u || ambient_src == 0u ? scene : emission_col);
    if (emission_src != 0u || ambient_src != 0u)
        c0 = lit_mad3(c0, lit_in3(emission_src != 0u && ambient_src == 0u ? emission_col : ambient_col), lit_in3(emission));
    vec3 c1 = vec3(0.0);
    vec3 amat = ambient_src == 0u ? vec3(1.0) : ambient_col;
    vec3 dmat = diffuse_src == 0u ? vec3(1.0) : XYZ(material_source(diffuse_src, vec4(1.0), diffuse, specular));
    vec3 smat = specular_src == 0u ? vec3(1.0) : XYZ(material_source(specular_src, vec4(1.0), diffuse, specular));
    uint mask = vs_read(NV097_SET_LIGHT_ENABLE_MASK);
    [[dont_unroll]] for (uint i = 0u; i < 8u; i++) {
        uint kind = (mask >> (i * 2u)) & 3u;    // 1 = infinite, 2 = local, 3 = spot
        if (kind == 0u) continue;
        uint l = NV097_SET_LIGHT_VS + i * LIGHT_SLOT_STRIDE;
        uint lc = back ? NV097_SET_BACK_LIGHT_VS + i * BACK_LIGHT_SLOT_STRIDE : l;   // the light's colours
        float att = 1.0, spot = 1.0, ndl, ndh;
        bool half_built = false;   // the half vector comes from the light unit
        vec3 ha = vs_vec3(l + LIGHT_HALF_ATTENUATION);
        if (kind == 1u) {
            // The direction is used as given, not normalised (Specular
            // ControlFlags_FF: D3D-style (1, 0, 1) lights the quads
            // sqrt(2) times brighter than the unit direction).
            // (Infinite viewer, N·H < 0: also Emusyne hardware research,
            // raddad772: tx_spec2 "infinite H -z N +n".)
            vec3 dir = vs_vec3(l + LIGHT_DIRECTION);
            ndl = hw_dot3(n, dir);
            ndh = local_eye ? dot(n, normalize(normalize(dir) + vp_eye)) : hw_dot3(n, ha);
            half_built = local_eye;
        } else {
            vec3 vp = vs_vec3(l + LIGHT_POSITION) - p;
            float d = length(vp);
            if (!(d <= uintBitsToFloat(vs_at(l + LIGHT_LOCAL_RANGE)))) continue;   // LOCAL_RANGE
            vp = normalize(vp);
            att = 1.0f / (ha.x + ha.y * d + ha.z * d * d);
            ndl = dot(n, vp);
            ndh = dot(n, normalize(vp + vp_eye));
            half_built = true;
            if (kind == 3u) {
                // Spot: s = spotDir·VP + w, clamped to 1, factor
                // (s + L) / (M·s + N) with falloff (L, M, N), clamped to
                // [0, 1]; 0 for s <= 0, s <= -L and a negative denominator.
                // The divide is the MAC's multiply by RCP: a factor below
                // 2^-126 is 0, and so is its product with N·L (hardware,
                // Lighting_spotlight AttenSpotScale_Finite: falloff
                // (0, 0, 2^126) is black under attenuation 2^126, the inner
                // cone too, while 2^120 draws as 1).  A zero denominator
                // gives an infinite factor (FoFixed_0_0_0: the colours
                // saturate where the light's colour is not 0, like
                // AtFixed_0_0_0).
                vec4 sd = vs_vec4(l + LIGHT_SPOT_DIRECTION);
                vec3 sf = vs_vec3(l + LIGHT_SPOT_FALLOFF);
                float sv = min(dot(XYZ(sd), vp) + sd.w, 1.0f);
                float den = hw_mad1(sf.y, sv, sf.z);
                bool lit = sv > 0.0f && sv > -sf.x && den >= 0.0f;
                // An infinite attenuation or factor saturates wherever the
                // factor is positive, however small, and is 0 elsewhere
                // (hardware, Lighting spotlight AttenSpotEdge_C0,
                // AttenSpotScale_Inf with the factor / 2^122).
                if (bits_isinf(att) || (lit && den == 0.0f)) att = lit ? uintBitsToFloat(0x7F800000u) : 0.0f;
                else spot = lit ? clamp(hw_curve(hw_add1(sv, sf.x), den), 0.0f, 1.0f) : 0.0f;
            }
        }
        float pf = 0.0;
        vec3 k = half_built ? sp2 : sp;
        float x = half_built ? ndh * ndh : ndh;
        float num = hw_add1(x, k.x), den = hw_mad1(k.y, x, k.z);
        if (ndl >= 0.0f && (!half_built || ndh >= 0.0f) && num > 0.0f)
            pf = den == 0.0f ? 10000.0f : clamp(hw_curve(num, den), -10000.0f, 10000.0f);
        ndl = max(ndl, 0.0f);
        // 0 times an infinite attenuation is 0 (AtFixed_0_0_0: a zero light
        // colour component stays 0, the others saturate).
        // (The factors and colours beyond one each, i.e. attenuation, spot
        // and material colours, multiply first; untested.)
        c0 = lit_mad3(c0, vec3(lit_in(hw_mul1(spot, att))), lit_in3(vs_vec3(lc + LIGHT_AMBIENT) * amat));
        c0 = lit_mad3(c0, vec3(lit_in(hw_mul1(hw_mul1(ndl, spot), att))), lit_in3(vs_vec3(lc + LIGHT_DIFFUSE) * dmat));
        c1 = lit_mad3(c1, vec3(lit_in(hw_mul1(hw_mul1(pf, spot), att))), lit_in3(vs_vec3(lc + LIGHT_SPECULAR) * smat));
    }
    d0 = vec4(c0, alpha);
    d1 = vec4(c1, specular.w);   // (SPECULAR_ENABLE: see specular_outputs())
}

// ===================== Texture coordinates =================================
// Per stage t: texgen per component (SET_TEXGEN_S/T/R/Q at 0x3C0 + t·16:
// 0 = off (the vertex's coordinate), EYE_LINEAR 0x2400, OBJECT_LINEAR
// 0x2401, SPHERE_MAP 0x2402, NORMAL_MAP 0x8511, REFLECTION_MAP 0x8512;
// planes at 0x840 + t·64), then the texture matrix (0x6C0 + t·64) when
// SET_TEXTURE_MATRIX_ENABLE[t].


vec4 texture_coordinates(uint t, vec4 tc, vec4 position, vec3 normal) {
    uint gen[4];
    bool any_gen = false;
    for (uint c = 0u; c < 4u; c++) {
        gen[c] = vs_reg(NV097_SET_TEXGEN_S, t * 4u + c);
        any_gen = any_gen || gen[c] != 0u;
    }
    if (any_gen) {
        vec4 ep = eye_position(position);
        vec3 n = eye_normal(normal);
        // SET_TEXGEN_VIEW_MODEL INFINITE_VIEWER: the eye vector is (0, 0, 1)
        // (as xemu); the local viewer the normalised eye space position.
        vec3 u = ep.w != 0.0f ? XYZ(ep) / ep.w : XYZ(ep);
        u = vs_read(NV097_SET_TEXGEN_VIEW_MODEL) != 0u ? vec3(0.0, 0.0, 1.0)
          : dot(u, u) > 0.0f ? normalize(u) : u;
        vec3 r = reflect(u, n);
        float m = 2.0f * sqrt(r.x * r.x + r.y * r.y + (r.z + 1.0f) * (r.z + 1.0f));
        vec2 sphere = m > 0.0f ? XY(r) / m + 0.5f : vec2(0.5f);
        for (uint c = 0u; c < 4u; c++) {
            vec4 plane = pg_row(NV097_SET_TEXGEN_PLANE_S, t, c);
            switch (gen[c]) {
            case NV097_SET_TEXGEN_S_V_EYE_LINEAR: tc[c] = dot(ep, plane); break;
            case NV097_SET_TEXGEN_S_V_OBJECT_LINEAR: tc[c] = dot(position, plane); break;
            case NV097_SET_TEXGEN_S_V_SPHERE_MAP: tc[c] = c < 2u ? sphere[c] : tc[c]; break;
            case NV097_SET_TEXGEN_S_V_NORMAL_MAP: tc[c] = c < 3u ? n[c] : tc[c]; break;
            case NV097_SET_TEXGEN_S_V_REFLECTION_MAP: tc[c] = c < 3u ? r[c] : tc[c]; break;
            default: break;
            }
        }
    }
    if (vs_reg(NV097_SET_TEXTURE_MATRIX_ENABLE, t) != 0u) {
        vec4 o;
        for (uint j = 0u; j < 4u; j++) o[j] = dot(tc, pg_row(NV097_SET_TEXTURE_MATRIX0, t, j));
        tc = o;
    }
    return tc;
}

// ===================== Fog =================================================
// The fog distance comes from the fixed-function fog generator
// (SET_FOG_GEN_MODE: 0 = specular alpha, 1 = radial, 2 = planar, 3 = |planar|,
// 6 = the vertex's fog coordinate) or a vertex program's oFog.x; the fog
// factor from SET_FOG_MODE with the SET_FOG_PARAMS bias / scale, as xemu.


// Inf / NaN tests on the bits: they hold whatever float optimisations the
// driver applies (a compiler may assume there are no NaNs in isnan()).

float fixed_function_fog_distance(vec4 position, vec4 specular, vec4 fog_coord) {
    // The eye space position after its w divide: the distance does not
    // change with the eye w (fog_eye_space_w_tests).  The divide is a
    // multiply by 1 / w where 0 times anything is 0 (eye (0, 0, 0, 0) gives
    // distance 0); RADIAL is r² · rsq(r²), 0 for an infinite r² (eye w 0)
    // (MVZeroW pages).
    uint gen = vs_read(NV097_SET_FOG_GEN_MODE);
    // Specular alpha is not clamped (hardware, Fog_eye_space_W SpecAlphaFF:
    // every value reads as the same FOG_X coordinate).
    if (gen == 0u) return specular.w;
    if (gen > 3u) return fog_coord.x;
    vec4 ep = eye_position(position);
    float rw = 1.0f / ep.w;
    vec3 e = mix(XYZ(ep) * rw, vec3(0.0), equal(XYZ(ep), vec3(0.0)));
    vec4 plane = pg_vec4(NV097_SET_FOG_PLANE);
    switch (gen) {
    case 1u: {
        float r2 = dot(e, e);
        return r2 == 0.0f || bits_isinf(r2) ? 0.0f : sqrt(r2);
    }
    // PLANAR and ABS_PLANAR alike: the signed plane distance, the plane's w
    // scaled with the eye w, (plane · eye) / eye w (hardware,
    // Fog_eye_space_W ConstEyePosSign / ConstEyePosAbs / ConstEyePlaneW:
    // absolute planar reads as planar, z / w + plane w, and eye
    // (0, 0, 0, 0) with plane w 10 gives distance 0).  Only the
    // LINEAR_ABS / EXP*_ABS fog modes take the absolute value.
    case 2u:
    case 3u: {
        float n = dot(XYZ(plane), XYZ(ep)) + plane.w * ep.w;
        return n == 0.0f ? 0.0f : n * rw;
    }
    default: return fog_coord.x;
    }
}



// Fetches stream vertex `s` and runs the vertex program or the fixed
// function on it: o_regs hold its outputs; returns its screen position
// (xyz screen space, w = clip w).
// The program run (an includer may run a specialised one: nv2a_vxf_spec.glsl).
#ifndef XF_RUN_PROGRAM
#define XF_RUN_PROGRAM run_program
#endif
vec4 transform_vertex(uint draw, uint s) {
    // A draw fetches only the inputs its program or the fixed function reads
    // (a lit program's colours read them all: fixed-function lighting).
    uint reads = dext(draw, EXT_VREADS);
    g_fetch_mask = xf_program(draw) && xf_lighting() ? NV2A_VA_ALL : reads;
    fetch_vertex(draw, s);

    // A program starts with r0-r11 zero and the outputs (0, 0, 0, 1), r12
    // (oPos) and oD0 too (Emusyne hardware research, raddad772: tx_vsinit,
    // unwritten r12 reads w 3F800000, unwritten oD0 components FF000000).
    for (uint i = 0u; i < 12u; i++) r_regs[i] = vec4(0.0);
    for (uint i = 0u; i < 16u; i++) o_regs[i] = vec4(0.0, 0.0, 0.0, 1.0);
    r_regs[12] = o_regs[0];
    a0 = 0;

    bool program = xf_program(draw);
    // Outputs the program does not write carry over from the vertex six
    // before (the parser's carry_* functions): slot [2:0], value buffer
    // [3], the outputs to take [31:16] (those the state reads).
    uint carry = gpu.data[DRAW_CARRY_DW + draw];
    if (program && (carry >> 16) != 0u) {
        uint b = CTL_CARRY_VALUES + (((carry >> 3) & 1u) * 6u + ((carry & 7u) + s) % 6u) * 64u;
        [[dont_unroll]] for (uint o = 5u; o < 13u; o++) {
            if ((carry & (0x10000u << o)) == 0u) continue;
            uint v = b + o * 4u;
            o_regs[o] = vec4(uintBitsToFloat(gpu.data[v]), uintBitsToFloat(gpu.data[v + 1u]),
                             uintBitsToFloat(gpu.data[v + 2u]), uintBitsToFloat(gpu.data[v + 3u]));
        }
    }
    vec4 screen;
    bool lighting = xf_lighting();
    if (program) {
        XF_RUN_PROGRAM(min(dext(draw, EXT_PROGRAM_START), 135u));
        screen = o_regs[0];
        if (lighting) eye_space(v_regs[0], XYZ(v_regs[2]), v_regs[1]);
    } else {
        // Fixed function: composite matrix (world·view·projection·viewport),
        // NV2A order out[j] = dot(v, M[j]).  Skinned, D3D loads the
        // composite with projection·viewport, applied to the blended eye
        // space position.
        // The eye space position and normal only where something reads
        // them: skinning, lighting, a generated texture coordinate, the
        // RADIAL / PLANAR fog generators, the point parameters.
        bool skinned = vs_read(NV097_SET_SKIN_MODE) != 0u;
        bool no_texgen = (reads & XF_NO_TEXGEN) != 0u;
        if (skinned || lighting || !no_texgen || vs_read(NV097_SET_FOG_GEN_MODE) - 1u < 3u ||
            vs_read(NV097_SET_POINT_PARAMS_ENABLE) != 0u)
            eye_space(v_regs[0], XYZ(v_regs[2]), v_regs[1]);
        vec4 h;
        vec4 src = skinned ? g_eye_pos : v_regs[0];
        for (uint j = 0u; j < 4u; j++) {
            uint b = g_vstate_regs + NV097_SET_COMPOSITE_MATRIX_VS + j * 4u;
            vec4 row = vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                            uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
            // The vertex programs' MAC (hw_dot4: truncated products and
            // sum, anything times 0 is 0, also infinity or NaN): a clip w
            // of +-inf with identity rows keeps x, y and z (W_param
            // ff_w_zero_inf_* w inf / w 0.00: kMinW / 0 and kMaxW x inf),
            // and the depths of Texture_shadow_comparator's 2F24 / 3F24
            // pages round as the hardware's do.  Fitted to the goldens;
            // that the transform runs on that MAC is inferred.
            h[j] = hw_dot4(src, row);
        }
        // A NaN w draws nothing, unlike a vertex program's (hardware,
        // FF_w_exceptional FF_W_NaN): it is made negative, as a vertex
        // behind the eye.  Denormal w reads as +0 (FF_W_Denormal: both signs
        // draw as w = +2^-64), which hw_dot4 already gives.
        // The fixed function runs only in the privileged transform range:
        // in the user range it draws nothing (XODK, MIT: console result
        // recorded in tests/gl_hw_probe variants 3-4 and its SDK's
        // PERFORMANCE.md section 9 rule 7), as a vertex behind the eye.
        bool user_range = NV_IS(dext(draw, EXT_TRANSFORM_MODE), NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE, USER);
        float w = bits_isnan(h.w) || user_range ? -1.0f : clamp_away_zero_inf(h.w);
        screen = vec4(XYZ(h) / w, w);
        // The depth divides on the vertex unit, RCP then MUL (hw_div1), not
        // exactly: W_buffering ZBuf24D_FloorQuad_V0_* (exact division read
        // 3-4 units high on every sample) match it exactly.  (x and y keep
        // the exact divide: untested.)
        screen.z = hw_div1(h.z, w);
        // SET_VIEWPORT_OFFSET x, y and z are added after the divide; the
        // composite matrix holds the viewport scale part D3D folds in, and
        // SET_VIEWPORT_SCALE is not applied.  (Golden: W_param ff_w_zero*:
        // scale 0, offset (320, 240), identity matrices draw at the screen
        // centre; hardware, Screen_z_precision
        // ScreenZ_FixedFunction_Assumptions: z offset 1000 adds 1000 to the
        // depth word, z scale 16777215 changes nothing.)
        SET_XYZ(screen, XYZ(screen) + vec3(uintBitsToFloat(ds(draw, DS_VIEWPORT_OFFSET)), uintBitsToFloat(ds(draw, DS_VIEWPORT_OFFSET + 1u)),
                                           uintBitsToFloat(ds(draw, DS_VIEWPORT_OFFSET + 2u))));
        if (!lighting) {
            o_regs[3] = v_regs[3];   // diffuse
            o_regs[4] = v_regs[4];   // specular
            // The back colours are not passed through: (0, 0, 0, 1)
            // (Specular_back ControlFlagsLightDisable_FF).
            o_regs[7] = o_regs[8] = vec4(0.0, 0.0, 0.0, 1.0);
        }
        o_regs[5] = vec4(fixed_function_fog_distance(v_regs[0], v_regs[4], v_regs[5]));
        // Texture coordinates, in an array of their own: indexing v_regs /
        // o_regs by the stage keeps every register of both live in the loop.
        vec4 tcs[4] = { v_regs[9], v_regs[10], v_regs[11], v_regs[12] };
        [[dont_unroll]] for (uint t = 0u; t < NV097_TEXTURE_STAGES; t++)
            if (!no_texgen || vs_reg(NV097_SET_TEXTURE_MATRIX_ENABLE, t) != 0u)
                tcs[t] = texture_coordinates(t, tcs[t], v_regs[0], XYZ(v_regs[2]));
        o_regs[9] = tcs[0]; o_regs[10] = tcs[1]; o_regs[11] = tcs[2]; o_regs[12] = tcs[3];
    }
    // Lighting replaces the colour outputs, also of a vertex program: with
    // LIGHTING_ENABLE set, hardware's colours are lit ones, whatever the
    // program writes to oD0 / oD1 (Specular ControlFlags_VS /
    // ControlFlagsNoLight_VS, a pass-through program).  Here the program's
    // input vertex (position, normal, colours) is lit with the
    // fixed-function state; hardware's lit colours there differ somewhat
    // from ControlFlags_FF's, for a reason unknown.  Front, and with
    // two-sided lighting back colours (one call site: the lighting is
    // large).
    if (lighting) {
        uint sides = (dext(draw, EXT_TWO_SIDE_LIGHT) & 1u) != 0u ? 2u : 1u;
        [[dont_unroll]] for (uint side = 0u; side < sides; side++) {
            vec4 d, sp;
            // A lit program's back side takes the back colours as its
            // material (Specular_back ControlFlagsNoLight_VS: the back
            // specular alphas under ALPHA_FROM_MATERIAL_SPECULAR); the fixed
            // function's both sides the front ones (ControlFlags_FF).
            bool bm = program && side != 0u;
            fixed_function_lighting(v_regs[0], XYZ(v_regs[2]), bm ? v_regs[7] : v_regs[3], bm ? v_regs[8] : v_regs[4],
                                    side != 0u, d, sp);
            o_regs[side == 0u ? 3u : 7u] = d;
            o_regs[side == 0u ? 4u : 8u] = sp;
        }
    }
    // Screen x, y snap to 1/16 pixel by truncation (xemu's
    // roundScreenCoords); pixel centres are at n + 0.5.  With D3D's
    // sub-pixel viewport offset (0.53125) integer-aligned edges land
    // exactly on pixel centres (the top-left rule decides).  Attributes
    // are evaluated exactly at the pixel centres, for fixed-function
    // vertices too (Pixel_shader DotZW: its z / w from interpolated
    // texture coordinates matches an exact model at the centres; a 1/128
    // pixel nudge put the depth up to 5 units low).
    // (Only below 2^20, where there is a fraction to cut: x · 16 would
    // overflow to infinity from 2^124 on, and Huge_screen_xy's (+inf, 2^125)
    // keeps its 2^125.)
    if (abs(screen.x) < 1048576.0f) screen.x = trunc(screen.x * 16.0f) / 16.0f;
    if (abs(screen.y) < 1048576.0f) screen.y = trunc(screen.y * 16.0f) / 16.0f;

    return screen;
}


// Point size in pixels.  Without SET_POINT_PARAMS_ENABLE it is
// SET_POINT_SIZE (6.3) for vertex programs too (oPts is ignored; the parser
// drops values above 0x1FF and those sent inside BEGIN/END).  With it, a
// vertex program's oPts.x (at least 1), or the fixed function's distance
// attenuation of SET_POINT_PARAMS (a, b, c, size range, -, -, scale bias,
// min size): the attenuation taken to the multiple of 1/128 below it, times
// the range, plus the min size, clamped to [min, min + range], + 1/16 when
// the range is not 0; both capped at 63.9375 (hardware: Point_size
// VSPointSize_Clamp, every PointParams_FF row; fitted, not derived).  With
// SET_POINT_SMOOTH_ENABLE no 1/16 is added (Point_params
// PointParamsOn_SmoothOn_*_FF).
float point_size(bool program) {
    float size;
    float sixteenth = vs_read(NV097_SET_POINT_SMOOTH_ENABLE) == 0u ? 1.0f / 16.0f : 0.0f;
    if (vs_read(NV097_SET_POINT_PARAMS_ENABLE) == 0u) {
        // (0: the pixel holding the point, see the draw vertex shader.)
        size = float(NV_GET(vs_read(NV097_SET_POINT_SIZE), NV097_SET_POINT_SIZE_V)) / 8.0f;
    } else if (program) {
        size = min(max(o_regs[6].x, 1.0f), 63.9375f);
    } else {
        // The distance is r² · RSQ(r²) and the size RSQ of the MAC's sum
        // (hardware, Point_params Detailed_FF: the host's square roots draw
        // some points a pixel off).
        float r2 = hw_dot3(XYZ(g_eye_pos), XYZ(g_eye_pos)), d = hw_mul1(r2, hw_rsq1(r2));
        float a = pg_float(NV097_SET_POINT_PARAMS), b = pg_float(NV097_SET_POINT_PARAMS_SCALE_B);
        float c = pg_float(NV097_SET_POINT_PARAMS_SCALE_C);
        float range = pg_float(NV097_SET_POINT_PARAMS_SIZE_RANGE);
        float min_size = pg_float(NV097_SET_POINT_PARAMS_MIN_SIZE);
        size = hw_add1(hw_rsq1(hw_sum(vec4(a, hw_mul1(b, d), hw_mul1(c, r2), 0.0f))), pg_float(NV097_SET_POINT_PARAMS_SIZE_BIAS));
        size = hw_mad1(ceil(size * 128.0f) / 128.0f - 1.0f / 128.0f, range, min_size);
        size = bits_isnan(size) ? min_size : clamp(size, min_size, min_size + range);
        size = min(size + (range != 0.0f ? sixteenth : 0.0f), 63.9375f);
    }
    return size;
}

// NaN colour outputs become 1.0 (xemu c720af00bb; clamp() of a NaN is
// undefined in GLSL).  A vertex program's NaN with the sign bit set becomes
// 0, as -inf does: MOV of -NaN to oD0 gives black, the arithmetic ops' NaN
// is positive (canon_nan) and gives white (Attrib_float -NaNq_NaNq,
// -NaNs_NaNs).  (The fixed function's sign of a NaN is untested.)
vec4 nan_colour(vec4 v, bool program) {
    uvec4 u = floatBitsToUint(v);
    vec4 n = program ? vec4(lessThan(u, uvec4(0x80000000u))) : vec4(1.0);
    return mix(v, n, bvec4(bits_isnan(v.x), bits_isnan(v.y), bits_isnan(v.z), bits_isnan(v.w)));
}

// The specular outputs D1 / B1 per SET_SPECULAR_ENABLE and SET_LIGHT_CONTROL
// (as xemu's vsh.c / vsh-ff.c), for vertex programs too: specular off gives
// (0, 0, 0, 1).  Fixed function without SEPARATE_SPECULAR (bit 0): the lit
// specular is added to the diffuse and D1 / B1 are the vertex's specular
// colours.  Without ALPHA_FROM_MATERIAL_SPECULAR (bit 17) the alpha is 1.
void specular_outputs(bool program) {
    // A lit vertex program's colours are fixed-function lighting's (see
    // transform_vertex), with its light control.
    bool lit = xf_lighting();
    bool ff = !program || lit;
    if (vs_read(NV097_SET_SPECULAR_ENABLE) == 0u) {
        // Fixed function: the lit specular still goes to the diffuse, as
        // without SEPARATE_SPECULAR (Lighting_control FF_*NoSpec).
        if (lit) {
            SET_XYZ(o_regs[3], XYZ(o_regs[3]) + XYZ(o_regs[4]));
            SET_XYZ(o_regs[7], XYZ(o_regs[7]) + XYZ(o_regs[8]));
        }
        o_regs[4] = o_regs[8] = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    uint lc = vs_read(NV097_SET_LIGHT_CONTROL);
    if (ff && (lc & 1u) == 0u) {
        if (lit) {
            SET_XYZ(o_regs[3], XYZ(o_regs[3]) + XYZ(o_regs[4]));
            SET_XYZ(o_regs[7], XYZ(o_regs[7]) + XYZ(o_regs[8]));
        }
        // The fixed function passes the *front* vertex specular through on
        // both sides (Specular_back ControlFlagsNoLight_FF), a lit program
        // the back one on the back (ControlFlagsNoLight_VS); unlit back
        // colours stay (0, 0, 0, 1) (ControlFlagsLightDisable_FF).
        o_regs[4] = v_regs[4];
        if (lit) o_regs[8] = program ? v_regs[8] : v_regs[4];
    }
    if ((lc & 0x20000u) == 0u) o_regs[4].w = o_regs[8].w = 1.0;
}
