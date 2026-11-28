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
#include "nv2a_common.glsl"

layout(push_constant) uniform PushConstants {
    uint rt_width;
    uint rt_height;
    uint scale;
    uint pc_pad0;
};

layout(location = 0) out vec4 v_color0;   // oD0 (diffuse)
layout(location = 1) out vec4 v_color1;   // oD1 (specular)
layout(location = 2) out vec4 v_tex0;
layout(location = 3) out vec4 v_tex1;
layout(location = 4) out vec4 v_tex2;
layout(location = 5) out vec4 v_tex3;
layout(location = 6) out vec4 v_fog;
layout(location = 7) flat out uint v_draw_idx;
layout(location = 8) out vec4 v_bcolor0;  // oB0 (back diffuse)
layout(location = 9) out vec4 v_bcolor1;  // oB1 (back specular)
layout(location = 10) out vec2 v_point;   // point sprite coordinate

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
    case 9u: {                                           // QUAD_STRIP: 0 1 3, 0 3 2
        uint q = lv / 6u, r = lv % 6u;
        uint o = r == 0u ? 0u : r == 1u ? 1u : r == 2u ? 3u : r == 3u ? 0u : r == 4u ? 3u : 2u;
        return q * 2u + o;
    }
    default:  return lv;                                 // TRIANGLES
    }
}

// ===================== Vertex attribute decode =============================
// The one place vertex data is decoded.  NV097_SET_VERTEX_DATA_ARRAY_FORMAT:
// [3:0] type (0 = UB_D3D, 1 = S1, 2 = F, 4 = UB_OGL, 5 = S32K, 6 = CMP),
// [7:4] components, [31:8] stride.  Absent attributes take the current
// value (SET_VERTEX_DATA*).

uint attr_bytes(uint fmt) {
    uint type = fmt & 0xFu, comps = (fmt >> 4) & 0xFu;
    if (type == 0u || type == 4u || type == 6u) return 4u;
    if (type == 1u || type == 5u) return comps * 2u;
    return comps * 4u;
}

// Vertex data source: guest RAM (byte address) or, for inline vertices,
// the vertex scratch (byte offset into it).
bool g_from_scratch;
uint src_read32(uint addr) {
    return g_from_scratch ? gpu.data[SCRATCH_DW + ((addr >> 2) & (MAX_SCRATCH - 1u))] : ram_read32(addr);
}
uint src_read16(uint addr) {
    return (src_read32(addr & ~3u) >> ((addr & 2u) * 8u)) & 0xFFFFu;
}

vec4 decode_attribute(uint fmt, uint addr) {
    uint type = fmt & 0xFu, comps = (fmt >> 4) & 0xFu;
    vec4 r = vec4(0.0, 0.0, 0.0, 1.0);
    if (type == 2u) {
        for (uint c = 0u; c < min(comps, 4u); c++)
            r[c] = uintBitsToFloat(src_read32(addr + c * 4u));
    } else if (type == 0u || type == 4u) {
        uint d = src_read32(addr);
        vec4 b = vec4(d & 0xFFu, (d >> 8) & 0xFFu, (d >> 16) & 0xFFu, d >> 24) / 255.0;
        r = type == 0u ? b.zyxw : b;   // D3DCOLOR is BGRA in memory
    } else if (type == 1u || type == 5u) {
        for (uint c = 0u; c < min(comps, 4u); c++) {
            int v = int(src_read16(addr + c * 2u) << 16) >> 16;
            r[c] = type == 1u ? max(float(v) / 32767.0, -1.0) : float(v);
        }
    } else if (type == 6u) {
        // CMP: 11:11:10 signed normalized.
        uint d = src_read32(addr);
        r.x = float(int(d << 21) >> 21) / 1023.0;
        r.y = float(int(d << 10) >> 21) / 1023.0;
        r.z = float(int(d) >> 22) / 511.0;
    }
    return r;
}

vec4 current_attribute(uint i) {
    uint b = g_vstate_regs + VSTATE_CUR_ATTR + i * 4u;
    return vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
}

vec4 fetch_attribute(uint draw, uint i, uint vertex, uint kind, uint inline_addr) {
    uint fmt = ds(draw, DS_ATTR_FORMAT + i);
    if (((fmt >> 4) & 0xFu) == 0u) return current_attribute(i);
    if (kind == 2u) {
        // Inline: enabled attributes packed in order, dword aligned.
        uint stride = 0u, offset = 0u;
        for (uint j = 0u; j < 16u; j++) {
            uint f = ds(draw, DS_ATTR_FORMAT + j);
            if (((f >> 4) & 0xFu) == 0u) continue;
            uint bytes = (attr_bytes(f) + 3u) & ~3u;
            if (j < i) offset += bytes;
            stride += bytes;
        }
        g_from_scratch = true;
        return decode_attribute(fmt, inline_addr * 4u + vertex * stride + offset);
    }
    uint base = ds(draw, DS_ATTR_OFFSET + i) & 0x0FFFFFFFu;
    g_from_scratch = false;
    return decode_attribute(fmt, base + vertex * (fmt >> 8));
}

// ===================== Fixed-function lighting =============================
// PGRAPH state, read from the method registers (the parser ends a batch
// before any of it changes).  Light i's block is at 0x1000 + i·0x80.

const uint NV097_SET_PROJECTION_MATRIX          = 0x0440;
const uint NV097_SET_MODEL_VIEW_MATRIX0         = 0x0480;
const uint NV097_SET_INVERSE_MODEL_VIEW_MATRIX0 = 0x0580;
const uint NV097_SET_LIGHTING_ENABLE            = 0x0314;
const uint NV097_SET_COLOR_MATERIAL             = 0x0298;
const uint NV097_SET_LIGHT_CONTROL              = 0x0294;
const uint NV097_SET_NORMALIZATION_ENABLE       = 0x03A4;
const uint NV097_SET_MATERIAL_EMISSION          = 0x03A8;
const uint NV097_SET_MATERIAL_ALPHA             = 0x03B4;
const uint NV097_SET_SPECULAR_ENABLE            = 0x03B8;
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

// The NV2A light model as D3D programs it: the light colours arrive
// premultiplied by the material, SCENE_AMBIENT_COLOR is the global
// ambient·material ambient + emission (as xemu).  Specular uses the
// half-vector power approximation pow(N·H, power) with the power D3D's
// SPECULAR_PARAMS encode not yet decoded: a fixed exponent.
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

// back: the back-side colours of two-sided lighting (the normal negated;
// SET_BACK_SCENE_AMBIENT_COLOR, SET_BACK_MATERIAL_*, the lights' back
// colours at 0x0C00 + i·64).
void fixed_function_lighting(vec4 position, vec3 normal, vec4 diffuse, vec4 specular, bool back,
                             out vec4 d0, out vec4 d1) {
    uint cm = vs_read(NV097_SET_COLOR_MATERIAL);
    uint emission_src = cm & 3u, ambient_src = (cm >> 2) & 3u;
    uint diffuse_src = (cm >> 4) & 3u, specular_src = (cm >> 6) & 3u;
    vec3 scene = pg_vec3(back ? NV097_SET_BACK_SCENE_AMBIENT_COLOR : NV097_SET_SCENE_AMBIENT_COLOR);
    vec3 emission = pg_vec3(back ? NV097_SET_BACK_MATERIAL_EMISSION : NV097_SET_MATERIAL_EMISSION);
    float alpha = diffuse_src == 0u ? pg_float(back ? NV097_SET_BACK_MATERIAL_ALPHA : NV097_SET_MATERIAL_ALPHA)
                : diffuse_src == 2u ? specular.a : diffuse.a;

    // Eye space position and normal (the normal by the inverse transpose).
    vec4 ep = eye_position(position);
    vec3 p = ep.w != 0.0 ? ep.xyz / ep.w : ep.xyz;
    vec3 n = back ? -eye_normal(normal) : eye_normal(normal);
    bool local_eye = (vs_read(NV097_SET_LIGHT_CONTROL) & 0x10000u) != 0u;

    vec3 c0 = ambient_src == 0u ? scene : material_source(ambient_src, vec4(0.0), diffuse, specular).rgb;
    if (ambient_src != 0u) {
        c0 *= emission;
        c0 += emission_src == 0u ? scene : material_source(emission_src, vec4(0.0), diffuse, specular).rgb;
    }
    vec3 c1 = vec3(0.0);
    vec3 dmat = diffuse_src == 0u ? vec3(1.0) : material_source(diffuse_src, vec4(1.0), diffuse, specular).rgb;
    vec3 smat = specular_src == 0u ? vec3(1.0) : material_source(specular_src, vec4(1.0), diffuse, specular).rgb;
    uint mask = vs_read(NV097_SET_LIGHT_ENABLE_MASK);
    for (uint i = 0u; i < 8u; i++) {
        uint kind = (mask >> (i * 2u)) & 3u;    // 1 = infinite, 2 = local, 3 = spot
        if (kind == 0u) continue;
        uint l = NV097_SET_LIGHT + i * 0x80u;
        uint lc = back ? NV097_SET_BACK_LIGHT + i * 0x40u : l;   // the light's colours
        float att = 1.0, spot = 1.0, ndl, ndh;
        if (kind == 1u) {
            ndl = dot(n, pg_vec3(l + LIGHT_DIRECTION));
            ndh = dot(n, pg_vec3(l + LIGHT_HALF_VECTOR));
        } else {
            vec3 vp = pg_vec3(l + LIGHT_POSITION) - p;
            float d = length(vp);
            vp = d > 0.0 ? vp / d : vp;
            vec3 a = pg_vec3(l + LIGHT_ATTENUATION);
            att = 1.0 / max(a.x + a.y * d + a.z * d * d, 1e-30);
            vec3 eye = local_eye ? -normalize(p) : vec3(0.0, 0.0, 1.0);
            ndl = dot(n, vp);
            ndh = dot(n, normalize(vp + eye));
            if (kind == 3u) {
                // Spot: falloff (a, b, c) and direction (xyz scaled, w).
                vec4 sd = pg_vec4(l + LIGHT_SPOT_DIRECTION);
                vec3 sf = pg_vec3(l + LIGHT_SPOT_FALLOFF);
                float rho = dot(sd.xyz, vp) + sd.w;
                spot = rho > 0.0 ? clamp(sf.x + rho * (sf.y + rho * sf.z), 0.0, 1.0) : 0.0;
            }
        }
        ndl = max(ndl, 0.0);
        float pf = ndl > 0.0 && ndh > 0.0 ? pow(ndh, 16.0) : 0.0;
        c0 += pg_vec3(lc + LIGHT_AMBIENT) * att * spot;
        c0 += pg_vec3(lc + LIGHT_DIFFUSE) * dmat * (ndl * att * spot);
        c1 += pg_vec3(lc + LIGHT_SPECULAR) * smat * (pf * att * spot);
    }
    d0 = vec4(c0, alpha);
    d1 = vs_read(NV097_SET_SPECULAR_ENABLE) != 0u ? vec4(c1, specular.a) : vec4(0.0, 0.0, 0.0, specular.a);
}

// ===================== Texture coordinates =================================
// Per stage t: texgen per component (SET_TEXGEN_S/T/R/Q at 0x3C0 + t·16:
// 0 = off (the vertex's coordinate), EYE_LINEAR 0x2400, OBJECT_LINEAR
// 0x2401, SPHERE_MAP 0x2402, NORMAL_MAP 0x8511, REFLECTION_MAP 0x8512;
// planes at 0x840 + t·64), then the texture matrix (0x6C0 + t·64) when
// SET_TEXTURE_MATRIX_ENABLE[t].

const uint NV097_SET_TEXGEN_S              = 0x03C0;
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
        vec3 u = ep.w != 0.0 ? ep.xyz / ep.w : ep.xyz;
        u = dot(u, u) > 0.0 ? normalize(u) : u;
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

float fixed_function_fog_distance(vec4 position, vec4 specular, vec4 fog_coord) {
    vec4 ep = eye_position(position);
    switch (vs_read(NV097_SET_FOG_GEN_MODE)) {
    case 0u: return specular.a;
    case 1u: return length(ep.xyz);
    case 2u: return dot(pg_vec4(NV097_SET_FOG_PLANE), ep);
    case 3u: return abs(dot(pg_vec4(NV097_SET_FOG_PLANE), ep));
    default: return fog_coord.x;
    }
}

float fog_factor(float d) {
    float bias = pg_float(NV097_SET_FOG_PARAMS), scale = pg_float(NV097_SET_FOG_PARAMS + 4u);
    uint mode = vs_read(NV097_SET_FOG_MODE);
    if (mode >= 0x802u) d = abs(d);             // *_ABS
    float f;
    switch (mode) {
    case 0x0800u: case 0x0802u:                 // EXP
        f = bias + exp2(d * scale * 16.0) - 1.5; break;
    case 0x0801u: case 0x0803u:                 // EXP2
        f = bias + exp2(-d * d * scale * scale * 32.0) - 1.5; break;
    default:                                    // LINEAR (0x2601), LINEAR_ABS (0x804)
        f = bias + d * scale - 1.0; break;
    }
    return clamp(f, 0.0, 1.0);
}

// ===================== Vertex program interpreter ==========================

vec4 r_regs[13];   // r0..r11, r12 = oPos alias
vec4 o_regs[16];
vec4 v_regs[16];
int a0;
uint g_draw;

uint fld(uvec4 w, uint word, uint bit, uint len) {
    return (w[word] >> bit) & ((1u << len) - 1u);
}

vec4 const_reg(uint i) {
    uint b = g_vstate_consts + min(i, 191u) * 4u;
    return vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
}

// Operand: mux 1 = temp, 2 = input, 3 = constant.
vec4 operand(uint mux, uint r, uint v, uint c, bool rel, uint neg, uint swz) {
    vec4 x;
    if (mux == 1u)      x = r_regs[min(r, 12u)];
    else if (mux == 2u) x = v_regs[v];
    else                x = const_reg(uint(max(int(c) + (rel ? a0 : 0), 0)));
    x = vec4(x[(swz >> 6) & 3u], x[(swz >> 4) & 3u], x[(swz >> 2) & 3u], x[swz & 3u]);
    return neg != 0u ? -x : x;
}

void write_masked(inout vec4 dst, vec4 v, uint mask) {
    if ((mask & 8u) != 0u) dst.x = v.x;
    if ((mask & 4u) != 0u) dst.y = v.y;
    if ((mask & 2u) != 0u) dst.z = v.z;
    if ((mask & 1u) != 0u) dst.w = v.w;
}

void run_program(uint start) {
    for (uint slot = start; slot < 136u; slot++) {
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

        vec4 m = vec4(0.0);
        switch (mac) {
        case 1u:  m = A; break;                                     // MOV
        case 2u:  m = A * B; break;                                 // MUL
        case 3u:  m = A + C; break;                                 // ADD
        case 4u:  m = A * B + C; break;                             // MAD
        case 5u:  m = vec4(dot(A.xyz, B.xyz)); break;               // DP3
        case 6u:  m = vec4(dot(A.xyz, B.xyz) + B.w); break;         // DPH
        case 7u:  m = vec4(dot(A, B)); break;                       // DP4
        case 8u:  m = vec4(1.0, A.y * B.y, A.z, B.w); break;        // DST
        case 9u:  m = min(A, B); break;                             // MIN
        case 10u: m = max(A, B); break;                             // MAX
        case 11u: m = vec4(lessThan(A, B)); break;                  // SLT
        case 12u: m = vec4(greaterThanEqual(A, B)); break;          // SGE
        case 13u: a0 = int(floor(A.x + 0.001)); break;              // ARL
        default: break;
        }
        vec4 il = vec4(0.0);
        switch (ilu) {
        case 1u: il = C; break;                                     // MOV
        case 2u: il = vec4(1.0 / C.x); break;                       // RCP
        case 3u: {                                                  // RCC
            float v = 1.0 / C.x;
            float av = clamp(abs(v), 5.42101e-20, 1.884467e+19);
            il = vec4(v < 0.0 ? -av : av);
            break;
        }
        case 4u: il = vec4(inversesqrt(abs(C.x))); break;           // RSQ
        case 5u: {                                                  // EXP
            float f = floor(C.x);
            il = vec4(exp2(f), C.x - f, exp2(C.x), 1.0);
            break;
        }
        case 6u: {                                                  // LOG
            float a = abs(C.x);
            float e = a != 0.0 ? floor(log2(a)) : -1e30;
            il = vec4(e, a != 0.0 ? a / exp2(e) : 1.0, a != 0.0 ? log2(a) : -1e30, 1.0);
            break;
        }
        case 7u: {                                                  // LIT
            float d = max(C.x, 0.0);
            float p = clamp(C.w, -127.9961, 127.9961);
            float s = C.x > 0.0 ? pow(max(C.y, 0.0), p) : 0.0;
            il = vec4(1.0, d, s, 1.0);
            break;
        }
        default: break;
        }

        uint mac_mask = fld(w, 3u, 24u, 4u), ilu_mask = fld(w, 3u, 16u, 4u);
        uint out_r = fld(w, 3u, 20u, 4u);
        bool mac_writes = mac != 0u && mac != 13u;
        if (mac_writes && mac_mask != 0u && out_r < 12u)
            write_masked(r_regs[out_r], m, mac_mask);
        if (ilu != 0u && ilu_mask != 0u) {
            // When the MAC unit is busy too (any MAC op, even one that only
            // writes an output register), the ILU's temp destination is r1.
            uint ir = mac != 0u ? 1u : out_r;
            if (ir < 12u) write_masked(r_regs[ir], il, ilu_mask);
        }
        uint o_mask = fld(w, 3u, 12u, 4u);
        if (o_mask != 0u) {
            vec4 val = fld(w, 3u, 2u, 1u) == 0u ? m : il;
            uint addr = fld(w, 3u, 3u, 8u);
            if (fld(w, 3u, 11u, 1u) != 0u) {
                write_masked(o_regs[addr & 0xFu], val, o_mask);
                if ((addr & 0xFu) == 0u) r_regs[12] = o_regs[0];
            }
            // (writes to constant memory, orb = 0, are not supported)
        }
        if (fld(w, 3u, 0u, 1u) != 0u) break;   // final
    }
}

// Fetches stream vertex `s` and runs the vertex program or the fixed
// function on it: o_regs hold its outputs; returns its screen position
// (xyz screen space, w = clip w).
vec4 transform_vertex(uint draw, uint s) {
    uint kind = ds(draw, DS_DRAW_KIND);
    uint first = ds(draw, DS_FIRST);
    uint vertex = s;
    if (kind == 0u) {
        vertex = first + s;
    } else if (kind == 1u) {
        vertex = gpu.data[SCRATCH_DW + first + s];   // the index
    }
    if (kind == 3u) {
        // Immediate mode: the attributes as SET_VERTEX_DATA* left them.
        for (uint i = 0u; i < 16u; i++) {
            uint b = IMMEDIATE_DW + (first + s) * 64u + i * 4u;
            v_regs[i] = vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                             uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
        }
    } else {
        for (uint i = 0u; i < 16u; i++)
            v_regs[i] = fetch_attribute(draw, i, vertex, kind, first);
    }

    for (uint i = 0u; i < 13u; i++) r_regs[i] = vec4(0.0);
    for (uint i = 0u; i < 16u; i++) o_regs[i] = vec4(0.0, 0.0, 0.0, 1.0);
    o_regs[3] = vec4(1.0);   // oD0 default
    a0 = 0;

    bool program = (dext(draw, EXT_TRANSFORM_MODE) & 3u) == 2u;
    vec4 screen;
    if (program) {
        run_program(min(dext(draw, EXT_PROGRAM_START), 135u));
        screen = o_regs[0];
    } else {
        // Fixed function: composite matrix (world·view·projection·viewport),
        // NV2A order out[j] = dot(v, M[j]); skinned, the eye space position
        // by the projection matrix (projection·viewport).
        eye_space(v_regs[0], v_regs[2].xyz, v_regs[1]);
        vec4 h;
        bool skinned = vs_read(NV097_SET_SKIN_MODE) != 0u;
        for (uint j = 0u; j < 4u; j++) {
            if (skinned) { h[j] = dot(g_eye_pos, pg_row(NV097_SET_PROJECTION_MATRIX, j)); continue; }
            uint b = g_vstate_regs + vstate_index(NV097_SET_COMPOSITE_MATRIX) + j * 4u;
            vec4 row = vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                            uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
            h[j] = dot(v_regs[0], row);
        }
        float w = (h.w == 0.0 || isinf(h.w)) ? 1.0 : h.w;
        screen = vec4(h.xyz / w, h.w);
        if (vs_read(NV097_SET_LIGHTING_ENABLE) != 0u) {
            fixed_function_lighting(v_regs[0], v_regs[2].xyz, v_regs[3], v_regs[4], false, o_regs[3], o_regs[4]);
            if (dext(draw, EXT_TWO_SIDE_LIGHT) != 0u)
                fixed_function_lighting(v_regs[0], v_regs[2].xyz, v_regs[3], v_regs[4], true, o_regs[7], o_regs[8]);
        } else {
            o_regs[3] = v_regs[3];   // diffuse
            o_regs[4] = v_regs[4];   // specular
            o_regs[7] = v_regs[7];   // back diffuse / specular
            o_regs[8] = v_regs[8];
        }
        o_regs[5] = vec4(fixed_function_fog_distance(v_regs[0], v_regs[4], v_regs[5]));
        for (uint t = 0u; t < 4u; t++)   // texture coordinates
            o_regs[9u + t] = texture_coordinates(t, v_regs[9u + t], v_regs[0], v_regs[2].xyz);
    }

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

// Point size in pixels: a vertex program's oPts.x; fixed function
// SET_POINT_SIZE (6.3) or, with SET_POINT_PARAMS_ENABLE, the distance
// attenuation of SET_POINT_PARAMS (a, b, c, scale, -, -, bias, bias2), as
// xemu.
float point_size(bool program) {
    float size;
    if (program) {
        size = o_regs[6].x;
    } else if (vs_read(NV097_SET_POINT_PARAMS_ENABLE) != 0u) {
        float d = length(g_eye_pos.xyz);
        float a = pg_float(NV097_SET_POINT_PARAMS), b = pg_float(NV097_SET_POINT_PARAMS + 4u);
        float c = pg_float(NV097_SET_POINT_PARAMS + 8u);
        size = inversesqrt(max(a + b * d + c * d * d, 1e-30)) + pg_float(NV097_SET_POINT_PARAMS + 24u);
        size = size * pg_float(NV097_SET_POINT_PARAMS + 12u) + pg_float(NV097_SET_POINT_PARAMS + 28u);
    } else {
        size = float(vs_read(NV097_SET_POINT_SIZE) & 0x1FFu) / 8.0;
    }
    return clamp(size, 1.0, 64.0);
}

void main() {
    uint draw = uint(gl_InstanceIndex);
    g_draw = draw;
    select_vstate(draw);
    uint prim = ds(draw, DS_PRIMITIVE);
    uint lv = uint(gl_VertexIndex);
    bool program = (dext(draw, EXT_TRANSFORM_MODE) & 3u) == 2u;
    vec2 aa = vec2(aa_factor(ds(draw, DS_SURFACE_FORMAT)));
    vec4 screen;
    v_point = vec2(0.0);
    if (prim == 1u) {
        // POINTS: a screen-aligned square of the point size (in pixels,
        // whatever the anti-aliasing), the corner as sprite coordinate.
        vec2 corner = quad_corner(lv % 6u);
        screen = transform_vertex(draw, lv / 6u);
        screen.xy += (corner - 0.5) * point_size(program) / aa;
        v_point = corner;
    } else if (prim >= 2u && prim <= 4u) {
        // LINES / LINE_LOOP / LINE_STRIP: a quad SET_LINE_WIDTH (6.3) wide
        // across the segment.
        uint seg = lv / 6u, n = ds(draw, DS_STREAM_COUNT);
        uint a = prim == 2u ? seg * 2u : seg;
        uint b = prim == 2u ? a + 1u : prim == 3u ? (seg + 1u) % max(n, 1u) : seg + 1u;
        vec2 corner = quad_corner(lv % 6u);
        vec4 other = transform_vertex(draw, corner.x == 0.0 ? b : a);
        screen = transform_vertex(draw, corner.x == 0.0 ? a : b);
        vec2 d = (corner.x == 0.0 ? other.xy - screen.xy : screen.xy - other.xy) * aa;
        vec2 nrm = dot(d, d) > 0.0 ? normalize(vec2(-d.y, d.x)) : vec2(0.0, 1.0);
        float width = max(float(vs_read(NV097_SET_LINE_WIDTH) & 0x1FFu) / 8.0, 1.0);
        screen.xy += nrm * (corner.y - 0.5) * width / aa;
    } else {
        screen = transform_vertex(draw, stream_vertex(prim, lv));
    }

    // Screen space → clip space of the render target (surface pixel x maps
    // to render target pixel x·scale); undo the perspective divide so that
    // interpolation stays perspective-correct.
    float w = screen.w;
    if (w == 0.0 || isinf(w) || isnan(w)) w = 1.0;
    // Depth: the clip range [CLIP_MIN, CLIP_MAX] maps to [0, 1] (geometry
    // outside it is clipped, as the NV2A does); the fragment shader turns
    // it back into zeta units.
    float zmin = uintBitsToFloat(vs_read(NV097_SET_CLIP_MIN));
    float zmax = uintBitsToFloat(vs_read(NV097_SET_CLIP_MAX));
    float zn = zmax > zmin ? (screen.z - zmin) / (zmax - zmin) : 0.5;
    // Anti-aliased surfaces hold 2 × 1 / 2 × 2 samples per screen unit.
    vec2 sc = aa * float(max(scale, 1u));
    vec3 ndc = vec3(2.0 * screen.x * sc.x / float(rt_width) - 1.0,
                    2.0 * screen.y * sc.y / float(rt_height) - 1.0,
                    zn);
    gl_Position = vec4(ndc * w, w);

    v_color0 = clamp(o_regs[3], 0.0, 1.0);
    v_color1 = clamp(o_regs[4], 0.0, 1.0);
    v_bcolor0 = clamp(o_regs[7], 0.0, 1.0);
    v_bcolor1 = clamp(o_regs[8], 0.0, 1.0);
    // Fog factor (the combiners' FOG register alpha); 1 without fog.
    v_fog    = vec4(vs_read(NV097_SET_FOG_ENABLE) != 0u ? fog_factor(o_regs[5].x) : 1.0);
    v_tex0   = o_regs[9];
    v_tex1   = o_regs[10];
    v_tex2   = o_regs[11];
    v_tex3   = o_regs[12];
    v_draw_idx = draw;
}
