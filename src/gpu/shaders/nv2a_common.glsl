// ---------------------------------------------------------------------------
// nv2a_common.glsl — layout shared by all NV2A shaders (mirrors
// nv2a_vk_renderer.hpp): bindings, buffer offsets, control block fields and
// RAM access.  Define NV2A_WRITABLE before including it in shaders that
// write the buffers (compute); vertex/fragment shaders read only.
// ---------------------------------------------------------------------------

#ifdef NV2A_WRITABLE
#define NV2A_ACCESS
#else
#define NV2A_ACCESS readonly
#endif

// Binding 0: renderer state (PGRAPH registers, control block, draws, VS).
layout(set = 0, binding = 0) NV2A_ACCESS buffer StateBuffer { uint data[]; } gpu;
// Binding 1: guest RAM (64/128/256 MB; size in the control block).
#ifndef NV2A_RAM_QUALIFIER
#define NV2A_RAM_QUALIFIER
#endif
layout(set = 0, binding = 1) NV2A_ACCESS NV2A_RAM_QUALIFIER buffer RamBuffer { uint d[]; } ram;

// State buffer layout, in dwords.
const uint PGRAPH_DW      = 0;
const uint CTL_DW         = 0x08000 / 4;
const uint DRAW_CMD_DW    = 0x10000 / 4;
const uint DRAW_STATE_DW  = 0x20000 / 4;
const uint VS_PROGRAM_DW  = 0xA0000 / 4;           // 136 slots × 4 dwords
const uint VS_CONST_DW    = VS_PROGRAM_DW + 136 * 4; // 192 × vec4
const uint MAX_DRAWS      = 1024;
// Per draw, after the draw commands: carryover slot [2:0], value buffer
// [3], outputs initialised from the carried values [31:16].
const uint DRAW_CARRY_DW  = DRAW_CMD_DW + MAX_DRAWS * 4;
const uint DRAW_STATE_DWORDS = 128;

// Current vertex attribute values (SET_VERTEX_DATA*), 16 × vec4, kept by
// the parser after the method registers.
const uint CUR_ATTR_DW    = PGRAPH_DW + 2048;

// Control block fields (PfifoControlBlock).
const uint CTL_DMA_PUT        = CTL_DW + 0;
const uint CTL_DMA_GET        = CTL_DW + 1;
const uint CTL_DMA_BASE       = CTL_DW + 2;
const uint CTL_RAMHT          = CTL_DW + 3;
const uint CTL_PRAMIN_BASE    = CTL_DW + 4;
const uint CTL_PCRTC_START    = CTL_DW + 5;
const uint CTL_DISPLAY_WIDTH  = CTL_DW + 6;
const uint CTL_DISPLAY_HEIGHT = CTL_DW + 7;
const uint CTL_DISPLAY_PITCH  = CTL_DW + 8;
const uint CTL_DISPLAY_BPP    = CTL_DW + 9;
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
const uint CTL_DISPLAY_FORMAT = CTL_DW + 61;
const uint CTL_LOOP_BUDGET    = CTL_DW + 62; // see PfifoControlBlock::loop_budget
const uint CTL_DIRTY          = CTL_DW + 64;   // [MAX_DIRTY][2]
const uint MAX_DIRTY          = 1024;
const uint CTL_CLEAR          = CTL_DW + 2112; // [16], see PfifoControlBlock::clear
const uint CTL_PGRAPH_SURFACE = CTL_DW + 2128;
const uint CTL_TRAP_PENDING   = CTL_DW + 2129;
const uint CTL_TRAP_ADDR      = CTL_DW + 2130;
const uint CTL_TRAP_DATA      = CTL_DW + 2131;
const uint CTL_DMA_LIMIT      = CTL_DW + 2132;
const uint CTL_IMM_COUNT      = CTL_DW + 2133;
const uint CTL_BATCH_ZETA     = CTL_DW + 2134; // [4] offset, pitch, kind, used
const uint CTL_CACHE1_HEAD    = CTL_DW + 2138; // see PfifoControlBlock::cache1
const uint CTL_CACHE1_COUNT   = CTL_DW + 2139;
const uint CTL_CACHE1         = CTL_DW + 2140; // [CACHE1_DEPTH][3]
const uint CACHE1_DEPTH       = 128u;
const uint CTL_OVERLAY        = CTL_DW + 2524; // [12], see Nv2aVkRenderer::set_overlay
const uint CTL_IMM_ATTR_MASK  = CTL_DW + 2536; // see PfifoControlBlock::imm_attr_mask
const uint CTL_ZPASS_COUNT    = CTL_DW + 2537; // see PfifoControlBlock::zpass_count
const uint CTL_GAMMA_ENABLE   = CTL_DW + 2538; // see PfifoControlBlock::gamma_enable
const uint CTL_GAMMA          = CTL_DW + 2539; // [256] 0x00RRGGBB
// Vertex output carryover (see PfifoControlBlock::carry_slot and the
// parser's carry_* functions).
const uint CTL_CARRY_SLOT     = CTL_DW + 2800;
const uint CTL_CARRY_PARITY   = CTL_DW + 2801;
const uint CTL_CARRY_FLAGS    = CTL_DW + 2802;
const uint CTL_CARRY_PROG     = CTL_DW + 2803; // [2] cached program start, its written outputs
const uint CTL_CARRY_OWNER    = CTL_DW + 2805; // [6]
const uint CTL_CARRY_VALUES   = CTL_DW + 2816; // [2][6][16] vec4
const uint CTL_ATTR_CARRY_MASK = CTL_DW + 2811;
const uint CTL_ATTR_CARRY     = CTL_DW + 3584; // [16]
const uint CTL_2D             = CTL_DW + 3600; // [32], see PfifoControlBlock::two_d
const uint CTL_PFB_TILES      = CTL_DW + 3632; // [16], see PfifoControlBlock::pfb_tiles
// Outputs that carry over: oFog (texture coordinates do not:
// texcoord_carryover_tests show (0, 0, 0, 1) for an unwritten oT0 / oT3).
const uint CARRY_OUTPUTS      = 1u << 5;
const uint IMMEDIATE_DW       = 0x100000 / 4;   // [4096][16] vec4
const uint MAX_IMMEDIATE      = 4096;
const uint SCRATCH_DW         = 0x200000 / 4;  // indices / inline vertex data
const uint MAX_SCRATCH        = 1u << 20;
const uint CTL_VSTATE_COUNT   = CTL_DW + 60;   // registers [15:0], constants [31:16]

// Vertex state versions.  A register version holds the method registers
// 0x0280..0x0B00 (544 dwords), the lights 0x1000..0x1400 (256), the
// current attributes (64), a few raster registers kept with them
// (VSTATE_EXTRA: the texture border colours, ZMIN_MAX_CONTROL and
// ANTI_ALIASING_CONTROL), the back lights' colours 0x0C00..0x0E00 (128),
// the back scene ambient / material 0x17A0..0x17C0 (8) and
// 0x1E20..0x1E40 (8, SET_SPECULAR_PARAMS_BACK); a constant version the
// 192 vertex program constants.  Each draw names the versions it uses
// (EXT_VSTATE).
const uint VSTATE_DW          = 0x600000 / 4;
const uint VSTATE_EXTRA       = 864u;   // [6]: see vstate_index()
const uint MAX_VSTATE         = 256;
const uint VSTATE_REG_DWORDS  = 1016;
const uint VSTATE_CONST_DW    = VSTATE_DW + MAX_VSTATE * VSTATE_REG_DWORDS;
const uint VSTATE_CONST_DWORDS = 768;

// Version-block dword of a method register (~0 when not versioned).
uint vstate_index(uint method) {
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

// Per-draw snapshot fields (DrawStateSnapshot), dword offsets.
const uint DS_SURFACE_FORMAT  = 0;
const uint DS_SURFACE_PITCH   = 1;
const uint DS_COLOR_OFFSET    = 2;
const uint DS_ZETA_OFFSET     = 3;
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
const uint DS_SPEC_FOG_CW1    = 109;
const uint DS_ATTR_OFFSET     = 110;
const uint DS_IMM_ATTR_MASK   = 110;  // immediate draws (no arrays): the attributes their records hold
const uint DS_DRAW_KIND       = 126;  // 0 = arrays, 1 = indexed, 2 = inline, 3 = immediate
const uint DS_FIRST           = 127;  // arrays: first vertex; indexed / inline: first
                                      // vertex scratch dword; immediate: first vertex
// Per-draw extension records (64 dwords each, see EXT_*).
const uint DRAW_EXT_DW        = 0xC0000 / 4;
const uint DRAW_EXT_DWORDS    = 64;
const uint EXT_VSTATE         = 0;    // vertex state versions: registers [15:0],
                                      // constants [31:16]
const uint EXT_TEX_CONTROL1   = 4;    // [4] pitch << 16
const uint EXT_TEX_ADDRESS    = 8;    // [4] wrap modes
const uint EXT_SHADER_STAGES  = 12;   // SET_SHADER_STAGE_PROGRAM
const uint EXT_TRANSFORM_MODE = 13;   // SET_TRANSFORM_EXECUTION_MODE
const uint EXT_PROGRAM_START  = 14;   // SET_TRANSFORM_PROGRAM_START
// Raster operation state (raw method values).
const uint EXT_ALPHA_TEST     = 15;   // SET_ALPHA_TEST_ENABLE
const uint EXT_ALPHA_FUNC     = 16;   // SET_ALPHA_FUNC
const uint EXT_ALPHA_REF      = 17;   // SET_ALPHA_REF
const uint EXT_STENCIL_TEST   = 18;   // SET_STENCIL_TEST_ENABLE
const uint EXT_STENCIL_MASK   = 19;   // SET_STENCIL_MASK (write mask)
const uint EXT_STENCIL_FUNC   = 20;   // SET_STENCIL_FUNC .. _OP_ZPASS (6)
const uint EXT_BLEND_COLOR    = 26;   // SET_BLEND_COLOR
const uint EXT_CULL_ENABLE    = 27;   // SET_CULL_FACE_ENABLE
const uint EXT_CULL_FACE      = 28;   // SET_CULL_FACE
const uint EXT_FRONT_FACE     = 29;   // SET_FRONT_FACE
const uint EXT_CONTROL0       = 30;   // SET_CONTROL0
const uint EXT_ZETA_KIND      = 31;   // 0 = none, 1 = Z16, 2 = Z24S8
const uint EXT_SPEC_FOG_FACTOR= 32;   // [2] SET_SPECULAR_FOG_FACTOR (final combiner C0 / C1)
const uint EXT_TEX_PALETTE    = 34;   // [4] SET_TEXTURE_PALETTE
const uint EXT_TWO_SIDE_LIGHT = 38;   // [0] SET_TWO_SIDE_LIGHT_EN, [1] SET_ZPASS_PIXEL_COUNT_ENABLE
const uint EXT_CLIP_PLANE_MODE= 39;   // SET_SHADER_CLIP_PLANE_MODE
const uint EXT_BUMP_ENV       = 40;   // [3][6] stages 1-3: SET_TEXTURE_SET_BUMP_ENV_MAT
                                      // (4), _SCALE, _OFFSET
const uint EXT_DOT_MAPPING    = 58;   // SET_DOT_RGBMAPPING
const uint EXT_STAGE_INPUT    = 59;   // SET_SHADER_OTHER_STAGE_INPUT
const uint EXT_SHADOW_FUNC    = 60;   // SET_SHADOW_DEPTH_FUNC
const uint EXT_EYE_VECTOR     = 61;   // [3] SET_EYE_VECTOR

// Zeta surface kind from SET_SURFACE_FORMAT [7:4] (1 = Z16, 2 = Z24S8).
uint zeta_kind(uint surface_format) {
    uint z = (surface_format >> 4) & 0xFu;
    return z == 1u || z == 2u ? z : 0u;
}

// Bytes per pixel of a colour surface format (SET_SURFACE_FORMAT [3:0]):
// X1R5G5B5 (1, 2) and R5G6B5 (3) 2, B8 (9) 1, G8B8 (0xA) 2, the rest 4.
uint surface_color_bpp(uint fmt) {
    return fmt <= 3u || fmt == 0xAu ? 2u : fmt == 9u ? 1u : 4u;
}

// Colour surface formats without a stored alpha (X1R5G5B5, R5G6B5,
// X8R8G8B8, B8, G8B8): the blender reads their alpha as one, so the render
// target's alpha is free and marks the pixels a draw wrote (0 as loaded, 1
// once drawn).  The store writes exactly those pixels, which then get the
// format's X bits, whatever their colour.  (Golden: Surface format
// X1R5G5B5_O, pixels drawn with colour 0.)
bool surface_drawn_flag(uint fmt) {
    return (fmt >= 1u && fmt <= 5u) || fmt == 9u || fmt == 0xAu;
}

// Anti-aliasing (SET_SURFACE_FORMAT [15:12]: 0 = CENTER_1, 1 =
// CENTER_CORNER_2, 2 = SQUARE_OFFSET_4): the surface holds 2 × 1 or 2 × 2
// samples per pixel; the clip / clear rectangles and the rasterized
// positions scale by these factors.
uvec2 aa_factor(uint surface_format) {
    uint aa = (surface_format >> 12) & 0xFu;
    return aa == 1u ? uvec2(2u, 1u) : aa == 2u ? uvec2(2u, 2u) : uvec2(1u);
}

uint ds(uint draw, uint field) { return gpu.data[DRAW_STATE_DW + draw * DRAW_STATE_DWORDS + field]; }
uint dext(uint draw, uint field) { return gpu.data[DRAW_EXT_DW + draw * DRAW_EXT_DWORDS + field]; }
#ifndef NV2A_PG_READ_DEFINED   // (the parser reads its copy in shared memory)
uint pg_read(uint method) { return gpu.data[PGRAPH_DW + method / 4]; }
#endif

#ifndef NV2A_WRITABLE
// Draw shaders: the vertex state version of the draw being shaded.
uint g_vstate_regs, g_vstate_consts;
void select_vstate(uint draw) {
    uint v = dext(draw, EXT_VSTATE);
    g_vstate_regs = VSTATE_DW + (v & 0xFFFFu) * VSTATE_REG_DWORDS;
    g_vstate_consts = VSTATE_CONST_DW + (v >> 16) * VSTATE_CONST_DWORDS;
}
uint vs_read(uint method) {
    uint i = vstate_index(method);
    return i != 0xFFFFFFFFu ? gpu.data[g_vstate_regs + i] : pg_read(method);
}

// Fog: the factor of t = fog distance · SET_FOG_PARAMS scale, with the
// SET_FOG_PARAMS bias b, per SET_FOG_MODE.  Fitted to the golden images of
// fog_param_tests and fog_exceptional_value_tests (xemu adds the bias
// outside the exponential and takes abs of the factor):
//   LINEAR     b + t − 1           LINEAR_ABS  b + |d|·scale − 1
//   EXP        2^(16 (t + b − 1.5))   EXP_ABS  2^(−16 |t + b − 1.5|)
//   EXP2 / EXP2_ABS  2^(−32 (t + b − 1.5)²)
// Evaluated per pixel on the interpolated t (the exponential modes differ
// from interpolating the factor; fog_tests' Fog vsh pages).
float fog_curve(float t) {
    float bias = uintBitsToFloat(vs_read(0x09C0u)), scale = uintBitsToFloat(vs_read(0x09C4u));
    uint mode = vs_read(0x029Cu);
    float x = t + bias - 1.5;
    if (mode == 0x0800u) return exp2(16.0 * x);                        // EXP
    if (mode == 0x0802u) return exp2(-16.0 * abs(x));                  // EXP_ABS
    if (mode == 0x0801u || mode == 0x0803u) return exp2(-32.0 * x * x); // EXP2(_ABS)
    if (mode == 0x0804u) t = scale < 0.0 ? -abs(t) : abs(t);            // LINEAR_ABS
    return bias + t - 1.0;                                              // LINEAR 0x2601
}
#endif

// ===================== RAM access ==========================================
// Addresses wrap at the RAM size (a power of two), as the NV2A's do.

#ifdef NV2A_CACHED_RAM_MASK
uint g_ram_mask = 0u;   // (set before any RAM access)
uint ram_mask() { return g_ram_mask; }
#else
uint ram_mask() { return gpu.data[CTL_RAM_SIZE] - 1u; }
#endif

uint ram_read32(uint addr) {
    return ram.d[(addr & ram_mask()) >> 2];
}
uint ram_read16(uint addr) {
    uint a = addr & ram_mask();
    return (ram.d[a >> 2] >> ((a & 2u) * 8u)) & 0xFFFFu;
}
uint ram_read8(uint addr) {
    uint a = addr & ram_mask();
    return (ram.d[a >> 2] >> ((a & 3u) * 8u)) & 0xFFu;
}

#ifdef NV2A_WRITABLE
void ram_write32(uint addr, uint v) {
    ram.d[(addr & ram_mask()) >> 2] = v;
}
#endif

// Exact unorm conversions (bit replication), so that 5/6-bit channels
// expand the way a DAC does: 0 → 0, max → 255.
uint expand5(uint v) { return (v << 3) | (v >> 2); }
uint expand6(uint v) { return (v << 2) | (v >> 4); }
uint expand4(uint v) { return (v << 4) | v; }
