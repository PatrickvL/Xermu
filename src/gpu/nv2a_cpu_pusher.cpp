// ---------------------------------------------------------------------------
// nv2a_cpu_pusher.cpp — the NV2A PFIFO DMA pusher + PGRAPH method processing
// on the CPU ("CPU pusher").
//
// This file MIRRORS src/gpu/shaders/pushbuf_parse.comp.glsl (with the parts
// of nv2a_common.glsl, nv2a_vsh.glsl and nv2a_fetch.glsl it includes) and
// must stay bit-identical to it with PARSE_LANES = 1: the same writes to
// every state buffer dword and RAM dword.  Method logic changes must go into
// both.  The functions keep the shader's names and order (and GLSL spelling
// where C++ allows: gpu.data[], s_reg[], uint, vec4), so that fixes port 1:1
// by diff; see the shader for the comments on what each part does.
//
// Mapping of the shader's resources:
//   - gpu.data[]: the state buffer passed to dispatch().
//   - ram.d[]:    guest RAM (ram_read32 / ram_write32, same address masking).
//   - s_reg[]:    the shared-memory copy of the PGRAPH registers, current
//                 attributes and vertex constants.  The shader loads it at
//                 the start of the dispatch and writes every change through
//                 to the state buffer (s_set()), and nothing else reads or
//                 writes those state buffer dwords, so here s_reg[] operates
//                 on the state buffer itself (index < S_CONST: PGRAPH_DW + i,
//                 else VS_CONST_DW + i - S_CONST, as s_reg_source()); s_set(i,
//                 v) is s_reg[i] = v.
//   - The cooperative copies: queued as in the shader (s_copy_draw,
//                 s_copy4[]) and run by "all lanes" (here: one) at the same
//                 sync points (sync_copies()), reading the registers then;
//                 likewise the queued 2D operation (two_d_run(), in the
//                 serial order, k = 0 .. n - 1 or backwards, as one lane
//                 runs it; the narrow-pixel atomics are a read-modify-write).
//   - s_draw_copy[] / s_mclass[]: constant tables, built once per process
//                 (the dispatch still counts their set-up loops in g_work).
//   - Per-invocation globals: members of Parser, a fresh object per
//                 dispatch with the shader's initial values.
// ---------------------------------------------------------------------------
#include "nv2a_cpu_pusher.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include "cpu/log.hpp"
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif
#include <cstdlib>
#include <cstring>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace xbox {
namespace {

using uint = uint32_t;

// ===================== GLSL helpers ========================================

inline float uintBitsToFloat(uint u) { float f; std::memcpy(&f, &u, 4); return f; }
inline uint floatBitsToUint(float f) { uint u; std::memcpy(&u, &f, 4); return u; }
inline int floatBitsToInt(float f) { int32_t i; std::memcpy(&i, &f, 4); return i; }

// (GLSL min / max / clamp: min(x, y) = y < x ? y : x, max(x, y) = x < y ? y : x,
// clamp(x, a, b) = min(max(x, a), b).)
inline uint umin(uint a, uint b) { return b < a ? b : a; }
inline uint umax(uint a, uint b) { return a < b ? b : a; }
inline int imax(int a, int b) { return a < b ? b : a; }
inline float fmin_glsl(float x, float y) { return y < x ? y : x; }
inline float fmax_glsl(float x, float y) { return x < y ? y : x; }
inline float fclamp_glsl(float x, float a, float b) { return fmin_glsl(fmax_glsl(x, a), b); }

inline int findLSB(uint v) {   // (v != 0)
#if defined(_MSC_VER)
    unsigned long i; _BitScanForward(&i, v); return int(i);
#else
    return __builtin_ctz(v);
#endif
}
inline int findMSB(uint v) {   // (v != 0)
#if defined(_MSC_VER)
    unsigned long i; _BitScanReverse(&i, v); return int(i);
#else
    return 31 - __builtin_clz(v);
#endif
}

struct vec4 {
    float v[4];
    vec4() : v{0.0f, 0.0f, 0.0f, 0.0f} {}
    explicit vec4(float s) : v{s, s, s, s} {}
    vec4(float x, float y, float z, float w) : v{x, y, z, w} {}
    float& operator[](uint i) { return v[i]; }
    float operator[](uint i) const { return v[i]; }
    vec4 operator-() const { return vec4(-v[0], -v[1], -v[2], -v[3]); }
};
struct uvec2 { uint x, y; };
struct uvec4 { uint x, y, z, w; };

// ===================== nv2a_common.glsl ====================================

const uint PGRAPH_DW      = 0;
const uint CTL_DW         = 0x08000 / 4;
const uint DRAW_CMD_DW    = 0x10000 / 4;
const uint DRAW_STATE_DW  = 0x20000 / 4;
const uint VS_PROGRAM_DW  = 0xA0000 / 4;
const uint VS_CONST_DW    = VS_PROGRAM_DW + 136 * 4;
const uint MAX_DRAWS      = 1024;
const uint DRAW_CARRY_DW  = DRAW_CMD_DW + MAX_DRAWS * 4;
const uint DRAW_STATE_DWORDS = 128;
const uint CUR_ATTR_DW    = PGRAPH_DW + 2048;

const uint CTL_DMA_PUT        = CTL_DW + 0;
const uint CTL_DMA_GET        = CTL_DW + 1;
const uint CTL_DMA_BASE       = CTL_DW + 2;
const uint CTL_RAMHT          = CTL_DW + 3;
const uint CTL_PRAMIN_BASE    = CTL_DW + 4;
const uint CTL_SUBROUTINE     = CTL_DW + 10;
const uint CTL_DRAW_COUNT     = CTL_DW + 11;
const uint CTL_REF            = CTL_DW + 12;
const uint CTL_SEM_CTX        = CTL_DW + 13;
const uint CTL_SEM_OFFSET     = CTL_DW + 14;
const uint CTL_NOTIFIER       = CTL_DW + 15;   // [8]
const uint CTL_SUBCHAN_CLASS  = CTL_DW + 23;   // [8]
const uint CTL_VS_PROGRAM_POS = CTL_DW + 31;
const uint CTL_VS_CONST_POS   = CTL_DW + 32;
const uint CTL_STATUS         = CTL_DW + 33;
const uint CTL_BATCH_HAS_DRAWS= CTL_DW + 34;
const uint CTL_BATCH_SURFACE  = CTL_DW + 35;   // [7]
const uint CTL_DISPATCH       = CTL_DW + 42;   // [3]
const uint CTL_PGRAPH_REF     = CTL_DW + 45;
const uint CTL_STAT_METHODS   = CTL_DW + 46;
const uint CTL_STAT_DRAWS     = CTL_DW + 47;
const uint CTL_STAT_CLEARS    = CTL_DW + 48;
const uint CTL_STAT_BATCHES   = CTL_DW + 49;
const uint CTL_DIRTY_COUNT    = CTL_DW + 50;
const uint CTL_PARTIAL_METHOD = CTL_DW + 51;
const uint CTL_PARTIAL_COUNT  = CTL_DW + 52;
const uint CTL_PENDING_FIRST  = CTL_DW + 53;
const uint CTL_PENDING_COUNT  = CTL_DW + 54;
const uint CTL_ERROR          = CTL_DW + 55;
const uint CTL_REF_SEEN       = CTL_DW + 56;
const uint CTL_RAM_SIZE       = CTL_DW + 57;
const uint CTL_PENDING_KIND   = CTL_DW + 58;
const uint CTL_SCRATCH_COUNT  = CTL_DW + 59;
const uint CTL_LOOP_BUDGET    = CTL_DW + 62;
const uint CTL_DIRTY          = CTL_DW + 64;   // [MAX_DIRTY][2]
const uint MAX_DIRTY          = 1024;
const uint CTL_CLEAR          = CTL_DW + 2112; // [16]
const uint CTL_PGRAPH_SURFACE = CTL_DW + 2128;
const uint CTL_TRAP_PENDING   = CTL_DW + 2129;
const uint CTL_TRAP_ADDR      = CTL_DW + 2130;
const uint CTL_TRAP_DATA      = CTL_DW + 2131;
const uint CTL_DMA_LIMIT      = CTL_DW + 2132;
const uint CTL_IMM_COUNT      = CTL_DW + 2133;
const uint CTL_BATCH_ZETA     = CTL_DW + 2134; // [4]
const uint CTL_CACHE1_HEAD    = CTL_DW + 2138;
const uint CTL_CACHE1_COUNT   = CTL_DW + 2139;
const uint CTL_CACHE1         = CTL_DW + 2140; // [CACHE1_DEPTH][3]
const uint CACHE1_DEPTH       = 128u;
const uint CTL_IMM_ATTR_MASK  = CTL_DW + 2536;
const uint CTL_ZPASS_COUNT    = CTL_DW + 2537;
const uint CTL_CARRY_SLOT     = CTL_DW + 2800;
const uint CTL_CARRY_PARITY   = CTL_DW + 2801;
const uint CTL_CARRY_FLAGS    = CTL_DW + 2802;
const uint CTL_CARRY_PROG     = CTL_DW + 2803; // [2]
const uint CTL_CARRY_OWNER    = CTL_DW + 2805; // [6]
const uint CTL_CARRY_VALUES   = CTL_DW + 2816; // [2][6][16] vec4
const uint CTL_ATTR_CARRY_MASK = CTL_DW + 2811;
const uint CTL_ATTR_CARRY     = CTL_DW + 3584; // [16]
const uint CTL_2D             = CTL_DW + 3600; // [32]
const uint CTL_PFB_TILES      = CTL_DW + 3632; // [16]
const uint CARRY_OUTPUTS      = 1u << 5;
const uint IMMEDIATE_DW       = 0x100000 / 4;
const uint MAX_IMMEDIATE      = 4096;
const uint SCRATCH_DW         = 0x200000 / 4;
const uint MAX_SCRATCH        = 1u << 20;
const uint CTL_VSTATE_COUNT   = CTL_DW + 60;

const uint VSTATE_DW          = 0x600000 / 4;
const uint VSTATE_EXTRA       = 864u;
const uint MAX_VSTATE         = 256;
const uint VSTATE_REG_DWORDS  = 1016;
const uint VSTATE_CONST_DW    = VSTATE_DW + MAX_VSTATE * VSTATE_REG_DWORDS;
const uint VSTATE_CONST_DWORDS = 768;

inline uint vstate_index(uint method) {
    if (method >= 0x0280u && method < 0x0B00u) return (method - 0x0280u) / 4u;
    if (method >= 0x1000u && method < 0x1400u) return 544u + (method - 0x1000u) / 4u;
    if (method >= 0x1B24u && method < 0x1C24u && (method & 0x3Fu) == 0x24u)   // BORDER_COLOR[4]
        return VSTATE_EXTRA + (method - 0x1B24u) / 64u;
    if (method == 0x1D78u || method == 0x1D7Cu)                                // ZMIN_MAX / AA_CONTROL
        return VSTATE_EXTRA + 4u + (method - 0x1D78u) / 4u;
    if (method >= 0x0C00u && method < 0x0E00u) return 872u + (method - 0x0C00u) / 4u;
    if (method >= 0x17A0u && method < 0x17C0u) return 1000u + (method - 0x17A0u) / 4u;
    if (method >= 0x1E20u && method < 0x1E40u) return 1008u + (method - 0x1E20u) / 4u;
    return 0xFFFFFFFFu;
}
const uint VSTATE_CUR_ATTR    = 800u;

const uint DS_SURFACE_FORMAT  = 0;
const uint DS_COMBINER_CONTROL= 20;
const uint DS_COLOR_ICW       = 21;
const uint DS_COLOR_OCW       = 29;
const uint DS_ALPHA_ICW       = 37;
const uint DS_ALPHA_OCW       = 45;
const uint DS_TEX_OFFSET      = 53;
const uint DS_TEX_FORMAT      = 57;
const uint DS_TEX_CONTROL0    = 61;
const uint DS_TEX_FILTER      = 65;
const uint DS_TEX_IMAGE_RECT  = 69;
const uint DS_ATTR_FORMAT     = 73;
const uint DS_STREAM_COUNT    = 89;
const uint DS_PRIMITIVE       = 90;
const uint DS_FACTOR0         = 91;
const uint DS_FACTOR1         = 99;
const uint DS_FOG_COLOR       = 107;
const uint DS_SPEC_FOG_CW0    = 108;
const uint DS_ATTR_OFFSET     = 110;
const uint DS_IMM_ATTR_MASK   = 110;
const uint DS_DRAW_KIND       = 126;
const uint DS_FIRST           = 127;
const uint DRAW_EXT_DW        = 0xC0000 / 4;
const uint DRAW_EXT_DWORDS    = 64;
const uint EXT_VSTATE         = 0;
const uint EXT_TEX_CONTROL1   = 4;
const uint EXT_TEX_ADDRESS    = 8;
const uint EXT_SHADER_STAGES  = 12;
const uint EXT_TRANSFORM_MODE = 13;
const uint EXT_PROGRAM_START  = 14;
const uint EXT_ALPHA_TEST     = 15;
const uint EXT_ALPHA_FUNC     = 16;
const uint EXT_STENCIL_TEST   = 18;
const uint EXT_STENCIL_MASK   = 19;
const uint EXT_BLEND_COLOR    = 26;
const uint EXT_CULL_ENABLE    = 27;
const uint EXT_CULL_FACE      = 28;
const uint EXT_CONTROL0       = 30;
const uint EXT_ZETA_KIND      = 31;
const uint EXT_SPEC_FOG_FACTOR= 32;
const uint EXT_TEX_PALETTE    = 34;
const uint EXT_TWO_SIDE_LIGHT = 38;
const uint EXT_CLIP_PLANE_MODE= 39;
const uint EXT_BUMP_ENV       = 40;
const uint EXT_DOT_MAPPING    = 58;
const uint EXT_SHADOW_FUNC    = 60;
const uint EXT_EYE_VECTOR     = 61;

inline uint zeta_kind(uint surface_format) {
    uint z = (surface_format >> 4) & 0xFu;
    return z == 1u || z == 2u ? z : 0u;
}

inline uint surface_color_bpp(uint fmt) {
    return fmt <= 3u || fmt == 0xAu ? 2u : fmt == 9u ? 1u : 4u;
}

inline uvec2 aa_factor(uint surface_format) {
    uint aa = (surface_format >> 12) & 0xFu;
    return aa == 1u ? uvec2{2u, 1u} : aa == 2u ? uvec2{2u, 2u} : uvec2{1u, 1u};
}

inline uint expand5(uint v) { return (v << 3) | (v >> 2); }
inline uint expand6(uint v) { return (v << 2) | (v >> 4); }

// ===================== pushbuf_parse.comp.glsl: constants ==================

const uint PARSE_LANES = 1u;

const uint S_ATTR = 2048u;            // CUR_ATTR_DW - PGRAPH_DW
const uint S_CONST = 2048u + 64u;     // VS_CONST_DW: 192 vec4
const uint S_REGS = S_CONST + 768u;
static_assert(S_ATTR == CUR_ATTR_DW - PGRAPH_DW, "s_reg[] maps onto the state buffer");

const uint MAX_COPY4 = 16u;
const uint COPY_NONE = 0xFFFFFFFFu, COPY_IMM = 0x80000000u;

// Kelvin methods (byte offsets).
const uint NV097_NO_OPERATION                   = 0x0100;
const uint NV097_SET_FLIP_READ                  = 0x0120;
const uint NV097_SET_FLIP_WRITE                 = 0x0124;
const uint NV097_SET_FLIP_MODULO                = 0x0128;
const uint NV097_FLIP_INCREMENT_WRITE           = 0x012C;
const uint NV097_FLIP_STALL                     = 0x0130;
const uint NV097_SET_CONTEXT_DMA_COLOR          = 0x0194;
const uint NV097_SET_CONTEXT_DMA_ZETA           = 0x0198;
const uint NV097_SET_CONTEXT_DMA_SEMAPHORE      = 0x01A4;
const uint NV097_SET_CONTEXT_DMA_REPORT         = 0x01A8;
const uint NV097_GET_REPORT                     = 0x17D0;
const uint NV097_CLEAR_REPORT_VALUE             = 0x17C8;
const uint NV097_SET_ZPASS_PIXEL_COUNT_ENABLE   = 0x17CC;
const uint NV097_SET_SURFACE_CLIP_HORIZONTAL    = 0x0200;
const uint NV097_SET_SURFACE_CLIP_VERTICAL      = 0x0204;
const uint NV097_SET_SURFACE_FORMAT             = 0x0208;
const uint NV097_SET_SURFACE_PITCH              = 0x020C;
const uint NV097_SET_SURFACE_COLOR_OFFSET       = 0x0210;
const uint NV097_SET_SURFACE_ZETA_OFFSET        = 0x0214;
const uint NV097_SET_COMBINER_ALPHA_ICW         = 0x0260;
const uint NV097_SET_CONTROL0                   = 0x0290;
const uint NV097_SET_ALPHA_TEST_ENABLE          = 0x0300;
const uint NV097_SET_CULL_FACE_ENABLE           = 0x0308;
const uint NV097_SET_STENCIL_TEST_ENABLE        = 0x032C;
const uint NV097_SET_ALPHA_FUNC                 = 0x033C;
const uint NV097_SET_BLEND_COLOR                = 0x034C;
const uint NV097_SET_STENCIL_MASK               = 0x0360;
const uint NV097_SET_CULL_FACE                  = 0x039C;
const uint NV097_SET_COMBINER_SPECULAR_FOG_CW0  = 0x0288;
const uint NV097_SET_FOG_COLOR                  = 0x02A8;
const uint NV097_SET_BLEND_ENABLE               = 0x0304;
const uint NV097_SET_DEPTH_TEST_ENABLE          = 0x030C;
const uint NV097_SET_BLEND_FUNC_SFACTOR         = 0x0344;
const uint NV097_SET_BLEND_EQUATION             = 0x0350;
const uint NV097_SET_DEPTH_FUNC                 = 0x0354;
const uint NV097_SET_COLOR_MASK                 = 0x0358;
const uint NV097_SET_DEPTH_MASK                 = 0x035C;
const uint NV097_SET_VIEWPORT_OFFSET            = 0x0A20;
const uint NV097_SET_COMBINER_FACTOR0           = 0x0A60;
const uint NV097_SET_COMBINER_FACTOR1           = 0x0A80;
const uint NV097_SET_COMBINER_ALPHA_OCW         = 0x0AA0;
const uint NV097_SET_COMBINER_COLOR_ICW         = 0x0AC0;
const uint NV097_SET_VIEWPORT_SCALE             = 0x0AF0;
const uint NV097_SET_TRANSFORM_PROGRAM          = 0x0B00;
const uint NV097_SET_TRANSFORM_CONSTANT         = 0x0B80;
const uint NV097_SET_VERTEX_DATA_ARRAY_OFFSET   = 0x1720;
const uint NV097_SET_VERTEX_DATA_ARRAY_FORMAT   = 0x1760;
const uint NV097_SET_TWO_SIDE_LIGHT_EN          = 0x17C4;
const uint NV097_SET_SHADER_CLIP_PLANE_MODE     = 0x17F8;
const uint NV097_SET_BEGIN_END                  = 0x17FC;
const uint NV097_SET_POINT_SIZE                 = 0x043C;
const uint NV097_ARRAY_ELEMENT16                = 0x1800;
const uint NV097_ARRAY_ELEMENT32                = 0x1808;
const uint NV097_DRAW_ARRAYS                    = 0x1810;
const uint NV097_INLINE_ARRAY                   = 0x1818;
const uint NV097_SET_VERTEX_DATA2F_M            = 0x1880;
const uint NV097_SET_VERTEX_DATA4UB             = 0x1940;
const uint NV097_SET_VERTEX_DATA4F_M            = 0x1A00;
const uint NV097_SET_TEXTURE_OFFSET             = 0x1B00;
const uint NV097_SET_TEXTURE_FORMAT             = 0x1B04;
const uint NV097_SET_TEXTURE_ADDRESS            = 0x1B08;
const uint NV097_SET_TEXTURE_CONTROL0           = 0x1B0C;
const uint NV097_SET_TEXTURE_CONTROL1           = 0x1B10;
const uint NV097_SET_TEXTURE_FILTER             = 0x1B14;
const uint NV097_SET_TEXTURE_IMAGE_RECT         = 0x1B1C;
const uint NV097_SET_TEXTURE_PALETTE            = 0x1B20;
const uint NV097_SET_TEXTURE_SET_BUMP_ENV_MAT   = 0x1B28;
const uint NV097_SET_EYE_VECTOR                 = 0x181C;
const uint NV097_SET_SHADOW_DEPTH_FUNC          = 0x1E6C;
const uint NV097_SET_DOT_RGBMAPPING             = 0x1E74;
const uint NV097_SET_SEMAPHORE_OFFSET           = 0x1D6C;
const uint NV097_BACK_END_WRITE_SEMAPHORE_RELEASE = 0x1D70;
const uint NV097_SET_ZSTENCIL_CLEAR_VALUE       = 0x1D8C;
const uint NV097_SET_COLOR_CLEAR_VALUE          = 0x1D90;
const uint NV097_CLEAR_SURFACE                  = 0x1D94;
const uint NV097_SET_CLEAR_RECT_HORIZONTAL      = 0x1D98;
const uint NV097_SET_CLEAR_RECT_VERTICAL        = 0x1D9C;
const uint NV097_SET_SPECULAR_FOG_FACTOR        = 0x1E20;
const uint NV097_SET_COMBINER_COLOR_OCW         = 0x1E40;
const uint NV097_SET_COMBINER_CONTROL           = 0x1E60;
const uint NV097_SET_SHADER_STAGE_PROGRAM       = 0x1E70;
const uint NV097_SET_TRANSFORM_EXECUTION_MODE   = 0x1E94;
const uint NV097_SET_TRANSFORM_PROGRAM_LOAD     = 0x1E9C;
const uint NV097_SET_TRANSFORM_PROGRAM_START    = 0x1EA0;
const uint NV097_SET_TRANSFORM_CONSTANT_LOAD    = 0x1EA4;
const uint NV097_SET_TRANSFORM_DATA             = 0x1E80;  // [4]
const uint NV097_LAUNCH_TRANSFORM_PROGRAM       = 0x1E90;

const uint CARRY_NONE = 0xFFFFFFFFu;
const uint CARRY_READ = 1u, CARRY_FLIP = 2u, CARRY_INIT = 4u, CARRY_IDLE = 8u;
const uint NV097_SET_FOG_ENABLE_P   = 0x02A4;
const uint NV097_SET_FOG_GEN_MODE_P = 0x02A0;

// ===================== Pure functions (no parser state) ====================

// Triangle-list vertices for an NV2A primitive of `n` stream vertices (the
// polygon fill mode is passed in: pg_read(0x038C) for prim >= 5).
inline uint list_vertex_count_fill(uint prim, uint n, uint fill) {
    if (fill == 0x1B00u || fill == 0x1B01u) {
        switch (prim) {
        case 5u:  return (n / 3u) * 18u;                          // TRIANGLES
        case 6u: case 7u: return n >= 3u ? (n - 2u) * 18u : 0u;   // STRIP / FAN
        case 8u:  return (n / 4u) * 24u;                          // QUADS
        case 9u:  return n >= 4u ? ((n - 2u) / 2u) * 24u : 0u;    // QUAD_STRIP
        case 10u: return n >= 3u ? n * 6u : 0u;                   // POLYGON
        default:  return 0u;
        }
    }
    switch (prim) {
    case 1u:  return n * 6u;                           // POINTS
    case 2u:  return (n / 2u) * 6u;                    // LINES
    case 3u:  return n >= 2u ? n * 6u : 0u;            // LINE_LOOP
    case 4u:  return n >= 2u ? (n - 1u) * 6u : 0u;     // LINE_STRIP
    case 5u:  return n - n % 3u;                       // TRIANGLES
    case 6u:                                           // TRIANGLE_STRIP
    case 7u:                                           // TRIANGLE_FAN
    case 10u: return n >= 3u ? (n - 2u) * 3u : 0u;     // POLYGON
    case 8u:  return (n / 4u) * 6u;                    // QUADS
    case 9u:  return n >= 4u ? ((n - 2u) / 2u) * 6u : 0u; // QUAD_STRIP
    default:  return 0u;
    }
}

const uint KIND_NONE = 0xFFFFFFFFu, KIND_ARRAYS = 0u, KIND_INDEXED = 1u, KIND_INLINE = 2u,
           KIND_IMMEDIATE = 3u;

const uint DRAW_COPY_EXT = 0x100u;
const uint DRAW_COPY_RUNS = 44u;
const uvec4 DRAW_COPY[DRAW_COPY_RUNS] = {
    {DS_SURFACE_FORMAT, NV097_SET_SURFACE_FORMAT, 4u, 4u},
    {4u, NV097_SET_VIEWPORT_OFFSET, 4u, 4u},
    {8u, NV097_SET_VIEWPORT_SCALE, 4u, 4u},
    {12u, NV097_SET_BLEND_ENABLE, 1u, 4u},
    {13u, NV097_SET_BLEND_FUNC_SFACTOR, 2u, 4u},
    {15u, NV097_SET_BLEND_EQUATION, 1u, 4u},
    {16u, NV097_SET_DEPTH_TEST_ENABLE, 1u, 4u},
    {17u, NV097_SET_DEPTH_FUNC, 1u, 4u},
    {18u, NV097_SET_DEPTH_MASK, 1u, 4u},
    {19u, NV097_SET_COLOR_MASK, 1u, 4u},
    {DS_COMBINER_CONTROL, NV097_SET_COMBINER_CONTROL, 1u, 4u},
    {DS_COLOR_ICW, NV097_SET_COMBINER_COLOR_ICW, 8u, 4u},
    {DS_COLOR_OCW, NV097_SET_COMBINER_COLOR_OCW, 8u, 4u},
    {DS_ALPHA_ICW, NV097_SET_COMBINER_ALPHA_ICW, 8u, 4u},
    {DS_ALPHA_OCW, NV097_SET_COMBINER_ALPHA_OCW, 8u, 4u},
    {DS_FACTOR0, NV097_SET_COMBINER_FACTOR0, 8u, 4u},
    {DS_FACTOR1, NV097_SET_COMBINER_FACTOR1, 8u, 4u},
    {DS_TEX_OFFSET, NV097_SET_TEXTURE_OFFSET, 4u, 64u},
    {DS_TEX_FORMAT, NV097_SET_TEXTURE_FORMAT, 4u, 64u},
    {DS_TEX_CONTROL0, NV097_SET_TEXTURE_CONTROL0, 4u, 64u},
    {DS_TEX_FILTER, NV097_SET_TEXTURE_FILTER, 4u, 64u},
    {DS_TEX_IMAGE_RECT, NV097_SET_TEXTURE_IMAGE_RECT, 4u, 64u},
    {DS_ATTR_FORMAT, NV097_SET_VERTEX_DATA_ARRAY_FORMAT, 16u, 4u},
    {DS_ATTR_OFFSET, NV097_SET_VERTEX_DATA_ARRAY_OFFSET, 16u, 4u},
    {DS_FOG_COLOR, NV097_SET_FOG_COLOR, 1u, 4u},
    {DS_SPEC_FOG_CW0, NV097_SET_COMBINER_SPECULAR_FOG_CW0, 2u, 4u},
    {DRAW_COPY_EXT | EXT_TEX_CONTROL1, NV097_SET_TEXTURE_CONTROL1, 4u, 64u},
    {DRAW_COPY_EXT | EXT_TEX_ADDRESS, NV097_SET_TEXTURE_ADDRESS, 4u, 64u},
    {DRAW_COPY_EXT | EXT_TEX_PALETTE, NV097_SET_TEXTURE_PALETTE, 4u, 64u},
    {DRAW_COPY_EXT | EXT_SHADER_STAGES, NV097_SET_SHADER_STAGE_PROGRAM, 1u, 4u},
    {DRAW_COPY_EXT | EXT_TRANSFORM_MODE, NV097_SET_TRANSFORM_EXECUTION_MODE, 1u, 4u},
    {DRAW_COPY_EXT | EXT_PROGRAM_START, NV097_SET_TRANSFORM_PROGRAM_START, 1u, 4u},
    {DRAW_COPY_EXT | EXT_ALPHA_TEST, NV097_SET_ALPHA_TEST_ENABLE, 1u, 4u},
    {DRAW_COPY_EXT | EXT_ALPHA_FUNC, NV097_SET_ALPHA_FUNC, 2u, 4u},
    {DRAW_COPY_EXT | EXT_STENCIL_TEST, NV097_SET_STENCIL_TEST_ENABLE, 1u, 4u},
    {DRAW_COPY_EXT | EXT_STENCIL_MASK, NV097_SET_STENCIL_MASK, 7u, 4u},
    {DRAW_COPY_EXT | EXT_BLEND_COLOR, NV097_SET_BLEND_COLOR, 1u, 4u},
    {DRAW_COPY_EXT | EXT_CULL_ENABLE, NV097_SET_CULL_FACE_ENABLE, 1u, 4u},
    {DRAW_COPY_EXT | EXT_CULL_FACE, NV097_SET_CULL_FACE, 2u, 4u},
    {DRAW_COPY_EXT | EXT_CONTROL0, NV097_SET_CONTROL0, 1u, 4u},
    {DRAW_COPY_EXT | EXT_SPEC_FOG_FACTOR, NV097_SET_SPECULAR_FOG_FACTOR, 2u, 4u},
    {DRAW_COPY_EXT | EXT_CLIP_PLANE_MODE, NV097_SET_SHADER_CLIP_PLANE_MODE, 1u, 4u},
    {DRAW_COPY_EXT | EXT_BUMP_ENV, NV097_SET_TEXTURE_SET_BUMP_ENV_MAT + 64u, 18u, 4u},
    {DRAW_COPY_EXT | EXT_DOT_MAPPING, NV097_SET_DOT_RGBMAPPING, 2u, 4u}};
const uint DRAW_COPY_N = 178u;   // (the sum of the counts)

constexpr uint draw_copy_sum() {
    uint n = 0u;
    const uint counts[DRAW_COPY_RUNS] = {4, 4, 4, 1, 2, 1, 1, 1, 1, 1, 1, 8, 8, 8, 8, 8, 8, 4, 4, 4, 4, 4,
                                         16, 16, 1, 2, 4, 4, 4, 1, 1, 1, 1, 2, 1, 7, 1, 1, 2, 1, 2, 1, 18, 2};
    for (uint k = 0u; k < DRAW_COPY_RUNS; k++) n += counts[k];
    return n;
}
static_assert(draw_copy_sum() == DRAW_COPY_N, "DRAW_COPY_N");

// Entry `f` of the copy: {destination, source dword in the register file}.
inline uvec2 draw_copy_entry(uint f) {
    uint base = 0u;
    uvec2 r = {0xFFFFFFFFu, 0xFFFFFFFFu};
    for (uint k = 0u; k < DRAW_COPY_RUNS; k++) {
        uvec4 g = DRAW_COPY[k];
        if (f >= base && f < base + g.z) {
            uint j = f - base;
            uint src = g.y + j * g.w;
            if ((g.x & ~DRAW_COPY_EXT) == EXT_BUMP_ENV && (g.x & DRAW_COPY_EXT) != 0u)
                src = g.y + (j / 6u) * 64u + (j % 6u) * 4u;
            r = uvec2{g.x + j, src / 4u};
        }
        base += g.z;
    }
    return r;
}
const uint DRAW_COPY_TAIL = 4u;
const uvec2 DRAW_COPY_TAIL_E[DRAW_COPY_TAIL] = {
    {DRAW_COPY_EXT | EXT_SHADOW_FUNC, NV097_SET_SHADOW_DEPTH_FUNC},
    {DRAW_COPY_EXT | (EXT_EYE_VECTOR), NV097_SET_EYE_VECTOR},
    {DRAW_COPY_EXT | (EXT_EYE_VECTOR + 1u), NV097_SET_EYE_VECTOR + 4u},
    {DRAW_COPY_EXT | (EXT_EYE_VECTOR + 2u), NV097_SET_EYE_VECTOR + 8u}};

// 2D objects: CTL_2D fields.
const uint S2D_SRC_DMA = 0u, S2D_DST_DMA = 1u, S2D_FORMAT = 2u, S2D_PITCH = 3u,
           S2D_OFF_SRC = 4u, S2D_OFF_DST = 5u,
           BLT_OP = 6u, BLT_IN = 7u, BLT_OUT = 8u, BLT_CLIP = 9u, CLIP_POINT = 10u, CLIP_SIZE = 11u,
           BETA1 = 12u, BETA4 = 13u, BLT_BETA = 14u,
           LIN_OP = 16u, LIN_FORMAT = 17u, LIN_COLOR = 18u, LIN_START = 19u, LIN_CLIP = 20u,
           M2M_IN_DMA = 21u, M2M_OUT_DMA = 22u, M2M_OFF_IN = 23u, M2M_OFF_OUT = 24u,
           M2M_PITCH_IN = 25u, M2M_PITCH_OUT = 26u, M2M_LEN = 27u, M2M_COUNT = 28u, M2M_FORMAT = 29u,
           LIN32_X0 = 15u, LIN32_Y0 = 30u, LIN32_X1 = 31u;
const uint OP2D_NONE = 0u, OP2D_BLIT = 1u, OP2D_COPY = 2u;

inline bool two_d_class(uint cls) {
    return cls == 0x42u || cls == 0x62u || cls == 0x9Fu || cls == 0x19u || cls == 0x12u ||
           cls == 0x72u || cls == 0x5Cu || cls == 0x39u;
}
inline bool two_d_operation(uint cls, uint method) {
    return (cls == 0x9Fu && method == 0x0308u) ||
           (cls == 0x5Cu && method >= 0x0400u && method < 0x0480u && (method & 4u) != 0u) ||
           (cls == 0x5Cu && method >= 0x0480u && method < 0x0500u && (method & 0xCu) == 0xCu) ||
           (cls == 0x39u && method == 0x0328u);
}
inline uint s2d_bpp(uint fmt) { return fmt == 1u ? 1u : fmt <= 5u ? 2u : 4u; }

// GLSL int arithmetic wraps; C++ signed overflow does not: these do (the
// solid line's LIN32 coordinates are any 32-bit values).
inline int iadd_w(int a, int b) { return int(uint(a) + uint(b)); }
inline int isub_w(int a, int b) { return int(uint(a) - uint(b)); }
inline int imul_w(int a, int b) { return int(uint(a) * uint(b)); }
inline int iabs_w(int a) { return a < 0 ? int(0u - uint(a)) : a; }
inline int imin(int a, int b) { return b < a ? b : a; }

const uvec4 NAMED_ATTRIBUTE[29] = {
    {0x1500u, 0u, 0u, 3u}, {0x1518u, 0u, 0u, 4u}, {0x1528u, 0u, 1u, 4u},   // VERTEX
    {0x1530u, 2u, 0u, 3u}, {0x1540u, 2u, 1u, 3u},                          // NORMAL
    {0x1550u, 3u, 0u, 4u}, {0x1560u, 3u, 0u, 3u}, {0x156Cu, 3u, 2u, 4u},   // DIFFUSE
    {0x1570u, 4u, 0u, 4u}, {0x1580u, 4u, 0u, 3u}, {0x158Cu, 4u, 2u, 4u},   // SPECULAR
    {0x1590u, 9u, 0u, 2u}, {0x1598u, 9u, 1u, 2u}, {0x15A0u, 9u, 0u, 4u}, {0x15B0u, 9u, 1u, 4u},
    {0x15B8u, 10u, 0u, 2u}, {0x15C0u, 10u, 1u, 2u}, {0x15C8u, 10u, 0u, 4u}, {0x15D8u, 10u, 1u, 4u},
    {0x15E0u, 11u, 0u, 2u}, {0x15E8u, 11u, 1u, 2u}, {0x15F0u, 11u, 0u, 4u}, {0x1600u, 11u, 1u, 4u},
    {0x1608u, 12u, 0u, 2u}, {0x1610u, 12u, 1u, 2u}, {0x1620u, 12u, 0u, 4u}, {0x1630u, 12u, 1u, 4u},
    {0x1698u, 5u, 0u, 1u}, {0x169Cu, 1u, 0u, 1u}};                         // FOG, WEIGHT

inline uint named_attribute_index(uint m) {
    if (m >= 0x1608u && m < 0x1638u) {
        uint o = m - 0x1608u;
        return o < 0x08u ? 23u : o < 0x10u ? 24u : o < 0x28u ? 25u : 26u;
    }
    if (m >= 0x1590u && m < 0x1608u) {
        uint t = (m - 0x1590u) / 0x28u, o = (m - 0x1590u) % 0x28u;
        return 11u + t * 4u + (o < 0x08u ? 0u : o < 0x10u ? 1u : o < 0x20u ? 2u : 3u);
    }
    if (m < 0x150Cu) return 0u;                                  // VERTEX3F
    if (m >= 0x1518u && m < 0x1528u) return 1u;                  // VERTEX4F
    if (m >= 0x1528u && m < 0x1530u) return 2u;                  // VERTEX4S
    if (m >= 0x1530u && m < 0x153Cu) return 3u;                  // NORMAL3F
    if (m >= 0x1540u && m < 0x1548u) return 4u;                  // NORMAL3S
    if (m >= 0x1550u && m < 0x1560u) return 5u;                  // DIFFUSE4F
    if (m >= 0x1560u && m < 0x156Cu) return 6u;                  // DIFFUSE3F
    if (m == 0x156Cu) return 7u;                                 // DIFFUSE4UB
    if (m >= 0x1570u && m < 0x1580u) return 8u;                  // SPECULAR4F
    if (m >= 0x1580u && m < 0x158Cu) return 9u;                  // SPECULAR3F
    if (m == 0x158Cu) return 10u;                                // SPECULAR4UB
    if (m == 0x1698u) return 27u;                                // FOG1F
    if (m == 0x169Cu) return 28u;                                // WEIGHT1F
    return 29u;
}

const uint MC_GENERAL = 0u, MC_PLAIN = 1u, MC_VERSIONED = 2u, MC_DRAW_ARRAYS = 3u;

inline uint method_class_of(uint m) {
    if (m < 0x0200u) {
        if (m < 0x0140u || m == 0x0180u || m == 0x0194u || m == 0x0198u || m == 0x01A4u) return MC_GENERAL;
    }
    if (m == NV097_DRAW_ARRAYS) return MC_DRAW_ARRAYS;
    if ((m >= NV097_SET_SURFACE_CLIP_HORIZONTAL && m <= NV097_SET_SURFACE_ZETA_OFFSET) ||
        (m >= 0x02C0u && m < 0x0300u) ||                                      // window clip
        m == NV097_SET_POINT_SIZE ||
        (m >= NV097_SET_VIEWPORT_OFFSET && m < NV097_SET_VIEWPORT_OFFSET + 16u) ||
        (m >= NV097_SET_VIEWPORT_SCALE && m < NV097_SET_VIEWPORT_SCALE + 16u) ||
        (m >= NV097_SET_TRANSFORM_PROGRAM && m < NV097_SET_TRANSFORM_CONSTANT + 128u) ||
        (m >= 0x1500u && m < 0x16A0u) ||                                      // named attributes
        (m >= NV097_ARRAY_ELEMENT16 && m < NV097_SET_TEXTURE_OFFSET) ||       // vertices, attributes
        m == NV097_SET_BEGIN_END || m == NV097_GET_REPORT || m == NV097_CLEAR_REPORT_VALUE ||
        m == NV097_SET_SEMAPHORE_OFFSET || m == NV097_BACK_END_WRITE_SEMAPHORE_RELEASE ||
        m == NV097_CLEAR_SURFACE || m == NV097_LAUNCH_TRANSFORM_PROGRAM ||
        m == NV097_SET_TRANSFORM_PROGRAM_LOAD || m == NV097_SET_TRANSFORM_CONSTANT_LOAD)
        return MC_GENERAL;
    return vstate_index(m) != 0xFFFFFFFFu ? MC_VERSIONED : MC_PLAIN;
}

// The shader's per-dispatch tables (s_draw_copy, s_mclass), which depend on
// nothing: built once.
struct ConstTables {
    uint draw_copy[DRAW_COPY_N + DRAW_COPY_TAIL];
    uint mclass[2048u / 16u];
    ConstTables() {
        for (uint f = 0u; f < DRAW_COPY_N + DRAW_COPY_TAIL; f++) {   // draw_copy_init()
            uvec2 c = f < DRAW_COPY_N ? draw_copy_entry(f)
                                      : uvec2{DRAW_COPY_TAIL_E[f - DRAW_COPY_N].x, DRAW_COPY_TAIL_E[f - DRAW_COPY_N].y / 4u};
            draw_copy[f] = c.x | (c.y << 16);
        }
        for (uint i = 0u; i < 2048u / 16u; i++) mclass[i] = 0u;     // method_class_init()
        for (uint i = 0u; i < 2048u; i++) {
            uint c = method_class_of(i * 4u);
            if (c != 0u) mclass[i / 16u] |= c << ((i % 16u) * 2u);
        }
    }
};
const ConstTables& const_tables() {
    static const ConstTables t;
    return t;
}

// ===================== Profile (XERMU_PUSHER_PROFILE=1) ====================
// Where the CPU pusher's time goes, by category (exclusive: a nested zone's
// time is its own), and the dwords it reads by kind.  TSC cycles, converted
// with the dispatches' steady-clock time.  Off: one predictable branch per
// zone.
enum ProfCat : int { PC_WALK, PC_DECODE, PC_SIDE, PC_PAYLOAD, PC_SNAPSHOT, PC_CARRY, PC_2D, PC_SETUP, PC_ATTR, PC_N };
enum ProfDw : int { PD_HEADER, PD_STATE, PD_PAYLOAD, PD_SIDE, PD_N };
struct Prof {
    bool on = [] { const char* e = std::getenv("XERMU_PUSHER_PROFILE"); return e && *e == '1'; }();
    uint64_t cyc[PC_N] = {}, dw[PD_N] = {}, draws = 0, dispatches = 0, prog_runs = 0, carry_resolves = 0;
    double ns = 0;
    int cur = PC_SETUP;
    uint64_t t0 = 0;
    std::chrono::steady_clock::time_point last_print = std::chrono::steady_clock::now();
};
Prof g_prof;
inline uint64_t prof_tsc() {
#if defined(_MSC_VER) || defined(__x86_64__) || defined(__i386__)
    return __rdtsc();
#else
    return uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}
struct Zone {
    int prev = -1;
    explicit Zone(int cat) {
        if (!g_prof.on) return;
        uint64_t t = prof_tsc();
        g_prof.cyc[g_prof.cur] += t - g_prof.t0;
        prev = g_prof.cur; g_prof.cur = cat; g_prof.t0 = t;
    }
    ~Zone() {
        if (prev < 0) return;
        uint64_t t = prof_tsc();
        g_prof.cyc[g_prof.cur] += t - g_prof.t0;
        g_prof.cur = prev; g_prof.t0 = t;
    }
};
void prof_print() {
    static const char* cn[PC_N] = { "walk", "decode", "side", "payload", "snapshot", "carry", "2d", "setup", "attr-carry" };
    static const char* dn[PD_N] = { "header", "state", "payload", "side" };
    uint64_t tot = 0;
    for (uint64_t c : g_prof.cyc) tot += c;
    if (!tot) return;
    char line[640];
    int n = std::snprintf(line, sizeof line, "[cpu-pusher-profile] %.1f ms in %llu dispatches, %llu draws:", g_prof.ns * 1e-6,
                          (unsigned long long)g_prof.dispatches, (unsigned long long)g_prof.draws);
    for (int i = 0; i < PC_N && n < int(sizeof line); ++i)
        n += std::snprintf(line + n, sizeof line - n, " %s %.1f", cn[i], g_prof.ns * 1e-6 * double(g_prof.cyc[i]) / double(tot));
    n += std::snprintf(line + n, sizeof line - n, " | program runs %llu in %llu carry resolves | dwords",
                       (unsigned long long)g_prof.prog_runs, (unsigned long long)g_prof.carry_resolves);
    for (int i = 0; i < PD_N && n < int(sizeof line); ++i)
        n += std::snprintf(line + n, sizeof line - n, " %s %llu", dn[i], (unsigned long long)g_prof.dw[i]);
    xlog::print(xlog::Level::info, "%s\n", line);
}

// The profile category of a general-path method: side effects the guest
// waits on, bulk payload (vertex data, program / constant uploads), or state.
inline int prof_kind(bool kelvin, uint m) {
    if (m == 0x0050u || m == 0x0104u) return PC_SIDE;   // SET_REFERENCE, NOTIFY
    if (!kelvin) return PC_DECODE;
    if (m == NV097_GET_REPORT || m == NV097_BACK_END_WRITE_SEMAPHORE_RELEASE || m == NV097_FLIP_STALL) return PC_SIDE;
    if ((m >= NV097_SET_TRANSFORM_PROGRAM && m < NV097_SET_TRANSFORM_CONSTANT + 128u) ||
        (m >= 0x1500u && m < 0x16A0u) || (m >= NV097_ARRAY_ELEMENT16 && m < NV097_SET_TEXTURE_OFFSET))
        return PC_PAYLOAD;
    return PC_DECODE;
}

// ===================== The invocation ======================================

struct Parser {
    // gpu.data[] and s_reg[] as in the shader.  Reads come from the host
    // copy of the state buffer (Nv2aCpuPusher::shadow), writes go to the
    // copy and to the state buffer (`delta` dwords further on).
    struct Ref {
        uint* s; ptrdiff_t delta;
        operator uint() const { return *s; }
        Ref& operator=(uint v) { *s = v; s[delta] = v; return *this; }
        Ref& operator=(const Ref& o) { return *this = uint(o); }
        Ref& operator+=(uint v) { return *this = *s + v; }
        Ref& operator-=(uint v) { return *this = *s - v; }
        Ref& operator|=(uint v) { return *this = *s | v; }
        Ref& operator&=(uint v) { return *this = *s & v; }
        Ref& operator^=(uint v) { return *this = *s ^ v; }
    };
    struct Data {
        uint* s; ptrdiff_t delta;
        Ref operator[](uint i) const { return Ref{s + i, delta}; }
    };
    struct Gpu { Data data; } gpu;
    struct SReg {
        Data d;
        Ref operator[](uint i) const { return d[i < S_CONST ? PGRAPH_DW + i : VS_CONST_DW + (i - S_CONST)]; }
    } s_reg;
    uint8_t* ram_bytes_ptr;
    uint ram_size_mask;   // (the RAM buffer's size - 1: an out-of-range read stays inside it)

    Parser(uint* shadow, uint* state, uint8_t* ram, uint ram_bytes)
        : gpu{{shadow, state - shadow}}, s_reg{{shadow, state - shadow}}, ram_bytes_ptr(ram), ram_size_mask(ram_bytes - 1u) {
        const ConstTables& t = const_tables();
        s_draw_copy = t.draw_copy;
        s_mclass = t.mclass;
    }

    // ----- nv2a_common.glsl: draw records, RAM access ----------------------
    uint ds(uint draw, uint field) const { return gpu.data[DRAW_STATE_DW + draw * DRAW_STATE_DWORDS + field]; }
    uint dext(uint draw, uint field) const { return gpu.data[DRAW_EXT_DW + draw * DRAW_EXT_DWORDS + field]; }

    uint g_ram_mask = 0u;
    uint ram_mask() const { return g_ram_mask; }
    uint ram_read32(uint addr) const {
        uint v;
        std::memcpy(&v, ram_bytes_ptr + (((addr & ram_mask()) & ~3u) & ram_size_mask), 4);
        return v;
    }
    uint ram_read16(uint addr) const {
        uint a = addr & ram_mask();
        return (ram_read32(a) >> ((a & 2u) * 8u)) & 0xFFFFu;
    }
    uint ram_read8(uint addr) const {
        uint a = addr & ram_mask();
        return (ram_read32(a) >> ((a & 3u) * 8u)) & 0xFFu;
    }
    void ram_write32(uint addr, uint v) {
        std::memcpy(ram_bytes_ptr + (((addr & ram_mask()) & ~3u) & ram_size_mask), &v, 4);
    }

    // ----- Registers in shared memory --------------------------------------
    uint pg_read(uint method) const { return s_reg[method / 4u]; }

    uint g_work = 0u;

    // ----- Cooperative copies ----------------------------------------------
    uint s_copy_draw = COPY_NONE;
    uint s_copy4_n = 0u;
    uvec4 s_copy4[MAX_COPY4];
    uint s_done = 0u;
    bool g_copies_pending = false;

    // Copies `n4` × 4 dwords of s_reg[] from s_reg index i4 * 4 to state
    // dword dst4 * 4 (a run never crosses S_CONST: both are multiples of 4).
    void copy_s_reg4(uint dst4, uint src4, uint n4) {
        if (n4 == 0u) return;
        uint* dst = gpu.data[dst4 * 4u].s;
        std::memcpy(dst, s_reg[src4 * 4u].s, size_t(n4) * 16u);
        std::memcpy(dst + gpu.data.delta, dst, size_t(n4) * 16u);
    }

    void copy4(uint dst, uint src, uint n4) {
        uint n = s_copy4_n;
        if (n >= MAX_COPY4) {   // (not reached: 7 per draw)
            g_work += n4;
            for (uint i = 0u; i < n4; i++) copy_s_reg4(dst / 4u + i, src / 4u + i, 1u);
            return;
        }
        g_work += (n4 + PARSE_LANES - 1u) / PARSE_LANES + 1u;
        s_copy4[n] = uvec4{dst / 4u, src / 4u, n4, 0u};
        s_copy4_n = n + 1u;
        g_copies_pending = true;
    }

    uint g_cls[8] = {};
    uint g_kelvin = 0u;
    uint g_dma_limit = 0u, g_stat_methods = 0u;
    uint g_vstate_count = 0u;

    uint vs_program_write_pos = 0u;
    uint vs_const_write_pos = 0u;
    bool batch_has_draws = false;
    bool batch_uses_zeta = false;
    uvec2 batch_color_range = {0u, 0u}, batch_zeta_range = {0u, 0u};
    bool vstate_regs_dirty = false, vstate_consts_dirty = false;

    uint g_la_get = 0xFFFFFFFFu, g_la_val = 0u;
    uint pb_base = 0u;
    uint pb_read(uint g) {
        uint v = g == g_la_get ? g_la_val : ram_read32(pb_base + g);
        g_la_get = g + 4u;
        g_la_val = ram_read32(pb_base + g + 4u);
        return v;
    }
    void pb_ram_written() { g_la_get = 0xFFFFFFFFu; }

    bool g_samples_known = false;
    bool g_array_mask_ok = false;
    uint g_array_mask = 0u;

    void pg_write(uint method, uint value) {
        s_reg[method / 4u] = value;
        if ((method & ~0xFFu) == NV097_SET_TEXTURE_OFFSET || method == NV097_SET_SHADER_STAGE_PROGRAM)
            g_samples_known = false;
        if (method - NV097_SET_VERTEX_DATA_ARRAY_FORMAT < 64u) g_array_mask_ok = false;
    }

    uint array_attributes() {
        if (!g_array_mask_ok) {
            uint m = 0u;
            for (uint i = 0u; i < 16u; i++)
                if (((pg_read(NV097_SET_VERTEX_DATA_ARRAY_FORMAT + i * 4u) >> 4) & 0xFu) != 0u) m |= 1u << i;
            g_array_mask = m;
            g_array_mask_ok = true;
        }
        return g_array_mask;
    }

    // ----- State shaders ---------------------------------------------------
    uint g_vsh_const_base = VS_CONST_DW;
    bool g_vsh_draw = false;

    vec4 vsh_const(uint i) const {
        if (!g_vsh_draw) {
            uint b = S_CONST + umin(i, 191u) * 4u;
            return vec4(uintBitsToFloat(s_reg[b]), uintBitsToFloat(s_reg[b + 1u]),
                        uintBitsToFloat(s_reg[b + 2u]), uintBitsToFloat(s_reg[b + 3u]));
        }
        uint b = g_vsh_const_base + umin(i, 191u) * 4u;
        return vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                    uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
    }
    void vsh_const_write(uint i, const vec4& v, uint mask) {
        if (i >= 192u || g_vsh_draw) return;
        uint b = S_CONST + i * 4u;
        if ((mask & 8u) != 0u) s_reg[b]      = floatBitsToUint(v[0]);
        if ((mask & 4u) != 0u) s_reg[b + 1u] = floatBitsToUint(v[1]);
        if ((mask & 2u) != 0u) s_reg[b + 2u] = floatBitsToUint(v[2]);
        if ((mask & 1u) != 0u) s_reg[b + 3u] = floatBitsToUint(v[3]);
        vstate_consts_dirty = true;
    }

    // ----- nv2a_vsh.glsl ---------------------------------------------------
    vec4 r_regs[13];
    vec4 o_regs[16];
    vec4 v_regs[16];
    int a0 = 0;

    static uint fld(const uint* w, uint word, uint bit, uint len) {
        return (w[word] >> bit) & ((1u << len) - 1u);
    }

    static float canon_nan(float v) { return (floatBitsToUint(v) & 0x7FFFFFFFu) > 0x7F800000u ? uintBitsToFloat(0x7FFFFFFFu) : v; }
    static vec4 canon_nan(const vec4& v) { return vec4(canon_nan(v[0]), canon_nan(v[1]), canon_nan(v[2]), canon_nan(v[3])); }

    static int order_key(float v) {
        int b = floatBitsToInt(v);
        return b < 0 ? b ^ 0x7FFFFFFF : b;
    }

    vec4 operand(uint mux, uint r, uint v, uint c, bool rel, uint neg, uint swz) const {
        vec4 x;
        if (mux == 1u)      x = r_regs[umin(r, 12u)];
        else if (mux == 2u) x = v_regs[v];
        else if (rel && std::abs(a0) > 0x10000) x = vec4(0.0f);
        else                x = vsh_const(uint(imax(int(c) + (rel ? a0 : 0), 0)));
        x = vec4(x[(swz >> 6) & 3u], x[(swz >> 4) & 3u], x[(swz >> 2) & 3u], x[swz & 3u]);
        // (sign bit only: denormals and NaN payloads survive)
        return neg != 0u ? vec4(uintBitsToFloat(floatBitsToUint(x[0]) ^ 0x80000000u),
                                uintBitsToFloat(floatBitsToUint(x[1]) ^ 0x80000000u),
                                uintBitsToFloat(floatBitsToUint(x[2]) ^ 0x80000000u),
                                uintBitsToFloat(floatBitsToUint(x[3]) ^ 0x80000000u)) : x;
    }

    static float hw_mul1(float a, float b) {
        if (a == 0.0f || b == 0.0f) return 0.0f;
        uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);
        uint ea = (ua >> 23) & 0xFFu, eb = (ub >> 23) & 0xFFu;
        if (ea == 0u || eb == 0u) return 0.0f;
        if (ea == 0xFFu || eb == 0xFFu) return canon_nan(a * b);
        uint64_t p = uint64_t((ua & 0x7FFFFFu) | 0x800000u) * uint64_t((ub & 0x7FFFFFu) | 0x800000u);   // umulExtended
        uint hi = uint(p >> 32), lo = uint(p);
        bool top = (hi & 0x8000u) != 0u;
        uint m = top ? (hi << 8) | (lo >> 24) : (hi << 9) | (lo >> 23);
        int e = int(ea + eb) - 127 + (top ? 1 : 0);
        uint sign = (ua ^ ub) & 0x80000000u;
        if (e >= 255) return uintBitsToFloat(sign | 0x7F7FFFFFu);
        if (e <= 0) return uintBitsToFloat(sign);
        return uintBitsToFloat(sign | (uint(e) << 23) | (m & 0x7FFFFFu));
    }
    static vec4 hw_mul(const vec4& a, const vec4& b) {
        return vec4(hw_mul1(a[0], b[0]), hw_mul1(a[1], b[1]), hw_mul1(a[2], b[2]), hw_mul1(a[3], b[3]));
    }
    static float hw_sum(const vec4& t) {
        uint u[4], e[4];
        for (uint i = 0u; i < 4u; i++) { u[i] = floatBitsToUint(t[i]); e[i] = (u[i] >> 23) & 0xFFu; }
        if (e[0] == 0xFFu || e[1] == 0xFFu || e[2] == 0xFFu || e[3] == 0xFFu)
            return canon_nan(t[0] + t[1] + t[2] + t[3]);
        uint emax = umax(umax(e[0], e[1]), umax(e[2], e[3]));
        if (emax == 0u) return 0.0f;
        int s = 0;
        for (uint i = 0u; i < 4u; i++) {
            uint d = emax - e[i];
            if (e[i] == 0u || d > 28u) continue;
            int m = int((((u[i] & 0x7FFFFFu) | 0x800000u) << 5) >> d);
            s += (u[i] >> 31) != 0u ? -m : m;
        }
        if (s == 0) return 0.0f;
        uint a = uint(std::abs(s));
        int msb = findMSB(a);
        if (msb > 23) a &= ~((1u << uint(msb - 23)) - 1u);
        int re = int(emax) - 155 + msb + 127;
        if (re >= 255) return uintBitsToFloat((s < 0 ? 0x80000000u : 0u) | 0x7F7FFFFFu);
        if (re <= 0) return 0.0f;
        float r = std::ldexp(float(a), int(emax) - 155);
        return s < 0 ? -r : r;
    }
    static float hw_add1(float a, float b) { return hw_sum(vec4(a, b, 0.0f, 0.0f)); }
    static vec4 hw_add(const vec4& a, const vec4& b) {
        return vec4(hw_add1(a[0], b[0]), hw_add1(a[1], b[1]), hw_add1(a[2], b[2]), hw_add1(a[3], b[3]));
    }
    static float hw_dot3(const vec4& a, const vec4& b) {   // (a.xyz, b.xyz)
        vec4 p = hw_mul(vec4(a[0], a[1], a[2], 0.0f), vec4(b[0], b[1], b[2], 0.0f));
        return hw_sum(vec4(p[0], p[1], p[2], 0.0f));
    }
    static float hw_dot4(const vec4& a, const vec4& b) { return hw_sum(hw_mul(a, b)); }

    static void write_masked(vec4& dst, const vec4& v, uint mask) {
        if ((mask & 8u) != 0u) dst[0] = v[0];
        if ((mask & 4u) != 0u) dst[1] = v[1];
        if ((mask & 2u) != 0u) dst[2] = v[2];
        if ((mask & 1u) != 0u) dst[3] = v[3];
    }

    void run_program(uint start) { if (g_prof.on) g_prof.prog_runs++;
        for (uint slot = start; slot < 136u; slot++) {
            uint b = VS_PROGRAM_DW + slot * 4u;
            const uint w[4] = {gpu.data[b], gpu.data[b + 1u], gpu.data[b + 2u], gpu.data[b + 3u]};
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
            case 5u:  m = vec4(hw_dot3(A, B)); break;                   // DP3
            case 6u: {                                                  // DPH
                vec4 p = hw_mul(vec4(A[0], A[1], A[2], 1.0f), B);
                m = vec4(hw_sum(vec4(p[0], p[1], p[2], B[3])));
                break;
            }
            case 7u:  m = vec4(hw_dot4(A, B)); break;                   // DP4
            case 8u:                                                    // DST
                m = vec4(1.0f, hw_mul(vec4(A[1]), vec4(B[1]))[1], A[2], B[3]);
                break;
            case 9u:                                                    // MIN
                for (uint c = 0u; c < 4u; c++) m[c] = order_key(B[c]) < order_key(A[c]) ? B[c] : A[c];
                break;
            case 10u:                                                   // MAX
                for (uint c = 0u; c < 4u; c++) m[c] = order_key(B[c]) > order_key(A[c]) ? B[c] : A[c];
                break;
            case 11u:                                                   // SLT
                for (uint c = 0u; c < 4u; c++) m[c] = order_key(A[c]) < order_key(B[c]) ? 1.0f : 0.0f;
                break;
            case 12u:                                                   // SGE
                for (uint c = 0u; c < 4u; c++) m[c] = order_key(A[c]) >= order_key(B[c]) ? 1.0f : 0.0f;
                break;
            case 13u:                                                   // ARL
                a0 = (floatBitsToUint(A[0]) & 0x7FFFFFFFu) >= 0x4B000000u ? 0x40000000
                   : int(std::floor(A[0] + 0.001f));
                break;
            default: break;
            }
            vec4 il = vec4(0.0f);
            switch (ilu) {
            case 1u: il = C; break;                                     // MOV
            case 2u: il = vec4(1.0f / C[0]); break;                     // RCP
            case 3u: {                                                  // RCC
                float v = 1.0f / C[0];
                float av = fclamp_glsl(std::fabs(v), uintBitsToFloat(0x1F800000u), uintBitsToFloat(0x5F800000u));
                il = vec4((floatBitsToUint(C[0]) >> 31) != 0u ? -av : av);
                if ((floatBitsToUint(C[0]) & 0x7FFFFFFFu) > 0x7F800000u) il = vec4(C[0]);
                break;
            }
            case 4u: il = vec4(1.0f / std::sqrt(std::fabs(C[0]))); break;   // RSQ (inversesqrt)
            case 5u: {                                                  // EXP
                uint cb = floatBitsToUint(C[0]), ex = (cb >> 23) & 0xFFu;
                float inf = uintBitsToFloat(0x7F800000u);
                if ((cb & 0x7FFFFFFFu) > 0x7F800000u) {
                    il = vec4(inf, C[0], uintBitsToFloat(0x7FFFFFFFu), 1.0f);
                } else if (ex == 0xFFu) {
                    il = (cb >> 31) != 0u ? vec4(0.0f, 0.0f, 0.0f, 1.0f) : vec4(inf, 0.0f, inf, 1.0f);
                } else if (ex == 0u) {
                    il = vec4(1.0f, 0.0f, 1.0f, 1.0f);
                } else {
                    int fl; float fr, ft;
                    if ((cb >> 31) == 0u) {
                        float fv = std::floor(C[0]);
                        fl = int(fmin_glsl(fv, 128.0f));
                        fr = C[0] - fv;
                        ft = fr;
                    } else {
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
                        fl = -int(umin(ip, 0x40000000u)) - (fb != 0u ? 1 : 0);
                        uint fu = 0x800000u - fb;
                        fr = float(fu) * (1.0f / 8388608.0f);
                        ft = float(fu & 0x7FFFFFu) * (1.0f / 8388608.0f);
                    }
                    float x = fl < -126 ? 0.0f : std::exp2(float(fl));
                    il = vec4(x, fr, fl < -126 ? 0.0f : x * std::exp2(ft), 1.0f);
                }
                break;
            }
            case 6u: {                                                  // LOG
                uint cb = floatBitsToUint(C[0]), a = cb & 0x7FFFFFFFu;
                float inf = uintBitsToFloat(0x7F800000u);
                if (a > 0x7F800000u) il = vec4(C[0], C[0], C[0], 1.0f);
                else if (a == 0x7F800000u) il = vec4(inf, 1.0f, inf, 1.0f);
                else if ((a >> 23) == 0u) il = vec4(-inf, 1.0f, -inf, 1.0f);
                else {
                    float e = float(int(a >> 23) - 127);
                    float m = uintBitsToFloat((a & 0x7FFFFFu) | 0x3F800000u);
                    il = vec4(e, m, e + std::log2(m), 1.0f);
                }
                break;
            }
            case 7u: {                                                  // LIT
                uint xb = floatBitsToUint(C[0]), yb = floatBitsToUint(C[1]), wb = floatBitsToUint(C[3]);
                float inf = uintBitsToFloat(0x7F800000u), cnan = uintBitsToFloat(0x7FFFFFFFu);
                float d = (xb >> 31) != 0u ? 0.0f : C[0];
                float s;
                if ((xb >> 31) != 0u || ((xb >> 23) & 0xFFu) == 0u) s = 0.0f;
                else if (((wb >> 23) & 0xFFu) == 0u) s = 1.0f;
                else if ((wb & 0x7FFFFFFFu) > 0x7F800000u || (yb & 0x7FFFFFFFu) > 0x7F800000u) s = cnan;
                else if ((yb >> 31) != 0u || ((yb >> 23) & 0xFFu) == 0u) s = (wb >> 31) != 0u ? inf : 0.0f;
                else if (yb == 0x7F800000u) s = (wb >> 31) != 0u ? 0.0f : inf;
                else {
                    float p = std::log2(C[1]) * fclamp_glsl(C[3], -128.0f, uintBitsToFloat(0x42FFFFFFu));
                    s = p >= 128.0f ? inf : (p < -126.0f ? 0.0f : std::exp2(p));
                }
                il = vec4(1.0f, d, s, 1.0f);
                break;
            }
            default: break;
            }
            if (ilu >= 2u && ilu <= 4u) il = canon_nan(il);

            uint mac_mask = fld(w, 3u, 24u, 4u), ilu_mask = fld(w, 3u, 16u, 4u);
            uint out_r = fld(w, 3u, 20u, 4u);
            bool mac_writes = mac != 0u && mac != 13u;
            if (mac_writes && mac_mask != 0u && out_r <= 12u) {
                write_masked(r_regs[out_r], m, mac_mask);
                if (out_r == 12u) o_regs[0] = r_regs[12];
            }
            if (ilu != 0u && ilu_mask != 0u) {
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
                        o_regs[5][0] = val[0];
                    } else {
                        write_masked(o_regs[addr & 0xFu], val, o_mask);
                    }
                    if ((addr & 0xFu) == 0u) r_regs[12] = o_regs[0];
                } else {
                    vsh_const_write(uint(imax(int(addr) + (rel ? a0 : 0), 0)), val, o_mask);
                }
            }
            if (fld(w, 3u, 0u, 1u) != 0u) break;   // final
        }
    }

    // ----- Vertex fetch for carry_resolve() --------------------------------
    uint g_vstate_regs = VSTATE_DW;
    vec4 current_attribute(uint i) const {
        uint b = g_vstate_regs + VSTATE_CUR_ATTR + i * 4u;
        return vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                    uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
    }

    // ----- nv2a_fetch.glsl -------------------------------------------------
    static uint attr_bytes(uint fmt) {
        uint type = fmt & 0xFu, comps = (fmt >> 4) & 0xFu;
        if (type == 0u || type == 4u || type == 6u) return 4u;
        if (type == 1u || type == 5u) return comps * 2u;
        return comps * 4u;
    }

    bool g_from_scratch = false;
    uint src_read32_aligned(uint addr) const {
        return g_from_scratch ? gpu.data[SCRATCH_DW + ((addr >> 2) & (MAX_SCRATCH - 1u))] : ram_read32(addr);
    }
    uint src_read32(uint addr) const {
        uint sh = (addr & 3u) * 8u;
        uint lo = src_read32_aligned(addr & ~3u);
        return sh == 0u ? lo : (lo >> sh) | (src_read32_aligned((addr & ~3u) + 4u) << (32u - sh));
    }
    uint src_read16(uint addr) const {
        return src_read32(addr) & 0xFFFFu;
    }

    vec4 decode_attribute(uint fmt, uint addr) const {
        uint type = fmt & 0xFu, comps = (fmt >> 4) & 0xFu;
        vec4 r = vec4(0.0f, 0.0f, 0.0f, 1.0f);
        if (type == 2u) {
            for (uint c = 0u; c < umin(comps, 4u); c++)
                r[c] = uintBitsToFloat(src_read32(addr + c * 4u));
        } else if (type == 0u || type == 4u) {
            uint d = src_read32(addr);
            vec4 b = vec4(float(d & 0xFFu) / 255.0f, float((d >> 8) & 0xFFu) / 255.0f,
                          float((d >> 16) & 0xFFu) / 255.0f, float(d >> 24) / 255.0f);
            r = type == 0u ? vec4(b[2], b[1], b[0], b[3]) : b;   // D3DCOLOR is BGRA in memory
            for (uint c = comps; c < 4u; c++) r[c] = c == 3u ? 1.0f : 0.0f;
        } else if (type == 1u || type == 5u) {
            for (uint c = 0u; c < umin(comps, 4u); c++) {
                int v = int32_t(src_read16(addr + c * 2u) << 16) >> 16;
                r[c] = type == 1u ? fmax_glsl(float(v) / 32767.0f, -1.0f) : float(v);
            }
        } else if (type == 6u) {
            uint d = src_read32(addr);
            r[0] = float(int32_t(d << 21) >> 21) / 1023.0f;
            r[1] = float(int32_t(d << 10) >> 21) / 1023.0f;
            r[2] = float(int32_t(d) >> 22) / 511.0f;
        }
        return r;
    }

    vec4 fetch_attribute(uint draw, uint i, uint vertex, uint kind, uint inline_addr) {
        uint fmt = ds(draw, DS_ATTR_FORMAT + i);
        if (((fmt >> 4) & 0xFu) == 0u) return current_attribute(i);
        if (kind == 2u) {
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

    void fetch_vertex(uint draw, uint s) {
        uint kind = ds(draw, DS_DRAW_KIND);
        uint first = ds(draw, DS_FIRST);
        uint vertex = s;
        if (kind == 0u) {
            vertex = first + s;
        } else if (kind == 1u) {
            vertex = gpu.data[SCRATCH_DW + first + s];
        }
        if (kind == 3u) {
            uint held = ds(draw, DS_IMM_ATTR_MASK);
            for (uint i = 0u; i < 16u; i++) {
                uint b = IMMEDIATE_DW + (first + s) * 64u + i * 4u;
                v_regs[i] = (held & (1u << i)) == 0u ? current_attribute(i)
                          : vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                                 uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
            }
        } else {
            for (uint i = 0u; i < 16u; i++)
                v_regs[i] = fetch_attribute(draw, i, vertex, kind, first);
        }
    }

    // ----- pushbuf_parse.comp.glsl, continued ------------------------------
    void launch_transform_program(uint start) { Zone zone_(PC_CARRY);
        g_work += 4096u;
        for (uint i = 0u; i < 16u; i++) v_regs[i] = vec4(0.0f);
        for (uint c = 0u; c < 4u; c++)
            v_regs[0][c] = uintBitsToFloat(pg_read(NV097_SET_TRANSFORM_DATA + c * 4u));
        for (uint i = 0u; i < 13u; i++) r_regs[i] = vec4(0.0f);
        for (uint i = 0u; i < 16u; i++) o_regs[i] = vec4(0.0f, 0.0f, 0.0f, 1.0f);
        a0 = 0;
        run_program(umin(start, 135u));
    }

    void mark_dirty(uint start, uint size) {
        uint n = gpu.data[CTL_DIRTY_COUNT];
        if (n > 0u && n <= MAX_DIRTY &&
            gpu.data[CTL_DIRTY + (n - 1u) * 2u] == start &&
            gpu.data[CTL_DIRTY + (n - 1u) * 2u + 1u] == size)
            return;
        if (n < MAX_DIRTY) {
            gpu.data[CTL_DIRTY + n * 2u] = start;
            gpu.data[CTL_DIRTY + n * 2u + 1u] = size;
        }
        gpu.data[CTL_DIRTY_COUNT] = n + 1u;
    }

    // ----- Instance memory (RAMHT, DMA objects) ----------------------------
    uint pramin_read(uint off) const {
        uint base = gpu.data[CTL_PRAMIN_BASE];
        if ((base & 1u) != 0u) return ram_read32((base & ~1u) - (off & ~63u) - 64u + (off & 60u));
        return ram_read32(base + off);
    }

    uint ramht_lookup(uint handle) {
        uint reg  = gpu.data[CTL_RAMHT];
        uint base = (reg & 0x1F0u) << 8;
        uint size = 0x1000u << ((reg >> 16) & 3u);
        for (uint e = base; e < base + size; e += 8u) {
            g_work++;
            if (pramin_read(e) != handle) continue;
            uint ctx = pramin_read(e + 4u);
            if ((ctx & 0x80000000u) != 0u) return (ctx & 0xFFFFu) << 4;
        }
        return 0xFFFFFFFFu;
    }

    uint dma_object_base(uint inst) const {
        uint flags = pramin_read(inst);
        uint frame = pramin_read(inst + 8u);
        return ((frame & 0xFFFFF000u) | ((flags >> 20) & 0xFFFu)) & ram_mask();
    }

    uint dma_handle_base(uint handle) {
        uint inst = ramht_lookup(handle);
        return dma_object_base(inst != 0xFFFFFFFFu ? inst : (handle & 0xFFFFu) << 4);
    }

    uint color_surface_addr() {
        return (dma_handle_base(pg_read(NV097_SET_CONTEXT_DMA_COLOR)) +
                pg_read(NV097_SET_SURFACE_COLOR_OFFSET)) & ram_mask();
    }
    uint zeta_surface_addr() {
        return (dma_handle_base(pg_read(NV097_SET_CONTEXT_DMA_ZETA)) +
                pg_read(NV097_SET_SURFACE_ZETA_OFFSET)) & ram_mask();
    }

    uvec4 surface_rect(uint format) const {
        uint clip_h = pg_read(NV097_SET_SURFACE_CLIP_HORIZONTAL);
        uint clip_v = pg_read(NV097_SET_SURFACE_CLIP_VERTICAL);
        uvec2 aa = aa_factor(format);
        uvec4 r = {(clip_h & 0xFFFFu) * aa.x, (clip_v & 0xFFFFu) * aa.y,
                   umin(((clip_h & 0xFFFFu) + (clip_h >> 16)) * aa.x, 4096u),
                   umin(((clip_v & 0xFFFFu) + (clip_v >> 16)) * aa.y, 4096u)};
        if (((format >> 8) & 0xFu) == 2u) {
            r.z = umin(r.z, 1u << umin((format >> 16) & 0xFu, 12u));
            r.w = umin(r.w, 1u << umin((format >> 24) & 0xFu, 12u));
            r.x = umin(r.x, r.z);
            r.y = umin(r.y, r.w);
        }
        return r;
    }

    static uint surface_bytes(uint format, const uvec4& r, uint pitch, uint bpp) {
        if (((format >> 8) & 0xFu) == 2u) return r.z * r.w * bpp;
        return r.w == 0u ? 0u : (r.w - 1u) * pitch + r.z * bpp;
    }

    // ----- Draws -----------------------------------------------------------
    uint list_vertex_count(uint prim, uint n) const {
        uint fill = prim >= 5u ? pg_read(0x038Cu) : 0x1B02u;
        return list_vertex_count_fill(prim, n, fill);
    }

    uint snapshot_vstate() {
        uint n = g_vstate_count;
        uint nr = n & 0xFFFFu, nc = n >> 16;
        if (nr >= MAX_VSTATE) { vstate_regs_dirty = false; gpu.data[CTL_ERROR] += 1u; }
        if (nc >= MAX_VSTATE) { vstate_consts_dirty = false; gpu.data[CTL_ERROR] += 1u; }
        if (vstate_regs_dirty || nr == 0u) {
            uint dst = VSTATE_DW + nr * VSTATE_REG_DWORDS;
            copy4(dst, 0x0280u / 4u, 544u / 4u);
            copy4(dst + 544u, 0x1000u / 4u, 256u / 4u);
            copy4(dst + VSTATE_CUR_ATTR, S_ATTR, 64u / 4u);
            for (uint t = 0u; t < 4u; t++)
                gpu.data[dst + VSTATE_EXTRA + t] = pg_read(0x1B24u + t * 64u);
            gpu.data[dst + VSTATE_EXTRA + 4u] = pg_read(0x1D78u);
            gpu.data[dst + VSTATE_EXTRA + 5u] = pg_read(0x1D7Cu);
            copy4(dst + 872u, 0x0C00u / 4u, 128u / 4u);
            copy4(dst + 1000u, 0x17A0u / 4u, 8u / 4u);
            copy4(dst + 1008u, 0x1E20u / 4u, 8u / 4u);
            nr++;
            vstate_regs_dirty = false;
        }
        if (vstate_consts_dirty || nc == 0u) {
            uint dst = VSTATE_CONST_DW + nc * VSTATE_CONST_DWORDS;
            copy4(dst, S_CONST, VSTATE_CONST_DWORDS / 4u);
            nc++;
            vstate_consts_dirty = false;
        }
        g_vstate_count = nr | (nc << 16);
        gpu.data[CTL_VSTATE_COUNT] = g_vstate_count;
        return (nr - 1u) | ((nc - 1u) << 16);
    }

    // ----- Vertex output carryover -----------------------------------------
    bool g_end_upload = false;

    uint carry_written(uint start) {
        if (gpu.data[CTL_CARRY_PROG] == start) return gpu.data[CTL_CARRY_PROG + 1u];
        uint mask = 0u;
        for (uint slot = start; slot < 136u; slot++) {
            uint b = VS_PROGRAM_DW + slot * 4u;
            uint w3 = gpu.data[b + 3u];
            g_work++;
            if (((w3 >> 12) & 0xFu) != 0u && ((w3 >> 11) & 1u) != 0u) mask |= 1u << ((w3 >> 3) & 0xFu);
            if ((w3 & 1u) != 0u) break;
        }
        gpu.data[CTL_CARRY_PROG] = start;
        gpu.data[CTL_CARRY_PROG + 1u] = mask;
        return mask;
    }

    bool carry_program() const { return (pg_read(NV097_SET_TRANSFORM_EXECUTION_MODE) & 3u) == 2u; }

    uint carry_reads() {
        if (!carry_program() || pg_read(NV097_SET_FOG_ENABLE_P) == 0u) return 0u;
        return CARRY_OUTPUTS & ~carry_written(umin(pg_read(NV097_SET_TRANSFORM_PROGRAM_START), 135u));
    }

    bool g_carry_pending = false;
    bool carry_pending() const { return g_carry_pending; }

    void carry_begin_dispatch() {
        uint f = gpu.data[CTL_CARRY_FLAGS];
        if ((f & CARRY_INIT) == 0u) {
            for (uint i = 0u; i < 2u * 6u * 16u; i++)
                for (uint c = 0u; c < 4u; c++)
                    gpu.data[CTL_CARRY_VALUES + i * 4u + c] = floatBitsToUint(c == 3u ? 1.0f : 0.0f);
            gpu.data[CTL_CARRY_SLOT] = 0u;
            gpu.data[CTL_CARRY_PARITY] = 0u;
            gpu.data[CTL_CARRY_PROG] = CARRY_NONE;
            f = CARRY_INIT;
        }
        if ((f & CARRY_FLIP) != 0u) gpu.data[CTL_CARRY_PARITY] ^= 1u;
        if ((f & CARRY_IDLE) != 0u) gpu.data[CTL_CARRY_SLOT] = 0u;
        gpu.data[CTL_CARRY_FLAGS] = f & ~(CARRY_FLIP | CARRY_IDLE);
        for (uint k = 0u; k < 6u; k++) gpu.data[CTL_CARRY_OWNER + k] = CARRY_NONE;
    }

    void carry_note_draw(uint draw_idx, uint stream_count) {
        bool program = carry_program();
        uint unwritten = program ? CARRY_OUTPUTS & ~carry_written(umin(pg_read(NV097_SET_TRANSFORM_PROGRAM_START), 135u)) : 0u;
        if (carry_reads() != 0u) gpu.data[CTL_CARRY_FLAGS] |= CARRY_READ;
        uint base = gpu.data[CTL_CARRY_SLOT];
        gpu.data[DRAW_CARRY_DW + draw_idx] = base | (gpu.data[CTL_CARRY_PARITY] << 3) | (unwritten << 16);
        uint n = stream_count;
        uint gen = pg_read(NV097_SET_FOG_GEN_MODE_P);
        if (program ? unwritten == 0u : gen == 0u || gen > 3u)
            for (uint i = n > 6u ? n - 6u : 0u; i < n; i++) {
                gpu.data[CTL_CARRY_OWNER + (base + i) % 6u] = draw_idx | (umin(i, 0x3FFFFFu) << 10);
                g_carry_pending = true;
            }
        gpu.data[CTL_CARRY_SLOT] = (base + n) % 6u;
    }

    void carry_resolve_vertex(uint draw, uint s, uint dst) {
        uint v = dext(draw, EXT_VSTATE);
        g_vstate_regs = VSTATE_DW + (v & 0xFFFFu) * VSTATE_REG_DWORDS;
        fetch_vertex(draw, s);
        for (uint i = 0u; i < 13u; i++) r_regs[i] = vec4(0.0f);
        for (uint o = 0u; o < 16u; o++) {
            uint b = dst + o * 4u;
            o_regs[o] = vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                             uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
        }
        a0 = 0;
        if ((dext(draw, EXT_TRANSFORM_MODE) & 3u) == 2u) {
            g_vsh_const_base = VSTATE_CONST_DW + (v >> 16) * VSTATE_CONST_DWORDS;
            g_vsh_draw = true;
            g_work += 1024u;
            run_program(umin(dext(draw, EXT_PROGRAM_START), 135u));
            g_vsh_draw = false;
            g_vsh_const_base = VS_CONST_DW;
        } else {
            uint gen = gpu.data[g_vstate_regs + vstate_index(NV097_SET_FOG_GEN_MODE_P)];
            o_regs[5][0] = gen == 0u ? fclamp_glsl(v_regs[4][3], 0.0f, 1.0f) : v_regs[5][0];
        }
        for (uint o = 0u; o < 16u; o++) {
            if ((CARRY_OUTPUTS & (1u << o)) == 0u) continue;
            for (uint c = 0u; c < 4u; c++) gpu.data[dst + o * 4u + c] = floatBitsToUint(o_regs[o][c]);
        }
    }

    void carry_resolve() { Zone zone_(PC_CARRY); if (g_prof.on) g_prof.carry_resolves++;
        if (!carry_pending()) return;
        if ((gpu.data[CTL_CARRY_FLAGS] & CARRY_READ) == 0u && !g_end_upload) return;
        uint p = gpu.data[CTL_CARRY_PARITY];
        for (uint k = 0u; k < 6u; k++) {
            uint src = CTL_CARRY_VALUES + (p * 6u + k) * 64u;
            uint dst = CTL_CARRY_VALUES + ((p ^ 1u) * 6u + k) * 64u;
            for (uint i = 0u; i < 64u; i++) gpu.data[dst + i] = gpu.data[src + i];
            uint own = gpu.data[CTL_CARRY_OWNER + k];
            if (own != CARRY_NONE) carry_resolve_vertex(own & 0x3FFu, own >> 10, dst);
        }
        gpu.data[CTL_CARRY_FLAGS] |= CARRY_FLIP;
    }

    // ----- Attribute carryover ---------------------------------------------
    void attr_carry_resolve(uint mask) { Zone zone_(PC_ATTR);
        uint pending = gpu.data[CTL_ATTR_CARRY_MASK];
        mask &= pending;
        if (mask == 0u) return;
        gpu.data[CTL_ATTR_CARRY_MASK] = pending & ~mask;
        vstate_regs_dirty = true;
        for (uint i = 0u; i < 16u; i++) {
            if ((mask & (1u << i)) == 0u) continue;
            uint src = gpu.data[CTL_ATTR_CARRY + i];
            uint draw = src & 0x3FFu, s = src >> 10;
            uint kind = ds(draw, DS_DRAW_KIND), first = ds(draw, DS_FIRST);
            uint vertex = kind == 0u ? first + s : kind == 1u ? gpu.data[SCRATCH_DW + first + s] : s;
            g_work += 16u;
            vec4 v = fetch_attribute(draw, i, vertex, kind, first);
            for (uint c = 0u; c < 4u; c++) s_reg[S_ATTR + i * 4u + c] = floatBitsToUint(v[c]);
        }
    }

    void attr_carry_begin() {
        attr_carry_resolve(~array_attributes() & 0xFFFFu);
    }

    void attr_carry_note_draw(uint draw_idx, uint kind, uint stream_count) {
        if (kind > 2u || stream_count == 0u) return;
        uint arrays = array_attributes();
        uint src = draw_idx | (umin(stream_count - 1u, 0x3FFFFFu) << 10);
        for (uint m = arrays; m != 0u; m &= m - 1u) gpu.data[CTL_ATTR_CARRY + uint(findLSB(m))] = src;
        gpu.data[CTL_ATTR_CARRY_MASK] |= arrays;
    }

    // ----- 2D objects ------------------------------------------------------
    uint s2d(uint f) const { return gpu.data[CTL_2D + f]; }
    void s2d_set(uint f, uint v) { gpu.data[CTL_2D + f] = v; }

    bool object_is(uint handle, uint cls) {
        uint inst = ramht_lookup(handle);
        return inst != 0xFFFFFFFFu && (pramin_read(inst) & 0xFFu) == cls;
    }

    uint ram_read_px(uint addr, uint bpp) const {
        return bpp == 4u ? ram_read32(addr) : bpp == 2u ? ram_read16(addr) : ram_read8(addr);
    }
    // (the shader's two atomics on disjoint bits of the dword: with one
    // lane, a read-modify-write)
    void ram_write_px(uint addr, uint v, uint bpp) {
        if (bpp == 4u) { ram_write32(addr, v); return; }
        uint a = addr & ram_mask(), sh = (a & 3u) * 8u;
        uint m = (bpp == 2u ? 0xFFFFu : 0xFFu) << sh;
        uint w = ram_read32(a);
        w &= ~m;
        w |= (v << sh) & m;
        ram_write32(a, w);
    }

    uint s_op2d = OP2D_NONE;
    uvec4 s_op2d_a = {0u, 0u, 0u, 0u}, s_op2d_b = {0u, 0u, 0u, 0u}, s_op2d_c = {0u, 0u, 0u, 0u};
    uint s_op2d_limit = 0u;

    uint blit_pixel(uint s, uint daddr, uint op, uint fmt, uint bpp, uint beta) const {
        uint v = s;
        if (op == 2u && bpp == 4u) {
            uint d = ram_read32(daddr);
            v = d & 0xFF000000u;
            for (uint c = 0u; c < 24u; c += 8u) {
                uint sc = (s >> c) & 0xFFu, dc = (d >> c) & 0xFFu;
                v |= ((sc * beta + dc * (255u - beta) + 127u) / 255u) << c;
            }
        }
        if (fmt == 6u) v &= 0x00FFFFFFu;
        if (fmt == 7u) v |= 0xFF000000u;
        return v;
    }

    void two_d_run(uint lane) { Zone zone_(PC_2D);
        uint kind = s_op2d;
        if (kind == OP2D_NONE) return;
        uvec4 a = s_op2d_a, b = s_op2d_b, c = s_op2d_c;
        uint w = b.x, h = b.y, bpp = b.z, op = b.w & 0xFFu, fmt = b.w >> 8;
        uint n = w * h + c.z;
        bool serial = c.y != 0u;
        if (serial && lane != 0u) return;
        bool back = serial && a.y > a.x;
        uint step = serial ? 1u : PARSE_LANES;
        for (uint k = serial ? 0u : lane; k < n; k += step) {
            uint i = back ? n - 1u - k : k;
            uint x = i % w, y = i / w;
            uint sa = a.x + y * a.z + x * bpp, da = a.y + y * a.w + x * bpp;
            if (da + bpp - 1u > s_op2d_limit) continue;
            uint s = ram_read_px(sa, bpp);
            ram_write_px(da, kind == OP2D_BLIT ? blit_pixel(s, da, op, fmt, bpp, c.x) : s, bpp);
        }
    }

    void queue_op2d(uint kind, uint src, uint dst, uint sp, uint dp, uint w, uint h, uint tail, uint bpp,
                    uint opfmt, uint beta) {
        if (w == 0u || (h == 0u && tail == 0u)) return;
        uint rows = h + (tail != 0u ? 1u : 0u);
        uint slo = src, shi = src + (rows - 1u) * sp + w * bpp;
        uint dlo = dst, dhi = dst + (rows - 1u) * dp + w * bpp;
        s_op2d = kind;
        s_op2d_a = uvec4{src, dst, sp, dp};
        s_op2d_b = uvec4{w, h, bpp, opfmt};
        s_op2d_c = uvec4{beta, (slo < dhi && dlo < shi) ? 1u : 0u, tail, 0u};
        g_work += (w * h + tail + PARSE_LANES - 1u) / PARSE_LANES + 1u;
        g_copies_pending = true;
        mark_dirty(dlo & ram_mask(), dhi - dlo);
    }

    void image_blit(uint size) {
        uint fmt = s2d(S2D_FORMAT), bpp = s2d_bpp(fmt);
        uint pitch = s2d(S2D_PITCH), sp = pitch & 0xFFFFu, dp = pitch >> 16;
        uint pin = s2d(BLT_IN), pout = s2d(BLT_OUT);
        int sx = int(pin & 0xFFFFu), sy = int(pin >> 16);
        int dx0 = int(pout & 0xFFFFu), dy0 = int(pout >> 16);
        int dx1 = dx0 + int(size & 0xFFFFu), dy1 = dy0 + int(size >> 16);
        if (object_is(s2d(BLT_CLIP), 0x19u)) {
            uint cp = s2d(CLIP_POINT), cs = s2d(CLIP_SIZE);
            int cx = int(cp & 0xFFFFu), cy = int(cp >> 16);
            int nx0 = imax(dx0, cx), ny0 = imax(dy0, cy);
            sx += nx0 - dx0; sy += ny0 - dy0;
            dx0 = nx0; dy0 = ny0;
            dx1 = imin(dx1, cx + int(cs & 0xFFFFu));
            dy1 = imin(dy1, cy + int(cs >> 16));
        }
        if (dx1 <= dx0 || dy1 <= dy0) return;
        uint op = s2d(BLT_OP);
        if (op != 3u && op != 2u) { gpu.data[CTL_ERROR] += 1u; return; }   // (only SRCCOPY / BLEND_AND)
        uint beta = s2d(BETA1);
        beta = (beta & 0x80000000u) != 0u ? 0u : (beta >> 23) & 0xFFu;
        uint src = (dma_handle_base(s2d(S2D_SRC_DMA)) + s2d(S2D_OFF_SRC)) + uint(sy) * sp + uint(sx) * bpp;
        uint dst = ((dma_handle_base(s2d(S2D_DST_DMA)) + s2d(S2D_OFF_DST)) + uint(dy0) * dp + uint(dx0) * bpp) & ram_mask();
        uint w = uint(dx1 - dx0), h = uint(dy1 - dy0), tail = 0u;
        uint len = (h - 1u) * dp + w * bpp;
        s_op2d_limit = 0xFFFFFFFFu;
        for (uint t = 0u; t < 8u; t++) {
            uint tb = gpu.data[CTL_PFB_TILES + t * 2u], tl = gpu.data[CTL_PFB_TILES + t * 2u + 1u];
            if ((tb & 1u) != 0u && dst >= (tb & ~0x3FFFu) && dst <= tl && dst + len > tl + 1u) { s_op2d_limit = tl; break; }
        }
        queue_op2d(OP2D_BLIT, src & ram_mask(), dst, sp, dp, w, h, tail, bpp, op | (fmt << 8), beta);
    }

    void m2m_copy(uint subch) {
        if (s2d(M2M_FORMAT) != 0x101u) { gpu.data[CTL_ERROR] += 1u; }
        else {
            uint src = (dma_handle_base(s2d(M2M_IN_DMA)) + s2d(M2M_OFF_IN)) & ram_mask();
            uint dst = (dma_handle_base(s2d(M2M_OUT_DMA)) + s2d(M2M_OFF_OUT)) & ram_mask();
            uint len = s2d(M2M_LEN), count = s2d(M2M_COUNT);
            uint sp = s2d(M2M_PITCH_IN), dp = s2d(M2M_PITCH_OUT);
            bool words = ((src | dst | sp | dp | len) & 3u) == 0u;
            s_op2d_limit = 0xFFFFFFFFu;
            queue_op2d(OP2D_COPY, src, dst, sp, dp, words ? len / 4u : len, count, 0u, words ? 4u : 1u, 0u, 0u);
        }
        uint handle = gpu.data[CTL_NOTIFIER + subch];
        if (handle != 0u) {
            uint entry = (dma_handle_base(handle) + 16u) & ram_mask();
            ram_write32(entry + 12u, 0u);   // status 0 = completed
            mark_dirty(entry + 12u, 4u);
            pb_ram_written();
        }
    }

    uint line_color_argb() const {
        uint c = s2d(LIN_COLOR), f = s2d(LIN_FORMAT);
        if (f == 1u) return 0xFF000000u | (expand5((c >> 11) & 31u) << 16) | (expand6((c >> 5) & 63u) << 8) | expand5(c & 31u);
        if (f == 2u) return 0xFF000000u | (expand5((c >> 10) & 31u) << 16) | (expand5((c >> 5) & 31u) << 8) | expand5(c & 31u);
        return 0xFF000000u | (c & 0x00FFFFFFu);
    }
    static uint pack_s2d(uint argb, uint fmt) {
        if (fmt == 4u) return ((argb >> 8) & 0xF800u) | ((argb >> 5) & 0x07E0u) | ((argb >> 3) & 0x001Fu);
        if (fmt == 2u || fmt == 3u) return (fmt == 3u ? 0x8000u : 0u) | ((argb >> 9) & 0x7C00u) | ((argb >> 6) & 0x03E0u) | ((argb >> 3) & 0x001Fu);
        if (fmt == 1u) return argb & 0xFFu;
        if (fmt == 6u) return argb & 0x00FFFFFFu;
        return argb;
    }

    // (int arithmetic that can overflow wraps, as in GLSL: *_w helpers)
    void solid_line(int x0, int y0, int x1, int y1) {
        int dx = isub_w(x1, x0), dy = isub_w(y1, y0);
        int adx = iabs_w(dx), ady = iabs_w(dy), n = imax(adx, ady);
        if (n == 0) return;
        uint fmt = s2d(S2D_FORMAT), bpp = s2d_bpp(fmt), dp = s2d(S2D_PITCH) >> 16;
        uint base = dma_handle_base(s2d(S2D_DST_DMA)) + s2d(S2D_OFF_DST);
        uint v = pack_s2d(line_color_argb(), fmt);
        bool clip = object_is(s2d(LIN_CLIP), 0x19u);
        uint cp = s2d(CLIP_POINT), cs = s2d(CLIP_SIZE);
        int cx0 = int(cp & 0xFFFFu), cy0 = int(cp >> 16);
        int cx1 = cx0 + int(cs & 0xFFFFu), cy1 = cy0 + int(cs >> 16);
        bool xmajor = adx >= ady;
        int sx = dx < 0 ? -1 : 1, sy = dy < 0 ? -1 : 1;
        uint lo = 0xFFFFFFFFu, hi = 0u;
        g_work += uint(n);
        for (int k = 0; k < n; k++) {
            int num = iadd_w(imul_w(imul_w(2, k), xmajor ? ady : adx), n), den = imul_w(2, n);
            int m = num / den;   // (den = 2n: even, nonzero)
            int x = xmajor ? iadd_w(x0, imul_w(sx, k)) : iadd_w(x0, imul_w(sx, m));
            int y = xmajor ? iadd_w(y0, imul_w(sy, m)) : iadd_w(y0, imul_w(sy, k));
            if (x < 0 || y < 0) continue;
            if (clip && (x < cx0 || x >= cx1 || y < cy0 || y >= cy1)) continue;
            uint a = (base + uint(y) * dp + uint(x) * bpp) & ram_mask();
            ram_write_px(a, v, bpp);
            lo = umin(lo, a); hi = umax(hi, a + bpp);
        }
        if (hi > lo) mark_dirty(lo, hi - lo);
        pb_ram_written();
    }

    void two_d_method(uint subch, uint cls, uint method, uint d) { Zone zone_(PC_2D);
        if (cls == 0x42u || cls == 0x62u) {
            if (method == 0x0184u) s2d_set(S2D_SRC_DMA, d);
            else if (method == 0x0188u) s2d_set(S2D_DST_DMA, d);
            else if (method == 0x0300u) s2d_set(S2D_FORMAT, d & 0xFFu);
            else if (method == 0x0304u) s2d_set(S2D_PITCH, d);
            else if (method == 0x0308u) s2d_set(S2D_OFF_SRC, d);
            else if (method == 0x030Cu) s2d_set(S2D_OFF_DST, d);
        } else if (cls == 0x9Fu) {
            if (method == 0x0188u) s2d_set(BLT_CLIP, d);
            else if (method == 0x0194u) s2d_set(BLT_BETA, d);
            else if (method == 0x02FCu) s2d_set(BLT_OP, d);
            else if (method == 0x0300u) s2d_set(BLT_IN, d);
            else if (method == 0x0304u) s2d_set(BLT_OUT, d);
            else if (method == 0x0308u) image_blit(d);
        } else if (cls == 0x19u) {
            if (method == 0x0300u) s2d_set(CLIP_POINT, d);
            else if (method == 0x0304u) s2d_set(CLIP_SIZE, d);
        } else if (cls == 0x12u) {
            if (method == 0x0300u) s2d_set(BETA1, d);
        } else if (cls == 0x72u) {
            if (method == 0x0300u) s2d_set(BETA4, d);
        } else if (cls == 0x5Cu) {
            if (method == 0x0184u) s2d_set(LIN_CLIP, d);
            else if (method == 0x02FCu) s2d_set(LIN_OP, d);
            else if (method == 0x0300u) s2d_set(LIN_FORMAT, d);
            else if (method == 0x0304u) s2d_set(LIN_COLOR, d);
            else if (method >= 0x0400u && method < 0x0480u) {        // LIN[16]: start, end (16-bit x, y)
                if ((method & 4u) == 0u) s2d_set(LIN_START, d);
                else {
                    uint s = s2d(LIN_START);
                    solid_line(int32_t(s << 16) >> 16, int32_t(s) >> 16, int32_t(d << 16) >> 16, int32_t(d) >> 16);
                }
            } else if (method >= 0x0480u && method < 0x0500u) {      // LIN32[16]: x0, y0, x1, y1
                uint f = (method >> 2) & 3u;
                if (f == 0u) s2d_set(LIN32_X0, d);
                else if (f == 1u) s2d_set(LIN32_Y0, d);
                else if (f == 2u) s2d_set(LIN32_X1, d);
                else solid_line(int(s2d(LIN32_X0)), int(s2d(LIN32_Y0)), int(s2d(LIN32_X1)), int(d));
            }
        } else if (cls == 0x39u) {
            if (method == 0x0184u) s2d_set(M2M_IN_DMA, d);
            else if (method == 0x0188u) s2d_set(M2M_OUT_DMA, d);
            else if (method == 0x030Cu) s2d_set(M2M_OFF_IN, d);
            else if (method == 0x0310u) s2d_set(M2M_OFF_OUT, d);
            else if (method == 0x0314u) s2d_set(M2M_PITCH_IN, d);
            else if (method == 0x0318u) s2d_set(M2M_PITCH_OUT, d);
            else if (method == 0x031Cu) s2d_set(M2M_LEN, d);
            else if (method == 0x0320u) s2d_set(M2M_COUNT, d);
            else if (method == 0x0324u) s2d_set(M2M_FORMAT, d);
            else if (method == 0x0328u) m2m_copy(subch);
        }
    }

    // ----- Draw state copy -------------------------------------------------
    const uint* s_draw_copy = nullptr;   // (ConstTables::draw_copy)
    void draw_copy_init(uint /*lane*/) {
        // (the table is built once, see ConstTables; the loop's iterations count)
        g_work += (DRAW_COPY_N + DRAW_COPY_TAIL + PARSE_LANES - 1u) / PARSE_LANES;
    }

    void cooperative_copies(uint lane) { Zone zone_(PC_SNAPSHOT);
        uint dr = s_copy_draw;
        if (dr != COPY_NONE) {
            uint draw = dr & ~COPY_IMM;
            uint s = DRAW_STATE_DW + draw * DRAW_STATE_DWORDS, e = DRAW_EXT_DW + draw * DRAW_EXT_DWORDS;
            for (uint f = lane; f < DRAW_COPY_N + DRAW_COPY_TAIL; f += PARSE_LANES) {
                uint c = s_draw_copy[f], to = c & 0xFFFFu;
                if (to == DS_IMM_ATTR_MASK && (dr & COPY_IMM) != 0u) continue;
                uint dst = (to & DRAW_COPY_EXT) != 0u ? e + (to & ~DRAW_COPY_EXT) : s + to;
                gpu.data[dst] = s_reg[c >> 16];
            }
        }
        uint n = s_copy4_n;
        for (uint k = 0u; k < n; k++) {
            uvec4 q = s_copy4[k];
            copy_s_reg4(q.x, q.y, q.z);   // (one lane: all of i = 0 .. q.z - 1)
        }
        two_d_run(lane);
    }

    void emit_draw(uint kind, uint first, uint stream_count) { Zone zone_(PC_SNAPSHOT); if (g_prof.on) g_prof.draws++;
        uint prim = pg_read(NV097_SET_BEGIN_END);
        uint list_count = list_vertex_count(prim, stream_count);
        if (list_count == 0u) return;
        uint draw_idx = gpu.data[CTL_DRAW_COUNT];
        if (draw_idx >= MAX_DRAWS) { gpu.data[CTL_ERROR] += 1u; return; }
        g_work += 128u;
        gpu.data[CTL_DRAW_COUNT] = draw_idx + 1u;
        gpu.data[CTL_STAT_DRAWS] += 1u;
        if (!batch_has_draws) {
            g_samples_known = false;
            uint fmt = pg_read(NV097_SET_SURFACE_FORMAT);
            uvec4 r = surface_rect(fmt);
            uint pitch = pg_read(NV097_SET_SURFACE_PITCH);
            uint c = color_surface_addr(), z = zeta_surface_addr();
            batch_color_range = uvec2{c, c + surface_bytes(fmt, r, pitch & 0xFFFFu, 4u)};
            batch_zeta_range = uvec2{z, z + surface_bytes(fmt, r, pitch >> 16, 4u)};
        }
        batch_has_draws = true;

        uint cmd = DRAW_CMD_DW + draw_idx * 4u;
        gpu.data[cmd + 0u] = list_count;
        gpu.data[cmd + 1u] = 1u;
        gpu.data[cmd + 2u] = 0u;
        gpu.data[cmd + 3u] = draw_idx;

        uint s = DRAW_STATE_DW + draw_idx * DRAW_STATE_DWORDS;
        uint e = DRAW_EXT_DW + draw_idx * DRAW_EXT_DWORDS;
        gpu.data[e + EXT_VSTATE] = snapshot_vstate();
        gpu.data[s + DS_STREAM_COUNT] = stream_count;
        gpu.data[s + DS_PRIMITIVE]    = prim;
        gpu.data[s + DS_DRAW_KIND] = kind;
        gpu.data[s + DS_FIRST]     = first;
        if (kind == 3u) gpu.data[s + DS_IMM_ATTR_MASK] = gpu.data[CTL_IMM_ATTR_MASK];   // KIND_IMMEDIATE
        uint zk = zeta_kind(pg_read(NV097_SET_SURFACE_FORMAT));
        gpu.data[e + EXT_ZETA_KIND]      = zk;
        gpu.data[e + EXT_TWO_SIDE_LIGHT] = (pg_read(NV097_SET_TWO_SIDE_LIGHT_EN) != 0u ? 1u : 0u) |
                                           (pg_read(NV097_SET_ZPASS_PIXEL_COUNT_ENABLE) != 0u ? 2u : 0u);
        g_work += (DRAW_COPY_N + DRAW_COPY_TAIL + PARSE_LANES - 1u) / PARSE_LANES + 1u;
        s_copy_draw = draw_idx | (kind == 3u ? COPY_IMM : 0u);
        g_copies_pending = true;
        carry_note_draw(draw_idx, stream_count);
        attr_carry_note_draw(draw_idx, kind, stream_count);
        if (zk != 0u && (pg_read(NV097_SET_DEPTH_TEST_ENABLE) != 0u ||
                         pg_read(NV097_SET_STENCIL_TEST_ENABLE) != 0u) && !batch_uses_zeta) {
            batch_uses_zeta = true;
            g_samples_known = false;
        }
    }

    void flush_pending() {
        uint kind = gpu.data[CTL_PENDING_KIND];
        if (kind == KIND_NONE) return;
        uint first = gpu.data[CTL_PENDING_FIRST];
        uint count = gpu.data[CTL_PENDING_COUNT];
        uint stream = count;
        if (kind == KIND_INLINE) {
            uint stride = 0u;
            for (uint i = 0u; i < 16u; i++) {
                uint fmt = pg_read(NV097_SET_VERTEX_DATA_ARRAY_FORMAT + i * 4u);
                uint type = fmt & 0xFu, comps = (fmt >> 4) & 0xFu;
                if (comps == 0u) continue;
                uint bytes = (type == 0u || type == 4u) ? 4u
                           : (type == 1u || type == 5u) ? comps * 2u
                           : (type == 6u) ? 4u : comps * 4u;
                stride += (bytes + 3u) / 4u;
            }
            stream = stride != 0u ? count / stride : 0u;
        }
        emit_draw(kind, first, stream);
        gpu.data[CTL_PENDING_KIND]  = KIND_NONE;
        gpu.data[CTL_PENDING_COUNT] = 0u;
    }

    bool g_flush_req = false;
    bool g_imm_req = false;
    uint g_start_kind = 0xFFFFFFFFu, g_start_first = 0u, g_start_count = 0u;

    void start_pending(uint kind, uint first, uint count) {
        g_start_kind = kind; g_start_first = first; g_start_count = count;
    }

    void scratch_append(uint kind, uint a, uint b, uint n) {
        uint pos = gpu.data[CTL_SCRATCH_COUNT];
        if (pos + n > MAX_SCRATCH) { gpu.data[CTL_ERROR] += 1u; return; }
        gpu.data[SCRATCH_DW + pos] = a;
        if (n > 1u) gpu.data[SCRATCH_DW + pos + 1u] = b;
        gpu.data[CTL_SCRATCH_COUNT] = pos + n;
        if (gpu.data[CTL_PENDING_KIND] == kind &&
            gpu.data[CTL_PENDING_FIRST] + gpu.data[CTL_PENDING_COUNT] == pos)
            gpu.data[CTL_PENDING_COUNT] += n;
        else
            start_pending(kind, pos, n);
    }

    void immediate_vertex() { g_imm_req = true; }

    void immediate_vertex_now() {
        if (pg_read(NV097_SET_BEGIN_END) == 0u) return;
        g_work += 80u;
        uint n = gpu.data[CTL_IMM_COUNT];
        if (n >= MAX_IMMEDIATE) { gpu.data[CTL_ERROR] += 1u; return; }
        uint mask = gpu.data[CTL_IMM_ATTR_MASK];
        while (mask != 0u) {
            uint a = uint(findLSB(mask));
            mask &= mask - 1u;
            for (uint c = 0u; c < 4u; c++)
                gpu.data[IMMEDIATE_DW + n * 64u + a * 4u + c] = s_reg[S_ATTR + a * 4u + c];
        }
        gpu.data[CTL_IMM_COUNT] = n + 1u;
        if (gpu.data[CTL_PENDING_KIND] == KIND_IMMEDIATE &&
            gpu.data[CTL_PENDING_FIRST] + gpu.data[CTL_PENDING_COUNT] == n)
            gpu.data[CTL_PENDING_COUNT] += 1u;
        else
            start_pending(KIND_IMMEDIATE, n, 1u);
    }

    void imm_attr_touch(uint a) {
        attr_carry_resolve(1u << a);
        uint mask = gpu.data[CTL_IMM_ATTR_MASK];
        if ((mask & (1u << a)) != 0u || pg_read(NV097_SET_BEGIN_END) == 0u) return;
        gpu.data[CTL_IMM_ATTR_MASK] = mask | (1u << a);
        if (gpu.data[CTL_PENDING_KIND] != KIND_IMMEDIATE) return;
        uint first = gpu.data[CTL_PENDING_FIRST], end = gpu.data[CTL_IMM_COUNT];
        g_work += (end - first) * 4u;
        for (uint v = first; v < end; v++)
            for (uint c = 0u; c < 4u; c++)
                gpu.data[IMMEDIATE_DW + v * 64u + a * 4u + c] = s_reg[S_ATTR + a * 4u + c];
    }

    void set_attribute_dword(uint a, uint kind, uint comps, uint k, uint d) {
        imm_attr_touch(a);
        uint b = S_ATTR + a * 4u;
        uint last;
        if (kind == 0u) {
            s_reg[b + k] = d;
            last = comps - 1u;
        } else if (kind == 1u) {
            s_reg[b + 2u * k] = floatBitsToUint(float(int32_t(d << 16) >> 16));
            if (2u * k + 1u < comps) s_reg[b + 2u * k + 1u] = floatBitsToUint(float(int32_t(d) >> 16));
            last = (comps + 1u) / 2u - 1u;
        } else {
            for (uint c = 0u; c < 4u; c++)
                s_reg[b + c] = floatBitsToUint(float((d >> (c * 8u)) & 0xFFu) / 255.0f);
            last = 0u;
        }
        vstate_regs_dirty = true;
        if (k != last) return;
        for (uint c = comps; c < 4u; c++) s_reg[b + c] = floatBitsToUint(c == 3u ? 1.0f : 0.0f);
        if (a == 0u) immediate_vertex();
    }

    bool attribute_method(uint method, uint d) {
        if (method >= 0x1500u && method < 0x16A0u) {
            uint i = named_attribute_index(method);
            if (i >= 29u) return false;
            uvec4 e = NAMED_ATTRIBUTE[i];
            uint dwords = e.z == 0u ? e.w : e.z == 1u ? (e.w + 1u) / 2u : 1u;
            if (method < e.x || method >= e.x + dwords * 4u) return false;
            set_attribute_dword(e.y, e.z, e.w, (method - e.x) / 4u, d);
            return true;
        }
        if (method >= 0x1900u && method < 0x1940u) {          // SET_VERTEX_DATA2S
            set_attribute_dword((method - 0x1900u) / 4u, 1u, 2u, 0u, d);
            return true;
        }
        if (method >= 0x1980u && method < 0x1A00u) {          // SET_VERTEX_DATA4S_M
            set_attribute_dword((method - 0x1980u) / 8u, 1u, 4u, ((method - 0x1980u) / 4u) & 1u, d);
            return true;
        }
        return false;
    }

    // ----- Clear -----------------------------------------------------------
    void clear_surface(uint flags) {
        gpu.data[CTL_STAT_CLEARS] += 1u;
        uint zk = zeta_kind(pg_read(NV097_SET_SURFACE_FORMAT));
        if (zk == 0u) flags &= ~3u;
        if ((flags & 0xF3u) == 0u) return;
        uint fb_offset  = color_surface_addr();
        uint pitch      = pg_read(NV097_SET_SURFACE_PITCH) & 0xFFFFu;
        uint format     = pg_read(NV097_SET_SURFACE_FORMAT);
        uint rect_h     = pg_read(NV097_SET_CLEAR_RECT_HORIZONTAL);
        uint rect_v     = pg_read(NV097_SET_CLEAR_RECT_VERTICAL);
        uvec2 aa = aa_factor(format);
        uvec4 sr = surface_rect(format);
        uint surf_w = sr.z, surf_h = sr.w;
        uint x0 = umax((rect_h & 0xFFFFu) * aa.x, sr.x), x1 = umin(((rect_h >> 16) + 1u) * aa.x, surf_w);
        uint y0 = umax((rect_v & 0xFFFFu) * aa.y, sr.y), y1 = umin(((rect_v >> 16) + 1u) * aa.y, surf_h);
        uint fmt = format & 0xFu;
        if (x1 > 4096u || y1 > 4096u || x0 >= x1 || y0 >= y1) return;
        if (pitch == 0u || fmt == 0u || fmt > 8u) flags &= ~0xF0u;
        if ((pg_read(NV097_SET_SURFACE_PITCH) >> 16) == 0u) flags &= ~3u;
        if ((flags & 0xF3u) == 0u) return;
        gpu.data[CTL_CLEAR + 0u] = 1u;
        gpu.data[CTL_CLEAR + 1u] = (x1 - x0 + 7u) / 8u;
        gpu.data[CTL_CLEAR + 2u] = (y1 - y0 + 7u) / 8u;
        gpu.data[CTL_CLEAR + 3u] = 1u;
        gpu.data[CTL_CLEAR + 4u] = fb_offset;
        gpu.data[CTL_CLEAR + 5u] = pitch;
        gpu.data[CTL_CLEAR + 6u] = format;
        gpu.data[CTL_CLEAR + 7u] = x0;
        gpu.data[CTL_CLEAR + 8u] = y0;
        gpu.data[CTL_CLEAR + 9u] = x1;
        gpu.data[CTL_CLEAR + 10u] = y1;
        gpu.data[CTL_CLEAR + 11u] = pg_read(NV097_SET_COLOR_CLEAR_VALUE);
        gpu.data[CTL_CLEAR + 12u] = flags;
        bool swz = ((format >> 8) & 0xFu) == 2u;
        if ((flags & 0xF0u) != 0u) {
            uint bpp = surface_color_bpp(fmt);
            if (swz) mark_dirty(fb_offset, surface_bytes(format, sr, pitch, bpp));
            else     mark_dirty(fb_offset + y0 * pitch, (y1 - y0 - 1u) * pitch + x1 * bpp);
        }
        if ((flags & 3u) != 0u) {
            uint zoff = zeta_surface_addr();
            uint zpitch = pg_read(NV097_SET_SURFACE_PITCH) >> 16;
            gpu.data[CTL_CLEAR + 13u] = zoff;
            gpu.data[CTL_CLEAR + 14u] = zpitch | (zk << 16);
            gpu.data[CTL_CLEAR + 15u] = pg_read(NV097_SET_ZSTENCIL_CLEAR_VALUE);
            uint zbpp = zk == 1u ? 2u : 4u;
            if (swz) mark_dirty(zoff, surface_bytes(format, sr, zpitch, zbpp));
            else     mark_dirty(zoff + y0 * zpitch, (y1 - y0 - 1u) * zpitch + x1 * zbpp);
        }
    }

    // ----- Kelvin methods --------------------------------------------------
    void kelvin_method(uint method, uint d, uint /*addr*/) {
        if (method == NV097_SET_DEPTH_FUNC && (d < 0x0200u || d > 0x0207u)) return;
        if (method >= 0x02C0u && method < 0x0300u) {
            uint first = method & ~0x1Fu;
            for (uint m = method; m < first + 32u; m += 4u) {
                if (pg_read(m) != d) vstate_regs_dirty = true;
                pg_write(m, d);
            }
            return;
        }
        if (method >= NV097_SET_TRANSFORM_PROGRAM && method < NV097_SET_TRANSFORM_PROGRAM + 128u) {
            if (vs_program_write_pos < 136u * 4u)
                gpu.data[VS_PROGRAM_DW + vs_program_write_pos] = d;
            gpu.data[CTL_CARRY_PROG] = CARRY_NONE;
            vs_program_write_pos++;
            return;
        }
        if (method >= NV097_SET_TRANSFORM_CONSTANT && method < NV097_SET_TRANSFORM_CONSTANT + 128u) {
            vstate_consts_dirty = true;
            if (vs_const_write_pos < 192u * 4u)
                s_reg[S_CONST + vs_const_write_pos] = d;
            vs_const_write_pos++;
            return;
        }
        if (method >= NV097_SET_VERTEX_DATA4UB && method < NV097_SET_VERTEX_DATA4UB + 64u) {
            uint a = (method - NV097_SET_VERTEX_DATA4UB) / 4u;
            imm_attr_touch(a);
            vstate_regs_dirty = true;
            for (uint c = 0u; c < 4u; c++)
                s_reg[S_ATTR + a * 4u + c] = floatBitsToUint(float((d >> (c * 8u)) & 0xFFu) / 255.0f);
            pg_write(method, d);
            if (a == 0u) immediate_vertex();
            return;
        }
        if (method >= NV097_SET_VERTEX_DATA4F_M && method < NV097_SET_VERTEX_DATA4F_M + 256u) {
            uint i = (method - NV097_SET_VERTEX_DATA4F_M) / 4u;
            imm_attr_touch(i / 4u);
            vstate_regs_dirty = true;
            s_reg[S_ATTR + i] = d;
            pg_write(method, d);
            if (i == 3u) immediate_vertex();
            return;
        }
        if (method >= NV097_SET_VERTEX_DATA2F_M && method < NV097_SET_VERTEX_DATA2F_M + 128u) {
            uint a = (method - NV097_SET_VERTEX_DATA2F_M) / 8u, c = ((method - NV097_SET_VERTEX_DATA2F_M) / 4u) & 1u;
            imm_attr_touch(a);
            vstate_regs_dirty = true;
            s_reg[S_ATTR + a * 4u + c] = d;
            if (c == 1u) {
                s_reg[S_ATTR + a * 4u + 2u] = floatBitsToUint(0.0f);
                s_reg[S_ATTR + a * 4u + 3u] = floatBitsToUint(1.0f);
                if (a == 0u) immediate_vertex();
            }
            pg_write(method, d);
            return;
        }
        if (attribute_method(method, d)) {
            pg_write(method, d);
            return;
        }

        switch (method) {
        case NV097_SET_POINT_SIZE:
            if (pg_read(NV097_SET_BEGIN_END) != 0u || d > 0x1FFu) return;
            break;
        case NV097_SET_TRANSFORM_PROGRAM_LOAD:
            vs_program_write_pos = d * 4u;
            break;
        case NV097_SET_TRANSFORM_CONSTANT_LOAD:
            vs_const_write_pos = d * 4u;
            break;
        case NV097_SET_BEGIN_END:   // (the pending draw was flushed before)
            gpu.data[CTL_IMM_ATTR_MASK] = 0u;
            if (d != 0u) attr_carry_begin();
            break;
        case NV097_LAUNCH_TRANSFORM_PROGRAM:
            launch_transform_program(d);
            break;
        case NV097_DRAW_ARRAYS: {
            uint first = d & 0x00FFFFFFu, count = (d >> 24) + 1u;
            if (gpu.data[CTL_PENDING_KIND] == KIND_ARRAYS &&
                gpu.data[CTL_PENDING_FIRST] + gpu.data[CTL_PENDING_COUNT] == first)
                gpu.data[CTL_PENDING_COUNT] += count;
            else
                start_pending(KIND_ARRAYS, first, count);
            return;
        }
        case NV097_ARRAY_ELEMENT16:
            scratch_append(KIND_INDEXED, d & 0xFFFFu, d >> 16, 2u);
            return;
        case NV097_ARRAY_ELEMENT32:
            scratch_append(KIND_INDEXED, d, 0u, 1u);
            return;
        case NV097_INLINE_ARRAY:
            scratch_append(KIND_INLINE, d, 0u, 1u);
            return;
        case NV097_CLEAR_SURFACE:
            pg_write(method, d);
            clear_surface(d);
            return;
        case NV097_SET_FLIP_READ:
            gpu.data[CTL_PGRAPH_SURFACE] = (gpu.data[CTL_PGRAPH_SURFACE] & ~0x7u) | (d & 7u);
            break;
        case NV097_SET_FLIP_WRITE:
            gpu.data[CTL_PGRAPH_SURFACE] = (gpu.data[CTL_PGRAPH_SURFACE] & ~0x70u) | ((d & 7u) << 4);
            break;
        case NV097_SET_FLIP_MODULO:
            gpu.data[CTL_PGRAPH_SURFACE] = (gpu.data[CTL_PGRAPH_SURFACE] & ~0x700u) | ((d & 7u) << 8);
            break;
        case NV097_FLIP_INCREMENT_WRITE: {
            uint s = gpu.data[CTL_PGRAPH_SURFACE];
            uint modulo = (s >> 8) & 7u;
            uint w = modulo != 0u ? (((s >> 4) & 7u) + 1u) % modulo : 0u;
            gpu.data[CTL_PGRAPH_SURFACE] = (s & ~0x70u) | (w << 4);
            break;
        }
        case NV097_SET_SEMAPHORE_OFFSET:
            gpu.data[CTL_SEM_OFFSET] = d;
            break;
        case NV097_SET_CONTEXT_DMA_SEMAPHORE:
            gpu.data[CTL_SEM_CTX] = d;
            break;
        case NV097_CLEAR_REPORT_VALUE:
            if (d == 1u) gpu.data[CTL_ZPASS_COUNT] = 0u;
            break;
        case NV097_GET_REPORT: {
            uint ctx = pg_read(NV097_SET_CONTEXT_DMA_REPORT);
            if (ctx != 0u) {
                uint a = (dma_handle_base(ctx) + (d & 0x00FFFFFFu)) & ram_mask() & ~3u;
                ram_write32(a + 0u, 0x44556677u);
                ram_write32(a + 4u, 0x00112233u);
                ram_write32(a + 8u, (d >> 24) == 1u ? gpu.data[CTL_ZPASS_COUNT] : 0u);
                ram_write32(a + 12u, 0u);
                mark_dirty(a, 16u);
                pb_ram_written();
            }
            break;
        }
        case NV097_BACK_END_WRITE_SEMAPHORE_RELEASE: {
            uint ctx = gpu.data[CTL_SEM_CTX];
            if (ctx != 0u) {
                uint a = (dma_handle_base(ctx) + gpu.data[CTL_SEM_OFFSET]) & ram_mask() & ~3u;
                ram_write32(a, d);
                mark_dirty(a, 4u);
                pb_ram_written();
            }
            break;
        }
        default:
            break;
        }
        if (method >= NV097_SET_VIEWPORT_OFFSET && method < NV097_SET_VIEWPORT_OFFSET + 16u) {
            s_reg[S_CONST + 0x3Bu * 4u + (method - NV097_SET_VIEWPORT_OFFSET) / 4u] = d;
            vstate_consts_dirty = true;
        } else if (method >= NV097_SET_VIEWPORT_SCALE && method < NV097_SET_VIEWPORT_SCALE + 16u) {
            s_reg[S_CONST + 0x3Au * 4u + (method - NV097_SET_VIEWPORT_SCALE) / 4u] = d;
            vstate_consts_dirty = true;
        }
        if (vstate_index(method) != 0xFFFFFFFFu && pg_read(method) != d) vstate_regs_dirty = true;
        pg_write(method, d);
    }

    void draw_requests() {
        if (g_imm_req) { g_imm_req = false; immediate_vertex_now(); }
        if (g_flush_req || g_start_kind != KIND_NONE) { g_flush_req = false; flush_pending(); }
        if (g_start_kind != KIND_NONE) {
            gpu.data[CTL_PENDING_KIND]  = g_start_kind;
            gpu.data[CTL_PENDING_FIRST] = g_start_first;
            gpu.data[CTL_PENDING_COUNT] = g_start_count;
            g_start_kind = KIND_NONE;
        }
    }

    uint process_method(uint subch, uint method, uint d, uint /*addr*/) {
        g_work += 64u;
        g_stat_methods++;
        switch (method) {
        case 0x0000u: {   // SET_OBJECT
            uint inst = ramht_lookup(d);
            g_cls[subch] = inst != 0xFFFFFFFFu ? (pramin_read(inst) & 0xFFu) : 0u;
            gpu.data[CTL_SUBCHAN_CLASS + subch] = g_cls[subch];
            if (g_cls[subch] == 0u || g_cls[subch] == 0x97u) g_kelvin |= 1u << subch;
            else g_kelvin &= ~(1u << subch);
            return 0u;
        }
        case 0x0050u:     // SET_REFERENCE
            gpu.data[CTL_REF] = d;
            gpu.data[CTL_REF_SEEN] |= 1u;
            return 0u;
        case 0x0180u:     // SET_CONTEXT_DMA_NOTIFIES
            gpu.data[CTL_NOTIFIER + subch] = d;
            return 0u;
        case 0x0104u: {   // NOTIFY
            uint handle = gpu.data[CTL_NOTIFIER + subch];
            if (handle != 0u) {
                uint entry = (dma_handle_base(handle) + d * 16u) & ram_mask();
                ram_write32(entry + 12u, 0u);
                mark_dirty(entry + 12u, 4u);
                pb_ram_written();
            }
            return 0u;
        }
        default:
            break;
        }
        uint cls = g_cls[subch];
        bool kelvin = (cls == 0u || cls == 0x97u) && method >= 0x0100u;
        g_flush_req = kelvin && method == NV097_SET_BEGIN_END;
        draw_requests();
        return kelvin ? 2u : 1u;
    }

    void begin_end_pass1(uint d) {
        gpu.data[CTL_IMM_ATTR_MASK] = 0u;
        if (d != 0u) attr_carry_begin();
        pg_write(NV097_SET_BEGIN_END, d);
    }

    void process_method_pass1(uint /*subch*/, uint method, uint d, uint addr) {
        kelvin_method(method, d, addr);
        draw_requests();
    }

    void process_method_tail(uint subch, uint method, uint d) {
        if (two_d_class(g_cls[subch])) two_d_method(subch, g_cls[subch], method, d);
        if (g_cls[subch] == 0x44u && method == 0x0310u) {
            gpu.data[CTL_PGRAPH_REF] = d;
            gpu.data[CTL_REF_SEEN] |= 2u;
        }
    }

    bool flip_stalled() const {
        uint s = gpu.data[CTL_PGRAPH_SURFACE];
        return (s & 7u) == ((s >> 4) & 7u);
    }

    static bool overlaps(const uvec2& r, uint lo, uint hi) { return lo < r.y && r.x < hi; }
    bool samples_batch_surface() const {
        uint modes = pg_read(NV097_SET_SHADER_STAGE_PROGRAM);
        for (uint t = 0u; t < 4u; t++) {
            uint stage = t * 64u;
            if (((modes >> (t * 5u)) & 0x1Fu) == 0u ||
                (pg_read(NV097_SET_TEXTURE_CONTROL0 + stage) & 0x40000000u) == 0u)
                continue;
            uint lo = pg_read(NV097_SET_TEXTURE_OFFSET + stage) & ram_mask();
            uint fmt = pg_read(NV097_SET_TEXTURE_FORMAT + stage);
            uint rect = pg_read(NV097_SET_TEXTURE_IMAGE_RECT + stage);
            uint pitch = pg_read(NV097_SET_TEXTURE_CONTROL1 + stage) >> 16;
            uint bytes = 4u << umin(((fmt >> 20) & 0xFu) + ((fmt >> 24) & 0xFu) + ((fmt >> 28) & 0xFu), 24u);
            bytes = umax(bytes, pitch * (rect & 0xFFFFu));
            if (overlaps(batch_color_range, lo, lo + bytes) ||
                (batch_uses_zeta && overlaps(batch_zeta_range, lo, lo + bytes)))
                return true;
        }
        return false;
    }

    bool ends_batch(uint subch, uint method, uint d) {
        uint cls = g_cls[subch];
        if (two_d_operation(cls, method))
            return batch_has_draws || gpu.data[CTL_CLEAR] != 0u ||
                   (gpu.data[CTL_PENDING_KIND] != KIND_NONE && pg_read(NV097_SET_BEGIN_END) == 0u);
        if (((g_kelvin >> subch) & 1u) == 0u) return false;
        if (method == NV097_CLEAR_SURFACE && gpu.data[CTL_CLEAR] != 0u) return true;
        if (!batch_has_draws) return false;
        if ((method >= NV097_SET_SURFACE_CLIP_HORIZONTAL && method <= NV097_SET_SURFACE_ZETA_OFFSET) ||
            method == NV097_SET_CONTEXT_DMA_COLOR || method == NV097_SET_CONTEXT_DMA_ZETA)
            return pg_read(method) != d;
        if (method == NV097_CLEAR_SURFACE) return true;
        if (method == NV097_GET_REPORT || method == NV097_CLEAR_REPORT_VALUE) return true;
        if (method >= NV097_SET_TRANSFORM_PROGRAM && method < NV097_SET_TRANSFORM_PROGRAM + 128u) {
            g_end_upload = true;
            return true;
        }
        uint n = g_vstate_count;
        if ((n & 0xFFFFu) >= MAX_VSTATE - 1u || (n >> 16) >= MAX_VSTATE - 1u) return true;
        if (method == NV097_SET_BEGIN_END && d != 0u && carry_pending() && carry_reads() != 0u) {
            gpu.data[CTL_CARRY_FLAGS] |= CARRY_READ;
            return true;
        }
        if (method == NV097_SET_BEGIN_END && d != 0u) {
            if (!g_samples_known) {
                if (samples_batch_surface()) return true;
                g_samples_known = true;
            }
            return gpu.data[CTL_DRAW_COUNT] >= MAX_DRAWS - 64u ||
                   gpu.data[CTL_IMM_COUNT] >= MAX_IMMEDIATE / 2u ||
                   gpu.data[CTL_SCRATCH_COUNT] >= MAX_SCRATCH / 2u;
        }
        return false;
    }

    uint pitch_reg_zeta() const { return pg_read(NV097_SET_SURFACE_PITCH) >> 16; }

    // ----- Fast path -------------------------------------------------------
    const uint* s_mclass = nullptr;   // (ConstTables::mclass)

    void method_class_init(uint /*lane*/) {
        // (the table is built once, see ConstTables; the loop's iterations count)
        g_work += (2048u + PARSE_LANES - 1u) / PARSE_LANES;
    }

    uint method_class(uint m) const { return (s_mclass[m >> 6] >> ((m >> 1) & 30u)) & 3u; }

    // Parser state (invocation 0), kept across the yields.
    uint get = 0u, put = 0u, base = 0u, subr = 0u, pm = 0u, pc = 0u, stall = 0u, budget = 0u,
         qhead = 0u, qcount = 0u, loop_budget = 0u;
    bool prefetch = false;
    bool r_pending = false;
    uint r_subch = 0u, r_method = 0u, r_d = 0u, r_addr = 0u;
    bool r_kelvin = false;

    void method_done(bool tail, bool kelvin, uint subch, uint method, uint d) {
        if (tail) process_method_tail(subch, method, d);
        if (kelvin && method == NV097_NO_OPERATION && d != 0u) {
            gpu.data[CTL_TRAP_PENDING] = 1u;
            gpu.data[CTL_TRAP_ADDR] = method | (subch << 16);
            gpu.data[CTL_TRAP_DATA] = d;
            stall = 2u;
            prefetch = true;
        }
    }

    void parse_begin() {
        for (uint i = 0u; i < 8u; i++) {
            g_cls[i] = gpu.data[CTL_SUBCHAN_CLASS + i];
            if (g_cls[i] == 0u || g_cls[i] == 0x97u) g_kelvin |= 1u << i;
        }
        g_dma_limit = gpu.data[CTL_DMA_LIMIT];
        get  = gpu.data[CTL_DMA_GET];
        put  = gpu.data[CTL_DMA_PUT];
        base = gpu.data[CTL_DMA_BASE];
        pb_base = base;
        subr = gpu.data[CTL_SUBROUTINE];
        pm   = gpu.data[CTL_PARTIAL_METHOD];
        pc   = gpu.data[CTL_PARTIAL_COUNT];
        vs_program_write_pos = gpu.data[CTL_VS_PROGRAM_POS];
        vs_const_write_pos   = gpu.data[CTL_VS_CONST_POS];
        batch_has_draws = false;
        batch_uses_zeta = false;
        batch_color_range = uvec2{0u, 0u};
        batch_zeta_range = uvec2{0u, 0u};
        gpu.data[CTL_DRAW_COUNT] = 0u;
        uint carried = gpu.data[CTL_PENDING_KIND];
        if (carried == KIND_NONE || carried == KIND_ARRAYS) {
            gpu.data[CTL_IMM_COUNT] = 0u;
            gpu.data[CTL_SCRATCH_COUNT] = 0u;
        }
        gpu.data[CTL_VSTATE_COUNT] = 0u;
        g_vstate_count = 0u;
        vstate_regs_dirty = true;
        carry_begin_dispatch();
        vstate_consts_dirty = true;
        gpu.data[CTL_CLEAR + 0u] = 0u;
        gpu.data[CTL_CLEAR + 1u] = 0u;
        gpu.data[CTL_CLEAR + 2u] = 0u;
        gpu.data[CTL_CLEAR + 3u] = 1u;

        stall = 0u;
        if (gpu.data[CTL_TRAP_PENDING] != 0u) stall = 2u;
        budget = stall != 0u ? 0u : 1u << 22;
        prefetch = false;
        qhead = gpu.data[CTL_CACHE1_HEAD]; qcount = gpu.data[CTL_CACHE1_COUNT];
        loop_budget = gpu.data[CTL_LOOP_BUDGET];
        if (loop_budget != 0u) loop_budget += g_work;
    }

    bool parse_run() { Zone zone_(PC_WALK);
        if (r_pending) {
            r_pending = false;
            if (r_kelvin && r_method == NV097_SET_BEGIN_END) begin_end_pass1(r_d);
            else process_method_pass1(r_subch, r_method, r_d, r_addr);
            method_done(true, r_kelvin, r_subch, r_method, r_d);
            if (g_copies_pending) return true;
        }
        while (budget > 0u && (loop_budget == 0u || g_work < loop_budget)) {
            g_work++;
            uint method, subch, d, addr;
            bool queued = !prefetch && qcount != 0u;
            if (queued) {
                uint e = CTL_CACHE1 + qhead * 3u;
                method = gpu.data[e] & 0x1FFCu;
                subch  = (gpu.data[e] >> 13) & 7u;
                d      = gpu.data[e + 1u];
                addr   = gpu.data[e + 2u];
            } else {
                if (prefetch && qcount == CACHE1_DEPTH) break;
                if (get > g_dma_limit) { stall = 4u; gpu.data[CTL_ERROR] += 1u; break; }
                if (pc == 0u) {
                    if (get == put) break;
                    uint hdr = pb_read(get);
                    get += 4u;
                    if (g_prof.on) g_prof.dw[PD_HEADER]++;
                    budget--;
                    if (hdr == 0u) continue;                                    // NOP
                    if ((hdr & 0xE0000003u) == 0x20000000u) { get = hdr & 0x1FFFFFFCu; continue; } // OLD_JUMP
                    if ((hdr & 3u) == 1u) { get = hdr & 0xFFFFFFFCu; continue; }  // JUMP
                    if ((hdr & 3u) == 2u) {                                       // CALL
                        if ((subr & 1u) == 0u) { subr = (get & 0x1FFFFFFCu) | 1u; get = hdr & 0xFFFFFFFCu; }
                        continue;
                    }
                    if (hdr == 0x00020000u) {                                     // RETURN
                        if ((subr & 1u) != 0u) { get = subr & 0x1FFFFFFCu; subr = 0u; }
                        continue;
                    }
                    uint masked = hdr & 0xE0030003u;
                    if (masked != 0u && masked != 0x40000000u) { gpu.data[CTL_ERROR] += 1u; continue; }
                    pm = hdr;
                    pc = (hdr >> 18) & 0x7FFu;
                    continue;
                }
                method = pm & 0x1FFCu;
                subch  = (pm >> 13) & 7u;
                // Fast path: index / inline-vertex runs into the vertex scratch.
                if (!prefetch && (pm & 0x40000000u) != 0u &&
                    (method == NV097_ARRAY_ELEMENT16 || method == NV097_ARRAY_ELEMENT32 ||
                     method == NV097_INLINE_ARRAY)) {
                    uint fcls = g_cls[subch];
                    uint kind = method == NV097_INLINE_ARRAY ? KIND_INLINE : KIND_INDEXED;
                    uint per = method == NV097_ARRAY_ELEMENT16 ? 2u : 1u;
                    uint pos = gpu.data[CTL_SCRATCH_COUNT];
                    if ((fcls == 0u || fcls == 0x97u) && gpu.data[CTL_PENDING_KIND] == kind &&
                        gpu.data[CTL_PENDING_FIRST] + gpu.data[CTL_PENDING_COUNT] == pos) {
                        uint n = umin(pc, budget);
                        if (put > get) n = umin(n, (put - get) / 4u);
                        n = umin(n, (MAX_SCRATCH - umin(pos, MAX_SCRATCH)) / per);
                        uint lim = g_dma_limit;
                        n = get <= lim ? umin(n, (lim - get) / 4u + 1u) : 0u;
                        if (loop_budget != 0u) n = umin(n, umax(loop_budget - umin(g_work, loop_budget), 1u));
                        if (n > 0u) {
                            Zone zone_(PC_PAYLOAD);
                            if (g_prof.on) g_prof.dw[PD_PAYLOAD] += n;
                            g_work += n;
                            for (uint i = 0u; i < n; i++) {
                                uint v = ram_read32(base + get + i * 4u);
                                if (per == 2u) {
                                    gpu.data[SCRATCH_DW + pos + 2u * i]      = v & 0xFFFFu;
                                    gpu.data[SCRATCH_DW + pos + 2u * i + 1u] = v >> 16;
                                } else {
                                    gpu.data[SCRATCH_DW + pos + i] = v;
                                }
                            }
                            get += 4u * n;
                            pc -= n;
                            budget -= n;
                            gpu.data[CTL_SCRATCH_COUNT] = pos + n * per;
                            gpu.data[CTL_PENDING_COUNT] += n * per;
                            g_stat_methods += n;
                            continue;
                        }
                    }
                }
                d      = pb_read(get);
                addr   = (base + get) & ram_mask();
            }
            bool kelvin = ((g_kelvin >> subch) & 1u) != 0u;
            uint mc = !prefetch && kelvin ? method_class(method) : MC_GENERAL;
            bool start = false;
            if (mc == MC_DRAW_ARRAYS) {
                uint pk = gpu.data[CTL_PENDING_KIND];
                start = pk == KIND_NONE;
                if (!start && (pk != KIND_ARRAYS ||
                               gpu.data[CTL_PENDING_FIRST] + gpu.data[CTL_PENDING_COUNT] != (d & 0x00FFFFFFu)))
                    mc = MC_GENERAL;
            }
            if (mc != MC_GENERAL) {
                Zone zone_(PC_DECODE);
                if (g_prof.on) g_prof.dw[PD_STATE]++;
                if (batch_has_draws) {
                    uint n = g_vstate_count;
                    if ((n & 0xFFFFu) >= MAX_VSTATE - 1u || (n >> 16) >= MAX_VSTATE - 1u) break;
                }
                budget--;
                if (queued) {
                    qhead = (qhead + 1u) % CACHE1_DEPTH;
                    qcount--;
                } else {
                    get += 4u;
                    pc--;
                    if ((pm & 0x40000000u) == 0u) pm = (pm & ~0x1FFCu) | ((method + 4u) & 0x1FFCu);
                }
                g_work += 64u;
                g_stat_methods++;
                if (mc == MC_DRAW_ARRAYS) {
                    if (start) {
                        gpu.data[CTL_PENDING_KIND]  = KIND_ARRAYS;
                        gpu.data[CTL_PENDING_FIRST] = d & 0x00FFFFFFu;
                        gpu.data[CTL_PENDING_COUNT] = (d >> 24) + 1u;
                    } else {
                        gpu.data[CTL_PENDING_COUNT] += (d >> 24) + 1u;
                    }
                } else if (method != NV097_SET_DEPTH_FUNC || (d >= 0x0200u && d <= 0x0207u)) {
                    if (mc == MC_VERSIONED && pg_read(method) != d) vstate_regs_dirty = true;
                    pg_write(method, d);
                }
                continue;
            }
            if (!prefetch) {
                if (ends_batch(subch, method, d)) break;
                if (kelvin && method == NV097_FLIP_STALL && flip_stalled()) { stall = 3u; break; }
            }
            budget--;
            if (queued) {
                qhead = (qhead + 1u) % CACHE1_DEPTH;
                qcount--;
            } else {
                get += 4u;
                pc--;
                if ((pm & 0x40000000u) == 0u)   // increasing methods advance
                    pm = (pm & ~0x1FFCu) | ((method + 4u) & 0x1FFCu);
                if (prefetch) {
                    uint e = CTL_CACHE1 + ((qhead + qcount) % CACHE1_DEPTH) * 3u;
                    gpu.data[e] = method | (subch << 13);
                    gpu.data[e + 1u] = d;
                    gpu.data[e + 2u] = addr;
                    qcount++;
                    continue;
                }
            }
            if (kelvin && method == NV097_SET_BEGIN_END) {
                Zone zone_(PC_DECODE);
                if (g_prof.on) g_prof.dw[PD_STATE]++;
                g_work += 64u;
                g_stat_methods++;
                flush_pending();
                if (g_copies_pending) {
                    r_pending = true;
                    r_subch = subch; r_method = method; r_d = d; r_addr = addr; r_kelvin = kelvin;
                    return true;
                }
                begin_end_pass1(d);
                continue;
            }
            const int pk = prof_kind(kelvin, method);
            if (g_prof.on) g_prof.dw[pk == PC_SIDE ? PD_SIDE : pk == PC_PAYLOAD ? PD_PAYLOAD : PD_STATE]++;
            Zone zone_(pk);
            uint r = process_method(subch, method, d, addr);
            if (r == 2u && g_copies_pending) {
                r_pending = true;
                r_subch = subch; r_method = method; r_d = d; r_addr = addr; r_kelvin = kelvin;
                return true;
            }
            if (r == 2u) process_method_pass1(subch, method, d, addr);
            method_done(r != 0u, kelvin, subch, method, d);
            if (g_copies_pending) return true;
        }
        return false;
    }

    void parse_flush() {
        if (gpu.data[CTL_PENDING_KIND] != KIND_ARRAYS && pg_read(NV097_SET_BEGIN_END) == 0u) flush_pending();
    }

    void parse_end() {
        gpu.data[CTL_STAT_METHODS] += g_stat_methods;
        gpu.data[CTL_CACHE1_HEAD]  = qhead;
        gpu.data[CTL_CACHE1_COUNT] = qcount;

        carry_resolve();
        attr_carry_resolve(0xFFFFu);

        gpu.data[CTL_DMA_GET]        = get;
        gpu.data[CTL_SUBROUTINE]     = subr;
        gpu.data[CTL_PARTIAL_METHOD] = pm;
        gpu.data[CTL_PARTIAL_COUNT]  = pc;
        gpu.data[CTL_VS_PROGRAM_POS] = vs_program_write_pos;
        gpu.data[CTL_VS_CONST_POS]   = vs_const_write_pos;
        gpu.data[CTL_STATUS]         = stall != 0u ? stall : (pc == 0u && get == put && qcount == 0u) ? 0u : 1u;
        if (gpu.data[CTL_STATUS] == 0u) gpu.data[CTL_CARRY_FLAGS] |= CARRY_IDLE;
        gpu.data[CTL_BATCH_HAS_DRAWS] = batch_has_draws ? 1u : 0u;

        uint format = pg_read(NV097_SET_SURFACE_FORMAT);
        uvec4 sr = surface_rect(format);
        uint w = sr.z, h = sr.w;
        uint color  = color_surface_addr();
        uint pitch  = pg_read(NV097_SET_SURFACE_PITCH) & 0xFFFFu;
        gpu.data[CTL_BATCH_SURFACE + 0u] = color;
        gpu.data[CTL_BATCH_SURFACE + 1u] = pitch;
        gpu.data[CTL_BATCH_SURFACE + 2u] = format;
        gpu.data[CTL_BATCH_SURFACE + 3u] = sr.x;
        gpu.data[CTL_BATCH_SURFACE + 4u] = sr.y;
        gpu.data[CTL_BATCH_SURFACE + 5u] = sr.z - sr.x;
        gpu.data[CTL_BATCH_SURFACE + 6u] = sr.w - sr.y;
        uint fmt = format & 0xFu;
        bool drawable = batch_has_draws && w != 0u && h != 0u && pitch != 0u && fmt >= 1u && fmt <= 0xAu;
        gpu.data[CTL_DISPATCH + 0u] = drawable ? (w + 7u) / 8u : 0u;
        gpu.data[CTL_DISPATCH + 1u] = drawable ? (h + 7u) / 8u : 0u;
        gpu.data[CTL_DISPATCH + 2u] = 1u;
        uint zk = zeta_kind(format);
        uint zoff = zeta_surface_addr();
        uint zpitch = pitch_reg_zeta();
        bool zeta = drawable && batch_uses_zeta && zk != 0u && zpitch != 0u;
        gpu.data[CTL_BATCH_ZETA + 0u] = zoff;
        gpu.data[CTL_BATCH_ZETA + 1u] = zpitch;
        gpu.data[CTL_BATCH_ZETA + 2u] = zk;
        gpu.data[CTL_BATCH_ZETA + 3u] = zeta ? 1u : 0u;
        if (zeta) mark_dirty(zoff, surface_bytes(format, sr, zpitch, zk == 1u ? 2u : 4u));
        if (drawable) {
            uint bpp = surface_color_bpp(fmt);
            gpu.data[CTL_STAT_BATCHES] += 1u;
            mark_dirty(color, surface_bytes(format, sr, pitch, bpp));
        } else {
            gpu.data[CTL_DRAW_COUNT] = 0u;   // nothing to render onto
        }
    }

    // One lane: the queued copies, then the reset (barriers need nothing).
    void sync_copies(uint lane) {
        cooperative_copies(lane);
        if (lane == 0u) {
            if (s_op2d != OP2D_NONE) pb_ram_written();
            s_copy_draw = COPY_NONE; s_copy4_n = 0u; s_op2d = OP2D_NONE; g_copies_pending = false;
        }
    }

    void main() {
        uint lane = 0u;
        g_ram_mask = gpu.data[CTL_RAM_SIZE] - 1u;
        // (the s_reg[] load: s_reg[] is the state buffer here; its loop
        // iterations count)
        g_work += (S_REGS + PARSE_LANES - 1u) / PARSE_LANES;
        draw_copy_init(lane);
        method_class_init(lane);
        if (lane == 0u) {
            s_copy_draw = COPY_NONE;
            s_copy4_n = 0u;
            s_op2d = OP2D_NONE;
            parse_begin();
        }
        for (;;) {
            if (lane == 0u) s_done = parse_run() ? 0u : 1u;
            bool done = s_done != 0u;
            sync_copies(lane);
            if (done) break;
        }
        if (lane == 0u) parse_flush();
        sync_copies(lane);
        if (lane == 0u) parse_end();
    }
};

} // namespace

void Nv2aCpuPusher::dispatch(uint32_t* state, uint8_t* ram, uint32_t ram_bytes, uint32_t frame_id) {
    (void)frame_id;   // (declared by the shader, not read)
    const bool prof = g_prof.on;
    std::chrono::steady_clock::time_point t_start;
    if (prof) { t_start = std::chrono::steady_clock::now(); g_prof.cur = PC_SETUP; g_prof.t0 = prof_tsc(); }
    if (!shadow_valid || shadow.size() != state_dwords) {
        shadow.assign(state, state + state_dwords);
        shadow_valid = true;
    } else {
        for (int i = 0; i < refresh_n; ++i)
            std::memcpy(shadow.data() + refresh[i].first, state + refresh[i].first, size_t(refresh[i].count) * 4u);
        static const bool check = [] { const char* e = std::getenv("XERMU_PUSHER_SHADOW_CHECK"); return e && *e == '1'; }();
        if (check) {
            uint32_t n = 0, first = 0;
            for (uint32_t i = 0; i < state_dwords; ++i)
                if (shadow[i] != state[i]) { if (!n++) first = i; shadow[i] = state[i]; }
            if (n) xlog::print(xlog::Level::warning, "[cpu-pusher] shadow check: %u dwords differ, first at dword %u\n", n, first);
        }
    }
    {
        Parser p(shadow.data(), state, ram, ram_bytes);
        p.main();
    }
    if (prof) {
        g_prof.cyc[g_prof.cur] += prof_tsc() - g_prof.t0;
        auto t_end = std::chrono::steady_clock::now();
        g_prof.ns += std::chrono::duration<double, std::nano>(t_end - t_start).count();
        g_prof.dispatches++;
        if (t_end - g_prof.last_print > std::chrono::seconds(2)) { prof_print(); g_prof.last_print = t_end; }
    }
}

} // namespace xbox
