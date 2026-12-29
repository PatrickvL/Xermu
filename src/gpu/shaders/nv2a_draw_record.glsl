// ---------------------------------------------------------------------------
// nv2a_draw_record.glsl — the fields of a draw's two state records (DS_*:
// its snapshot in DRAW_STATE, EXT_*: its extension record in DRAW_EXT), as
// dword offsets, and the state buffer areas they and the draw slots size.
// One list for the shaders (through nv2a_common.glsl) and the C++ code
// (nv2a_draw_record.hpp): only CONST uint lines.
// ---------------------------------------------------------------------------
// Per-draw snapshot fields, dword offsets.
CONST uint DRAW_STATE_DWORDS  = 128;
CONST uint DS_SURFACE_FORMAT  = 0;
CONST uint DS_PRIMITIVE       = 1;    // (emit_draw(); with the format one 4-word read)
CONST uint DS_STIPPLE_CONTROL = 2;    // SET_STIPPLE_CONTROL
CONST uint DS_ZMIN_MAX_CONTROL= 3;    // SET_ZMIN_MAX_CONTROL
CONST uint DS_VIEWPORT_OFFSET = 4;    // [4] SET_VIEWPORT_OFFSET
CONST uint DS_VIEWPORT_SCALE  = 8;    // [4] SET_VIEWPORT_SCALE
CONST uint DS_BLEND_ENABLE    = 12;   // SET_BLEND_ENABLE, then (one 4-word read):
CONST uint DS_BLEND_SFACTOR   = 13;   // SET_BLEND_FUNC_SFACTOR
CONST uint DS_BLEND_DFACTOR   = 14;   // SET_BLEND_FUNC_DFACTOR
CONST uint DS_BLEND_EQUATION  = 15;   // SET_BLEND_EQUATION
CONST uint DS_DEPTH_TEST      = 16;   // SET_DEPTH_TEST_ENABLE, then (one 4-word read):
CONST uint DS_DEPTH_FUNC      = 17;   // SET_DEPTH_FUNC
CONST uint DS_DEPTH_MASK      = 18;   // SET_DEPTH_MASK
CONST uint DS_COLOR_MASK      = 19;   // SET_COLOR_MASK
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
CONST uint DS_IMM_ATTR_MASK   = 90;   // immediate draws (no arrays): the attributes their records hold
CONST uint DS_FACTOR0         = 91;
CONST uint DS_FACTOR1         = 99;
CONST uint DS_FOG_COLOR       = 107;
CONST uint DS_SPEC_FOG_CW0    = 108;
CONST uint DS_SPEC_FOG_CW1    = 109;
CONST uint DS_ATTR_OFFSET     = 110;
CONST uint DS_DRAW_KIND       = 126;  // 0 = arrays, 1 = indexed, 2 = inline, 3 = immediate
CONST uint DS_FIRST           = 127;  // arrays: first vertex; indexed / inline: first
                                      // vertex scratch dword; immediate: first vertex
// Per-draw extension records (DRAW_EXT_DWORDS dwords each).
CONST uint DRAW_EXT_DWORDS    = 80;
CONST uint EXT_VSTATE         = 0;    // vertex state versions: registers [15:0],
                                      // constants [31:16]
CONST uint EXT_SHADER_STAGES  = 1;    // SET_SHADER_STAGE_PROGRAM
CONST uint EXT_CULL_ENABLE    = 2;    // SET_CULL_FACE_ENABLE
CONST uint EXT_POLYGON_MODE   = 3;    // SET_FRONT_POLYGON_MODE
CONST uint EXT_TEX_CONTROL1   = 4;    // [4] pitch << 16
CONST uint EXT_TEX_ADDRESS    = 8;    // [4] wrap modes
// Raster operation state (raw method values).  The tests' enables and the
// alpha function are one 4-word read.
CONST uint EXT_ALPHA_TEST     = 12;   // SET_ALPHA_TEST_ENABLE
CONST uint EXT_ALPHA_FUNC     = 13;   // SET_ALPHA_FUNC
CONST uint EXT_ALPHA_REF      = 14;   // SET_ALPHA_REF
CONST uint EXT_STENCIL_TEST   = 15;   // SET_STENCIL_TEST_ENABLE
CONST uint EXT_TRANSFORM_MODE = 16;   // SET_TRANSFORM_EXECUTION_MODE
CONST uint EXT_PROGRAM_START  = 17;   // SET_TRANSFORM_PROGRAM_START
CONST uint EXT_STENCIL_MASK   = 19;   // SET_STENCIL_MASK (write mask)
CONST uint EXT_STENCIL_FUNC   = 20;   // SET_STENCIL_FUNC .. _OP_ZPASS (6)
CONST uint EXT_STENCIL_OP_FAIL = 23;  // (of those: SET_STENCIL_OP_FAIL)
CONST uint EXT_STENCIL_OP_ZFAIL = 24; // (SET_STENCIL_OP_ZFAIL)
CONST uint EXT_BLEND_COLOR    = 26;   // SET_BLEND_COLOR
CONST uint EXT_CULL_FACE      = 28;   // SET_CULL_FACE
CONST uint EXT_FRONT_FACE     = 29;   // SET_FRONT_FACE
CONST uint EXT_CONTROL0       = 30;   // SET_CONTROL0
CONST uint EXT_ZETA_KIND      = 31;   // 0 = none, 1 = Z16, 2 = Z24S8
CONST uint EXT_SPEC_FOG_FACTOR= 32;   // [2] SET_SPECULAR_FOG_FACTOR (final combiner C0 / C1)
CONST uint EXT_TEX_PALETTE    = 34;   // [4] SET_TEXTURE_PALETTE
CONST uint EXT_TWO_SIDE_LIGHT = 38;   // [0] SET_TWO_SIDE_LIGHT_EN, [1] SET_ZPASS_PIXEL_COUNT_ENABLE,
                                      // [2] counted in EXT_ZPASS_PASSED (the report list)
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
// The report list (Nv2aCpuPusher::ZpassList; the GPU parser's:
// pushbuf_parse.glsl zpass_resolve): a draw counting ZPASS pixels
// (EXT_TWO_SIDE_LIGHT [2]) counts them here, not in CTL_ZPASS_COUNT; with
// the CPU parser the renderer copies the count to the report ring at
// EXT_ZPASS_SEQ (Nv2aVkRenderer::zpass_ring).
CONST uint EXT_ZPASS_SEQ      = 71;   // the draw's place in the report ring
CONST uint EXT_ZPASS_PASSED   = 72;   // its samples past the depth and stencil tests
CONST uint EXT_VREADS         = 73;   // the inputs the draw's program or fixed function reads (bit per v register; fixed_function_reads())

// The state buffer's areas that follow the batch's draw slots, in dwords
// (nv2a_common.glsl; GpuBufferLayout): from the draw commands to the vertex
// state versions, each sized by MAX_DRAWS where it is per draw.  A batch
// ends before its draws run out (pushbuf_parse.glsl batch_end_reason).
CONST uint MAX_DRAWS          = 1024;
CONST uint DRAW_CMD_DW        = 0x10000 / 4;                     // [MAX_DRAWS] 4-dword commands, then
CONST uint DRAW_CARRY_DW      = DRAW_CMD_DW + MAX_DRAWS * 4;     // a carry dword per draw (nv2a_common.glsl)
CONST uint DRAW_STATE_DW      = DRAW_CARRY_DW + MAX_DRAWS;
CONST uint VS_PROGRAM_DW      = DRAW_STATE_DW + MAX_DRAWS * DRAW_STATE_DWORDS;
CONST uint VS_PROGRAM_DWORDS  = 0x20000 / 4;                     // the program, its constants and versions, the drawn rows
CONST uint DRAW_EXT_DW        = VS_PROGRAM_DW + VS_PROGRAM_DWORDS;
CONST uint IMMEDIATE_DW       = DRAW_EXT_DW + MAX_DRAWS * DRAW_EXT_DWORDS;   // [3838][16] vec4
CONST uint SCRATCH_DW         = IMMEDIATE_DW + 0xF0000 / 4;      // indices / inline vertex data
CONST uint IMM_EDGE_DW        = SCRATCH_DW - 128;                // a bit per immediate record: its SET_EDGE_FLAG is 0
CONST uint MAX_SCRATCH        = 1u << 20;
CONST uint VSTATE_DW          = SCRATCH_DW + MAX_SCRATCH;
