// ---------------------------------------------------------------------------
// nv2a_common.glsl — layout shared by all NV2A shaders (mirrors
// nv2a_vk_renderer.hpp): bindings, buffer offsets, control block fields and
// RAM access.  Define NV2A_WRITABLE before including it in shaders that
// write the buffers (compute); vertex/fragment shaders read only.
// ---------------------------------------------------------------------------

// The push buffer parser's files (this one, nv2a_vsh.glsl, nv2a_fetch.glsl,
// pushbuf_parse.glsl) are also compiled as C++ (nv2a_cpu_pusher.cpp, with
// NV2A_CPP defined, inside a struct): file-scope constants are CONST, and
// what C++ cannot spell goes through the few macros below (defined for C++
// by nv2a_cpu_pusher.cpp).
#ifndef NV2A_CPP
#define CONST const
#define INOUT(T) inout T
#define OUT(T) out T
#define CONST_ARRAY(T, name, n) const T name[n] = T[](
#define CONST_ARRAY_END )
#define XYZ(v) (v).xyz
#define XY(v) (v).xy
#define ZW(v) (v).zw
#define YYYY(v) (v).yyyy
#define ZYXW(v) (v).zyxw
#define SET_XY(v, e) (v).xy = (e)
#define SET_XYZ(v, e) (v).xyz = (e)
// The CPU parser's profiler (XERMU_PUSHER_PROFILE): zones and counters.
#define PROF_ZONE(category)
#define PROF_COUNT(expr)
#define PROF_METHOD(kelvin, method)
#endif

// Specialization constants: use them directly (in run-time expressions),
// never in constant expressions (a `const` initialised from them, which
// glslang emits as OpSpecConstantOp): ANV (Mesa, Intel Xe) fails the
// pipeline (VK_ERROR_UNKNOWN, -13) on those.  The driver folds the run-time
// uses once the constants are specialised (see tk_setup(), nv2a_texel.glsl).
// Check: glslang -H <shader> | grep -c SpecConstantOp prints 0.

#ifdef NV2A_WRITABLE
#define NV2A_ACCESS
#else
#define NV2A_ACCESS readonly
#endif

#ifndef NV2A_CPP   // (C++: the parser's buffer adapters)
// Binding 0: renderer state (PGRAPH registers, control block, draws, VS).
layout(set = 0, binding = 0) NV2A_ACCESS buffer StateBuffer { uint data[]; } gpu;
// Binding 1: guest RAM (64/128/256 MB; size in the control block).
#ifndef NV2A_RAM_QUALIFIER
#define NV2A_RAM_QUALIFIER
#endif
layout(set = 0, binding = 1) NV2A_ACCESS NV2A_RAM_QUALIFIER buffer RamBuffer { uint d[]; } ram;
// Binding 9: the state slot's vertex arena data (nv2a_vertex_arena.hpp): the
// batch's vertex array copies, then its texture decodes' source snapshots.
// Its length, a power of two, grows on demand.
layout(set = 0, binding = 9) readonly buffer VarenaBuffer { uint d[]; } varena;
#endif

// NV2A method offsets, classes and fields (C++ and every shader).
#include "nv2a_regs.h"

// State buffer layout, in dwords.
CONST uint PGRAPH_DW      = 0;
CONST uint CTL_DW         = 0x08000 / 4;
CONST uint DRAW_CMD_DW    = 0x10000 / 4;
CONST uint DRAW_STATE_DW  = 0x20000 / 4;
CONST uint VS_PROGRAM_DW  = 0xA0000 / 4;           // 136 slots × 4 dwords
CONST uint VS_CONST_DW    = VS_PROGRAM_DW + 136 * 4; // 192 × vec4
// The batch's vertex program versions (pushbuf_parse.glsl snapshot_vprog()):
// the 136 slots as a program draw found them, MAX_VPROG copies after the
// constants (to byte 0xAF480).  Each program draw names its version
// (EXT_VPROG); run_program() reads the one at g_vsh_program.
CONST uint VPROG_DWORDS   = 136 * 4;
CONST uint VPROG_DW       = VS_PROGRAM_DW + 0x800;     // (byte 0xA2000)
CONST uint MAX_VPROG      = 25;
uint vprog_base(uint v) { return VPROG_DW + v * VPROG_DWORDS; }
uint g_vsh_program = VS_PROGRAM_DW;   // the slots run_program() runs
// The batch's drawn surface rows, one dword each (row y at y % MAX_ROWS):
// the load pass zeroes them, every live fragment sets its row, the store
// pass skips the rows still 0 (nothing to write back there).
CONST uint ROWS_DRAWN_DW  = VS_PROGRAM_DW + 0x4000;   // (byte 0xB0000)
CONST uint MAX_ROWS       = 4096;
CONST uint MAX_DRAWS      = 1024;
// Per draw, after the draw commands: carryover slot [2:0], value buffer
// [3], outputs initialised from the carried values [31:16].
CONST uint DRAW_CARRY_DW  = DRAW_CMD_DW + MAX_DRAWS * 4;
CONST uint DRAW_STATE_DWORDS = 128;

// Current vertex attribute values (SET_VERTEX_DATA*), 16 × vec4, kept by
// the parser after the method registers.
CONST uint CUR_ATTR_DW    = PGRAPH_DW + 2048;

// Control block fields (PfifoControlBlock).
CONST uint CTL_DMA_PUT        = CTL_DW + 0;
CONST uint CTL_DMA_GET        = CTL_DW + 1;
CONST uint CTL_DMA_BASE       = CTL_DW + 2;
CONST uint CTL_RAMHT          = CTL_DW + 3;
CONST uint CTL_PRAMIN_BASE    = CTL_DW + 4;
CONST uint CTL_PCRTC_START    = CTL_DW + 5;
CONST uint CTL_DISPLAY_WIDTH  = CTL_DW + 6;
CONST uint CTL_DISPLAY_HEIGHT = CTL_DW + 7;
CONST uint CTL_DISPLAY_PITCH  = CTL_DW + 8;
CONST uint CTL_DISPLAY_BPP    = CTL_DW + 9;
CONST uint CTL_SUBROUTINE     = CTL_DW + 10;
CONST uint CTL_DRAW_COUNT     = CTL_DW + 11;
CONST uint CTL_REF            = CTL_DW + 12;
CONST uint CTL_SEM_CTX        = CTL_DW + 13;
CONST uint CTL_SEM_OFFSET     = CTL_DW + 14;
CONST uint CTL_NOTIFIER       = CTL_DW + 15;   // [8]
CONST uint CTL_SUBCHAN_CLASS  = CTL_DW + 23;   // [8]
CONST uint CTL_VS_PROGRAM_POS = CTL_DW + 31;
CONST uint CTL_VS_CONST_POS   = CTL_DW + 32;
CONST uint CTL_STATUS         = CTL_DW + 33;
CONST uint CTL_BATCH_HAS_DRAWS= CTL_DW + 34;
CONST uint CTL_BATCH_SURFACE  = CTL_DW + 35;   // [7]
CONST uint CTL_DISPATCH       = CTL_DW + 42;   // [3]
CONST uint CTL_PGRAPH_REF     = CTL_DW + 45;
CONST uint CTL_STAT_METHODS   = CTL_DW + 46;
CONST uint CTL_STAT_DRAWS     = CTL_DW + 47;
CONST uint CTL_STAT_CLEARS    = CTL_DW + 48;
CONST uint CTL_STAT_BATCHES   = CTL_DW + 49;
CONST uint CTL_DIRTY_COUNT    = CTL_DW + 50;
CONST uint CTL_PARTIAL_METHOD = CTL_DW + 51;
CONST uint CTL_PARTIAL_COUNT  = CTL_DW + 52;
CONST uint CTL_PENDING_FIRST  = CTL_DW + 53;
CONST uint CTL_PENDING_COUNT  = CTL_DW + 54;
CONST uint CTL_ERROR          = CTL_DW + 55;
CONST uint CTL_REF_SEEN       = CTL_DW + 56;
CONST uint CTL_RAM_SIZE       = CTL_DW + 57;
CONST uint CTL_PENDING_KIND   = CTL_DW + 58;
CONST uint CTL_SCRATCH_COUNT  = CTL_DW + 59;
CONST uint CTL_VSTATE_COUNT   = CTL_DW + 60;   // registers [15:0], constants [31:16]
CONST uint CTL_DISPLAY_FORMAT = CTL_DW + 61;
CONST uint CTL_LOOP_BUDGET    = CTL_DW + 62; // see PfifoControlBlock::loop_budget
CONST uint CTL_CLEAR_SLOTS    = CTL_DW + 63; // see PfifoControlBlock::clear_slots
CONST uint CTL_DIRTY          = CTL_DW + 64;   // [MAX_DIRTY][2]
CONST uint MAX_DIRTY          = 1024;
CONST uint CTL_CLEAR          = CTL_DW + 2112; // [16], see PfifoControlBlock::clear
CONST uint CTL_PGRAPH_SURFACE = CTL_DW + 2128;
CONST uint CTL_TRAP_PENDING   = CTL_DW + 2129;
CONST uint CTL_TRAP_ADDR      = CTL_DW + 2130;
CONST uint CTL_TRAP_DATA      = CTL_DW + 2131;
CONST uint CTL_DMA_LIMIT      = CTL_DW + 2132;
CONST uint CTL_IMM_COUNT      = CTL_DW + 2133;
CONST uint CTL_BATCH_ZETA     = CTL_DW + 2134; // [4] offset, pitch, kind, used
CONST uint CTL_CACHE1_HEAD    = CTL_DW + 2138; // see PfifoControlBlock::cache1
CONST uint CTL_CACHE1_COUNT   = CTL_DW + 2139;
CONST uint CTL_CACHE1         = CTL_DW + 2140; // [CACHE1_DEPTH][3]
CONST uint CACHE1_DEPTH       = 128u;
CONST uint CTL_OVERLAY        = CTL_DW + 2524; // [12], see Nv2aVkRenderer::set_overlay
CONST uint CTL_IMM_ATTR_MASK  = CTL_DW + 2536; // see PfifoControlBlock::imm_attr_mask
CONST uint CTL_ZPASS_COUNT    = CTL_DW + 2537; // see PfifoControlBlock::zpass_count
CONST uint CTL_GAMMA_ENABLE   = CTL_DW + 2538; // see PfifoControlBlock::gamma_enable
CONST uint CTL_GAMMA          = CTL_DW + 2539; // [256] 0x00RRGGBB
CONST uint CTL_IMM_CARRY      = CTL_DW + 2795; // see PfifoControlBlock::imm_carry
CONST uint CTL_IMM_LOOP       = CTL_DW + 2796; // see PfifoControlBlock::imm_loop
// Vertex output carryover (see PfifoControlBlock::carry_slot and the
// parser's carry_* functions).
CONST uint CTL_CARRY_SLOT     = CTL_DW + 2800;
CONST uint CTL_CARRY_PARITY   = CTL_DW + 2801;
CONST uint CTL_CARRY_FLAGS    = CTL_DW + 2802;
CONST uint CTL_CARRY_PROG     = CTL_DW + 2803; // [2] cached program start, its written outputs
CONST uint CTL_CARRY_OWNER    = CTL_DW + 2805; // [6]
CONST uint CTL_ATTR_CARRY_MASK = CTL_DW + 2811;
// The pending indexed draw's smallest / largest stream vertex index so far
// (PfifoControlBlock::pending_index): the RAM pages its vertex arrays read
// (Nv2aTexCache::watch_sources, from the draw's extension record).  Empty:
// MIN > MAX.
CONST uint CTL_PENDING_MIN_INDEX = CTL_DW + 2812;
CONST uint CTL_PENDING_MAX_INDEX = CTL_DW + 2813;
CONST uint CTL_JMP_SHADOW    = CTL_DW + 2814; // see PfifoControlBlock::jmp_shadow
CONST uint CTL_DATA_SHADOW   = CTL_DW + 2815;
CONST uint CTL_CARRY_VALUES   = CTL_DW + 2816; // [2][6][16] vec4
CONST uint CTL_ATTR_CARRY     = CTL_DW + 3584; // [16]
CONST uint CTL_2D             = CTL_DW + 3600; // [32], see PfifoControlBlock::two_d
CONST uint CTL_PFB_TILES      = CTL_DW + 3632; // [16], see PfifoControlBlock::pfb_tiles
CONST uint CTL_EVAL           = CTL_DW + 3648; // [8], see PfifoControlBlock::evaluator
CONST uint CTL_S0_JUMPS       = CTL_DW + 3656; // see PfifoControlBlock::stat_s0
CONST uint CTL_S0_CALLS       = CTL_DW + 3657;
CONST uint CTL_S0_RETURNS     = CTL_DW + 3658;
CONST uint CTL_S0_REPORTS     = CTL_DW + 3659;
CONST uint CTL_S0_REPORTS_ZPASS = CTL_DW + 3660;
CONST uint CTL_S0_REPORT_DRAWS  = CTL_DW + 3661;
CONST uint CTL_S0_REPORT_LAST   = CTL_DW + 3662;
CONST uint CTL_S0_BATCH_END     = CTL_DW + 3663; // why the dispatch's batch ended (BE_*, pushbuf_parse.glsl)
// Parser work the renderer turned off (CPU -> GPU): [0] the per-draw texture
// records (XERMU_VK_TEXREC=0).  See PfifoControlBlock::opt_off.
CONST uint CTL_OPT_OFF        = CTL_DW + 3664;
CONST uint CTL_PTIMER_LO      = CTL_DW + 3665; // see PfifoControlBlock::ptimer_lo
CONST uint CTL_PTIMER_HI      = CTL_DW + 3666;
CONST uint CTL_CXT_COUNT      = CTL_DW + 3667; // see PfifoControlBlock::cxt_count
CONST uint CTL_CXT_LIST       = CTL_DW + 3668; // [128][2]: draw, stream vertices
CONST uint CTL_DMA_ERROR      = CTL_DW + 3924; // see PfifoControlBlock::dma_error
CONST uint CTL_GPU_COST       = CTL_DW + 3925; // see PfifoControlBlock::gpu_cost
CONST uint GPU_COST_ESTIMATE  = 1;    // CTL_GPU_COST: draws priced by the surface clip's area
CONST uint GPU_COST_COUNTS    = 2;    // and by the pixels the GPU counts (EXT_COST_*)
// DMA pusher errors (NV_PFIFO_CACHE1_DMA_STATE [31:29], envytools).
CONST uint DMA_ERROR_CALL_SUBR_ACTIVE  = 1u;
CONST uint DMA_ERROR_RET_SUBR_INACTIVE = 3u;
CONST uint DMA_ERROR_INVALID_CMD       = 4u;
CONST uint DMA_ERROR_MEM_FAULT         = 6u;
CONST uint CXT_LIST_MAX       = 128u;
CONST uint CTL_CLEAR_LIST     = CTL_DW + 4096; // [255][16], see PfifoControlBlock::clear_list
// Outputs that carry over: oFog (texture coordinates do not:
// texcoord_carryover_tests show (0, 0, 0, 1) for an unwritten oT0 / oT3).
CONST uint CARRY_OUTPUTS      = 1u << 5;
CONST uint IMMEDIATE_DW       = 0x110000 / 4;   // [3840][16] vec4
CONST uint SCRATCH_DW         = 0x200000 / 4;  // indices / inline vertex data
// (The immediate vertices end where the scratch starts: 4096 of them ran
// 256 into it.)
CONST uint MAX_IMMEDIATE      = (SCRATCH_DW - IMMEDIATE_DW) / 64u;
CONST uint MAX_SCRATCH        = 1u << 20;

// Vertex state versions.  A register version holds the method registers
// 0x0280..0x0B00 (544 dwords), the lights 0x1000..0x1400 (256), the
// current attributes (64), a few raster registers kept with them (the
// texture border colours, ZMIN_MAX_CONTROL and ANTI_ALIASING_CONTROL), the
// back lights' colours 0x0C00..0x0E00 (128), the back scene ambient /
// material 0x17A0..0x17C0 (8) and 0x1E20..0x1E40 (8,
// SET_SPECULAR_PARAMS_BACK), and two raster registers read per pixel: the
// polygon stipple 0x147C..0x1500 (control and 32 pattern rows) and
// SET_LOGIC_OP 0x17C0; a constant version the 192 vertex program
// constants.  Each draw names the versions it uses (EXT_VSTATE).
// A version's block is the method range 0x0280..0x1E40 itself, a dword per
// method: the register of method m is dword m / 4 from the block's base
// (vstate_base(): where method 0 would be), with no range tests and no
// table; the current attributes take the unused slots of methods
// 0x0B00..0x0C00.  The block's other dwords (760 of 1776) are not written.
CONST uint VSTATE_DW          = 0x600000 / 4;
CONST uint MAX_VSTATE         = 256;
CONST uint VSTATE_FIRST_METHOD = NV097_SET_COMBINER_ALPHA_ICW + 4u * NV097_COMBINER_STAGES;   // 0x0280
CONST uint VSTATE_FIRST       = VSTATE_FIRST_METHOD / 4u;      // the block's first dword
CONST uint VSTATE_REG_DWORDS  = NV097_SET_COMBINER_COLOR_OCW / 4u - VSTATE_FIRST;   // 1776
// Dword of method 0 in register version v's block (its first dword is at
// VSTATE_FIRST from here).
uint vstate_base(uint v) { return VSTATE_DW + v * VSTATE_REG_DWORDS - VSTATE_FIRST; }
// Constant versions are paged: a version is a table of VCONST_PAGES page
// numbers (VSTATE_PTAB_DW, VSTATE_PTAB_DWORDS each), a page 16 constants
// (VCONST_PAGE_DWORDS) in the page pool at VSTATE_CONST_DW (room for every
// page of MAX_VSTATE versions).  A new version copies only the pages that
// changed since the previous one (a title updating a few constants per
// draw copied all 192 for each).
CONST uint VSTATE_CONST_DW    = VSTATE_DW + MAX_VSTATE * VSTATE_REG_DWORDS;
CONST uint VSTATE_CONST_DWORDS = 768;
CONST uint VCONST_PAGES       = 12u;
CONST uint VCONST_PAGE_DWORDS = 64u;
CONST uint VSTATE_PTAB_DW     = VSTATE_CONST_DW + MAX_VSTATE * VSTATE_CONST_DWORDS;
CONST uint VSTATE_PTAB_DWORDS = 16u;
// Per-draw texture records (nv2a_texlayout.glsl nv_texrec()): TEXREC_DWORDS
// (20) dwords per stage, four stages per draw, after the vertex state.
CONST uint TEXREC_DW          = VSTATE_PTAB_DW + MAX_VSTATE * VSTATE_PTAB_DWORDS;   // (byte 0x880000)
CONST uint TEXREC_DWORDS      = 20u;
CONST uint TEXREC_STRIDE      = 4u;    // a cube face's stride
CONST uint TEXREC_LEVEL       = 5u;    // + level: its address (face 0)
// The vertex arena (nv2a_vertex_arena.hpp), after the state (byte 0x8D0000
// of a slot): per draw a mask of the attributes taken from it and their
// bases; the copied vertex array bytes are binding 9's (varena).  Only the
// draws' fetch reads it (NV2A_VERTEX_ARENA), never the parser, and the
// texture decodes (NV2A_TEXCACHE_DECODE) their snapshots.
CONST uint VARENA_DW          = TEXREC_DW + MAX_DRAWS * 4u * TEXREC_DWORDS;   // (byte 0x8D0000)
CONST uint VARENA_MASK_DW     = VARENA_DW;
CONST uint VARENA_BASE_DW     = VARENA_DW + MAX_DRAWS;
// Dword of constant i (0..191) of the version whose page table is at `tab`.
uint vconst_dword(uint tab, uint i) {
    return VSTATE_CONST_DW + gpu.data[tab + (i >> 4)] * VCONST_PAGE_DWORDS + (i & 15u) * 4u;
}

// Whether a method register is versioned (in the vertex state).
bool vstate_has(uint method) {
    return (method >= VSTATE_FIRST_METHOD && method < NV097_SET_TRANSFORM_PROGRAM) ||
           (method >= NV097_SET_LIGHT && method < NV097_LIGHT_N(NV097_SET_LIGHT, NV097_LIGHTS)) ||
           (method >= NV097_SET_TEXTURE_BORDER_COLOR &&
            method < NV097_TEX(NV097_SET_TEXTURE_BORDER_COLOR, NV097_TEXTURE_STAGES) &&
            ((method - NV097_SET_TEXTURE_BORDER_COLOR) & (NV097_TEXTURE_STRIDE - 1u)) == 0u) ||
           method == NV097_SET_ZMIN_MAX_CONTROL || method == NV097_SET_SMOOTHING_CONTROL ||
           (method >= NV097_SET_BACK_LIGHT && method < NV097_BACK_LIGHT_N(NV097_SET_BACK_LIGHT, NV097_LIGHTS)) ||
           (method >= NV097_SET_BACK_SCENE_AMBIENT_COLOR && method < NV097_SET_TWO_SIDE_LIGHT_EN) ||
           (method >= NV097_SET_SPECULAR_FOG_FACTOR && method < NV097_SET_COMBINER_COLOR_OCW) ||
           (method >= NV097_SET_STIPPLE_CONTROL && method < NV097_SET_VERTEX3F);
}
// Whether a write that changes a method register makes a new version: the
// versioned registers but those the draw's own record holds (alpha test,
// blend, depth, stencil, colour mask, cull face: DRAW_COPY in
// pushbuf_parse.glsl), which the shaders read there.  (Their dwords in a
// version are whatever the registers held when it was made.)
bool vstate_tracks(uint method) {
    return vstate_has(method) &&
           !((method >= NV097_SET_ALPHA_TEST_ENABLE && method <= NV097_SET_DEPTH_TEST_ENABLE) ||
             method == NV097_SET_STENCIL_TEST_ENABLE ||
             (method >= NV097_SET_ALPHA_FUNC && method <= NV097_SET_STENCIL_OP_ZPASS) ||
             method == NV097_SET_CULL_FACE || method == NV097_SET_FRONT_FACE);
}
// A versioned method register's dword from its version's vstate_base().
uint vstate_index(uint method) { return method >> 2; }
CONST uint VSTATE_CUR_ATTR    = NV097_SET_TRANSFORM_PROGRAM / 4u;   // (as a vstate_index(): 16 x vec4)

// Per-draw snapshot fields (DrawStateSnapshot), dword offsets.
CONST uint DS_SURFACE_FORMAT  = 0;
CONST uint DS_SURFACE_PITCH   = 1;
CONST uint DS_COLOR_OFFSET    = 2;
CONST uint DS_ZETA_OFFSET     = 3;
CONST uint DS_COMBINER_CONTROL= 20;
CONST uint DS_COLOR_ICW       = 21;
CONST uint DS_COLOR_OCW       = 29;
CONST uint DS_ALPHA_ICW       = 37;
CONST uint DS_ALPHA_OCW       = 45;
CONST uint DS_TEX_OFFSET      = 53;
CONST uint DS_TEX_FORMAT      = 57;
CONST uint DS_TEX_CONTROL0    = 61;
CONST uint DS_TEX_FILTER      = 65;
CONST uint DS_TEX_IMAGE_RECT  = 69;
CONST uint DS_ATTR_FORMAT     = 73;
CONST uint DS_STREAM_COUNT    = 89;
CONST uint DS_PRIMITIVE       = 90;
CONST uint DS_FACTOR0         = 91;
CONST uint DS_FACTOR1         = 99;
CONST uint DS_FOG_COLOR       = 107;
CONST uint DS_SPEC_FOG_CW0    = 108;
CONST uint DS_SPEC_FOG_CW1    = 109;
CONST uint DS_ATTR_OFFSET     = 110;
CONST uint DS_IMM_ATTR_MASK   = 110;  // immediate draws (no arrays): the attributes their records hold
CONST uint DS_DRAW_KIND       = 126;  // 0 = arrays, 1 = indexed, 2 = inline, 3 = immediate
CONST uint DS_FIRST           = 127;  // arrays: first vertex; indexed / inline: first
                                      // vertex scratch dword; immediate: first vertex
// Per-draw extension records (64 dwords each, see EXT_*).
CONST uint DRAW_EXT_DW        = 0xC0000 / 4;
CONST uint DRAW_EXT_DWORDS    = 80;
CONST uint EXT_VSTATE         = 0;    // vertex state versions: registers [15:0],
                                      // constants [31:16]
CONST uint EXT_TEX_CONTROL1   = 4;    // [4] pitch << 16
CONST uint EXT_TEX_ADDRESS    = 8;    // [4] wrap modes
CONST uint EXT_SHADER_STAGES  = 12;   // SET_SHADER_STAGE_PROGRAM
CONST uint EXT_TRANSFORM_MODE = 13;   // SET_TRANSFORM_EXECUTION_MODE
CONST uint EXT_PROGRAM_START  = 14;   // SET_TRANSFORM_PROGRAM_START
// Raster operation state (raw method values).
CONST uint EXT_ALPHA_TEST     = 15;   // SET_ALPHA_TEST_ENABLE
CONST uint EXT_ALPHA_FUNC     = 16;   // SET_ALPHA_FUNC
CONST uint EXT_ALPHA_REF      = 17;   // SET_ALPHA_REF
CONST uint EXT_STENCIL_TEST   = 18;   // SET_STENCIL_TEST_ENABLE
CONST uint EXT_STENCIL_MASK   = 19;   // SET_STENCIL_MASK (write mask)
CONST uint EXT_STENCIL_FUNC   = 20;   // SET_STENCIL_FUNC .. _OP_ZPASS (6)
CONST uint EXT_BLEND_COLOR    = 26;   // SET_BLEND_COLOR
CONST uint EXT_CULL_ENABLE    = 27;   // SET_CULL_FACE_ENABLE
CONST uint EXT_CULL_FACE      = 28;   // SET_CULL_FACE
CONST uint EXT_FRONT_FACE     = 29;   // SET_FRONT_FACE
CONST uint EXT_CONTROL0       = 30;   // SET_CONTROL0
CONST uint EXT_ZETA_KIND      = 31;   // 0 = none, 1 = Z16, 2 = Z24S8
CONST uint EXT_SPEC_FOG_FACTOR= 32;   // [2] SET_SPECULAR_FOG_FACTOR (final combiner C0 / C1)
CONST uint EXT_TEX_PALETTE    = 34;   // [4] SET_TEXTURE_PALETTE
CONST uint EXT_TWO_SIDE_LIGHT = 38;   // [0] SET_TWO_SIDE_LIGHT_EN, [1] SET_ZPASS_PIXEL_COUNT_ENABLE
CONST uint EXT_CLIP_PLANE_MODE= 39;   // SET_SHADER_CLIP_PLANE_MODE
CONST uint EXT_BUMP_ENV       = 40;   // [3][6] stages 1-3: SET_TEXTURE_SET_BUMP_ENV_MAT
                                      // (4), _SCALE, _OFFSET
CONST uint EXT_DOT_MAPPING    = 58;   // SET_DOT_RGBMAPPING
CONST uint EXT_STAGE_INPUT    = 59;   // SET_SHADER_OTHER_STAGE_INPUT
CONST uint EXT_SHADOW_FUNC    = 60;   // SET_SHADOW_DEPTH_FUNC
CONST uint EXT_EYE_VECTOR     = 61;   // [3] SET_EYE_VECTOR
CONST uint EXT_INDEX_MIN      = 64;   // indexed draws: smallest / largest stream
CONST uint EXT_INDEX_MAX      = 65;   // vertex index (MIN > MAX: none)
CONST uint EXT_VPROG          = 66;   // program draws: their vertex program version
// The GPU time model's pixel counts (CTL_GPU_COST = GPU_COST_COUNTS): the
// parse writes the draw's rates (nv2a_cost.glsl, 1/1024 ns a pixel) and
// zeroes the counts, the fragment shader (OPT_COST) counts its pixels.
CONST uint EXT_COST_TEX       = 67;   // texturing, per pixel textured
CONST uint EXT_COST_ROP       = 68;   // the ROP, per pixel written
CONST uint EXT_COST_KILLED    = 69;   // pixels textured, then failed the alpha test
CONST uint EXT_COST_PASSED    = 70;   // pixels past the alpha, depth and stencil tests

// Zeta surface kind from SET_SURFACE_FORMAT [7:4] (1 = Z16, 2 = Z24S8).
uint zeta_kind(uint surface_format) {
    uint z = NV_GET(surface_format, NV097_SET_SURFACE_FORMAT_ZETA);
    return z == NV097_SET_SURFACE_FORMAT_ZETA_Z16 || z == NV097_SET_SURFACE_FORMAT_ZETA_Z24S8 ? z : 0u;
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
    uint aa = NV_GET(surface_format, NV097_SET_SURFACE_FORMAT_ANTI_ALIASING);
    return aa == NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_CENTER_CORNER_2 ? uvec2(2u, 1u) : aa == NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_SQUARE_OFFSET_4 ? uvec2(2u, 2u) : uvec2(1u);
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
    g_vstate_regs = vstate_base(v & 0xFFFFu);
    g_vstate_consts = VSTATE_PTAB_DW + (v >> 16) * VSTATE_PTAB_DWORDS;   // (its page table)
    g_vsh_program = vprog_base(dext(draw, EXT_VPROG));
}
uint vs_read(uint method) {
    return vstate_tracks(method) ? gpu.data[g_vstate_regs + vstate_index(method)] : pg_read(method);
}
// Word n after a method the vertex state holds (the register of method
// + 4 * n: a matrix's elements, a per-stage array's entries), without
// vs_read()'s test that the method is versioned.
// (test_nv2a_xform checks every run the shaders read this way.)
uint vs_reg(uint method, uint n) { return gpu.data[g_vstate_regs + vstate_index(method) + n]; }

// Fog: x = t + b − 1.5 for t = fog distance · SET_FOG_PARAMS scale and b
// the SET_FOG_PARAMS bias, rounded down to 1/4096.
float fog_x(float t) { return t + uintBitsToFloat(vs_read(NV097_SET_FOG_PARAMS)) - 1.5f; }

// The exponential modes' factors at x = −j/64, in 1/255 (round(255 · 2^(−j/4))
// for EXP / EXP_ABS, round(255 · 2^(−32 (j/64)²)) for EXP2 / EXP2_ABS).
CONST_ARRAY(uint, NV_FOG_EXP, 33)
    255u, 214u, 180u, 152u, 128u, 107u, 90u, 76u, 64u, 54u, 45u, 38u, 32u, 27u, 23u, 19u, 16u,
    13u, 11u, 9u, 8u, 7u, 6u, 5u, 4u, 3u, 3u, 2u, 2u, 2u, 1u, 1u, 1u
CONST_ARRAY_END;
CONST_ARRAY(uint, NV_FOG_EXP2, 33)
    255u, 254u, 250u, 243u, 234u, 223u, 210u, 196u, 180u, 164u, 148u, 132u, 117u, 102u, 88u, 75u, 64u,
    53u, 44u, 36u, 29u, 23u, 19u, 15u, 11u, 9u, 7u, 5u, 4u, 3u, 2u, 1u, 1u
CONST_ARRAY_END;

// The 8-bit fog factor of t per SET_FOG_MODE, from k = x · 4096 (hardware,
// Fog_eye_space_W FactorCurves: the factor at every k of 0 .. 2047 for EXP,
// EXP2 and LINEAR; FogCoordFF; Fog_param VshFogGrad-*):
//   LINEAR      (clamp(k + 2048, 0, 4096) + 1) · 255 / 4096, rounded down;
//               LINEAR_ABS takes |t| (−|t| for a negative scale).
//   EXP         255 for k ≥ 0, else the EXP table at −k.
//   EXP_ABS     the EXP table at |k|; EXP2 / EXP2_ABS the EXP2 table at |k|.
// A table holds the factor every 64 steps of k; between two entries it is
// interpolated linearly, rounded half up; 0 from |k| = 2048 (x = −1/2) on.
// So the curves step on a coarse grid where they are flat (EXP: 1 level per
// 64 steps of k from k 1249 on).  An EXP2 k rounded down makes x = ±1/6
// differ by a level (FogCoordFF ±10: 137 and 138).  Also: Fog_param
// FogParam*-lin (0.01 steps), Fog_exceptional_value FogQuant-linear
// ((k + 0.75) / 255 reads k), InfNaNMul-fog_x (EXP 2^-2 reads 64, EXP2
// 2^-0.5 180) and INF-FogExc-exp (bias 1, multiplier 0: x = −1/2 reads 0).
uint fog_factor8(float t) {
    uint mode = vs_read(NV097_SET_FOG_MODE);
    if (mode == NV097_SET_FOG_MODE_V_LINEAR_ABS)
        t = uintBitsToFloat(vs_read(NV097_SET_FOG_PARAMS_SCALE)) < 0.0f ? -abs(t) : abs(t);
    int k = int(floor(clamp(fog_x(t), -1.0f, 1.0f) * 4096.0f));
    if (mode < NV097_SET_FOG_MODE_V_EXP || mode > NV097_SET_FOG_MODE_V_EXP2_ABS)
        return uint(clamp(k + 2048, 0, 4096) + 1) * 255u >> 12;              // LINEAR, LINEAR_ABS
    if (mode == NV097_SET_FOG_MODE_V_EXP && k >= 0) return 255u;
    uint a = uint(abs(k)), j = a >> 6, m = a & 63u;
    if (a >= 2048u) return 0u;
    bool e2 = mode == NV097_SET_FOG_MODE_V_EXP2 || mode == NV097_SET_FOG_MODE_V_EXP2_ABS;
    uint n0 = e2 ? NV_FOG_EXP2[j] : NV_FOG_EXP[j], n1 = e2 ? NV_FOG_EXP2[j + 1u] : NV_FOG_EXP[j + 1u];
    return n0 - ((n0 - n1) * m + 31u) / 64u;
}
#endif

// ===================== Reciprocal ==========================================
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

// ===================== RAM access ==========================================
// Addresses wrap at the RAM size (a power of two), as the NV2A's do.

#ifdef NV2A_CACHED_RAM_MASK
uint g_ram_mask = 0u;   // (set before any RAM access)
uint ram_mask() { return g_ram_mask; }
#else
uint ram_mask() { return gpu.data[CTL_RAM_SIZE] - 1u; }
#endif

#ifdef NV2A_TEXCACHE_DECODE
// The decode job's source snapshot (Nv2aTexCache::Snapshots): its texture
// bytes [g_snap_lo, + g_snap_n) and palette [g_pal_lo, + g_pal_n) (dword
// aligned) as copied at the parse, at dwords g_snap_dw / g_pal_dw of the
// vertex arena's data (varena); n = 0: guest RAM.
uint g_snap_lo = 0u, g_snap_n = 0u, g_snap_dw = 0u, g_pal_lo = 0u, g_pal_n = 0u, g_pal_dw = 0u;
#ifdef NV2A_TEXCACHE_SURFACE
// Else a resident render target's RAM [g_surf_lo, + g_surf_n) (n = 0:
// none), rebuilt from the target (texdecode.comp.glsl).
uint g_surf_lo = 0u, g_surf_n = 0u;
uint tc_surface_read32(uint a);
#endif
#endif
uint ram_read32(uint addr) {
#ifdef NV2A_TEXCACHE_DECODE
    uint a = addr & ram_mask();
    if (a - g_snap_lo < g_snap_n) return varena.d[g_snap_dw + ((a - g_snap_lo) >> 2)];
    if (a - g_pal_lo < g_pal_n) return varena.d[g_pal_dw + ((a - g_pal_lo) >> 2)];
#ifdef NV2A_TEXCACHE_SURFACE
    if (a - g_surf_lo < g_surf_n) return tc_surface_read32(a & ~3u);
#endif
#endif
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

// An n-bit unsigned normalized value as float (vertex attribute bytes and
// shorts): v / (2^n - 1) rounded toward zero, never above it (1 <= n <= 16;
// v masked to n bits): 0 -> +0, the maximum -> 1.0.  The console truncates
// (Emusyne hardware research, raddad772: fetch, UB 80h reads 3F008080, not
// the nearest 3F008081; tx_current, SET_VERTEX_DATA4UB the same).  Integers
// only, so that the GPU parser, the draws and the CPU pusher (this source
// compiled as C++) produce the same bits: Vulkan allows 2.5 ULP for a float
// division.  test_nv2a_unorm checks it for every n and v.
// v / (2^n - 1) = 0.vvvv... in binary (v repeated every n bits): rotate v
// so that its leading one comes first; the top 24 of 32 bits of the
// repeated rotation are the significand, the rest is dropped.
float nv_unorm_to_float(uint v, uint n) {
    uint mask = (1u << n) - 1u;
    v &= mask;
    if (v == 0u) return 0.0f;
    if (v == mask) return 1.0f;
    uint z = n - 1u - uint(findMSB(v));               // zero bits before the leading one
    uint r = z == 0u ? v : (((v << z) | (v >> (n - z))) & mask);
    uint w = 0u;
    for (uint s = 32u; s > 0u; s -= (s < n ? s : n))  // 32 bits of r repeated, from the top
        w |= s >= n ? r << (s - n) : r >> (n - s);
    uint e = 126u - z;                                // biased exponent of 2^-(z + 1)
    return uintBitsToFloat((e << 23) | ((w >> 8) & 0x7FFFFFu));
}
// A signed short as a normalized attribute (NORMAL3S, array type S1):
// (2s + 1) / 65535 toward zero, so -32768 -> -1.0 and 32767 -> 1.0, and 0 is
// not 0 (Emusyne hardware research, raddad772: arl_s1, fetch, tx_current).
float nv_s1_to_float(int s) {
    int t = 2 * s + 1;
    float f = nv_unorm_to_float(uint(t < 0 ? -t : t), 16u);
    return t < 0 ? -f : f;
}
