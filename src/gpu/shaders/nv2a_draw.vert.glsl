// ---------------------------------------------------------------------------
// nv2a_draw.vert.glsl — NV2A vertex processing (ubershader).
//
//   1. Maps the triangle-list vertex to its vertex in the NV2A primitive
//      stream (strips, fans, quads, ... are drawn as lists), then to the
//      vertex index (arrays, 16/32-bit indices or inline data read in place
//      from the push buffer).
//   2. Fetches the 16 attributes through fetch_attribute() — the single
//      vertex decode point.
//   3. Runs the vertex program (interpreter of the NV2A transform program
//      encoding, as in xemu's vsh.c) or a fixed-function approximation
//      (composite matrix, pass-through colours and texture coordinates; no
//      lighting, texgen or texture matrices yet).
//   4. Converts the screen-space position to clip space for the render
//      target (internal render scale applied here).
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#include "nv2a_common.glsl"

layout(push_constant) uniform PushConstants {
    uint rt_width;
    uint rt_height;
    uint scale;
    uint depth_unclipped;   // no Vulkan clipping at the depth range (depthClamp)
};

layout(location = 0) out vec4 v_color0;   // oD0 (diffuse)
layout(location = 1) out vec4 v_color1;   // oD1 (specular)
layout(location = 2) out vec4 v_tex0;
layout(location = 3) out vec4 v_tex1;
layout(location = 4) out vec4 v_tex2;
layout(location = 5) out vec4 v_tex3;
layout(location = 6) out vec4 v_fog;   // see fog_output()
layout(location = 7) flat out uint v_draw_idx;
layout(location = 8) out vec4 v_bcolor0;  // oB0 (back diffuse)
layout(location = 9) out vec4 v_bcolor1;  // oB1 (back specular)
layout(location = 10) out vec2 v_point;   // point sprite coordinate
layout(location = 11) noperspective out float v_zn;   // z in the clip range, 0..1 (unclamped)
layout(location = 12) flat out float v_wslope;   // w-buffer polygon offset slope (see w_offset_slope)
// Exact depth (see main): the triangle's reference z, floored, in zeta
// units (flat, the same at all three vertices) and the vertex's z minus it
// (small, so interpolating it keeps the fraction).  v_zok: 1 when used.
layout(location = 11, component = 1) noperspective out float v_zlo;
layout(location = 12, component = 1) flat out float v_zhi;
layout(location = 12, component = 2) flat out float v_zok;
layout(location = 13) noperspective out float v_rw;   // 1 / w (CONTROL0 TEXTURE_PERSPECTIVE_ENABLE off)
// Smoothed lines: the distance from the line's centre and the half width
// plus a half, both in samples across the line ((0, 0) for everything
// else; see main).
layout(location = 13, component = 1) noperspective out vec2 v_lsmooth;

const uint NV097_SET_COMPOSITE_MATRIX = 0x0680;
const uint NV097_SET_CLIP_MIN         = 0x0394;
const uint NV097_SET_CLIP_MAX         = 0x0398;

// ===================== Stream / index mapping ==============================

uint stream_vertex(uint prim, uint lv) {
    uint t = lv / 3u, k = lv % 3u;
    switch (prim) {
    case 6u:                                             // TRIANGLE_STRIP: odd triangles
        return (t & 1u) == 0u || k == 2u ? t + k : t + 1u - k;  // swap 0/1 (keep winding)
    case 7u:
    case 10u: return k == 0u ? 0u : t + k;               // TRIANGLE_FAN / POLYGON
    case 8u: {                                           // QUADS: 0 1 2, 0 2 3
        uint q = lv / 6u, r = lv % 6u;
        uint o = r < 3u ? r : (r == 3u ? 0u : r - 2u);
        return q * 4u + o;
    }
    case 9u: {                                           // QUAD_STRIP: 0 1 2, 2 1 3 (diagonal 1-2,
        uint q = lv / 6u, r = lv % 6u;                   // golden: Shade model QuadStrip)
        uint o = r < 3u ? r : r == 3u ? 2u : r == 4u ? 1u : 3u;
        return q * 2u + o;
    }
    default:  return lv;                                 // TRIANGLES
    }
}

// Flat shading (SET_SHADE_MODE FLAT): the stream vertex whose colours the
// primitive of list vertex `lv` takes, per SET_PROVOKING_VERTEX (0 = last,
// 1 = first).  Fans: the hub is never the provoking vertex; polygons: their
// first vertex, quads and quad strips their last, either way (golden
// images of shade_model_tests).
bool g_fill_back = false;   // fill modes: the polygon faces back

uint provoking_vertex(uint prim, uint lv, bool first) {
    uint t = lv / 3u;
    switch (prim) {
    case 6u:  return first ? t : t + 2u;                    // TRIANGLE_STRIP
    case 7u:  return first ? t + 1u : t + 2u;               // TRIANGLE_FAN
    case 10u: return 0u;                                    // POLYGON: its first vertex
    case 8u:  return (lv / 6u) * 4u + 3u;                   // QUADS
    case 9u:  return (lv / 6u) * 2u + 3u;                   // QUAD_STRIP
    default:  return first ? t * 3u : t * 3u + 2u;          // TRIANGLES
    }
}

// Polygon fill modes (SET_FRONT_POLYGON_MODE LINE / POINT): the parser
// emits six list vertices (a line or point quad) per corner of each
// polygon (see list_vertex_count).  Corner k of the polygon of element e,
// as a stream vertex; `m` is the polygon's corner count.
uint fill_corner(uint draw, uint prim, uint e, uint k, out uint m, out bool odd) {
    uint n = ds(draw, DS_STREAM_COUNT);
    m = prim == 8u || prim == 9u ? 4u : prim == 10u ? max(n, 1u) : 3u;
    uint p = e / m;
    k = (e % m + k) % m;
    odd = prim == 6u && (p & 1u) != 0u;   // strips: odd triangles wind the other way
    switch (prim) {
    case 6u:  return p + k;                                  // TRIANGLE_STRIP
    case 7u:  return k == 0u ? 0u : p + k;                   // TRIANGLE_FAN
    case 8u:  return p * 4u + k;                             // QUADS
    case 9u:  return p * 2u + (k == 2u ? 3u : k == 3u ? 2u : k);   // QUAD_STRIP: 0 1 3 2
    case 10u: return k;                                      // POLYGON
    default:  return p * 3u + k;                             // TRIANGLES
    }
}

// FRONT_POLYGON_MODE LINE: the order in which a polygon's edges are drawn
// (wide edges overlap at the corners, the later one on top).  Line_width
// pages match the hardware when each polygon is taken as its triangles
// (quads and polygons a fan from corner 0, quad strips the strip's two
// triangles a b c / c b d) and each triangle draws its edges b-c, c-a,
// a-b, leaving out the edges inside the polygon: element e's edge, as an
// edge index for fill_corner (edge j runs from corner j to j + 1).
// Triangle strips are untested (no golden page); they follow the rule
// with the odd triangles' a b c = p + 1, p, p + 2.
uint fill_edge(uint draw, uint prim, uint e) {
    uint n = ds(draw, DS_STREAM_COUNT);
    uint m = prim == 8u || prim == 9u ? 4u : prim == 10u ? max(n, 1u) : 3u;
    uint p = e / m, r = e % m, j;
    if (prim == 6u && (p & 1u) != 0u) j = 2u - r;            // odd strip triangles: 2 1 0
    else if (m == 3u) j = (r + 1u) % 3u;                     // 1 2 0
    else if (prim == 9u) j = (r + 3u) % 4u;                  // QUAD_STRIP corners 0 1 3 2: 3 0 1 2
    else j = r == 0u ? 1u : r == 1u ? 0u : r;                // QUADS / POLYGON fan: 1 0 2 3 ...
    return p * m + j;
}

// ===================== Vertex attribute decode =============================
// Attributes the draw has no array for take the current value of the
// draw's vertex state (the fetch itself: nv2a_fetch.glsl).

vec4 current_attribute(uint i) {
    uint b = g_vstate_regs + VSTATE_CUR_ATTR + i * 4u;
    return vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
}

// ===================== Fixed-function lighting =============================
// PGRAPH state, read from the method registers (the parser ends a batch
// before any of it changes).  Light i's block is at 0x1000 + i·0x80.

const uint NV097_SET_MODEL_VIEW_MATRIX0         = 0x0480;
const uint NV097_SET_INVERSE_MODEL_VIEW_MATRIX0 = 0x0580;
const uint NV097_SET_LIGHTING_ENABLE            = 0x0314;
const uint NV097_SET_COLOR_MATERIAL             = 0x0298;
const uint NV097_SET_LIGHT_CONTROL              = 0x0294;
const uint NV097_SET_NORMALIZATION_ENABLE       = 0x03A4;
const uint NV097_SET_MATERIAL_EMISSION          = 0x03A8;
const uint NV097_SET_MATERIAL_ALPHA             = 0x03B4;
const uint NV097_SET_SPECULAR_ENABLE            = 0x03B8;
const uint NV097_SET_SHADE_MODE                 = 0x037C;
const uint NV097_SET_ZMIN_MAX_CONTROL           = 0x1D78;
const uint NV097_SET_CONTROL0                   = 0x0290;
const uint NV097_SET_FRONT_POLYGON_MODE         = 0x038C;
const uint NV097_SET_PROVOKING_VERTEX           = 0x09FC;
const uint NV097_SET_LIGHT_ENABLE_MASK          = 0x03BC;
const uint NV097_SET_SCENE_AMBIENT_COLOR        = 0x0A10;
const uint NV097_SET_LIGHT                      = 0x1000;
const uint NV097_SET_BACK_LIGHT                 = 0x0C00;
const uint NV097_SET_BACK_SCENE_AMBIENT_COLOR   = 0x17A0;
const uint NV097_SET_BACK_MATERIAL_ALPHA        = 0x17AC;
const uint NV097_SET_BACK_MATERIAL_EMISSION     = 0x17B0;
const uint LIGHT_AMBIENT = 0x00u, LIGHT_DIFFUSE = 0x0Cu, LIGHT_SPECULAR = 0x18u,
           LIGHT_HALF_VECTOR = 0x28u, LIGHT_DIRECTION = 0x34u, LIGHT_SPOT_FALLOFF = 0x40u,
           LIGHT_SPOT_DIRECTION = 0x4Cu, LIGHT_POSITION = 0x5Cu, LIGHT_ATTENUATION = 0x68u;

float pg_float(uint method) { return uintBitsToFloat(vs_read(method)); }
vec3 pg_vec3(uint method) { return vec3(pg_float(method), pg_float(method + 4u), pg_float(method + 8u)); }
vec4 pg_vec4(uint method) { return vec4(pg_vec3(method), pg_float(method + 12u)); }

// Row j of the matrix at `method` (out[j] = dot(v, row j)).
vec4 pg_row(uint method, uint j) { return pg_vec4(method + j * 16u); }

// Material colour source (SET_COLOR_MATERIAL, 2 bits each: emission [1:0],
// ambient [3:2], diffuse [5:4], specular [7:6]): 0 = material, 1 = vertex
// diffuse, 2 = vertex specular.
vec4 material_source(uint src, vec4 material, vec4 diffuse, vec4 specular) {
    return src == 1u ? diffuse : src == 2u ? specular : material;
}

// Eye space position and normal (by the inverse transpose): model-view 0,
// or with SET_SKIN_MODE the weighted sum over model-view 0..3 (weights in
// attribute 1; the *G modes generate the last weight as 1 − the others).
// Computed once per vertex by eye_space().
const uint NV097_SET_SKIN_MODE = 0x0328;
vec4 g_eye_pos;
vec3 g_eye_normal;

void eye_space(vec4 position, vec3 normal, vec4 weights) {
    uint skin = vs_read(NV097_SET_SKIN_MODE);
    // 1 = 2G, 2 = 2, 3 = 3G, 4 = 3, 5 = 4G, 6 = 4 matrices.
    uint count = skin == 0u ? 1u : skin <= 2u ? 2u : skin <= 4u ? 3u : 4u;
    bool generated = (skin & 1u) != 0u;
    vec4 ep = vec4(0.0);
    vec3 n = vec3(0.0);
    float sum = 0.0;
    for (uint m = 0u; m < count; m++) {
        float w = count == 1u ? 1.0 : generated && m == count - 1u ? 1.0 - sum : weights[m];
        sum += w;
        vec4 p;
        vec3 q = vec3(0.0);
        for (uint j = 0u; j < 4u; j++) p[j] = dot(position, pg_row(NV097_SET_MODEL_VIEW_MATRIX0 + m * 64u, j));
        for (uint i = 0u; i < 3u; i++)
            q += normal[i] * pg_row(NV097_SET_INVERSE_MODEL_VIEW_MATRIX0 + m * 64u, i).xyz;
        ep += w * p;
        n += w * q;
    }
    if (vs_read(NV097_SET_NORMALIZATION_ENABLE) != 0u && dot(n, n) > 0.0) n = normalize(n);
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
const uint NV097_SET_SPECULAR_PARAMS      = 0x09E0;
const uint NV097_SET_SPECULAR_PARAMS_BACK = 0x1E28;
const uint NV097_SET_EYE_POSITION         = 0x0A50;
const uint LIGHT_LOCAL_RANGE = 0x24u;
// The light unit's multiply: 0 times anything (Inf included) is 0.
float zmul1(float a, float b) { return a == 0.0 || b == 0.0 ? 0.0 : a * b; }
vec3 zmul(vec3 a, float b) { return vec3(zmul1(a.x, b), zmul1(a.y, b), zmul1(a.z, b)); }
void fixed_function_lighting(vec4 position, vec3 normal, vec4 diffuse, vec4 specular, bool back,
                             out vec4 d0, out vec4 d1) {
    // The back side's sources are SET_COLOR_MATERIAL [15:8] (from the
    // front vertex colours; Lighting_Two_Sided BackMaterialSource*).
    uint cm = vs_read(NV097_SET_COLOR_MATERIAL) >> (back ? 8u : 0u);
    uint emission_src = cm & 3u, ambient_src = (cm >> 2) & 3u;
    uint diffuse_src = (cm >> 4) & 3u, specular_src = (cm >> 6) & 3u;
    vec3 scene = pg_vec3(back ? NV097_SET_BACK_SCENE_AMBIENT_COLOR : NV097_SET_SCENE_AMBIENT_COLOR);
    vec3 emission = pg_vec3(back ? NV097_SET_BACK_MATERIAL_EMISSION : NV097_SET_MATERIAL_EMISSION);
    float alpha = diffuse_src == 0u ? pg_float(back ? NV097_SET_BACK_MATERIAL_ALPHA : NV097_SET_MATERIAL_ALPHA)
                : diffuse_src == 2u ? specular.a : diffuse.a;
    // Specular power factor (N·H + L) / (M·N·H + N) (patent US6417851).
    // SET_SPECULAR_PARAMS holds two triplets: the second approximates half
    // the power of the first (D3D: "the second triplet of power 2p is the
    // first of power p").  A half vector the light unit builds per vertex
    // (local lights) is not normalised: it evaluates the second triplet on
    // (N·H)² / (H·H), i.e. cos² at half the power (Lighting_accumulation
    // Point-*, SpecParams_FF at low powers).  The factor is not clamped
    // at 0: a negative denominator gives a negative factor, which takes
    // light off the sum (InvMechAssault; Lighting_control: the meshes'
    // unnormalised normals push N·H past MechAssault's pole, and without
    // SEPARATE_SPECULAR the negative specular darkens the diffuse it is
    // added to).  Only x <= -L and the unlit side give 0.
    uint spm = back ? NV097_SET_SPECULAR_PARAMS_BACK : NV097_SET_SPECULAR_PARAMS;
    vec3 sp = pg_vec3(spm), sp2 = pg_vec3(spm + 12u);

    vec4 ep = eye_position(position);
    vec3 p = ep.xyz / ep.w;
    vec3 n = back ? -eye_normal(normal) : eye_normal(normal);
    bool local_eye = (vs_read(NV097_SET_LIGHT_CONTROL) & 0x10000u) != 0u;
    vec3 vp_eye = vec3(0.0);
    if (local_eye) {
        vec4 eye = pg_vec4(NV097_SET_EYE_POSITION);
        vp_eye = normalize(eye.xyz / eye.w - p);
    }

    // Emission and ambient: from the scene ambient colour unless both come
    // from vertex colours; then it is rebuilt from them.
    vec3 emission_col = material_source(emission_src, vec4(0.0), diffuse, specular).rgb;
    vec3 ambient_col = material_source(ambient_src, vec4(0.0), diffuse, specular).rgb;
    vec3 c0;
    if (emission_src == 0u || ambient_src == 0u) {
        c0 = scene;
        if (emission_src != 0u) c0 += emission_col * emission;
        else if (ambient_src != 0u) c0 += ambient_col * emission;
    } else {
        c0 = emission_col + ambient_col * emission;
    }
    vec3 c1 = vec3(0.0);
    vec3 amat = ambient_src == 0u ? vec3(1.0) : ambient_col;
    vec3 dmat = diffuse_src == 0u ? vec3(1.0) : material_source(diffuse_src, vec4(1.0), diffuse, specular).rgb;
    vec3 smat = specular_src == 0u ? vec3(1.0) : material_source(specular_src, vec4(1.0), diffuse, specular).rgb;
    uint mask = vs_read(NV097_SET_LIGHT_ENABLE_MASK);
    [[dont_unroll]] for (uint i = 0u; i < 8u; i++) {
        uint kind = (mask >> (i * 2u)) & 3u;    // 1 = infinite, 2 = local, 3 = spot
        if (kind == 0u) continue;
        uint l = NV097_SET_LIGHT + i * 0x80u;
        uint lc = back ? NV097_SET_BACK_LIGHT + i * 0x40u : l;   // the light's colours
        float att = 1.0, ndl, ndh;
        bool half_built = false;   // the half vector comes from the light unit
        if (kind == 1u) {
            // The direction is used as given, not normalised (Specular
            // ControlFlags_FF: D3D-style (1, 0, 1) lights the quads
            // sqrt(2) times brighter than the unit direction).
            vec3 dir = pg_vec3(l + LIGHT_DIRECTION);
            ndl = max(dot(n, dir), 0.0);
            ndh = max(dot(n, local_eye ? normalize(normalize(dir) + vp_eye) : pg_vec3(l + LIGHT_HALF_VECTOR)), 0.0);
        } else {
            vec3 vp = pg_vec3(l + LIGHT_POSITION) - p;
            float d = length(vp);
            if (!(d <= pg_float(l + LIGHT_LOCAL_RANGE))) continue;   // LOCAL_RANGE
            vp = normalize(vp);
            vec3 a = pg_vec3(l + LIGHT_ATTENUATION);
            att = 1.0 / (a.x + a.y * d + a.z * d * d);
            ndl = max(dot(n, vp), 0.0);
            ndh = max(dot(n, normalize(vp + vp_eye)), 0.0);
            half_built = true;
            if (kind == 3u) {
                // Spot: s = spotDir·VP + w, factor (s + L) / (M·s + N) for
                // 0 < s < 1, with falloff (L, M, N), clamped to [0, 1].  A
                // zero denominator saturates inside the inner cone (s >= 1)
                // as well (FoFixed_0_0_0), while the steep D3D falloffs,
                // whose denominator turns negative just past s = 1, still
                // give 1 there (FoFixed falloff 10..1000, PTFixed).
                vec4 sd = pg_vec4(l + LIGHT_SPOT_DIRECTION);
                vec3 sf = pg_vec3(l + LIGHT_SPOT_FALLOFF);
                float sv = dot(sd.xyz, vp) + sd.w;
                if (sv <= 0.0) {
                    att = 0.0;
                } else if (sv < 1.0 || sf.y * sv + sf.z == 0.0) {
                    float f = 0.0;
                    if (sv > -sf.x) {
                        // A zero denominator gives an infinite factor
                        // (FoFixed_0_0_0: the colours saturate where the
                        // light's colour is not 0, like AtFixed_0_0_0).
                        float den = sf.y * sv + sf.z;
                        f = den == 0.0 ? uintBitsToFloat(0x7F800000u)
                          : den > 0.0 ? clamp((sv + sf.x) / den, 0.0, 1.0) : 0.0;
                    }
                    att *= f;
                }
            }
        }
        float pf = 0.0;
        vec3 k = half_built ? sp2 : sp;
        float x = half_built ? ndh * ndh : ndh;
        if (ndl > 0.0 && x > -k.x) {
            float den = k.y * x + k.z;
            pf = den == 0.0 ? 10000.0 : clamp((x + k.x) / den, -10000.0, 10000.0);
        }
        // 0 times an infinite attenuation is 0 (AtFixed_0_0_0: a zero light
        // colour component stays 0, the others saturate).
        c0 += zmul(pg_vec3(lc + LIGHT_AMBIENT) * amat, att);
        c0 += zmul(pg_vec3(lc + LIGHT_DIFFUSE) * dmat, zmul1(ndl, att));
        c1 += zmul(pg_vec3(lc + LIGHT_SPECULAR) * smat, zmul1(pf, att));
    }
    d0 = vec4(c0, alpha);
    d1 = vec4(c1, specular.a);   // (SPECULAR_ENABLE: see specular_outputs())
}

// ===================== Texture coordinates =================================
// Per stage t: texgen per component (SET_TEXGEN_S/T/R/Q at 0x3C0 + t·16:
// 0 = off (the vertex's coordinate), EYE_LINEAR 0x2400, OBJECT_LINEAR
// 0x2401, SPHERE_MAP 0x2402, NORMAL_MAP 0x8511, REFLECTION_MAP 0x8512;
// planes at 0x840 + t·64), then the texture matrix (0x6C0 + t·64) when
// SET_TEXTURE_MATRIX_ENABLE[t].

const uint NV097_SET_TEXGEN_S              = 0x03C0;
const uint NV097_SET_TEXGEN_VIEW_MODEL     = 0x09CC;
const uint NV097_SET_TEXTURE_MATRIX_ENABLE = 0x0420;
const uint NV097_SET_TEXTURE_MATRIX0       = 0x06C0;
const uint NV097_SET_TEXGEN_PLANE_S        = 0x0840;

vec4 texture_coordinates(uint t, vec4 tc, vec4 position, vec3 normal) {
    uint gen[4];
    bool any_gen = false;
    for (uint c = 0u; c < 4u; c++) {
        gen[c] = vs_read(NV097_SET_TEXGEN_S + t * 16u + c * 4u);
        any_gen = any_gen || gen[c] != 0u;
    }
    if (any_gen) {
        vec4 ep = eye_position(position);
        vec3 n = eye_normal(normal);
        // SET_TEXGEN_VIEW_MODEL INFINITE_VIEWER: the eye vector is (0, 0, 1)
        // (as xemu); the local viewer the normalised eye space position.
        vec3 u = ep.w != 0.0 ? ep.xyz / ep.w : ep.xyz;
        u = vs_read(NV097_SET_TEXGEN_VIEW_MODEL) != 0u ? vec3(0.0, 0.0, 1.0)
          : dot(u, u) > 0.0 ? normalize(u) : u;
        vec3 r = reflect(u, n);
        float m = 2.0 * sqrt(r.x * r.x + r.y * r.y + (r.z + 1.0) * (r.z + 1.0));
        vec2 sphere = m > 0.0 ? r.xy / m + 0.5 : vec2(0.5);
        for (uint c = 0u; c < 4u; c++) {
            vec4 plane = pg_vec4(NV097_SET_TEXGEN_PLANE_S + t * 64u + c * 16u);
            switch (gen[c]) {
            case 0x2400u: tc[c] = dot(ep, plane); break;
            case 0x2401u: tc[c] = dot(position, plane); break;
            case 0x2402u: tc[c] = c < 2u ? sphere[c] : tc[c]; break;
            case 0x8511u: tc[c] = c < 3u ? n[c] : tc[c]; break;
            case 0x8512u: tc[c] = c < 3u ? r[c] : tc[c]; break;
            default: break;
            }
        }
    }
    if (vs_read(NV097_SET_TEXTURE_MATRIX_ENABLE + t * 4u) != 0u) {
        vec4 o;
        for (uint j = 0u; j < 4u; j++) o[j] = dot(tc, pg_row(NV097_SET_TEXTURE_MATRIX0 + t * 64u, j));
        tc = o;
    }
    return tc;
}

// ===================== Fog =================================================
// The fog distance comes from the fixed-function fog generator
// (SET_FOG_GEN_MODE: 0 = specular alpha, 1 = radial, 2 = planar, 3 = |planar|,
// 6 = the vertex's fog coordinate) or a vertex program's oFog.x; the fog
// factor from SET_FOG_MODE with the SET_FOG_PARAMS bias / scale, as xemu.

const uint NV097_SET_FOG_MODE     = 0x029C;
const uint NV097_SET_FOG_GEN_MODE = 0x02A0;
const uint NV097_SET_FOG_ENABLE   = 0x02A4;
const uint NV097_SET_FOG_PARAMS   = 0x09C0;
const uint NV097_SET_FOG_PLANE    = 0x09D0;

// Inf / NaN tests on the bits: they hold whatever float optimisations the
// driver applies (a compiler may assume there are no NaNs in isnan()).
bool bits_isinf(float x) { return (floatBitsToUint(x) & 0x7FFFFFFFu) == 0x7F800000u; }
bool bits_isnan(float x) { return (floatBitsToUint(x) & 0x7FFFFFFFu) > 0x7F800000u; }

float fixed_function_fog_distance(vec4 position, vec4 specular, vec4 fog_coord) {
    // The eye space position after its w divide: the distance does not
    // change with the eye w (fog_eye_space_w_tests).  The divide is a
    // multiply by 1 / w where 0 times anything is 0 (eye (0, 0, 0, 0) gives
    // distance 0); RADIAL is r² · rsq(r²), 0 for an infinite r² (eye w 0)
    // (MVZeroW pages; ABS_PLANAR with eye w -1e-6 is still unexplained).
    vec4 ep = eye_position(position);
    float rw = 1.0 / ep.w;
    vec3 e = mix(ep.xyz * rw, vec3(0.0), equal(ep.xyz, vec3(0.0)));
    vec4 plane = pg_vec4(NV097_SET_FOG_PLANE);
    switch (vs_read(NV097_SET_FOG_GEN_MODE)) {
    case 0u: return clamp(specular.a, 0.0, 1.0);
    case 1u: {
        float r2 = dot(e, e);
        return r2 == 0.0 || bits_isinf(r2) ? 0.0 : sqrt(r2);
    }
    case 2u: return dot(plane.xyz, e) + plane.w;
    case 3u: return abs(dot(plane.xyz, e) + plane.w);
    default: return fog_coord.x;
    }
}


// The fog output: x = t, the fog distance · scale (an NV2A multiply: 0 if
// either is 0), interpolated for fog_curve() per pixel; y = the weight of
// z, the constant an infinite t or a NaN factor gives (per mode, as xemu),
// or 1 without fog.  The [0, 1] clamp is per pixel too (q8() of the FOG
// register), so a large triangle keeps its gradient.
vec4 fog_output(float d) {
    if (vs_read(NV097_SET_FOG_ENABLE) == 0u) return vec4(0.0, 1.0, 1.0, 0.0);
    uint mode = vs_read(NV097_SET_FOG_MODE);
    float special = mode == 0x0801u || mode == 0x0802u || mode == 0x0803u ? 0.0 : 1.0;
    float scale = pg_float(NV097_SET_FOG_PARAMS + 4u);
    // A NaN distance stays NaN, also times 0; an infinite one times 0 is 0
    // for the exponential modes but NaN for LINEAR / LINEAR_ABS
    // (Fog_exceptional_value INF- / NaN- pages, multiplier 0).
    bool linear = mode == 0x2601u || mode == 0x0804u;
    float t = bits_isnan(d) ? d
            : d == 0.0 || scale == 0.0 ? (bits_isinf(d) && linear ? uintBitsToFloat(0x7FC00000u) : 0.0)
            : d * scale;
    if (bits_isinf(t) || bits_isnan(t) || bits_isnan(fog_curve(t))) return vec4(0.0, 1.0, special, 0.0);
    // (Clamped well inside the float range, where every curve has
    // saturated, so that interpolation cannot overflow.)
    return vec4(clamp(t, -1e18, 1e18), 0.0, special, 0.0);
}

// w is clamped away from 0 and infinity, keeping its sign, to
// ±[2^-64, 2^64] (xemu f54b207812; -0 counts as negative).  NaN: 1.
float clamp_away_zero_inf(float t) {
    if (bits_isnan(t)) return 1.0;
    uint b = floatBitsToUint(t);
    return (b >> 31) == 0u ? clamp(t, uintBitsToFloat(0x1F800000u), uintBitsToFloat(0x5F800000u))
                           : clamp(t, uintBitsToFloat(0xDF800000u), uintBitsToFloat(0x9F800000u));
}

// The polygon offset slope with w-buffering, constant per triangle: the
// w gradient at a reference point near where the rasteriser starts the
// triangle, w(R)^2 * max(|d(1/w)/dx|, |d(1/w)/dy|) (1/w is linear in
// screen space).  R is the lower right corner of the triangle's first
// pixel: the first row of pixel centres it covers inside window clip
// rectangle 0, at the end of that row nearer the top vertex.  (Golden:
// W buffering *_ZS1 print Z = w + 65536 * slope; RoofQuad / WallQuad's two
// triangles give 6466 and 44202 / 199543, i.e. w at R = (151, 367) and
// (637, 1), to a few units in 2^16.)  p: screen positions, w: their w.
// The differences of 1/w are taken as (w0 - wi) / (w0 wi), which keeps
// them for large, nearly equal w (LargeZ: w 16777046 and 16777047).
float w_offset_slope(vec2 p[3], vec3 w) {
    vec3 q = vec3(0.0, (w.x - w.y) / (w.x * w.y), (w.x - w.z) / (w.x * w.z));   // 1/w - 1/w0
    vec2 e1 = p[1] - p[0], e2 = p[2] - p[0];
    float det = e1.x * e2.y - e2.x * e1.y;
    if (det == 0.0) return 0.0;
    vec2 g = vec2((q.y - q.x) * e2.y - (q.z - q.x) * e1.y,
                  (q.z - q.x) * e1.x - (q.y - q.x) * e2.x) / det;
    // The triangle clipped to the window rectangle (pixels lo..hi inclusive).
    uint h = vs_read(0x02C0u), v = vs_read(0x02E0u);
    vec2 lo = vec2(float(h & 0xFFFu), float(v & 0xFFFu));
    vec2 hi = vec2(float((h >> 16) & 0xFFFu), float((v >> 16) & 0xFFFu)) + 1.0;
    if ((vs_read(0x02B4u) & 1u) != 0u || any(greaterThanEqual(lo, hi))) { lo = vec2(0.0); hi = vec2(4096.0); }
    vec2 poly[9], next[9];
    uint n = 3u;
    poly[0] = p[0]; poly[1] = p[1]; poly[2] = p[2];
    for (uint e = 0u; e < 4u; e++) {
        uint axis = e & 1u;
        float bound = e < 2u ? lo[axis] : hi[axis];
        float sgn = e < 2u ? 1.0 : -1.0;
        uint m = 0u;
        for (uint i = 0u; i < n; i++) {
            vec2 a = poly[i], b = poly[(i + 1u) % n];
            float da = (a[axis] - bound) * sgn, db = (b[axis] - bound) * sgn;
            if (da >= 0.0 && m < 9u) next[m++] = a;
            if ((da >= 0.0) != (db >= 0.0) && m < 9u) next[m++] = mix(a, b, da / (da - db));
        }
        n = m;
        for (uint i = 0u; i < n; i++) poly[i] = next[i];
        if (n == 0u) return 0.0;
    }
    float ymin = poly[0].y;
    for (uint i = 1u; i < n; i++) ymin = min(ymin, poly[i].y);
    float row = ceil(ymin - 0.5), yc = row + 0.5;
    // The span of that row of centres.
    float xl = 1e30, xr = -1e30;
    for (uint i = 0u; i < n; i++) {
        vec2 a = poly[i], b = poly[(i + 1u) % n];
        if ((a.y <= yc) != (b.y <= yc)) {
            float x = mix(a.x, b.x, (yc - a.y) / (b.y - a.y));
            xl = min(xl, x); xr = max(xr, x);
        }
    }
    if (xl > xr) {
        for (uint i = 0u; i < n; i++) if (poly[i].y == ymin) { xl = poly[i].x; xr = xl; }
    }
    float pl = ceil(xl - 0.5), pr = max(ceil(xr - 0.5) - 1.0, pl);
    uint t = p[1].y < p[0].y || (p[1].y == p[0].y && p[1].x < p[0].x) ? 1u : 0u;
    if (p[2].y < p[t].y || (p[2].y == p[t].y && p[2].x < p[t].x)) t = 2u;
    float px = abs(p[t].x - (pl + 0.5)) <= abs(p[t].x - (pr + 0.5)) ? pl : pr;
    float wr = 1.0 / (1.0 / w.x + dot(g, vec2(px + 1.0, row + 1.0) - p[0]));
    float slope = wr * wr * max(abs(g.x), abs(g.y));
    return isnan(slope) ? 0.0 : slope;
}

// ===================== Vertex program interpreter ==========================

uint g_draw;

vec4 vsh_const(uint i) {
    uint b = vconst_dword(g_vstate_consts, min(i, 191u));
    return vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
}
// A draw's vertex program cannot write constant memory (only a state
// shader, see LAUNCH_TRANSFORM_PROGRAM, can).
void vsh_const_write(uint i, vec4 v, uint mask) {}

#include "nv2a_vsh.glsl"
#include "nv2a_fetch.glsl"

// Fetches stream vertex `s` and runs the vertex program or the fixed
// function on it: o_regs hold its outputs; returns its screen position
// (xyz screen space, w = clip w).
vec4 transform_vertex(uint draw, uint s) {
    fetch_vertex(draw, s);

    for (uint i = 0u; i < 13u; i++) r_regs[i] = vec4(0.0);
    for (uint i = 0u; i < 16u; i++) o_regs[i] = vec4(0.0, 0.0, 0.0, 1.0);
    o_regs[3] = vec4(1.0);   // oD0 default
    a0 = 0;

    bool program = (dext(draw, EXT_TRANSFORM_MODE) & 3u) == 2u;
    // Outputs the program does not write carry over from the vertex six
    // before (the parser's carry_* functions): slot [2:0], value buffer
    // [3], the outputs to take [31:16].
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
    if (program) {
        run_program(min(dext(draw, EXT_PROGRAM_START), 135u));
        screen = o_regs[0];
    } else {
        // Fixed function: composite matrix (world·view·projection·viewport),
        // NV2A order out[j] = dot(v, M[j]).  Skinned, D3D loads the
        // composite with projection·viewport, applied to the blended eye
        // space position.
        eye_space(v_regs[0], v_regs[2].xyz, v_regs[1]);
        vec4 h;
        bool skinned = vs_read(NV097_SET_SKIN_MODE) != 0u;
        vec4 src = skinned ? g_eye_pos : v_regs[0];
        for (uint j = 0u; j < 4u; j++) {
            uint b = g_vstate_regs + vstate_index(NV097_SET_COMPOSITE_MATRIX) + j * 4u;
            vec4 row = vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                            uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
            h[j] = dot(src, row);
        }
        float w = clamp_away_zero_inf(h.w);
        screen = vec4(h.xyz / w, w);
        // SET_VIEWPORT_OFFSET is added after the divide (as xemu's
        // vsh-ff.c); the composite matrix holds only the viewport scale
        // part D3D folds in.  (Golden: W_param ff_w_zero*: scale 0, offset
        // (320, 240), identity matrices draw at the screen centre.)
        screen.xy += vec2(uintBitsToFloat(ds(draw, 4u)), uintBitsToFloat(ds(draw, 5u)));
        if (vs_read(NV097_SET_LIGHTING_ENABLE) != 0u) {
            // Front, and with two-sided lighting back colours (one call
            // site: the lighting is large).
            uint sides = (dext(draw, EXT_TWO_SIDE_LIGHT) & 1u) != 0u ? 2u : 1u;
            [[dont_unroll]] for (uint side = 0u; side < sides; side++) {
                vec4 d, sp;
                fixed_function_lighting(v_regs[0], v_regs[2].xyz, v_regs[3], v_regs[4], side != 0u, d, sp);
                o_regs[side == 0u ? 3u : 7u] = d;
                o_regs[side == 0u ? 4u : 8u] = sp;
            }
        } else {
            o_regs[3] = v_regs[3];   // diffuse
            o_regs[4] = v_regs[4];   // specular
            // The back colours are not passed through: (0, 0, 0, 1)
            // (Specular_back ControlFlagsLightDisable_FF).
            o_regs[7] = o_regs[8] = vec4(0.0, 0.0, 0.0, 1.0);
        }
        o_regs[5] = vec4(fixed_function_fog_distance(v_regs[0], v_regs[4], v_regs[5]));
        [[dont_unroll]] for (uint t = 0u; t < 4u; t++)   // texture coordinates
            o_regs[9u + t] = texture_coordinates(t, v_regs[9u + t], v_regs[0], v_regs[2].xyz);
    }
    // Screen x, y snap to 1/16 pixel by truncation (xemu's
    // roundScreenCoords); pixel centres are at n + 0.5.  With D3D's
    // sub-pixel viewport offset (0.53125) integer-aligned edges land
    // exactly on pixel centres (the top-left rule decides).  Where a
    // texture coordinate then falls exactly on a texel boundary, the
    // hardware takes the larger texel in x, and in y one side per triangle
    // (doc/XEMU_NV2A_LESSONS.md, "Needs hardware"); fixed-function
    // vertices move up by 1/128 pixel, which keeps every edge's coverage
    // (positions are on the 1/16 grid) but makes those y ties take the
    // larger texel too (Combiner's checkerboards).
    screen.xy = trunc(screen.xy * 16.0) / 16.0;
    if (!program) screen.y -= 1.0 / 128.0;

    return screen;
}

// Points and lines are drawn as quads (two triangles, six list vertices
// each); corner k of a quad: (0,0) (1,0) (1,1) (0,0) (1,1) (0,1).
vec2 quad_corner(uint k) {
    return vec2(k == 1u || k == 2u || k == 4u ? 1.0 : 0.0, k == 2u || k == 4u || k == 5u ? 1.0 : 0.0);
}

const uint NV097_SET_POINT_PARAMS_ENABLE = 0x0318;
const uint NV097_SET_LINE_WIDTH          = 0x0380;
const uint NV097_SET_POINT_PARAMS        = 0x0A30;
const uint NV097_SET_POINT_SIZE          = 0x043C;

// Point size in pixels, as xemu.  Without SET_POINT_PARAMS_ENABLE it is
// SET_POINT_SIZE (6.3) for vertex programs too (oPts is ignored; the parser
// drops values above 0x1FF and those sent inside BEGIN/END).  With it, a
// vertex program's oPts.x, or the fixed function's distance attenuation of
// SET_POINT_PARAMS (a, b, c, size range, -, -, scale bias, min size)
// clamped to [min(p7, 63.875), min(p3 + min, 63.875)].
float point_size(bool program) {
    float size;
    if (vs_read(NV097_SET_POINT_PARAMS_ENABLE) == 0u) {
        size = float(vs_read(NV097_SET_POINT_SIZE) & 0x1FFu) / 8.0;
        size = program ? (size <= 0.0 ? 1.0 : size) : max(size, 1.0);
    } else if (program) {
        size = clamp(o_regs[6].x, 1.0, 64.0);
    } else {
        float d = length(g_eye_pos);
        float a = pg_float(NV097_SET_POINT_PARAMS), b = pg_float(NV097_SET_POINT_PARAMS + 4u);
        float c = pg_float(NV097_SET_POINT_PARAMS + 8u);
        float range = pg_float(NV097_SET_POINT_PARAMS + 12u);
        float min_size = pg_float(NV097_SET_POINT_PARAMS + 28u);
        float lo = min(min_size, 63.875), hi = min(range + lo, 63.875);
        size = inversesqrt(a + b * d + c * d * d) + pg_float(NV097_SET_POINT_PARAMS + 24u);
        size = size * range + min_size;
        size = bits_isnan(size) ? lo : clamp(size, lo, hi);
    }
    return size;
}

// NaN colour outputs become 1.0 (xemu c720af00bb; clamp() of a NaN is
// undefined in GLSL).
vec4 nan_to_one(vec4 v) {
    return mix(v, vec4(1.0), bvec4(bits_isnan(v.x), bits_isnan(v.y), bits_isnan(v.z), bits_isnan(v.w)));
}

// The specular outputs D1 / B1 per SET_SPECULAR_ENABLE and SET_LIGHT_CONTROL
// (as xemu's vsh.c / vsh-ff.c), for vertex programs too: specular off gives
// (0, 0, 0, 1).  Fixed function without SEPARATE_SPECULAR (bit 0): the lit
// specular is added to the diffuse and D1 / B1 are the vertex's specular
// colours.  Without ALPHA_FROM_MATERIAL_SPECULAR (bit 17) the alpha is 1.
void specular_outputs(bool program) {
    if (vs_read(NV097_SET_SPECULAR_ENABLE) == 0u) {
        // Fixed function: the lit specular still goes to the diffuse, as
        // without SEPARATE_SPECULAR (Lighting_control FF_*NoSpec).
        if (!program && vs_read(NV097_SET_LIGHTING_ENABLE) != 0u) {
            o_regs[3].rgb += o_regs[4].rgb;
            o_regs[7].rgb += o_regs[8].rgb;
        }
        o_regs[4] = o_regs[8] = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    uint lc = vs_read(NV097_SET_LIGHT_CONTROL);
    if (!program && (lc & 1u) == 0u) {
        if (vs_read(NV097_SET_LIGHTING_ENABLE) != 0u) {
            o_regs[3].rgb += o_regs[4].rgb;
            o_regs[7].rgb += o_regs[8].rgb;
        }
        // Both sides pass the *front* vertex specular through
        // (Specular_back ControlFlagsNoLight_FF); unlit back colours stay
        // (0, 0, 0, 1) (ControlFlagsLightDisable_FF).
        o_regs[4] = v_regs[4];
        if (vs_read(NV097_SET_LIGHTING_ENABLE) != 0u) o_regs[8] = v_regs[4];
    }
    if ((lc & 0x20000u) == 0u) o_regs[4].a = o_regs[8].a = 1.0;
}

// Colour outputs: NaN -> 1, clamped; a program's rounded to 8 bits.
// The fixed function's lit colours land a little below an exact half step
// (Lighting_accumulation ColorPrecision-HalfStep: ambient base + 0.5 / 255,
// 1.5 / 255, 2.5 / 255 read 0, 1, 2, + 0.56 / 255 reads 1, where rounding
// the exact value would give 0 or 1, 2, 3): 0.002 of a step is taken off.
vec4 vertex_colour(vec4 c, bool program) {
    c = clamp(nan_to_one(c), 0.0, 1.0);
    if (!program && vs_read(NV097_SET_LIGHTING_ENABLE) != 0u) c = max(c - 0.002 / 255.0, 0.0);
    return program ? round(c * 255.0) / 255.0 : c;
}

void main() {
    uint draw = uint(gl_InstanceIndex);
    g_draw = draw;
    select_vstate(draw);
    uint prim = ds(draw, DS_PRIMITIVE);
    uint lv = uint(gl_VertexIndex);
    bool program = (dext(draw, EXT_TRANSFORM_MODE) & 3u) == 2u;
    vec2 aa = vec2(aa_factor(ds(draw, DS_SURFACE_FORMAT)));
    v_point = vec2(0.0);
    v_lsmooth = vec2(0.0);
    // The stream vertices to transform (one call site of transform_vertex:
    // the vertex program interpreter and the fixed function are large).
    // Lines transform the segment's other end first; the vertex's own
    // outputs are those of the last one.
    // Polygons in LINE / POINT fill mode are drawn as their edges / corners
    // (lines / points of the polygon's vertices).
    uint fill = prim >= 5u ? vs_read(NV097_SET_FRONT_POLYGON_MODE) : 0x1B02u;
    bool fill_line = fill == 0x1B01u, fill_point = fill == 0x1B00u;
    bool line = (prim >= 2u && prim <= 4u) || fill_line;
    bool point = prim == 1u || fill_point;
    vec2 corner = quad_corner(lv % 6u);
    // Flat shading: the colours of the provoking vertex, transformed first
    // (lines: whichever end it is).
    bool flat_shade = !point && vs_read(NV097_SET_SHADE_MODE) == 0x1D00u;
    bool provoking_first = (vs_read(NV097_SET_PROVOKING_VERTEX) & 1u) != 0u;
    uint provoking = 0xFFFFFFFFu;
    uint first, last;
    // Fill modes: the polygon's next corner(s) (a b c in its winding, for
    // its facing: culling and two-sided colours are the polygon's), are
    // transformed first; the vertex's own outputs are the last's.
    uint pre = 0xFFFFFFFFu, pre2 = 0xFFFFFFFFu;
    bool odd = false;
    if (prim == 1u) {
        first = last = lv / 6u;
    } else if (fill_point) {
        uint m;
        first = last = fill_corner(draw, prim, lv / 6u, 0u, m, odd);
        pre = fill_corner(draw, prim, lv / 6u, 1u, m, odd);
        pre2 = fill_corner(draw, prim, lv / 6u, 2u, m, odd);
    } else if (line) {
        uint a, b;
        if (fill_line) {
            uint m, fe = fill_edge(draw, prim, lv / 6u);
            a = fill_corner(draw, prim, fe, 0u, m, odd);
            b = fill_corner(draw, prim, fe, 1u, m, odd);
            pre = fill_corner(draw, prim, fe, 2u, m, odd);
        } else {
            uint seg = lv / 6u, n = ds(draw, DS_STREAM_COUNT);
            a = prim == 2u ? seg * 2u : seg;
            b = prim == 2u ? a + 1u : prim == 3u ? (seg + 1u) % max(n, 1u) : seg + 1u;
        }
        first = corner.x == 0.0 ? b : a;
        last  = corner.x == 0.0 ? a : b;
        if (flat_shade) provoking = provoking_first ? a : b;
    } else {
        first = last = stream_vertex(prim, lv);
        if (flat_shade) first = provoking = provoking_vertex(prim, lv, provoking_first);
    }
    uint iters = fill_point ? 3u : fill_line ? 3u : line || flat_shade ? 2u : 1u;
    // ZMIN_MAX_CONTROL CULL_NEAR_FAR_EN [0]: a primitive whose vertices all
    // lie before CLIP_MIN or all beyond CLIP_MAX (screen z, also with
    // w-buffering) is culled whole.  Only needed where the per-pixel test
    // (fragment shader) does not already cull it: ZCLAMP_EN CLAMP, or
    // w-buffering (which culls w).  Triangles transform their other two
    // vertices first.  (Golden: ZMinMaxControl *_NEARFAR_*.)
    uint zmm = vs_read(NV097_SET_ZMIN_MAX_CONTROL);
    bool near_far = (zmm & 1u) != 0u && depth_unclipped != 0u &&
                    (((zmm >> 4) & 0xFu) == 1u || (vs_read(NV097_SET_CONTROL0) & 0x10000u) != 0u);
    // W-buffer polygon offset: the triangle's slope needs all three vertices.
    bool wslope = prim >= 5u && !fill_line && !fill_point &&
                  (vs_read(NV097_SET_CONTROL0) & 0x10000u) != 0u && vs_read(0x0338u) != 0u &&
                  vs_read(0x0384u) != 0u;   // POLY_OFFSET_FILL_ENABLE, SCALE_FACTOR
    // Exact depth with a fixed-point z-buffer: fp32 interpolation of a
    // zeta-unit z near 2^24 cannot keep the fraction that the floor needs
    // (W buffering ZBuf24* pages one LSB low).  The triangle's first list
    // vertex gives a reference z; each vertex passes its z minus that,
    // which interpolates precisely, and the fragment shader adds the two
    // as integers.  Costs one more vertex transform for two of the three
    // vertices of each triangle.  Vertex programs only: the fixed
    // function's own screen z is a few units off hardware (W buffering
    // ZBuf24D FloorQuad_V0 prints z 1-2 low), and exact interpolation of it
    // moved those pages further from golden.
    bool zexact = program && prim >= 5u && !fill_line && !fill_point &&
                  (vs_read(NV097_SET_CONTROL0) & 0x11000u) == 0u;   // not w-buffered, not float zeta
    uint lt = (lv / 3u) * 3u, k = lv % 3u;
    uint tri0 = 0u, tri1 = 0u, extra = 0u;
    if ((near_far || wslope) && prim >= 5u && !fill_line && !fill_point) {
        tri0 = stream_vertex(prim, lt + (k + 1u) % 3u);
        tri1 = stream_vertex(prim, lt + (k + 2u) % 3u);
        extra = 2u;
    } else if (zexact && k != 0u) {
        tri0 = stream_vertex(prim, lt);
        extra = 1u;
    }
    vec2 tri_z = vec2(0.0);
    vec4 tri_s0 = vec4(0.0), tri_s1 = vec4(0.0);
    vec4 other = vec4(0.0), screen = vec4(0.0), corner2 = vec4(0.0);
    vec4 flat_regs[4];
    [[dont_unroll]] for (uint ii = 0u; ii < iters + extra; ii++) {
        uint i = ii - min(ii, extra);
        uint sv = ii < extra ? (ii == 0u ? tri0 : tri1)
                : fill_point ? (i == 0u ? pre : i == 1u ? pre2 : last)
                : fill_line ? (i == 0u ? pre : i == 1u ? first : last)
                : i == 0u && iters == 2u ? first : last;
        if (ii == 1u && extra != 0u) { tri_z.x = screen.z; tri_s0 = screen; }   // (tri0's)
        if (ii == 2u && extra == 2u) { tri_z.y = screen.z; tri_s1 = screen; }   // (tri1's)
        corner2 = other;
        other = screen;
        screen = transform_vertex(draw, sv);
        if (sv == provoking) {
            vec4 keep[4] = vec4[4](o_regs[3], o_regs[4], o_regs[7], o_regs[8]);
            specular_outputs(program);
            flat_regs = vec4[4](o_regs[3], o_regs[4], o_regs[7], o_regs[8]);
            o_regs[3] = keep[0]; o_regs[4] = keep[1]; o_regs[7] = keep[2]; o_regs[8] = keep[3];
        }
    }
    // Fill modes: the polygon's facing from three consecutive corners (a b c
    // in its winding); culled polygons draw nothing, and both colour pairs
    // take the facing's (the fragment shader's facing is the quad's).
    bool fill_cull = false;
    if (near_far) {
        float zlo = uintBitsToFloat(vs_read(NV097_SET_CLIP_MIN)), zhi = uintBitsToFloat(vs_read(NV097_SET_CLIP_MAX));
        vec3 zs = extra != 0u ? vec3(tri_z, screen.z) : line ? vec3(other.z, screen.z, screen.z) : vec3(screen.z);
        if (all(lessThan(zs, vec3(zlo))) || all(greaterThan(zs, vec3(zhi)))) fill_cull = true;
    }
    if (fill_line || fill_point) {
        vec2 pa, pb, pc;
        if (fill_point) { pa = screen.xy; pb = corner2.xy; pc = other.xy; }   // own, pre, pre2
        else {
            vec2 ea = corner.x == 0.0 ? screen.xy : other.xy;   // a
            vec2 eb = corner.x == 0.0 ? other.xy : screen.xy;   // b
            pa = ea; pb = eb; pc = corner2.xy;                  // pre (transformed first)
        }
        float area = (pb.x - pa.x) * (pc.y - pa.y) - (pc.x - pa.x) * (pb.y - pa.y);
        bool ccw = (area < 0.0) != odd;   // counter-clockwise on screen (y down)
        bool front = (dext(draw, EXT_FRONT_FACE) == 0x901u) == ccw;
        uint cf = dext(draw, EXT_CULL_FACE);
        fill_cull = fill_cull || (dext(draw, EXT_CULL_ENABLE) != 0u &&
                    (cf == 0x408u || (cf == 0x404u && front) || (cf == 0x405u && !front)));
        g_fill_back = !front;
    }
    if (point) {
        // POINTS: a screen-aligned square of the point size (in pixels,
        // whatever the anti-aliasing), the corner as sprite coordinate.
        screen.xy += (corner - 0.5) * point_size(program) / aa;
        v_point = corner;
    } else if (line) {
        // LINES / LINE_LOOP / LINE_STRIP: a quad SET_LINE_WIDTH (6.3) wide
        // across the segment.
        // The width is in pixels whatever the anti-aliasing (3D_primitive
        // *-ps: a 1-pixel vertical line on a CENTER_CORNER_2 surface
        // covers both samples of its pixel).
        vec2 d = corner.x == 0.0 ? other.xy - screen.xy : screen.xy - other.xy;
        vec2 nrm = dot(d, d) > 0.0 ? normalize(vec2(-d.y, d.x)) : vec2(0.0, 1.0);
        // (6.3; 64 pixels and more draw 1 pixel wide: Line_width 0064.x and
        // FFFFFFFF are thin, 0063.7 is not.)
        uint lw = vs_read(NV097_SET_LINE_WIDTH);
        float width = lw >= 0x200u ? 1.0 : max(float(lw) / 8.0, 1.0);
        // Diagonal lines are wider: the half width is (w / 2) (max + min / 2)
        // / length of the segment's |dx|, |dy| (an approximate length over
        // the exact one).  Line_width pages: 9.5 / 21 / 45 degree edges
        // measure 1.07 / 1.12 / 1.08 times w, axis-aligned ones w.
        vec2 ad = abs(d);
        if (dot(d, d) > 0.0) width *= (max(ad.x, ad.y) + 0.5 * min(ad.x, ad.y)) / length(d);
        // SET_LINE_SMOOTH_ENABLE with SET_SMOOTHING_CONTROL's multisample
        // enable [3:0] clear: the coverage of a one-sample box filter
        // across the line, in samples (k: one sample across the line in
        // pixels), which the fragment shader multiplies into alpha.  The
        // quad grows by k so that it reaches coverage 0.  3D_primitive
        // Line*-ls (2 x 1 samples): a horizontal line at y + 0.75 covers
        // its rows 0.75 / 0.25 (a tent); a vertical one covers its
        // samples 1 / 0.76 / 0.24 (a trapezoid two samples wide).
        bool smooth_line = !fill_line && vs_read(0x0320u) != 0u && (vs_read(0x1D7Cu) & 0xFu) == 0u;
        float k = smooth_line ? length(nrm / aa) : 0.0;
        screen.xy += nrm * (corner.y - 0.5) * (width + k);
        // Ties: an edge on a pixel centre covers it on the right, not the
        // left (Line_width 0003.0 / 0005.0: a vertical line at x = 160.0
        // draws 159..161 / 158..162).
        screen.x += 1.0 / 256.0;
        if (smooth_line) v_lsmooth = vec2((corner.y - 0.5) * (width + k), 0.5 * (width + k)) / k;
    }

    // Screen space → clip space of the render target (surface pixel x maps
    // to render target pixel x·scale); undo the perspective divide so that
    // interpolation stays perspective-correct.
    float w = clamp_away_zero_inf(screen.w);
    // An infinite screen position (an RCC result of 2^64 times a large x)
    // is drawn as a far but finite one: the hardware draws the triangle
    // towards it (W_param rcc_w_zero_inf_*), where Vulkan would drop it.
    // Finite positions stay (clamping them breaks ff_w_zero_inf_* w-1e-34).
    screen.xy = mix(screen.xy, sign(screen.xy) * 1099511627776.0, isinf(screen.xy));   // 2^40
    // Depth: the clip range [CLIP_MIN, CLIP_MAX] maps to [0, 1]; the
    // fragment shader turns it back into zeta units.  Geometry outside it
    // is culled or clamped per pixel there (depth_unclipped), else Vulkan
    // clips it.
    float zmin = uintBitsToFloat(vs_read(NV097_SET_CLIP_MIN));
    float zmax = uintBitsToFloat(vs_read(NV097_SET_CLIP_MAX));
    float zn = zmax > zmin ? (screen.z - zmin) / (zmax - zmin) : 0.5;
    // Anti-aliased surfaces hold 2 × 1 / 2 × 2 samples per screen unit.
    vec2 sc = aa * float(max(scale, 1u));
    vec3 ndc = vec3(2.0 * screen.x * sc.x / float(rt_width) - 1.0,
                    2.0 * screen.y * sc.y / float(rt_height) - 1.0,
                    zn);
    // CONTROL0 TEXTURE_PERSPECTIVE_ENABLE [20] off: every attribute, the
    // colours too, is interpolated linearly in screen space (W_param
    // w_pos_strip / w_gaps: smooth gradients across w = 0 / Inf corners);
    // the fragment shader takes 1 / w from v_rw for the w-buffer.
    bool persp = (vs_read(NV097_SET_CONTROL0) & 0x100000u) != 0u;
    gl_Position = fill_cull ? vec4(2.0, 2.0, 2.0, 1.0)   // (culled: off screen)
                : persp ? vec4(ndc * w, w) : vec4(ndc, 1.0);
    v_rw = 1.0 / w;
    v_zn = zn;
    v_wslope = 0.0;
    float zref = k == 0u ? screen.z : extra == 2u && k == 1u ? tri_s1.z : tri_s0.z;
    v_zok = zexact && !(abs(zref) > 1e9) && !(abs(screen.z) > 1e9) ? 1.0 : 0.0;
    v_zhi = floor(zref);
    v_zlo = screen.z - v_zhi;
    // Float zeta (CONTROL0 [12]): the screen z itself, interpolated
    // linearly (v_zok 2).  Through the clip range's [0, 1] a float z far
    // below CLIP_MAX (2^-33 against 3.4e38) underflows to 0 (Depth_buffer
    // DepthFmt_z24_*_FZy: only the quads with a denormal z, read as 0, pass
    // LESS against a cleared 0x2F).
    if ((vs_read(NV097_SET_CONTROL0) & 0x1000u) != 0u && !isinf(screen.z) && !isnan(screen.z)) {
        v_zok = 2.0; v_zhi = 0.0; v_zlo = screen.z;
    }
    if (wslope) {
        vec2 tp[3] = vec2[3](screen.xy * aa, tri_s0.xy * aa, tri_s1.xy * aa);
        v_wslope = w_offset_slope(tp, vec3(w, clamp_away_zero_inf(tri_s0.w), clamp_away_zero_inf(tri_s1.w)));
    }

    specular_outputs(program);
    if (flat_shade) {
        o_regs[3] = flat_regs[0]; o_regs[4] = flat_regs[1];
        o_regs[7] = flat_regs[2]; o_regs[8] = flat_regs[3];
    }
    // A vertex program's colour outputs reach the rasteriser as 8-bit
    // values, rounded (Alpha_func: the 0.495 .. 0.505 alpha ramp passes
    // EQUAL 0x7F exactly where 126 .. 129 interpolates to 127, i.e. rounds
    // to it).  The fixed function's lit colours keep more precision
    // (Shade_model Fixed_*_Smooth gradients are farther from golden when
    // rounded).
    v_color0 = vertex_colour(o_regs[3], program);
    v_color1 = vertex_colour(o_regs[4], program);
    v_bcolor0 = vertex_colour(o_regs[7], program);
    v_bcolor1 = vertex_colour(o_regs[8], program);
    if (fill_line || fill_point) {
        // The fragment shader picks a pair by its own (the quad's) facing.
        bool two_side = (dext(draw, EXT_TWO_SIDE_LIGHT) & 1u) != 0u;
        if (two_side && g_fill_back) { v_color0 = v_bcolor0; v_color1 = v_bcolor1; }
        v_bcolor0 = v_color0; v_bcolor1 = v_color1;
    }
    // Vertex programs: oFog.x, except that the RADIAL fog generator gives
    // a huge distance (FogGen_VS-*-radial: fully fogged in every mode).
    bool radial_program = program && vs_read(NV097_SET_FOG_GEN_MODE) == 1u;
    v_fog    = fog_output(radial_program ? uintBitsToFloat(0x7F7FFFFFu) : o_regs[5].x);
    v_tex0   = o_regs[9];
    v_tex1   = o_regs[10];
    v_tex2   = o_regs[11];
    v_tex3   = o_regs[12];
    v_draw_idx = draw;
}
