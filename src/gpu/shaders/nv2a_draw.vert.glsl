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
#include "nv2a_convert.glsl"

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
layout(location = 12) flat out float v_wslope;   // polygon offset slope of the triangle (w_offset_slope, zslope), -1: none
// Exact depth (see main): the triangle's reference z, floored, in zeta
// units (flat, the same at all three vertices) and the vertex's z minus it
// (small, so interpolating it keeps the fraction).  v_zok: 1 when used.
layout(location = 11, component = 1) noperspective out float v_zlo;
layout(location = 11, component = 2) noperspective out float v_wneg;   // > 0: a triangle with a vertex of w < 0 (TEXTURE_PERSPECTIVE_ENABLE off)
layout(location = 12, component = 1) flat out float v_zhi;
layout(location = 12, component = 2) flat out float v_zok;
// A triangle's second vertex: the colour channels of it that are 255
// (bits 0-3 D0, 4-7 D1, 8-11 B0, 12-15 B1, rgba; see main).  Flat: the
// triangle's first vertex, Vulkan's provoking vertex, gives it.
layout(location = 12, component = 3) flat out float v_orgf;
layout(location = 13) noperspective out float v_rw;   // 1 / w (CONTROL0 TEXTURE_PERSPECTIVE_ENABLE off)
// Smoothed lines: the distance from the line's centre and the half width
// plus a half, both in samples across the line ((0, 0) for everything
// else; see main).
layout(location = 13, component = 1) noperspective out vec2 v_lsmooth;
layout(location = 13, component = 3) noperspective out float v_lalong;   // smoothed lines: 0..1 along the segment
// Smoothed polygons (SET_POLY_SMOOTH_ENABLE, multisample off): the
// triangle's three vertices on the 1/16 pixel grid (floor, in 1/16 pixels)
// as a, b, c = (xy of v_psa.xy, v_psa.zw, v_psc.xy); v_psc.z 1 when used.
layout(location = 14) flat out vec4 v_psa;
layout(location = 15) flat out vec4 v_psc;


// ===================== Stream / index mapping ==============================

// The draw's vertex word (nv2a_fs_key.hpp nv2a_vert_key(), key index VERT):
// 0 = generic, every path compiled in.  Otherwise bit 0 is set and a path
// is compiled in when its bit is: a bit only has to be set whenever the
// path could act, and the state behind it is still tested where it is in.
// (Read through g_vw, a run-time copy: no constant expressions over
// specialization constants, nv2a_texel.glsl.)
layout(constant_id = 5) const uint SC_VERT = 0u;
const uint VW_LINES = 0x2u;      // points, lines, LINE / POINT fill modes
const uint VW_FLAT = 0x4u;       // SET_SHADE_MODE FLAT
const uint VW_NEAR_FAR = 0x8u;   // ZMIN_MAX_CONTROL CULL_NEAR_FAR_EN
const uint VW_SLOPE = 0x10u;     // a polygon offset slope (fill offset with a scale factor)
const uint VW_PSMOOTH = 0x20u;   // polygon smoothing, or multisample off on an AA surface
const uint VW_CYL = 0x40u;       // a stage's cylinder wrap
uint g_vw = 0u;
bool vw(uint bit) { return g_vw == 0u || (g_vw & bit) != 0u; }
// Specialization constant 10 (Nv2aFsKey::MSAA, the fragment shader's too):
// the batch's raster mode (nv2a_common.glsl MSAA_*).  MSAA_OFF draws an
// anti-aliased surface's samples as pixels; the others its pixels, the
// render target's top left 1 / 2 x 1 or 2 x 2, with Vulkan's samples on the
// NV2A sample points (MSAA_CC2_STD: the geometry shifted onto the standard
// 2x positions).  (Read through g_ms, a run-time copy.)
layout(constant_id = 10) const uint SC_MSAA = 0u;
uint g_ms = 0u;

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

#include "nv2a_xform_draw.glsl"

// NV2A_VXF variant: the stream vertices come transformed from the vertex
// pre-transform pass (nv2a_vxf.comp.glsl): the records hold the outputs
// after specular_outputs() and the point size, so the transform itself is
// not run here (and is left out of the shader).
#ifdef NV2A_VXF
layout(set = 0, binding = 5) readonly buffer VxfBuffer { uint data[]; } vxf;
#include "nv2a_vxf.glsl"
float g_vxf_psize;
vec4 vxf_transform(uint draw, uint s) {
    uint header = vxf.data[draw];
    if ((header & VXF_BY_INDEX) != 0u) s = gpu.data[SCRATCH_DW + ds(draw, DS_FIRST) + s];
    return vxf_load(vxf_record(header, s), g_vxf_psize);
}
#define TRANSFORM_VERTEX(draw, s) vxf_transform(draw, s)
#define SPECULAR_OUTPUTS(program)
#define POINT_SIZE(program) g_vxf_psize
#else
#define TRANSFORM_VERTEX(draw, s) transform_vertex(draw, s)
#define SPECULAR_OUTPUTS(program) specular_outputs(program)
#define POINT_SIZE(program) point_size(program)
#endif

// The fog output: x = t, the fog distance · scale (an NV2A multiply: 0 if
// either is 0), interpolated for fog_factor8() per pixel; y = 1 where an
// infinite t or a NaN bias gives the constant z (per mode, as xemu), or
// without fog.  Such a vertex sets the factor of its whole triangle
// (hardware, Fog_exceptional_value VshFogMix-*: a quad with one infinite
// or NaN edge is one solid level), so the fragment shader takes z wherever
// the interpolated y is above 0.  The [0, 1] clamp is per pixel too (q8()
// of the FOG register), so a large triangle keeps its gradient.
vec4 fog_output(float d) {
    if (vs_read(NV097_SET_FOG_ENABLE) == 0u) return vec4(0.0, 1.0, 1.0, 0.0);
    uint mode = vs_read(NV097_SET_FOG_MODE);
    float special = mode == NV097_SET_FOG_MODE_V_EXP2 || mode == NV097_SET_FOG_MODE_V_EXP_ABS ||
                    mode == NV097_SET_FOG_MODE_V_EXP2_ABS ? 0.0 : 1.0;
    float scale = pg_float(NV097_SET_FOG_PARAMS_SCALE);
    // A NaN distance stays NaN, also times 0; an infinite one times 0 is 0
    // for the exponential modes but NaN for LINEAR / LINEAR_ABS
    // (Fog_exceptional_value INF- / NaN- pages, multiplier 0).  A NaN
    // without the quiet bit acts as an infinity (hardware, InfNaNMul-fog_x:
    // 0x7F800001 x 0 gives the +inf x 0 factors in every mode).
    if (bits_isnan(d) && (floatBitsToUint(d) & 0x00400000u) == 0u)
        d = uintBitsToFloat((floatBitsToUint(d) & 0x80000000u) | 0x7F800000u);
    bool linear = mode == NV097_SET_FOG_MODE_V_LINEAR || mode == NV097_SET_FOG_MODE_V_LINEAR_ABS;
    float t = bits_isnan(d) ? d
            : d == 0.0 || scale == 0.0 ? (bits_isinf(d) && linear ? uintBitsToFloat(0x7FC00000u) : 0.0)
            : d * scale;
    if (bits_isinf(t) || bits_isnan(t) || bits_isnan(fog_x(t))) return vec4(0.0, 1.0, special, 0.0);
    // (Clamped well inside the float range, where every curve has
    // saturated, so that interpolation cannot overflow.)
    return vec4(clamp(t, -1e18, 1e18), 0.0, special, 0.0);
}

// The polygon offset slope with w-buffering, constant per triangle: the
// change of w between two neighbouring pixel centres at a reference pixel
// R, in x and in y, the larger one.  (W buffering TriH / TriV / Floor /
// Roof / Wall / Clip*, OffsetRef_*: every documented value to within 1.)
//  * s = the first row of pixel centres of the triangle clipped to window
//    clip rectangle 0, ceil(top - 0.5).  Column: on that row, at the end
//    nearer the top vertex; of two top vertices, the one the winding leaves
//    the top edge from (OffsetSetup_Shape: STF, TFS and FST take the right
//    end).  The left end, L its first pixel: column 4 * floor(L / 4) + 2,
//    row 4 * floor(s / 4) + 2 (TriV, TriH); cut by a
//    window clip edge c > 0, column 2 * floor(c / 2), row 2 * floor(s / 2)
//    (OffsetRef_ClipLeft*, ClipW; OffsetSetup_RoofSplit T1c: row 0 where
//    clip 0 takes row 2).  The right end, R its last pixel: column
//    2 * floor(R / 2), row 4 * floor(s / 4) + 2 (WallQuad's right triangle,
//    OffsetSetup_Shape STF, RoofSplit T4).  A triangle whose top the
//    window clip's top edge c cuts takes row 0 for c = 0, else
//    4 * floor(c / 4) + 2, whatever the column (OffsetRef_ClipTop*, ClipF,
//    FloorQuad).
//  * When the first and the third list vertex have the same w and the
//    second another, the change in x is scaled by 1 - 5384 / 65536 with
//    det > 0, by 1 + 5384 / 65536 with det < 0 (fitted, not derived:
//    OffsetSetup_Shape SFT and TFS, TriV, OffsetRef_ClipLeft; every other
//    vertex order of OffsetSetup_Shape takes it unscaled).
// The differences of w are taken as d(1/w) w(a) w(b), which keeps them for
// large, nearly equal w (LargeZ: w 16777046 and 16777047).
// p: screen positions, w: their w.
// Whether c lies inside (or on an edge of) the triangle p, either winding.
bool inside_triangle(vec2 p[3], vec2 c) {
    vec3 e;
    for (uint i = 0u; i < 3u; i++) {
        vec2 a = p[i], b = p[(i + 1u) % 3u];
        e[i] = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    }
    return all(greaterThanEqual(e, vec3(0.0))) || all(lessThanEqual(e, vec3(0.0)));
}
float w_offset_slope(vec2 p[3], vec3 w) {
    vec3 q = vec3(0.0, (w.x - w.y) / (w.x * w.y), (w.x - w.z) / (w.x * w.z));   // 1/w - 1/w0
    vec2 e1 = p[1] - p[0], e2 = p[2] - p[0];
    float det = e1.x * e2.y - e2.x * e1.y;
    if (det == 0.0) return 0.0;
    vec2 g = vec2((q.y - q.x) * e2.y - (q.z - q.x) * e1.y,
                  (q.z - q.x) * e1.x - (q.y - q.x) * e2.x) / det;
    // The triangle clipped to the window rectangle (pixels lo..hi inclusive).
    uint h = vs_read(NV097_SET_WINDOW_CLIP_HORIZONTAL), v = vs_read(NV097_SET_WINDOW_CLIP_VERTICAL);
    // (either order (a reversed HORIZONTAL is refused); both axes at once: VERTICAL's YMIN / YMAX are HORIZONTAL's XMIN / XMAX bits)
    vec2 a = vec2(NV_GET(uvec2(h, v), NV097_SET_WINDOW_CLIP_HORIZONTAL_XMIN));
    vec2 b = vec2(NV_GET(uvec2(h, v), NV097_SET_WINDOW_CLIP_HORIZONTAL_XMAX));
    vec2 lo = min(a, b), hi = max(a, b) + 1.0;
    if (NV_TEST(vs_read(NV097_SET_WINDOW_CLIP_TYPE), NV097_SET_WINDOW_CLIP_TYPE_EXCLUSIVE)) { lo = vec2(0.0); hi = vec2(4096.0); }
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
    float s = ceil(ymin - 0.5);
    bool topcut = min(min(p[0].y, p[1].y), p[2].y) < lo.y;   // the top cut by the window clip's top edge
    // The span of the triangle on the first row of centres.
    float yc = s + 0.5;
    float xl = 1e30, xr = -1e30;
    for (uint i = 0u; i < 3u; i++) {
        vec2 a = p[i], b = p[(i + 1u) % 3u];
        if ((a.y <= yc) != (b.y <= yc)) {
            float x = mix(a.x, b.x, (yc - a.y) / (b.y - a.y));
            xl = min(xl, x); xr = max(xr, x);
        }
    }
    if (xl > xr) {
        for (uint i = 0u; i < n; i++) if (poly[i].y == ymin) { xl = min(xl, poly[i].x); xr = max(xr, poly[i].x); }
    }
    float l0 = ceil(xl - 0.5), pl = max(l0, lo.x), pr = min(ceil(xr - 0.5) - 1.0, hi.x - 1.0);
    float tx = det > 0.0 ? 1.0 : -1.0;
    uint t = p[1].y < p[0].y || (p[1].y == p[0].y && p[1].x * tx < p[0].x * tx) ? 1u : 0u;
    if (p[2].y < p[t].y || (p[2].y == p[t].y && p[2].x * tx < p[t].x * tx)) t = 2u;
    bool right = abs(p[t].x - (pl + 0.5)) > abs(p[t].x - (pr + 0.5));
    bool cut = !right && lo.x > max(l0, 0.0);
    float px = right ? 2.0 * floor(pr / 2.0) : cut ? 2.0 * floor(lo.x / 2.0) : 4.0 * floor(pl / 4.0) + 2.0;
    float yr = topcut ? (lo.y == 0.0 ? 0.0 : 4.0 * floor(lo.y / 4.0) + 2.0)
             : cut ? 2.0 * floor(s / 2.0) : 4.0 * floor(s / 4.0) + 2.0;
    // A reference quad (px..px + 1, yr..yr + 1) with no pixel centre inside
    // the triangle moves up one quad (ClipF-150-032: the upper triangle, its
    // first row 32 covered only right of the diagonal, takes row 32, not 34).
    bool covered = false;
    for (uint k = 0u; k < 4u; k++) covered = covered || inside_triangle(p, vec2(px, yr) + vec2(k & 1u, k >> 1u) + 0.5);
    if (!covered) yr -= 2.0;
    float qr = 1.0 / w.x + dot(g, vec2(px, yr) + 0.5 - p[0]);
    float wr = 1.0 / qr;
    float dx = g.x * wr / (qr + g.x), dy = g.y * wr / (qr + g.y);
    if (w.x == w.z && w.x != w.y) dx *= 1.0 - tx * 5384.0 / 65536.0;
    float slope = max(abs(dx), abs(dy));
    return isnan(slope) || isinf(slope) ? 0.0 : slope;
}


// Points and lines are drawn as quads (two triangles, six list vertices
// each); corner k of a quad: (0,0) (1,0) (1,1) (0,0) (1,1) (0,1).
vec2 quad_corner(uint k) {
    return vec2(k == 1u || k == 2u || k == 4u ? 1.0 : 0.0, k == 2u || k == 4u || k == 5u ? 1.0 : 0.0);
}



// Colour outputs: NaN -> 1 (a program's -NaN -> 0), clamped; a program's
// rounded to 8 bits (nv_colour8()), the fixed function's truncated to 13
// mantissa bits (the fragment shader rounds the interpolated colour, q8c).
// (Truncating the interpolated colour to 13 bits instead puts gradients a
// step low against the hardware: Line_width, 3D_primitive.)
vec4 vertex_colour(vec4 c, bool program) {
    c = clamp(nan_colour(c, program), 0.0, 1.0);
    return program ? nv_unorm8(vec4(nv_colour8(c.r), nv_colour8(c.g), nv_colour8(c.b), nv_colour8(c.a)))
                   : vec4(nv_trunc13(c.r), nv_trunc13(c.g), nv_trunc13(c.b), nv_trunc13(c.a));
}

// The attributes polygon smoothing extrapolates: the colours as the
// rasteriser receives them (clamped, a program's rounded), fog and texture
// coordinates (o_regs 3 4 7 8 | 5 9 10 11 12), after specular_outputs().
vec4[9] ps_pack(bool program) {
    return vec4[9](vertex_colour(o_regs[3], program), vertex_colour(o_regs[4], program),
                   vertex_colour(o_regs[7], program), vertex_colour(o_regs[8], program),
                   o_regs[5], o_regs[9], o_regs[10], o_regs[11], o_regs[12]);
}

// The colour origin's channels of 255 (v_orgf) of the vertex just
// transformed: its colours as the rasteriser receives them (vertex_colour()
// after specular_outputs()).  o_regs stay as they were.
uint colour_org_bits(bool program) {
    vec4 keep[4] = vec4[4](o_regs[3], o_regs[4], o_regs[7], o_regs[8]);
    SPECULAR_OUTPUTS(program);
    vec4 c[4] = vec4[4](vertex_colour(o_regs[3], program), vertex_colour(o_regs[4], program),
                        vertex_colour(o_regs[7], program), vertex_colour(o_regs[8], program));
    o_regs[3] = keep[0]; o_regs[4] = keep[1]; o_regs[7] = keep[2]; o_regs[8] = keep[3];
    uint bits = 0u;
    [[unroll]] for (int r = 0; r < 4; r++)
        [[unroll]] for (int ch = 0; ch < 4; ch++) bits |= (c[r][ch] >= 254.5 / 255.0 ? 1u : 0u) << (r * 4 + ch);
    return bits;
}

void main() {
    g_vw = SC_VERT;
    g_ms = SC_MSAA;
    xf_setup();
    uint draw = uint(gl_InstanceIndex);
    g_draw = draw;
    select_vstate(draw);
    uint prim = ds(draw, DS_PRIMITIVE);
    uint lv = uint(gl_VertexIndex);
    bool program = xf_program(draw);
    vec2 aa = vec2(aa_factor(ds(draw, DS_SURFACE_FORMAT)));
    v_point = vec2(0.0);
    v_lsmooth = vec2(0.0);
    v_lalong = 0.5;
    v_psa = vec4(0.0);
    v_psc = vec4(0.0);
    // The stream vertices to transform (one call site of transform_vertex:
    // the vertex program interpreter and the fixed function are large).
    // Lines transform the segment's other end first; the vertex's own
    // outputs are those of the last one.
    // Polygons in LINE / POINT fill mode are drawn as their edges / corners
    // (lines / points of the polygon's vertices).
    uint fill = prim >= 5u ? dext(g_draw, EXT_POLYGON_MODE) : NV097_SET_FRONT_POLYGON_MODE_V_FILL;
    bool fill_line = vw(VW_LINES) && fill == NV097_SET_FRONT_POLYGON_MODE_V_LINE, fill_point = vw(VW_LINES) && fill == NV097_SET_FRONT_POLYGON_MODE_V_POINT;
    bool line = vw(VW_LINES) && ((prim >= 2u && prim <= 4u) || fill_line);
    bool point = vw(VW_LINES) && (prim == 1u || fill_point);
    vec2 corner = quad_corner(lv % 6u);
    // Flat shading: the colours of the provoking vertex, transformed first
    // (lines: whichever end it is).
    bool flat_shade = vw(VW_FLAT) && !point && vs_read(NV097_SET_SHADE_MODE) == NV097_SET_SHADE_MODE_V_FLAT;
    bool provoking_first = (vs_read(NV097_SET_PROVOKING_VERTEX) & 1u) != 0u;
    uint provoking = 0xFFFFFFFFu;
    uint first, last;
    // Fill modes: the polygon's next corner(s) (a b c in its winding, for
    // its facing: culling and two-sided colours are the polygon's), are
    // transformed first; the vertex's own outputs are the last's.
    uint pre = 0xFFFFFFFFu, pre2 = 0xFFFFFFFFu;
    bool odd = false, edge_off = false;
    if (vw(VW_LINES) && prim == 1u) {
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
            // Immediate mode: a triangle's, quad's or polygon's edge a -> a + 1
            // is drawn only where vertex a's SET_EDGE_FLAG is set; quad strips
            // and fans draw every edge (pgraph Edge_flag; Emusyne hardware
            // research, raddad772: px_r19, quads never draw their diagonal).
            // Triangle strips are untested: taken as the fan.
            if ((prim == 5u || prim == 8u || prim == 10u) && ds(draw, DS_DRAW_KIND) == 3u) {
                uint r = ds(draw, DS_FIRST) + a;
                edge_off = ((gpu.data[IMM_EDGE_DW + r / 32u] >> (r % 32u)) & 1u) != 0u;
            }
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
    // With SET_SMOOTHING_CONTROL's multisample enable [3:0] clear, a line is
    // smoothed (SET_LINE_SMOOTH_ENABLE, not the LINE polygon mode's) or
    // aliased (nv2a_line.glsl); with it set, the quad below.
    bool ms_off = (vs_read(NV097_SET_SMOOTHING_CONTROL) & 0xFu) == 0u;
    bool smooth_line = line && !fill_line && vs_read(NV097_SET_LINE_SMOOTH_ENABLE) != 0u && ms_off;
    bool aliased_line = line && !smooth_line && ms_off;
    // ZMIN_MAX_CONTROL CULL_NEAR_FAR_EN [0]: a primitive whose vertices all
    // lie before CLIP_MIN or all beyond CLIP_MAX (screen z before the
    // polygon offset, also with w-buffering) is culled whole.  Only needed
    // where the per-pixel test (fragment shader) does not already cull it:
    // ZCLAMP_EN CLAMP, w-buffering (which culls w), or a polygon offset
    // that may carry it back into the range.  Triangles transform their
    // other two vertices first.  (Golden: ZMinMaxControl *_NEARFAR_*;
    // hardware: Emusyne hardware research, raddad772, probe off_ends: a
    // quad one unit under CLIP_MIN with an offset of +5 is culled under
    // both ZCLAMP_EN settings.)
    uint zmm = ds(g_draw, DS_ZMIN_MAX_CONTROL);
    bool near_far = vw(VW_NEAR_FAR) && NV_TEST(zmm, NV097_SET_ZMIN_MAX_CONTROL_CULL_NEAR_FAR_EN) && depth_unclipped != 0u &&
                    (NV_IS(zmm, NV097_SET_ZMIN_MAX_CONTROL_ZCLAMP_EN, CLAMP) || NV_TEST(dext(g_draw, EXT_CONTROL0), NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE) ||
                     (prim >= 5u && (vs_read(NV097_SET_POLYGON_OFFSET_FILL_ENABLE) | vs_read(NV097_SET_POLYGON_OFFSET_LINE_ENABLE) |
                                     vs_read(NV097_SET_POLYGON_OFFSET_POINT_ENABLE)) != 0u));
    // W-buffer polygon offset: the triangle's slope needs all three vertices.
    bool wslope = vw(VW_SLOPE) && prim >= 5u && !fill_line && !fill_point &&
                  NV_TEST(dext(g_draw, EXT_CONTROL0), NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE) && vs_read(NV097_SET_POLYGON_OFFSET_FILL_ENABLE) != 0u &&
                  vs_read(NV097_SET_POLYGON_OFFSET_SCALE_FACTOR) != 0u;   // POLY_OFFSET_FILL_ENABLE, SCALE_FACTOR
    // Z-buffer polygon offset: the slope from the triangle's plane, exact
    // where derivatives of the interpolated depth are not (a ramp of 100
    // units a pixel under factor -1 stores 150 - 100 = 50, not 49: Emusyne
    // hardware research, raddad772, probe off_ends).
    bool zslope = vw(VW_SLOPE) && prim >= 5u && !fill_line && !fill_point &&
                  !NV_TEST(dext(g_draw, EXT_CONTROL0), NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE) && vs_read(NV097_SET_POLYGON_OFFSET_FILL_ENABLE) != 0u &&
                  vs_read(NV097_SET_POLYGON_OFFSET_SCALE_FACTOR) != 0u;
    // Exact depth with a fixed-point z-buffer: fp32 interpolation of a
    // zeta-unit z near 2^24 cannot keep the fraction that the floor needs
    // (W buffering ZBuf24* pages one LSB low).  The triangle's first list
    // vertex gives a reference z; each vertex passes its z minus that,
    // which interpolates precisely, and the fragment shader adds the two
    // as integers.  Costs one more vertex transform for two of the three
    // vertices of each triangle.  The fixed function too: its screen z is
    // stored as exactly as a program's (hardware, Screen_z_precision: one
    // word per unit up to FFFFFF, identical pages; FF_composite_rounding
    // PrimitiveDepth: z = 2^24 - 2 stores FFFFFE for points, quads and
    // triangles).  Points: their own z (one for the whole point).
    bool zfixed = (dext(g_draw, EXT_CONTROL0) & (NV_PLACE(NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE) | NV_PLACE(NV097_SET_CONTROL0_Z_FORMAT))) == 0u;   // not w-buffered, not float zeta
    bool zexact = prim >= 5u && !fill_line && !fill_point && zfixed;
    bool zpoint = vw(VW_LINES) && prim == 1u && zfixed;
    // Polygon smoothing, and triangles on anti-aliased surfaces with
    // SET_SMOOTHING_CONTROL's multisample enable [3:0] off (every sample
    // takes the coverage of its pixel's centre): the triangle's coverage in
    // the fragment shader needs all three vertices (see where v_psa is set).
    bool tri = prim >= 5u && !fill_line && !fill_point;
    // (On the pixel grid the fragment shader takes the multisample-off
    // coverage from the centre sample: polygon smoothing only.)
    bool psmooth = vw(VW_PSMOOTH) && tri && ms_off && (vs_read(NV097_SET_POLY_SMOOTH_ENABLE) != 0u || (aa.x > 1.0 && g_ms == MSAA_OFF));
    // Cylinder wrap of u (SET_TEXTURE_ADDRESS bit 4; stage t's in bit t
    // here): a triangle's u takes the short way around, so every vertex
    // needs the other two (see where the texture outputs are written).
    uint cyl_bits = 0u;
    if (vw(VW_CYL) && prim >= 5u && !fill_line && !fill_point)
        for (uint t = 0u; t < NV097_TEXTURE_STAGES; t++) cyl_bits |= ((dext(draw, EXT_TEX_ADDRESS + t) >> 4u) & 1u) << t;
    uint lt = (lv / 3u) * 3u, k = lv % 3u;
    uint tri0 = 0u, tri1 = 0u, extra = 0u;
    if ((near_far || wslope || zslope || psmooth || cyl_bits != 0u) && prim >= 5u && !fill_line && !fill_point) {
        tri0 = stream_vertex(prim, lt + (k + 1u) % 3u);
        tri1 = stream_vertex(prim, lt + (k + 2u) % 3u);
        extra = 2u;
    } else if (zexact && k != 0u) {
        tri0 = stream_vertex(prim, lt);
        extra = 1u;
    }
    // The colour origin (v_orgf): the triangle's first vertex reads the
    // second's colours, transformed first (tri0 above, when it is there).
    bool org_first = tri && !flat_shade && k == 0u;
    if (org_first && extra == 0u) {
        tri0 = stream_vertex(prim, lt + 1u);
        extra = 1u;
    }
    uint org_bits = 0u;
    vec2 tri_z = vec2(0.0);
    vec4 tri_s0 = vec4(0.0), tri_s1 = vec4(0.0);
    vec4 other = vec4(0.0), screen = vec4(0.0), corner2 = vec4(0.0);
    vec4 flat_regs[4];
    vec4 ps_r0[9], ps_r1[9];   // the other two vertices' attributes (ps_pack)
    vec3 ps_iw = vec3(0.0);    // the grown vertex's attribute weights of own, tri0, tri1
    float ps_isum = 0.0;
    vec4 cyl_u0 = vec4(0.0), cyl_u1 = vec4(0.0);   // tri0's, tri1's u of each stage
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
        screen = TRANSFORM_VERTEX(draw, sv);
        if (cyl_bits != 0u && ii < 2u) {
            vec4 u = vec4(o_regs[9].x, o_regs[10].x, o_regs[11].x, o_regs[12].x);
            if (ii == 0u) cyl_u0 = u; else cyl_u1 = u;
        }
        if (org_first && ii == 0u) org_bits = colour_org_bits(program);
        if (psmooth && ii < 2u) {   // tri0's, tri1's attributes (see the polygon smoothing below)
            vec4 keep[4] = vec4[4](o_regs[3], o_regs[4], o_regs[7], o_regs[8]);
            SPECULAR_OUTPUTS(program);
            if (ii == 0u) ps_r0 = ps_pack(program); else ps_r1 = ps_pack(program);
            o_regs[3] = keep[0]; o_regs[4] = keep[1]; o_regs[7] = keep[2]; o_regs[8] = keep[3];
        }
        if (aliased_line && corner.x == 0.0 && ii + 2u == iters + extra) {   // the line's end (extrapolated from, below)
            vec4 keep[4] = vec4[4](o_regs[3], o_regs[4], o_regs[7], o_regs[8]);
            SPECULAR_OUTPUTS(program);
            ps_r0 = ps_pack(program); ps_r1 = ps_r0;
            o_regs[3] = keep[0]; o_regs[4] = keep[1]; o_regs[7] = keep[2]; o_regs[8] = keep[3];
        }
        if (sv == provoking) {
            vec4 keep[4] = vec4[4](o_regs[3], o_regs[4], o_regs[7], o_regs[8]);
            SPECULAR_OUTPUTS(program);
            flat_regs = vec4[4](o_regs[3], o_regs[4], o_regs[7], o_regs[8]);
            o_regs[3] = keep[0]; o_regs[4] = keep[1]; o_regs[7] = keep[2]; o_regs[8] = keep[3];
        }
    }
    // Fill modes: the polygon's facing from three consecutive corners (a b c
    // in its winding); culled polygons draw nothing, and both colour pairs
    // take the facing's (the fragment shader's facing is the quad's).
    bool fill_cull = edge_off;
    // A zero-length line, or a triangle of zero area with a vertex behind
    // the eye (w < 0), draws nothing, compared on a 1/16-pixel grid of the
    // screen positions.  Vulkan clips the homogeneous positions instead,
    // which turns opposite-sign w into wedges and rays (W_param
    // w_mixed_join_* / w_zero_len_*: degenerate strip joins whose vertices
    // share a screen position but carry w of opposite signs, xemu #665).
    // The triangle's negative w is made positive, so that it is degenerate
    // in clip space too.
    bool flip_w = false;
    // A behind-the-eye vertex's |w| stays within 2^±96 of the triangle's
    // other two: the clipper loses the outside-the-edges triangle past a
    // ratio of about 2^120 (W_param prog_w_zero_inf_bitri: w = -0 or -2^-58
    // against 2^64), while the result does not change (the vertex with the
    // smaller |w| dominates the interpolation either way).
    vec2 w_range = vec2(0.0f, uintBitsToFloat(0x7F7FFFFFu));
    if (line) {
        // (An aliased line's ends snap to the nearest, ties down, nv2a_line.glsl.)
        if (aliased_line ? all(equal(ceil(other.xy * 16.0 - 0.5), ceil(screen.xy * 16.0 - 0.5)))
                         : all(equal(round(other.xy * 16.0), round(screen.xy * 16.0)))) fill_cull = true;
    } else if (prim >= 5u && !fill_point && (floatBitsToUint(screen.w) & 0x80000000u) != 0u) {
        vec4 sa = tri_s0, sb = tri_s1;
        if (extra != 2u) {
            sa = TRANSFORM_VERTEX(draw, stream_vertex(prim, lt + (k + 1u) % 3u));
            sb = TRANSFORM_VERTEX(draw, stream_vertex(prim, lt + (k + 2u) % 3u));
            screen = TRANSFORM_VERTEX(draw, last);   // (the vertex's own outputs again)
        }
        vec2 a = round(screen.xy * 16.0), b = round(sa.xy * 16.0), c = round(sb.xy * 16.0);
        // (Within 2^20 pixels, where the products stay finite and exact
        // enough: a far vertex, x / w ~ 1e36, is no degenerate join.)
        vec2 m = max(max(abs(a), abs(b)), abs(c));
        vec2 ow = abs(vec2(clamp_away_zero_inf(sa.w), clamp_away_zero_inf(sb.w)));
        w_range = vec2(max(ow.x, ow.y) * uintBitsToFloat(0x0F800000u), min(ow.x, ow.y) * uintBitsToFloat(0x6F800000u));
        flip_w = max(m.x, m.y) < 16777216.0 &&
                 (b.x - a.x) * (c.y - a.y) == (c.x - a.x) * (b.y - a.y);
    }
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
        // POINTS: a screen-aligned square of the point size in pixels,
        // whatever the anti-aliasing (Point_sprite AntiAliasedSurface: the
        // same sprites on CENTER_1, CENTER_CORNER_2 and SQUARE_OFFSET_4),
        // the corner as sprite coordinate.
        // Without SET_POINT_SMOOTH_ENABLE a pixel centre exactly on the
        // square's edge is covered on all four sides, but only on the left
        // and top for a power-of-two size (hardware, Point_size
        // PointSmoothOff_*: at pixel centres 6 px points draw 7 pixels wide,
        // 2 and 4 px points 2 and 4; at pixel corners 3 px draws 4 and 1 px
        // 1): the square grows or moves up-left by 1/256 pixel.  Size 0
        // covers the pixel that holds the point (PointSmoothOff_01_VS: a
        // point at a pixel corner draws the pixel below right of it).
        float ps = POINT_SIZE(program);
        if (ps == 0.0) { screen.xy = floor(screen.xy) + 0.5; ps = 1.0; }
        float tie = vs_read(NV097_SET_POINT_SMOOTH_ENABLE) != 0u ? 0.0 : 1.0 / 256.0;
        bool pow2 = (floatBitsToUint(ps) & 0x7FFFFFu) == 0u;
        screen.xy += (corner - 0.5) * ps + (pow2 ? vec2(-tie) : (corner * 2.0 - 1.0) * tie);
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
        // Width 0 draws nothing (Line_width Line_0000.0, ZPass_pixel_count
        // ZPassLineWidth-0x0000: no pixel counted).
        // An aliased line: a parallelogram over the pixels it can cover,
        // the major axis from a pixel before the start to the end, across it
        // the half width plus a pixel; the fragment shader picks the pixels
        // (nv2a_line.glsl: ends on the 1/16 grid, v_psa; the half width in
        // 1/16 pixels, v_psc.x; v_psc.z -1).  The start's attributes are
        // extrapolated a pixel back (perspective-correct unless CONTROL0
        // TEXTURE_PERSPECTIVE_ENABLE is off).  Ends 1024 pixels apart and
        // more, or far off screen, keep the quad below.
        vec2 la = ceil((corner.x == 0.0 ? screen.xy : other.xy) * 16.0 - 0.5);
        vec2 lb = ceil((corner.x == 0.0 ? other.xy : screen.xy) * 16.0 - 0.5);
        vec2 ld = lb - la, lad = abs(ld);
        if (aliased_line && all(lessThan(lad, vec2(16384.0))) && all(lessThan(max(abs(la), abs(lb)), vec2(262144.0)))) {
            if (lw == 0u) fill_cull = true;
            float hw = lw >= 0x200u ? 8.0 : float(lw);
            bool xm = lad.x >= lad.y;
            float dj = max(xm ? lad.x : lad.y, 1.0);
            vec2 across = (xm ? vec2(0.0, 1.0) : vec2(1.0, 0.0)) * ((hw / 16.0 + 1.0) * (corner.y * 2.0 - 1.0));
            if (corner.x == 0.0) {
                float e = 16.0 / dj;
                vec2 lam = vec2(1.0 + e, -e);
                bool ps_persp = NV_TEST(dext(g_draw, EXT_CONTROL0), NV097_SET_CONTROL0_TEXTURE_PERSPECTIVE_ENABLE);
                vec2 lw2 = vec2(screen.w, other.w);
                if (!ps_persp || (all(greaterThan(lw2, vec2(0.0))) && all(lessThan(lw2, vec2(1e30))))) {
                    vec2 iw = ps_persp ? lam / lw2 : lam;
                    float isum = ps_persp ? iw.x + iw.y : 1.0;
                    if (isum > 0.0) {
                        ps_iw = vec3(iw, 0.0); ps_isum = isum;
                        if (ps_persp) screen.w = 1.0 / isum;
                        screen.z = lam.x * screen.z + lam.y * other.z;
                    }
                }
                screen.xy = (la - ld / dj * 16.0) / 16.0 + across;
            } else {
                screen.xy = lb / 16.0 + across;
            }
            v_psa = vec4(la, lb);
            v_psc = vec4(hw, 0.0, -1.0, 0.0);
        } else {
            // No minimum: a line covers the pixel centres less than half its
            // width away (plus the ties below), so a thin line away from a
            // centre draws nothing (hardware, ZPass_pixel_count
            // ZPassLineSubpixel: widths 1/8 and 4/8 at y or x = whole + k/16
            // are 1 pixel thick at 2 and 8 of the 16 k, else empty).  Smoothed
            // lines keep 1/8 .. 7/8 at 1 wide.
            float width = lw >= 0x200u ? 1.0 : lw == 0u ? 0.0 : float(lw) / 8.0;
            if (smooth_line && width > 0.0) width = max(width, 1.0);
            // Diagonal lines are wider: the half width is (w / 2) (max + min / 2)
            // / length of the segment's |dx|, |dy| (an approximate length over
            // the exact one).  Line_width pages: 9.5 / 21 / 45 degree edges
            // measure 1.07 / 1.12 / 1.08 times w, axis-aligned ones w.
            vec2 ad = abs(d);
            if (dot(d, d) > 0.0) width *= (max(ad.x, ad.y) + 0.5 * min(ad.x, ad.y)) / length(d);
            // SET_LINE_SMOOTH_ENABLE with SET_SMOOTHING_CONTROL's multisample
            // enable [3:0] clear: the coverage of eight points per pixel (every
            // sample of a pixel alike), which the fragment shader counts and
            // multiplies into alpha.  The quad grows by a pixel on each side, so
            // that every sample of a pixel with coverage is drawn.  v_lsmooth:
            // the distance from the line's centre and the half width, in pixels.
            // The points of a vertical line sit 1/8 pixel to the left of a
            // horizontal one's (hardware, Smoothed_line_coverage: a vertical
            // line at offset k stores what a horizontal one stores at k + 1/8:
            // the line moves right here).  A y-major line (|dy| >= |dx|) takes
            // its distance 1/8 pixel further up as well, which only a slanted one
            // shows (Line_width AntiAliasedSurfaceLS_*: both diagonals at widths
            // 1, 1.5, 2 and 4); not its ends, which hardware cuts as here at a
            // vertical line but one point differently at the steep diagonal's.
            float k = smooth_line && width > 0.0 ? 2.0 : 0.0;
            screen.xy += nrm * (corner.y - 0.5) * (width + k);
            // Ties: an edge on a pixel centre covers it on the right, not the
            // left (Line_width 0003.0 / 0005.0: a vertical line at x = 160.0
            // draws 159..161 / 158..162).
            screen.x += smooth_line ? 0.125 : 1.0 / 256.0;
            if (smooth_line) {
                vec2 up = vec2(0.0, abs(d.y) >= abs(d.x) ? 0.125 : 0.0);
                v_lsmooth = vec2((corner.y - 0.5) * (width + k) - dot(nrm, up), 0.5 * width);
                // The ends cut the same points (see the fragment shader): the
                // quad grows a pixel along the segment.
                float len = length(d);
                if (len > 0.0) {
                    screen.xy += d / len * (corner.x * 2.0 - 1.0);
                    v_lalong = corner.x + (corner.x * 2.0 - 1.0) / len;
                }
            }
        }
    }

    // Polygon smoothing and the multisample-off coverage, in pixels (the
    // Smoothing_control MultisampleEdges NoMS and NoMS PS rows: every sample
    // of a pixel alike, the NoMS PS row the same on 1 x 1, 2 x 1 and 2 x 2
    // surfaces): the vertices snapped to 1/16 pixel (floor) for the
    // fragment shader's coverage test, and the triangle grown by a pixel at
    // each edge so that every sample of a pixel with a tested point inside
    // gets a fragment (its attributes and z extrapolated from the
    // triangle's).  Only with every w positive and finite: Vulkan clips a
    // triangle with a vertex behind the eye, whose x / w says nothing.
    float zown = screen.z;
    vec3 ws = vec3(screen.w, tri_s0.w, tri_s1.w);
    if (psmooth && extra == 2u && !fill_cull && all(greaterThan(ws, vec3(0.0))) && all(lessThan(ws, vec3(1e30)))) {
        vec2 P[3];
        P[k] = screen.xy; P[(k + 1u) % 3u] = tri_s0.xy; P[(k + 2u) % 3u] = tri_s1.xy;
        vec2 m = max(max(abs(P[0]), abs(P[1])), abs(P[2]));
        float cr = (P[1].x - P[0].x) * (P[2].y - P[0].y) - (P[2].x - P[0].x) * (P[1].y - P[0].y);
        if (max(m.x, m.y) < 100000.0 && cr != 0.0) {
            vec2 S0 = floor(P[0] * 16.0), S1 = floor(P[1] * 16.0), S2 = floor(P[2] * 16.0);
            v_psa = vec4(S0, S1);
            // v_psc.w: 0 polygon smoothing (a coverage count), 1 the pixel's
            // centre only.
            v_psc = vec4(S2, 1.0, vs_read(NV097_SET_POLY_SMOOTH_ENABLE) != 0u ? 0.0 : 1.0);
            vec2 cur = P[k], prv = P[(k + 2u) % 3u], nxt = P[(k + 1u) % 3u];
            vec2 d1 = normalize(cur - prv), d2 = normalize(nxt - cur);
            float sg = cr > 0.0 ? 1.0 : -1.0;
            vec2 n1 = sg * vec2(d1.y, -d1.x), n2 = sg * vec2(d2.y, -d2.x);
            vec2 off = (n1 + n2) / max(1.0 + dot(n1, n2), 1e-4);
            float ol = length(off);
            if (ol > 128.0) off *= 128.0 / ol;
            // The attributes of the grown vertex: the triangle's own,
            // extrapolated (perspective-correct unless CONTROL0
            // TEXTURE_PERSPECTIVE_ENABLE is off, flat colours kept).
            vec2 q = screen.xy + off, p0 = tri_s0.xy, p1 = tri_s1.xy;
            float den = (p0.x - cur.x) * (p1.y - cur.y) - (p1.x - cur.x) * (p0.y - cur.y);
            vec2 c0 = cur;
            vec2 dq = q - c0;
            float l0 = (dq.x * (p1.y - c0.y) - (p1.x - c0.x) * dq.y) / den;
            float l1 = ((p0.x - c0.x) * dq.y - dq.x * (p0.y - c0.y)) / den;
            vec3 lam = vec3(1.0 - l0 - l1, l0, l1);
            bool ps_persp = NV_TEST(dext(g_draw, EXT_CONTROL0), NV097_SET_CONTROL0_TEXTURE_PERSPECTIVE_ENABLE);
            if (den != 0.0 && abs(l0) < 1e4 && abs(l1) < 1e4) {
                vec3 iw = ps_persp ? lam / ws : lam;
                float isum = ps_persp ? iw.x + iw.y + iw.z : 1.0;
                if (isum > 0.0) {
                    ps_iw = iw; ps_isum = isum;
                    if (ps_persp) screen.w = 1.0 / isum;
                    screen.z = lam.x * screen.z + lam.y * tri_s0.z + lam.z * tri_s1.z;
                }
            }
            screen.xy = q;
        }
    }

    // Screen space → clip space of the render target (surface pixel x maps
    // to render target pixel x·scale); undo the perspective divide so that
    // interpolation stays perspective-correct.
    float w = clamp_away_zero_inf(screen.w);
    if (flip_w) w = abs(w);
    else if (w < 0.0f) w = -clamp(-w, w_range.x, w_range.y);
    // Screen x and y saturate per axis at ±2^127: FLT_MAX and infinity
    // draw as 2^127 (hardware, Huge_screen_xy: a far vertex at (+inf, 2^125)
    // gives a slope of 1/4, (FLT_MAX, FLT_MAX / 2) one of 1; 2^127 itself
    // is kept), where Vulkan would drop an infinite one (W_param
    // rcc_w_zero_inf_*: an RCC result of 2^64 times a large x).
    float xy_max = uintBitsToFloat(0x7F000000u);   // 2^127
    screen.xy = mix(screen.xy, sign(screen.xy) * xy_max, greaterThan(abs(screen.xy), vec2(xy_max)));
    // Depth: the clip range [CLIP_MIN, CLIP_MAX] maps to [0, 1]; the
    // fragment shader turns it back into zeta units.  Geometry outside it
    // is culled or clamped per pixel there (depth_unclipped), else Vulkan
    // clips it.
    float zmin = uintBitsToFloat(vs_read(NV097_SET_CLIP_MIN));
    float zmax = uintBitsToFloat(vs_read(NV097_SET_CLIP_MAX));
    float zn = zmax > zmin ? (screen.z - zmin) / (zmax - zmin) : 0.5;
    // Anti-aliased surfaces hold 2 × 1 / 2 × 2 samples per screen unit
    // (drawn per sample; on the pixel grid one render target pixel).
    vec2 sc = (g_ms == MSAA_OFF ? aa : vec2(1.0)) * float(max(scale, 1u));
    // (Scale first: 2 · 2^127 overflows.)
    // Their sample points sit on the pixel's corner and centre (fitted
    // exactly to Smoothing_control MultisampleEdges, vertices on the 1/16
    // pixel grid): SQUARE_OFFSET_4 (0, 0), (½, 0), (0, ½), (½, ½) (top
    // left, top right, bottom left, bottom right samples), CENTER_CORNER_2
    // (0, 0) left and (½, ½) right: half a sample before the sample's
    // centre where Vulkan rasterizes, so triangles shift by half a sample.
    // (CENTER_CORNER_2's left sample keeps the right one's y: measured too
    // slow in the fragment shader.  With SET_SMOOTHING_CONTROL's
    // multisample enable off the fragment shader tests the pixel's centre,
    // see v_psc.)  Lines and points keep their own fitted rules (Line_width
    // AntiAliasedSurface and Smoothed_line_coverage AA2x1 / AA2x2 move away
    // from hardware with the shift).
    // On the pixel grid the samples are at these points (MSAA_CC2_STD: the
    // standard (1/4, 1/4) and (3/4, 3/4) of a pixel, the geometry 1/4 pixel
    // after them).
    vec2 ss = !tri ? vec2(0.0) : g_ms == MSAA_OFF ? (aa - 1.0) * 0.5 * float(max(scale, 1u))
            : vec2(g_ms == MSAA_CC2_STD ? 0.25 : 0.0);
    precise vec3 ndc = vec3((screen.x * sc.x + ss.x) * (2.0 / float(rt_width)) - 1.0,
                    (screen.y * sc.y + ss.y) * (2.0 / float(rt_height)) - 1.0,
                    zn);
    // CONTROL0 TEXTURE_PERSPECTIVE_ENABLE [20] off: every attribute, the
    // colours too, is interpolated linearly in screen space (W_param
    // w_pos_strip / w_gaps: smooth gradients across w = 0 / Inf corners);
    // the fragment shader takes 1 / w from v_rw for the w-buffer.
    bool persp = NV_TEST(dext(g_draw, EXT_CONTROL0), NV097_SET_CONTROL0_TEXTURE_PERSPECTIVE_ENABLE);
    gl_Position = fill_cull ? vec4(2.0, 2.0, 2.0, 1.0)   // (culled: off screen)
                : persp ? vec4(ndc * w, w) : vec4(ndc, 1.0);
    v_rw = 1.0 / w;
    // Texture perspective off: a triangle with a vertex behind the eye
    // (w < 0) draws nothing (Texture_perspective_enable TexPerspective_*:
    // the triangle with the w = -0.5 corner is not drawn, the one with
    // w = 0 is; W_param w_neg_strip).  Drawn with w = 1, Vulkan does not
    // clip it.  Linear, so that every fragment inside such a triangle sees
    // a positive weight (the fragment shader drops it); one on the edge
    // opposite the vertex sees 0.
    v_wneg = tri && !persp && screen.w < 0.0 ? 1.0 : 0.0;
    v_zn = zn;
    v_wslope = -1.0;   // (no triangle slope: derivatives)
    float zref = k == 0u || zpoint ? zown : extra == 2u && k == 1u ? tri_s1.z : tri_s0.z;
    v_zok = (zexact || zpoint) && !(abs(zref) > 1e9) && !(abs(screen.z) > 1e9) ? 1.0 : 0.0;
    v_zhi = floor(zref);
    v_zlo = screen.z - v_zhi;
    // Float zeta (CONTROL0 [12]): the screen z itself, interpolated
    // linearly (v_zok 2).  Through the clip range's [0, 1] a float z far
    // below CLIP_MAX (2^-33 against 3.4e38) underflows to 0 (Depth_buffer
    // DepthFmt_z24_*_FZy: only the quads with a denormal z, read as 0, pass
    // LESS against a cleared 0x2F).
    if (NV_TEST(dext(g_draw, EXT_CONTROL0), NV097_SET_CONTROL0_Z_FORMAT) && !isinf(screen.z) && !isnan(screen.z)) {
        v_zok = 2.0; v_zhi = 0.0; v_zlo = screen.z;
    }
    if (wslope) {
        vec2 tp[3] = vec2[3](screen.xy * aa, tri_s0.xy * aa, tri_s1.xy * aa);
        v_wslope = w_offset_slope(tp, vec3(w, clamp_away_zero_inf(tri_s0.w), clamp_away_zero_inf(tri_s1.w)));
    }
    if (zslope && extra == 2u) {
        vec2 e1 = (tri_s0.xy - screen.xy) * aa, e2 = (tri_s1.xy - screen.xy) * aa;
        float dz1 = tri_s0.z - screen.z, dz2 = tri_s1.z - screen.z;
        float det = e1.x * e2.y - e2.x * e1.y;
        vec2 g = det != 0.0 ? vec2(dz1 * e2.y - dz2 * e1.y, dz2 * e1.x - dz1 * e2.x) / det : vec2(0.0);
        v_wslope = all(lessThan(abs(g), vec2(1e30))) ? max(abs(g.x), abs(g.y)) : 0.0;
    }

    SPECULAR_OUTPUTS(program);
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
    if (ps_isum > 0.0) {
        // Polygon smoothing's grown vertex: the attributes extrapolated from
        // the triangle's three (unclamped, flat colours kept).
        vec4 own[9] = ps_pack(program), a[9];
        [[unroll]] for (int r = 0; r < 9; r++)
            a[r] = (ps_iw.x * own[r] + ps_iw.y * ps_r0[r] + ps_iw.z * ps_r1[r]) / ps_isum;
        if (!flat_shade) { v_color0 = a[0]; v_color1 = a[1]; v_bcolor0 = a[2]; v_bcolor1 = a[3]; }
        o_regs[5] = a[4]; o_regs[9] = a[5]; o_regs[10] = a[6]; o_regs[11] = a[7]; o_regs[12] = a[8];
    }
    if (fill_line || fill_point) {
        // The fragment shader picks a pair by its own (the quad's) facing.
        bool two_side = (dext(draw, EXT_TWO_SIDE_LIGHT) & 1u) != 0u;
        if (two_side && g_fill_back) { v_color0 = v_bcolor0; v_color1 = v_bcolor1; }
        v_bcolor0 = v_color0; v_bcolor1 = v_color1;
    }
    // The rasteriser's colour origin (inferred, Alpha_func): a triangle's
    // colours are interpolated from its second vertex with the gradients of
    // the 8-bit values; a channel of 255 (FF) there reads as 256, so the
    // whole triangle is one step high in it (AlphaRampOrder_X*), while 129
    // adds nothing visible (AlphaFunc*_Enabled's 0.495 - 0.505 rectangle).
    // Triangles in Xermu's list order; flat shading interpolates nothing.
    // A constant of the triangle, so a flat output of its first vertex (the
    // second's colours, transformed first): no division of interpolated
    // values, whose rounding differs between host GPUs near the edge
    // opposite the second vertex (there the weight goes to 0).
    v_orgf = float(org_bits);
    // Vertex programs: oFog.x, except that the RADIAL fog generator gives
    // a huge distance (FogGen_VS-*-radial: fully fogged in every mode).
    bool radial_program = program && vs_read(NV097_SET_FOG_GEN_MODE) == 1u;
    v_fog    = fog_output(radial_program ? uintBitsToFloat(0x7F7FFFFFu) : o_regs[5].x);
    // Cylinder wrap (Emusyne hardware research, raddad772: probe tx_wrap
    // "cylinder on ends E"; TextureWrapMode CylinderWrapping): a vertex's u
    // more than 1/2 below the triangle's largest gains 1, so the triangle
    // interpolates across the wrap (.9 to .1 runs .9 to 1.1; .7 to .3 and
    // .9 to 1.1 stay; .5 to 1.5 is 1.5 throughout).  Independent of the
    // vertex order, so a quad's two triangles agree on their shared edge.
    // v's bit (12) changes nothing with v mirrored (CylinderWrapping); v
    // repeated and r, q untested, so not applied.
    if (cyl_bits != 0u && extra == 2u) {
        [[unroll]] for (uint t = 0u; t < NV097_TEXTURE_STAGES; t++) {
            float u = o_regs[9u + t].x, m = max(u, max(cyl_u0[t], cyl_u1[t]));
            if ((cyl_bits & (1u << t)) != 0u && u < m - 0.5) o_regs[9u + t].x = u + 1.0;
        }
    }
    v_tex0   = o_regs[9];
    v_tex1   = o_regs[10];
    v_tex2   = o_regs[11];
    v_tex3   = o_regs[12];
    v_draw_idx = draw;
}
