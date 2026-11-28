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

const uint NV097_SET_COMPOSITE_MATRIX = 0x0680;
const uint NV097_SET_CLIP_MIN         = 0x0394;
const uint NV097_SET_CLIP_MAX         = 0x0398;

// ===================== Stream / index mapping ==============================

uint stream_vertex(uint prim, uint lv) {
    uint t = lv / 3u, k = lv % 3u;
    switch (prim) {
    case 6u:  return t + k;                              // TRIANGLE_STRIP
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

vec4 decode_attribute(uint fmt, uint addr) {
    uint type = fmt & 0xFu, comps = (fmt >> 4) & 0xFu;
    vec4 r = vec4(0.0, 0.0, 0.0, 1.0);
    if (type == 2u) {
        for (uint c = 0u; c < min(comps, 4u); c++)
            r[c] = uintBitsToFloat(ram_read32(addr + c * 4u));
    } else if (type == 0u || type == 4u) {
        uint d = ram_read32(addr);
        vec4 b = vec4(d & 0xFFu, (d >> 8) & 0xFFu, (d >> 16) & 0xFFu, d >> 24) / 255.0;
        r = type == 0u ? b.zyxw : b;   // D3DCOLOR is BGRA in memory
    } else if (type == 1u || type == 5u) {
        for (uint c = 0u; c < min(comps, 4u); c++) {
            int v = int(ram_read16(addr + c * 2u) << 16) >> 16;
            r[c] = type == 1u ? max(float(v) / 32767.0, -1.0) : float(v);
        }
    } else if (type == 6u) {
        // CMP: 11:11:10 signed normalized.
        uint d = ram_read32(addr);
        r.x = float(int(d << 21) >> 21) / 1023.0;
        r.y = float(int(d << 10) >> 21) / 1023.0;
        r.z = float(int(d) >> 22) / 511.0;
    }
    return r;
}

vec4 current_attribute(uint i) {
    uint b = CUR_ATTR_DW + i * 4u;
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
        return decode_attribute(fmt, inline_addr + vertex * stride + offset);
    }
    uint base = ds(draw, DS_ATTR_OFFSET + i) & 0x0FFFFFFFu;
    return decode_attribute(fmt, base + vertex * (fmt >> 8));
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
    uint b = VS_CONST_DW + min(i, 191u) * 4u;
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
            // With both units writing temps, the ILU writes r1.
            uint ir = (mac_writes && mac_mask != 0u) ? 1u : out_r;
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

void main() {
    uint draw = uint(gl_InstanceIndex);
    g_draw = draw;
    uint prim = ds(draw, DS_PRIMITIVE);
    uint kind = ds(draw, DS_DRAW_KIND);
    uint first = ds(draw, DS_FIRST);
    uint s = stream_vertex(prim, uint(gl_VertexIndex));

    uint vertex = s;
    if (kind == 0u) {
        vertex = first + s;
    } else if (kind == 1u) {
        uint n16 = dext(draw, EXT_N16);
        vertex = s < n16 ? ram_read16(first + s * 2u)
                         : ram_read32(dext(draw, EXT_A32) + (s - n16) * 4u);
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
    vec4 screen;   // xyz screen space, w = clip w
    if (program) {
        run_program(min(dext(draw, EXT_PROGRAM_START), 135u));
        screen = o_regs[0];
    } else {
        // Fixed function: composite matrix (world·view·projection·viewport),
        // NV2A order out[j] = dot(v, M[j]).
        vec4 h;
        for (uint j = 0u; j < 4u; j++) {
            uint b = PGRAPH_DW + NV097_SET_COMPOSITE_MATRIX / 4u + j * 4u;
            vec4 row = vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                            uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
            h[j] = dot(v_regs[0], row);
        }
        float w = (h.w == 0.0 || isinf(h.w)) ? 1.0 : h.w;
        screen = vec4(h.xyz / w, h.w);
        o_regs[3] = v_regs[3];   // diffuse
        o_regs[4] = v_regs[4];   // specular
        o_regs[5] = v_regs[5];   // fog
        o_regs[9] = v_regs[9];   // texture coordinates
        o_regs[10] = v_regs[10];
        o_regs[11] = v_regs[11];
        o_regs[12] = v_regs[12];
    }

    // Screen space → clip space of the render target (surface pixel x maps
    // to render target pixel x·scale); undo the perspective divide so that
    // interpolation stays perspective-correct.
    float w = screen.w;
    if (w == 0.0 || isinf(w) || isnan(w)) w = 1.0;
    // Depth: the clip range [CLIP_MIN, CLIP_MAX] maps to [0, 1] (geometry
    // outside it is clipped, as the NV2A does); the fragment shader turns
    // it back into zeta units.
    float zmin = uintBitsToFloat(pg_read(NV097_SET_CLIP_MIN));
    float zmax = uintBitsToFloat(pg_read(NV097_SET_CLIP_MAX));
    float zn = zmax > zmin ? (screen.z - zmin) / (zmax - zmin) : 0.5;
    float sc = float(max(scale, 1u));
    vec3 ndc = vec3(2.0 * screen.x * sc / float(rt_width) - 1.0,
                    2.0 * screen.y * sc / float(rt_height) - 1.0,
                    zn);
    gl_Position = vec4(ndc * w, w);

    v_color0 = clamp(o_regs[3], 0.0, 1.0);
    v_color1 = clamp(o_regs[4], 0.0, 1.0);
    v_fog    = o_regs[5];
    v_tex0   = o_regs[9];
    v_tex1   = o_regs[10];
    v_tex2   = o_regs[11];
    v_tex3   = o_regs[12];
    v_draw_idx = draw;
}
