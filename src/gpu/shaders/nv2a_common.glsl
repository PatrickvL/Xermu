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
#endif

// NV097 (PGRAPH) method offsets: one place for every shader and the C++
// builds (every includer takes this header first), ordered by value.
CONST uint NV097_NO_OPERATION                     = 0x0100;
CONST uint NV097_SET_FLIP_READ                    = 0x0120;
CONST uint NV097_SET_FLIP_WRITE                   = 0x0124;
CONST uint NV097_SET_FLIP_MODULO                  = 0x0128;
CONST uint NV097_FLIP_INCREMENT_WRITE             = 0x012C;
CONST uint NV097_FLIP_STALL                       = 0x0130;
CONST uint NV097_SET_CONTEXT_DMA_COLOR            = 0x0194;
CONST uint NV097_SET_CONTEXT_DMA_ZETA             = 0x0198;
CONST uint NV097_SET_CONTEXT_DMA_SEMAPHORE        = 0x01A4;
CONST uint NV097_SET_CONTEXT_DMA_REPORT           = 0x01A8;
CONST uint NV097_SET_SURFACE_CLIP_HORIZONTAL      = 0x0200;
CONST uint NV097_SET_SURFACE_CLIP_VERTICAL        = 0x0204;
CONST uint NV097_SET_SURFACE_FORMAT               = 0x0208;
CONST uint NV097_SET_SURFACE_PITCH                = 0x020C;
CONST uint NV097_SET_SURFACE_COLOR_OFFSET         = 0x0210;
CONST uint NV097_SET_SURFACE_ZETA_OFFSET          = 0x0214;
CONST uint NV097_SET_COMBINER_ALPHA_ICW           = 0x0260;
CONST uint NV097_SET_COMBINER_SPECULAR_FOG_CW0    = 0x0288;
CONST uint NV097_SET_COMBINER_SPECULAR_FOG_CW1    = 0x028C;
CONST uint NV097_SET_CONTROL0                     = 0x0290;
CONST uint NV097_SET_LIGHT_CONTROL                = 0x0294;
CONST uint NV097_SET_COLOR_MATERIAL               = 0x0298;
CONST uint NV097_SET_FOG_MODE                     = 0x029C;
CONST uint NV097_SET_FOG_GEN_MODE                 = 0x02A0;
CONST uint NV097_SET_FOG_GEN_MODE_P               = 0x02A0;
CONST uint NV097_SET_FOG_ENABLE                   = 0x02A4;
CONST uint NV097_SET_FOG_ENABLE_P                 = 0x02A4;
CONST uint NV097_SET_FOG_COLOR                    = 0x02A8;
CONST uint NV097_SET_WINDOW_CLIP_TYPE             = 0x02B4;
CONST uint NV097_SET_WINDOW_CLIP_HORIZONTAL       = 0x02C0;
CONST uint NV097_SET_WINDOW_CLIP_VERTICAL         = 0x02E0;
CONST uint NV097_SET_ALPHA_TEST_ENABLE            = 0x0300;
CONST uint NV097_SET_BLEND_ENABLE                 = 0x0304;
CONST uint NV097_SET_CULL_FACE_ENABLE             = 0x0308;
CONST uint NV097_SET_DEPTH_TEST_ENABLE            = 0x030C;
CONST uint NV097_SET_DITHER_ENABLE                = 0x0310;
CONST uint NV097_SET_LIGHTING_ENABLE              = 0x0314;
CONST uint NV097_SET_POINT_PARAMS_ENABLE          = 0x0318;
CONST uint NV097_SET_POINT_SMOOTH_ENABLE          = 0x031C;
CONST uint NV097_SET_LINE_SMOOTH_ENABLE           = 0x0320;
CONST uint NV097_SET_POLY_SMOOTH_ENABLE           = 0x0324;
CONST uint NV097_SET_SKIN_MODE                    = 0x0328;
CONST uint NV097_SET_STENCIL_TEST_ENABLE          = 0x032C;
CONST uint NV097_SET_POLYGON_OFFSET_POINT_ENABLE  = 0x0330;
CONST uint NV097_SET_POLYGON_OFFSET_LINE_ENABLE   = 0x0334;
CONST uint NV097_SET_POLYGON_OFFSET_FILL_ENABLE   = 0x0338;
CONST uint NV097_SET_ALPHA_FUNC                   = 0x033C;
CONST uint NV097_SET_ALPHA_REF                    = 0x0340;
CONST uint NV097_SET_BLEND_FUNC_SFACTOR           = 0x0344;
CONST uint NV097_SET_BLEND_FUNC_DFACTOR           = 0x0348;
CONST uint NV097_SET_BLEND_COLOR                  = 0x034C;
CONST uint NV097_SET_BLEND_EQUATION               = 0x0350;
CONST uint NV097_SET_DEPTH_FUNC                   = 0x0354;
CONST uint NV097_SET_COLOR_MASK                   = 0x0358;
CONST uint NV097_SET_DEPTH_MASK                   = 0x035C;
CONST uint NV097_SET_STENCIL_MASK                 = 0x0360;
CONST uint NV097_SET_STENCIL_FUNC                 = 0x0364;
CONST uint NV097_SET_SHADE_MODE                   = 0x037C;
CONST uint NV097_SET_LINE_WIDTH                   = 0x0380;
CONST uint NV097_SET_POLYGON_OFFSET_SCALE_FACTOR  = 0x0384;
CONST uint NV097_SET_POLYGON_OFFSET_BIAS          = 0x0388;
CONST uint NV097_SET_FRONT_POLYGON_MODE           = 0x038C;
CONST uint NV097_SET_BACK_POLYGON_MODE            = 0x0390;
CONST uint NV097_SET_CLIP_MIN                     = 0x0394;
CONST uint NV097_SET_CLIP_MAX                     = 0x0398;
CONST uint NV097_SET_CULL_FACE                    = 0x039C;
CONST uint NV097_SET_FRONT_FACE                   = 0x03A0;
CONST uint NV097_SET_NORMALIZATION_ENABLE         = 0x03A4;
CONST uint NV097_SET_MATERIAL_EMISSION            = 0x03A8;
CONST uint NV097_SET_MATERIAL_ALPHA               = 0x03B4;
CONST uint NV097_SET_SPECULAR_ENABLE              = 0x03B8;
CONST uint NV097_SET_LIGHT_ENABLE_MASK            = 0x03BC;
CONST uint NV097_SET_TEXGEN_S                     = 0x03C0;
CONST uint NV097_SET_TEXTURE_MATRIX_ENABLE        = 0x0420;
CONST uint NV097_SET_POINT_SIZE                   = 0x043C;
CONST uint NV097_SET_MODEL_VIEW_MATRIX0           = 0x0480;
CONST uint NV097_SET_INVERSE_MODEL_VIEW_MATRIX0   = 0x0580;
CONST uint NV097_SET_COMPOSITE_MATRIX             = 0x0680;
CONST uint NV097_SET_TEXTURE_MATRIX0              = 0x06C0;
CONST uint NV097_SET_TEXGEN_PLANE_S               = 0x0840;
CONST uint NV097_SET_FOG_PARAMS                   = 0x09C0; // bias; + 4 = scale
CONST uint NV097_SET_TEXGEN_VIEW_MODEL            = 0x09CC;
CONST uint NV097_SET_FOG_PLANE                    = 0x09D0;
CONST uint NV097_SET_SPECULAR_PARAMS              = 0x09E0;
CONST uint NV097_SET_PROVOKING_VERTEX             = 0x09FC;
CONST uint NV097_SET_SCENE_AMBIENT_COLOR          = 0x0A10;
CONST uint NV097_SET_VIEWPORT_OFFSET              = 0x0A20;
CONST uint NV097_SET_POINT_PARAMS                 = 0x0A30;
CONST uint NV097_SET_EYE_POSITION                 = 0x0A50;
CONST uint NV097_SET_COMBINER_FACTOR0             = 0x0A60;
CONST uint NV097_SET_COMBINER_FACTOR1             = 0x0A80;
CONST uint NV097_SET_COMBINER_ALPHA_OCW           = 0x0AA0;
CONST uint NV097_SET_COMBINER_COLOR_ICW           = 0x0AC0;
CONST uint NV097_SET_COLOR_KEY_COLOR              = 0x0AE0; // + 4 * stage
CONST uint NV097_SET_VIEWPORT_SCALE               = 0x0AF0;
CONST uint NV097_SET_TRANSFORM_PROGRAM            = 0x0B00; // 32-dword upload window
CONST uint NV097_SET_TRANSFORM_CONSTANT           = 0x0B80; // 32-dword upload window
CONST uint NV097_SET_BACK_LIGHT                   = 0x0C00;
CONST uint NV097_SET_LIGHT                        = 0x1000;
CONST uint NV097_SET_STIPPLE_CONTROL              = 0x147C;
CONST uint NV097_SET_STIPPLE_PATTERN              = 0x1480; // [32]
CONST uint NV097_SET_VERTEX_DATA_ARRAY_OFFSET     = 0x1720;
CONST uint NV097_SET_VERTEX_DATA_ARRAY_FORMAT     = 0x1760;
CONST uint NV097_SET_BACK_SCENE_AMBIENT_COLOR     = 0x17A0;
CONST uint NV097_SET_BACK_MATERIAL_ALPHA          = 0x17AC;
CONST uint NV097_SET_BACK_MATERIAL_EMISSION       = 0x17B0;
CONST uint NV097_SET_LOGIC_OP_ENABLE              = 0x17BC;
CONST uint NV097_SET_LOGIC_OP                     = 0x17C0;
CONST uint NV097_SET_TWO_SIDE_LIGHT_EN            = 0x17C4;
CONST uint NV097_CLEAR_REPORT_VALUE               = 0x17C8;
CONST uint NV097_SET_ZPASS_PIXEL_COUNT_ENABLE     = 0x17CC;
CONST uint NV097_GET_REPORT                       = 0x17D0;
CONST uint NV097_SET_SHADER_CLIP_PLANE_MODE       = 0x17F8;
CONST uint NV097_SET_BEGIN_END                    = 0x17FC;
CONST uint NV097_ARRAY_ELEMENT16                  = 0x1800;
CONST uint NV097_ARRAY_ELEMENT32                  = 0x1808;
CONST uint NV097_DRAW_ARRAYS                      = 0x1810;
CONST uint NV097_INLINE_ARRAY                     = 0x1818;
CONST uint NV097_SET_EYE_VECTOR                   = 0x181C;
CONST uint NV097_SET_VERTEX_DATA2F_M              = 0x1880;
CONST uint NV097_SET_VERTEX_DATA4UB               = 0x1940;
CONST uint NV097_SET_VERTEX_DATA4F_M              = 0x1A00;
CONST uint NV097_SET_TEXTURE_OFFSET               = 0x1B00;
CONST uint NV097_SET_TEXTURE_FORMAT               = 0x1B04;
CONST uint NV097_SET_TEXTURE_ADDRESS              = 0x1B08;
CONST uint NV097_SET_TEXTURE_CONTROL0             = 0x1B0C;
CONST uint NV097_SET_TEXTURE_CONTROL1             = 0x1B10;
CONST uint NV097_SET_TEXTURE_FILTER               = 0x1B14;
CONST uint NV097_SET_TEXTURE_IMAGE_RECT           = 0x1B1C;
CONST uint NV097_SET_TEXTURE_PALETTE              = 0x1B20;
CONST uint NV097_SET_TEXTURE_BORDER_COLOR         = 0x1B24; // + 64 * stage
CONST uint NV097_SET_TEXTURE_SET_BUMP_ENV_MAT     = 0x1B28; // then _SCALE 0x1B38, _OFFSET 0x1B3C
CONST uint NV097_SET_SEMAPHORE_OFFSET             = 0x1D6C;
CONST uint NV097_BACK_END_WRITE_SEMAPHORE_RELEASE = 0x1D70;
CONST uint NV097_SET_ZMIN_MAX_CONTROL             = 0x1D78;
CONST uint NV097_SET_SMOOTHING_CONTROL            = 0x1D7C;
CONST uint NV097_SET_ZSTENCIL_CLEAR_VALUE         = 0x1D8C;
CONST uint NV097_SET_COLOR_CLEAR_VALUE            = 0x1D90;
CONST uint NV097_CLEAR_SURFACE                    = 0x1D94;
CONST uint NV097_SET_CLEAR_RECT_HORIZONTAL        = 0x1D98;
CONST uint NV097_SET_CLEAR_RECT_VERTICAL          = 0x1D9C;
CONST uint NV097_SET_BEGIN_PATCH0                 = 0x1DE0;
CONST uint NV097_SET_END_PATCH                    = 0x1DF0;
CONST uint NV097_SET_BEGIN_END_SWATCH             = 0x1DF4;
CONST uint NV097_SET_BEGIN_END_CURVE              = 0x1DF8;
CONST uint NV097_SET_CURVE_COEFFICIENTS           = 0x1E00;
CONST uint NV097_SET_SPECULAR_FOG_FACTOR          = 0x1E20;
CONST uint NV097_SET_SPECULAR_PARAMS_BACK         = 0x1E28;
CONST uint NV097_SET_COMBINER_COLOR_OCW           = 0x1E40;
CONST uint NV097_SET_COMBINER_CONTROL             = 0x1E60;
CONST uint NV097_SET_SHADOW_DEPTH_FUNC            = 0x1E6C;
CONST uint NV097_SET_SHADER_STAGE_PROGRAM         = 0x1E70;
CONST uint NV097_SET_DOT_RGBMAPPING               = 0x1E74;
CONST uint NV097_SET_SHADER_OTHER_STAGE_INPUT     = 0x1E78;
CONST uint NV097_SET_TRANSFORM_DATA               = 0x1E80; // [4]
CONST uint NV097_LAUNCH_TRANSFORM_PROGRAM         = 0x1E90;
CONST uint NV097_SET_TRANSFORM_EXECUTION_MODE     = 0x1E94;
CONST uint NV097_SET_TRANSFORM_PROGRAM_LOAD       = 0x1E9C;
CONST uint NV097_SET_TRANSFORM_PROGRAM_CXT_WRITE_EN = 0x1E98;
CONST uint NV097_SET_TRANSFORM_PROGRAM_START      = 0x1EA0;
CONST uint NV097_SET_TRANSFORM_CONSTANT_LOAD      = 0x1EA4;

// State buffer layout, in dwords.
CONST uint PGRAPH_DW      = 0;
CONST uint CTL_DW         = 0x08000 / 4;
CONST uint DRAW_CMD_DW    = 0x10000 / 4;
CONST uint DRAW_STATE_DW  = 0x20000 / 4;
CONST uint VS_PROGRAM_DW  = 0xA0000 / 4;           // 136 slots × 4 dwords
CONST uint VS_CONST_DW    = VS_PROGRAM_DW + 136 * 4; // 192 × vec4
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
CONST uint CTL_DISPLAY_FORMAT = CTL_DW + 61;
CONST uint CTL_LOOP_BUDGET    = CTL_DW + 62; // see PfifoControlBlock::loop_budget
CONST uint CTL_CLEAR_SLOTS    = CTL_DW + 63; // see PfifoControlBlock::clear_slots
// The pending indexed draw's smallest / largest stream vertex index so far
// (carry_reserved[0..1]): the RAM pages its vertex arrays read
// (Nv2aTexCache::watch_sources, from the draw's extension record).  Empty:
// MIN > MAX.
CONST uint CTL_PENDING_MIN_INDEX = CTL_DW + 2812;
CONST uint CTL_PENDING_MAX_INDEX = CTL_DW + 2813;
CONST uint CTL_JMP_SHADOW    = CTL_DW + 2814; // see PfifoControlBlock::jmp_shadow
CONST uint CTL_DATA_SHADOW   = CTL_DW + 2815;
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
// Vertex output carryover (see PfifoControlBlock::carry_slot and the
// parser's carry_* functions).
CONST uint CTL_CARRY_SLOT     = CTL_DW + 2800;
CONST uint CTL_CARRY_PARITY   = CTL_DW + 2801;
CONST uint CTL_CARRY_FLAGS    = CTL_DW + 2802;
CONST uint CTL_CARRY_PROG     = CTL_DW + 2803; // [2] cached program start, its written outputs
CONST uint CTL_CARRY_OWNER    = CTL_DW + 2805; // [6]
CONST uint CTL_CARRY_VALUES   = CTL_DW + 2816; // [2][6][16] vec4
CONST uint CTL_ATTR_CARRY_MASK = CTL_DW + 2811;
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
CONST uint CTL_VSTATE_COUNT   = CTL_DW + 60;   // registers [15:0], constants [31:16]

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
CONST uint VSTATE_FIRST       = 0x0280u / 4u;                  // the block's first dword: method 0x0280
CONST uint VSTATE_REG_DWORDS  = 0x1E40u / 4u - VSTATE_FIRST;   // 1776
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
// bases, then the copied vertex array bytes.  Only the draws' fetch reads it
// (NV2A_VERTEX_ARENA), never the parser.
CONST uint VARENA_DW          = TEXREC_DW + MAX_DRAWS * 4u * TEXREC_DWORDS;   // (byte 0x8D0000)
CONST uint VARENA_MASK_DW     = VARENA_DW;
CONST uint VARENA_BASE_DW     = VARENA_DW + MAX_DRAWS;
CONST uint VARENA_DATA_DW     = VARENA_DW + MAX_DRAWS * 17u;
CONST uint VARENA_DATA_DWORDS = 1u << 22;
// Dword of constant i (0..191) of the version whose page table is at `tab`.
uint vconst_dword(uint tab, uint i) {
    return VSTATE_CONST_DW + gpu.data[tab + (i >> 4)] * VCONST_PAGE_DWORDS + (i & 15u) * 4u;
}

// Whether a method register is versioned (in the vertex state).
bool vstate_has(uint method) {
    return (method >= 0x0280u && method < 0x0B00u) || (method >= 0x1000u && method < 0x1400u) ||
           (method >= 0x1B24u && method < 0x1C24u && (method & 0x3Fu) == 0x24u) ||   // BORDER_COLOR[4]
           method == 0x1D78u || method == 0x1D7Cu ||                                 // ZMIN_MAX / AA_CONTROL
           (method >= 0x0C00u && method < 0x0E00u) || (method >= 0x17A0u && method < 0x17C4u) ||
           (method >= 0x1E20u && method < 0x1E40u) ||
           (method >= 0x147Cu && method < 0x1500u);                                  // STIPPLE_CONTROL, PATTERN[32]
}
// A versioned method register's dword from its version's vstate_base().
uint vstate_index(uint method) { return method >> 2; }
CONST uint VSTATE_CUR_ATTR    = 0x0B00u / 4u;   // (as a vstate_index(): 16 x vec4)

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
    g_vstate_regs = vstate_base(v & 0xFFFFu);
    g_vstate_consts = VSTATE_PTAB_DW + (v >> 16) * VSTATE_PTAB_DWORDS;   // (its page table)
}
uint vs_read(uint method) {
    return vstate_has(method) ? gpu.data[g_vstate_regs + vstate_index(method)] : pg_read(method);
}
// Word n after a method the vertex state holds (the register of method
// + 4 * n: a matrix's elements, a per-stage array's entries), without
// vs_read()'s test that the method is versioned.
// (test_nv2a_xform checks every run the shaders read this way.)
uint vs_reg(uint method, uint n) { return gpu.data[g_vstate_regs + vstate_index(method) + n]; }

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
    float bias = uintBitsToFloat(vs_read(NV097_SET_FOG_PARAMS)), scale = uintBitsToFloat(vs_read(NV097_SET_FOG_PARAMS + 4u));
    uint mode = vs_read(NV097_SET_FOG_MODE);
    float x = t + bias - 1.5f;
    if (mode == 0x0800u) return exp2(16.0f * x);                        // EXP
    if (mode == 0x0802u) return exp2(-16.0f * abs(x));                  // EXP_ABS
    if (mode == 0x0801u || mode == 0x0803u) return exp2(-32.0f * x * x); // EXP2(_ABS)
    if (mode == 0x0804u) t = scale < 0.0f ? -abs(t) : abs(t);            // LINEAR_ABS
    return bias + t - 1.0f;                                              // LINEAR 0x2601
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
