// ---------------------------------------------------------------------------
// nv2a_regs.h — NV2A method offsets, object classes, push buffer command
// encodings and register fields: one header for the C++ code and the
// shaders (valid C++ and GLSL; shaders include it through nv2a_common.glsl).
//
// Names follow nouveau, envytools, pbkit and xemu (NV097_SET_...,
// NV_PGRAPH_..., NV_PFIFO_..., NVIDIA's class names); only the facts are
// taken.  Fields are NVIDIA DRF style, `hi:lo` (bit numbers, inclusive);
// code reads and writes them only through the wrappers below:
//   NV_GET(v, F)            field F of v, right-aligned
//   NV_SET(v, F, x)         v with field F replaced by x
//   NV_IS(v, F, VALUE)      field F of v equals F's value VALUE (F##_##VALUE)
//   NV_FIELD(F, x)          x placed in field F (for building words)
//   NV_TEST(v, F)           any bit of field F set in v (a flag test)
//   NV_PLACE(F)             field F's bits in place (to test several fields at once)
//   NV_DRF(v, REG, FIELD)   NV_GET(v, REG##_##FIELD), the short form
// Values are right-aligned (F_VALUE); one-bit fields are fields too.
// Blocks are ordered by value: methods by offset, each register's fields
// (by lowest bit) under it, each field's values (by value) under the field.
// NV_FIELD_LO / NV_FIELD_HI / NV_FIELD_MASK are the wrappers' own: not for callers.
// Array methods: a base plus a stride macro (NV097_TEX(m, t): method m of
// texture stage t).
// ---------------------------------------------------------------------------
#ifndef NV2A_REGS_H
#define NV2A_REGS_H

// --- Field wrappers (the ternary picks hi or lo out of `hi:lo`) ------------
#define NV_FIELD_LO(f)      (false ? f)
#define NV_FIELD_HI(f)      (true ? f)
#define NV_FIELD_MASK(f)    (0xFFFFFFFFu >> (31 - NV_FIELD_HI(f) + NV_FIELD_LO(f)))
#define NV_GET(v, f)        (((v) >> NV_FIELD_LO(f)) & NV_FIELD_MASK(f))
#define NV_SET(v, f, x)     (((v) & ~(NV_FIELD_MASK(f) << NV_FIELD_LO(f))) | (((x) & NV_FIELD_MASK(f)) << NV_FIELD_LO(f)))
#define NV_FIELD(f, x)      (((x) & NV_FIELD_MASK(f)) << NV_FIELD_LO(f))
#define NV_PLACE(f)         (NV_FIELD_MASK(f) << NV_FIELD_LO(f))
#define NV_TEST(v, f)       (((v) & NV_PLACE(f)) != 0u)
#define NV_IS(v, f, value)  (NV_GET(v, f) == f##_##value)
#define NV_DRF(v, reg, fld) NV_GET(v, reg##_##fld)

// --- Methods every class has -----------------------------------------------
#define NV_SET_OBJECT                                0x0000u
#define NV_SET_REFERENCE                             0x0050u   // channel method
#define NV_NOTIFY                                    0x0104u
#define NV_SET_CONTEXT_DMA_NOTIFIES                  0x0180u

// --- Object classes (NV_PGRAPH_CTX_SWITCH1_GRCLASS of the object's word 0;
// NVIDIA's class names) ------------------------------------------------------
#define NV_PGRAPH_CTX_SWITCH1_GRCLASS                7:0
#define NV01_CONTEXT_BETA                            0x12u
#define NV01_CONTEXT_CLIP_RECTANGLE                  0x19u
#define NV03_MEMORY_TO_MEMORY_FORMAT                 0x39u
#define NV04_CONTEXT_SURFACES_2D                     0x42u
#define NV04_CONTEXT_PATTERN                         0x44u
#define NV04_RENDER_SOLID_LIN                        0x5Cu
#define NV10_CONTEXT_SURFACES_2D                     0x62u
#define NV04_CONTEXT_BETA                            0x72u
#define NV20_KELVIN_PRIMITIVE                        0x97u
#define NV15_IMAGE_BLIT                              0x9Fu

// --- DMA objects and RAMHT entries ------------------------------------------
#define NV_DMA_ADJUST                                31:20         // (word 0)
#define NV_DMA_ADDRESS                               0xFFFFF000u   // (word 2: the frame, in place)
#define NV_RAMHT_INSTANCE                            15:0

// --- Push buffer commands (envytools: the DMA pusher's first word) ----------
#define NV_DMA_CMD_TYPE                              1:0
#define NV_DMA_CMD_TYPE_JUMP                         1u
#define NV_DMA_CMD_TYPE_CALL                         2u
#define NV_DMA_CMD_METHOD_OFFSET                     0x1FFCu       // the method's byte offset (bits 12:2, in place)
#define NV_DMA_CMD_SUBCHANNEL                        15:13
#define NV_DMA_CMD_COUNT                             28:18
#define NV_DMA_CMD_RETURN                            0x00020000u
#define NV_DMA_CMD_OLD_JUMP                          0x20000000u
#define NV_DMA_CMD_NON_INCREASING                    0x40000000u   // (masked: non-increasing methods)
#define NV_DMA_CMD_OLD_JUMP_MASK                     0xE0000003u
#define NV_DMA_CMD_METHODS_MASK                      0xE0030003u   // 0: increasing methods
#define NV_DMA_CMD_OLD_JUMP_ADDRESS                  0x1FFFFFFCu
#define NV_DMA_CMD_JUMP_ADDRESS                      0xFFFFFFFCu
#define NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE         0x1u
#define NV_PFIFO_CACHE1_DMA_SUBROUTINE_RETURN_OFFSET 0x1FFFFFFCu
// A register write holds bits 31:2 and bit 1 reads 0 (hardware:
// nxdk_low_level_nv2a_tests, DMA_SUBROUTINE return offset width).  The
// state bit was not part of that measurement: stored as written.
#define NV_PFIFO_CACHE1_DMA_SUBROUTINE_WRITABLE      0xFFFFFFFDu

// --- PGRAPH registers' fields ------------------------------------------------
// NV_PGRAPH_DEBUG_3 (0x40008C): the hardware loads and saves channel contexts
// itself (nouveau nv20: "auto ctx switch"); pbkit leaves it clear.
#define NV_PGRAPH_DEBUG_3_HW_CONTEXT_SWITCH          2:2
// NV_PGRAPH_INTR (0x400100): a method of a channel PGRAPH does not hold.
#define NV_PGRAPH_INTR_CONTEXT_SWITCH                12:12
// NV_PGRAPH_CTX_CONTROL (0x400144), as envytools describes NV1's: TIME set
// (NOT_EXPIRED) clears itself once PTIMER bit 14 + 3 * MINIMUM_TIME has
// changed 3 times; CHANGE_AVAILABLE is read-only.
#define NV_PGRAPH_CTX_CONTROL_MINIMUM_TIME           1:0
#define NV_PGRAPH_CTX_CONTROL_TIME                   8:8
#define NV_PGRAPH_CTX_CONTROL_CHID_VALID             16:16
#define NV_PGRAPH_CTX_CONTROL_CHANGE_AVAILABLE       20:20
#define NV_PGRAPH_CTX_CONTROL_SWITCHING_BUSY         24:24
#define NV_PGRAPH_CTX_CONTROL_DEVICE_ENABLED         28:28
// NV_PGRAPH_CTX_USER (0x400148); a context image's word 0 has its layout.
#define NV_PGRAPH_CTX_USER_CHANNEL_3D                0:0
#define NV_PGRAPH_CTX_USER_CHID                      28:24
#define NV_PGRAPH_TRAPPED_ADDR_MTHD                  12:2
#define NV_PGRAPH_TRAPPED_ADDR_SUBCH                 18:16
#define NV_PGRAPH_TRAPPED_ADDR_CHID                  24:20
// NV_PGRAPH_SURFACE's 3D flip counters (also Xermu's copy CTL_PGRAPH_SURFACE,
// the stall scanner's `surface`).  Hardware: READ_3D at 26:24, WRITE_3D at
// 22:20, MODULO_3D at 30:28 (nxdk_low_level_nv2a_tests, PGRAPH Flip Stall).
#define NV_PGRAPH_SURFACE_READ_3D                   26:24
#define NV_PGRAPH_SURFACE_WRITE_3D                  22:20
#define NV_PGRAPH_SURFACE_MODULO_3D                 30:28
// NV_PGRAPH_CHANNEL_CTX_POINTER (0x400784): the context image, PRAMIN / 16;
// NV_PGRAPH_CHANNEL_CTX_TRIGGER (0x400788; pbkit: CTX_STATUS LOADED = 1,
// UNLOADED = 2).
#define NV_PGRAPH_CHANNEL_CTX_POINTER_INST          15:0
#define NV_PGRAPH_CHANNEL_CTX_TRIGGER_READ_IN       0:0
#define NV_PGRAPH_CHANNEL_CTX_TRIGGER_WRITE_OUT     1:1
// NV_PGRAPH_DEBUG_7 (0x400880; also Xermu's copy CTL_PGRAPH_DEBUG_7): set, a
// draw that writes nothing raises an error (nv2a_method_error.glsl).  The
// name is Xermu's (pbkit sets the bit, in NV_PGRAPH_DEBUG_7_UNKNOWN_OPTIONS).
#define NV_PGRAPH_DEBUG_7_WRITE_CHECK               11:11

// --- PTIMER registers' fields ------------------------------------------------
#define NV_PTIMER_TIME_0_NSEC                        31:5   // TIME_0 counts in steps of 32 ns

// --- PVIDEO registers' fields ------------------------------------------------
#define NV_PVIDEO_POINT_IN_S                         14:0   // 12.4 fixed point
#define NV_PVIDEO_POINT_IN_T                         31:17   // 12.3 fixed point

// --- 2D class methods, by class (NV04_CONTEXT_SURFACES_2D: NV062's offsets) -
#define NV012_SET_BETA                               0x0300u
#define NV012_SET_BETA_VALUE                         30:23   // 1.31 fixed point, top 8 bits
#define NV012_SET_BETA_NEGATIVE                      31:31   // clamps to 0
#define NV019_SET_POINT                              0x0300u
#define NV019_SET_POINT_X                            15:0
#define NV019_SET_POINT_Y                            31:16
#define NV019_SET_SIZE                               0x0304u
#define NV019_SET_SIZE_WIDTH                         15:0
#define NV019_SET_SIZE_HEIGHT                        31:16
#define NV039_SET_CONTEXT_DMA_BUFFER_IN              0x0184u
#define NV039_SET_CONTEXT_DMA_BUFFER_OUT             0x0188u
#define NV039_OFFSET_IN                              0x030Cu
#define NV039_OFFSET_OUT                             0x0310u
#define NV039_PITCH_IN                               0x0314u
#define NV039_PITCH_OUT                              0x0318u
#define NV039_LINE_LENGTH_IN                         0x031Cu
#define NV039_LINE_COUNT                             0x0320u
#define NV039_FORMAT                                 0x0324u
#define NV039_FORMAT_IN                              7:0   // bytes between input bytes
#define NV039_FORMAT_OUT                             15:8
#define NV039_BUFFER_NOTIFY                          0x0328u
#define NV044_SET_MONOCHROME_COLOR0                  0x0310u
#define NV05C_SET_CONTEXT_CLIP_RECTANGLE             0x0184u
#define NV05C_SET_OPERATION                          0x02FCu
#define NV05C_SET_COLOR_FORMAT                       0x0300u
#define NV05C_COLOR                                  0x0304u
#define NV05C_LIN                                    0x0400u   // [16]: start, end
#define NV05C_LIN32                                  0x0480u   // [16]: x0, y0, x1, y1
#define NV05C_LIN32_END                              0x0500u
#define NV062_SET_CONTEXT_DMA_IMAGE_SOURCE           0x0184u
#define NV062_SET_CONTEXT_DMA_IMAGE_DESTIN           0x0188u
#define NV062_SET_COLOR_FORMAT                       0x0300u
#define NV062_SET_COLOR_FORMAT_VALUE                 7:0
#define NV062_SET_PITCH                              0x0304u
#define NV062_SET_PITCH_SOURCE                       15:0
#define NV062_SET_PITCH_DESTIN                       31:16
#define NV062_SET_OFFSET_SOURCE                      0x0308u
#define NV062_SET_OFFSET_DESTIN                      0x030Cu
#define NV072_SET_BETA_FACTOR                        0x0300u
#define NV09F_SET_CONTEXT_CLIP_RECTANGLE             0x0188u
#define NV09F_SET_CONTEXT_BETA1                      0x0194u
#define NV09F_SET_OPERATION                          0x02FCu
#define NV09F_CONTROL_POINT_IN                       0x0300u
#define NV09F_CONTROL_POINT_IN_X                     15:0
#define NV09F_CONTROL_POINT_IN_Y                     31:16
#define NV09F_CONTROL_POINT_OUT                      0x0304u
#define NV09F_CONTROL_POINT_OUT_X                    15:0
#define NV09F_CONTROL_POINT_OUT_Y                    31:16
#define NV09F_SIZE                                   0x0308u
#define NV09F_SIZE_WIDTH                             15:0
#define NV09F_SIZE_HEIGHT                            31:16

// --- NV097 (Kelvin) methods by offset, each with its fields (by bit) -----
#define NV097_NO_OPERATION                             0x0100u
#define NV097_SET_FLIP_READ                            0x0120u
#define NV097_SET_FLIP_WRITE                           0x0124u
#define NV097_SET_FLIP_MODULO                          0x0128u
#define NV097_FLIP_INCREMENT_WRITE                     0x012Cu
#define NV097_FLIP_STALL                               0x0130u
#define NV097_SET_CONTEXT_DMA_COLOR                    0x0194u
#define NV097_SET_CONTEXT_DMA_ZETA                     0x0198u
#define NV097_SET_CONTEXT_DMA_SEMAPHORE                0x01A4u
#define NV097_SET_CONTEXT_DMA_REPORT                   0x01A8u
#define NV097_SET_SURFACE_CLIP_HORIZONTAL              0x0200u
#define NV097_SET_SURFACE_CLIP_HORIZONTAL_X            15:0
#define NV097_SET_SURFACE_CLIP_HORIZONTAL_WIDTH        31:16
#define NV097_SET_SURFACE_CLIP_VERTICAL                0x0204u
#define NV097_SET_SURFACE_CLIP_VERTICAL_Y              15:0
#define NV097_SET_SURFACE_CLIP_VERTICAL_HEIGHT         31:16
#define NV097_SET_SURFACE_FORMAT                       0x0208u
#define NV097_SET_SURFACE_FORMAT_COLOR                 3:0
#define NV097_SET_SURFACE_FORMAT_COLOR_LE_X1R5G5B5_Z1R5G5B5 1u
#define NV097_SET_SURFACE_FORMAT_COLOR_LE_X1R5G5B5_O1R5G5B5 2u
#define NV097_SET_SURFACE_FORMAT_COLOR_LE_R5G6B5       3u
#define NV097_SET_SURFACE_FORMAT_COLOR_LE_X8R8G8B8_Z8R8G8B8 4u
#define NV097_SET_SURFACE_FORMAT_COLOR_LE_X8R8G8B8_O8R8G8B8 5u
#define NV097_SET_SURFACE_FORMAT_COLOR_LE_X1A7R8G8B8_Z1A7R8G8B8 6u
#define NV097_SET_SURFACE_FORMAT_COLOR_LE_X1A7R8G8B8_O1A7R8G8B8 7u
#define NV097_SET_SURFACE_FORMAT_COLOR_LE_A8R8G8B8     8u
#define NV097_SET_SURFACE_FORMAT_COLOR_LE_B8          9u
#define NV097_SET_SURFACE_FORMAT_COLOR_LE_G8B8         0xAu
#define NV097_SET_SURFACE_FORMAT_ZETA                  7:4
#define NV097_SET_SURFACE_FORMAT_ZETA_Z16              1u
#define NV097_SET_SURFACE_FORMAT_ZETA_Z24S8            2u
#define NV097_SET_SURFACE_FORMAT_TYPE                  11:8
#define NV097_SET_SURFACE_FORMAT_TYPE_PITCH            1u
#define NV097_SET_SURFACE_FORMAT_TYPE_SWIZZLE          2u
#define NV097_SET_SURFACE_FORMAT_ANTI_ALIASING         15:12
#define NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_CENTER_1 0u
#define NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_CENTER_CORNER_2 1u
#define NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_SQUARE_OFFSET_4 2u
#define NV097_SET_SURFACE_FORMAT_WIDTH                 23:16
#define NV097_SET_SURFACE_FORMAT_HEIGHT                31:24
#define NV097_SET_SURFACE_PITCH                        0x020Cu
#define NV097_SET_SURFACE_PITCH_COLOR                  15:0
#define NV097_SET_SURFACE_PITCH_ZETA                   31:16
#define NV097_SET_SURFACE_COLOR_OFFSET                 0x0210u
#define NV097_SET_SURFACE_ZETA_OFFSET                  0x0214u
#define NV097_SET_COMBINER_ALPHA_ICW                   0x0260u   // [8], the COLOR_ICW fields
#define NV097_SET_COMBINER_SPECULAR_FOG_CW0            0x0288u   // final combiner inputs (NV097_SET_COMBINER_ICW_*)
#define NV097_SET_COMBINER_SPECULAR_FOG_CW0_D        7:0
#define NV097_SET_COMBINER_SPECULAR_FOG_CW0_C        15:8
#define NV097_SET_COMBINER_SPECULAR_FOG_CW0_B        23:16
#define NV097_SET_COMBINER_SPECULAR_FOG_CW0_A        31:24
#define NV097_SET_COMBINER_SPECULAR_FOG_CW1            0x028Cu
#define NV097_SET_COMBINER_SPECULAR_FOG_CW1_SPECULAR_ADD_INVERT_R12 5:5   // R0
#define NV097_SET_COMBINER_SPECULAR_FOG_CW1_SPECULAR_ADD_INVERT_R5 6:6   // V1
#define NV097_SET_COMBINER_SPECULAR_FOG_CW1_SPECULAR_CLAMP 7:7
#define NV097_SET_COMBINER_SPECULAR_FOG_CW1_G        15:8
#define NV097_SET_COMBINER_SPECULAR_FOG_CW1_F        23:16
#define NV097_SET_COMBINER_SPECULAR_FOG_CW1_E        31:24
#define NV097_SET_CONTROL0                             0x0290u
#define NV097_SET_CONTROL0_STENCIL_WRITE_ENABLE        0:0
#define NV097_SET_CONTROL0_Z_FORMAT                    12:12   // 1: float zeta
#define NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE        16:16   // w-buffering
#define NV097_SET_CONTROL0_TEXTURE_PERSPECTIVE_ENABLE  20:20
#define NV097_SET_CONTROL0_COLOR_SPACE_CONVERT         31:28
#define NV097_SET_LIGHT_CONTROL                        0x0294u
#define NV097_SET_LIGHT_CONTROL_SEPARATE_SPECULAR      0:0
#define NV097_SET_LIGHT_CONTROL_LOCALEYE               16:16
#define NV097_SET_LIGHT_CONTROL_ALPHA_FROM_MATERIAL_SPECULAR 17:17
#define NV097_SET_COLOR_MATERIAL                       0x0298u
#define NV097_SET_FOG_MODE                             0x029Cu
#define NV097_SET_FOG_MODE_V_EXP                       0x0800u
#define NV097_SET_FOG_MODE_V_EXP2                      0x0801u
#define NV097_SET_FOG_MODE_V_EXP_ABS                   0x0802u
#define NV097_SET_FOG_MODE_V_EXP2_ABS                  0x0803u
#define NV097_SET_FOG_MODE_V_LINEAR_ABS                0x0804u
#define NV097_SET_FOG_MODE_V_LINEAR                    0x2601u
#define NV097_SET_FOG_GEN_MODE                         0x02A0u
#define NV097_SET_FOG_GEN_MODE_P                       0x02A0u
#define NV097_SET_FOG_ENABLE                           0x02A4u
#define NV097_SET_FOG_ENABLE_P                         0x02A4u
#define NV097_SET_FOG_COLOR                            0x02A8u
#define NV097_SET_WINDOW_CLIP_TYPE                     0x02B4u
#define NV097_SET_WINDOW_CLIP_TYPE_EXCLUSIVE           0:0   // 1: outside all rectangles
#define NV097_SET_WINDOW_CLIP_HORIZONTAL               0x02C0u   // [8], inclusive bounds; XMIN > XMAX refused
#define NV097_SET_WINDOW_CLIP_HORIZONTAL_XMIN          11:0
#define NV097_SET_WINDOW_CLIP_HORIZONTAL_XMAX          27:16
#define NV097_SET_WINDOW_CLIP_VERTICAL                 0x02E0u   // [8]
#define NV097_SET_WINDOW_CLIP_VERTICAL_YMIN            11:0
#define NV097_SET_WINDOW_CLIP_VERTICAL_YMAX            27:16
#define NV097_SET_WINDOW_CLIP_VERTICAL_END             0x0300u   // after the 8 vertical bounds
#define NV097_SET_ALPHA_TEST_ENABLE                    0x0300u
#define NV097_SET_BLEND_ENABLE                         0x0304u
#define NV097_SET_CULL_FACE_ENABLE                     0x0308u
#define NV097_SET_DEPTH_TEST_ENABLE                    0x030Cu
#define NV097_SET_DITHER_ENABLE                        0x0310u
#define NV097_SET_LIGHTING_ENABLE                      0x0314u
#define NV097_SET_POINT_PARAMS_ENABLE                  0x0318u
#define NV097_SET_POINT_SMOOTH_ENABLE                  0x031Cu
#define NV097_SET_LINE_SMOOTH_ENABLE                   0x0320u
#define NV097_SET_POLY_SMOOTH_ENABLE                   0x0324u
#define NV097_SET_SKIN_MODE                            0x0328u
#define NV097_SET_STENCIL_TEST_ENABLE                  0x032Cu
#define NV097_SET_POLYGON_OFFSET_POINT_ENABLE          0x0330u
#define NV097_SET_POLYGON_OFFSET_LINE_ENABLE           0x0334u
#define NV097_SET_POLYGON_OFFSET_FILL_ENABLE           0x0338u
#define NV097_SET_ALPHA_FUNC                           0x033Cu
#define NV097_SET_ALPHA_REF                            0x0340u
#define NV097_SET_BLEND_FUNC_SFACTOR                   0x0344u   // (DFACTOR takes the same values)
#define NV097_SET_BLEND_FUNC_SFACTOR_V_ZERO            0x0000u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_ONE             0x0001u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_COLOR       0x0300u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_SRC_COLOR 0x0301u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_ALPHA       0x0302u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_SRC_ALPHA 0x0303u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_DST_ALPHA       0x0304u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_DST_ALPHA 0x0305u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_DST_COLOR       0x0306u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_DST_COLOR 0x0307u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_ALPHA_SATURATE 0x0308u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_CONSTANT_COLOR  0x8001u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_CONSTANT_COLOR 0x8002u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_CONSTANT_ALPHA  0x8003u
#define NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_CONSTANT_ALPHA 0x8004u
#define NV097_SET_BLEND_FUNC_DFACTOR                   0x0348u
#define NV097_SET_BLEND_COLOR                          0x034Cu
#define NV097_SET_BLEND_EQUATION                       0x0350u
#define NV097_SET_BLEND_EQUATION_V_FUNC_ADD            0x8006u
#define NV097_SET_BLEND_EQUATION_V_MIN                 0x8007u
#define NV097_SET_BLEND_EQUATION_V_MAX                 0x8008u
#define NV097_SET_BLEND_EQUATION_V_FUNC_SUBTRACT       0x800Au
#define NV097_SET_BLEND_EQUATION_V_FUNC_REVERSE_SUBTRACT 0x800Bu
#define NV097_SET_BLEND_EQUATION_V_FUNC_REVERSE_SUBTRACT_SIGNED 0xF005u
#define NV097_SET_BLEND_EQUATION_V_FUNC_ADD_SIGNED     0xF006u
#define NV097_SET_DEPTH_FUNC                           0x0354u
#define NV097_SET_DEPTH_FUNC_V_NEVER                   0x0200u
#define NV097_SET_DEPTH_FUNC_V_LESS                    0x0201u
#define NV097_SET_DEPTH_FUNC_V_EQUAL                   0x0202u
#define NV097_SET_DEPTH_FUNC_V_LEQUAL                  0x0203u
#define NV097_SET_DEPTH_FUNC_V_ALWAYS                  0x0207u
#define NV097_SET_COLOR_MASK                           0x0358u
#define NV097_SET_COLOR_MASK_BLUE_WRITE_ENABLE         0:0
#define NV097_SET_COLOR_MASK_GREEN_WRITE_ENABLE        8:8
#define NV097_SET_COLOR_MASK_RED_WRITE_ENABLE          16:16
#define NV097_SET_COLOR_MASK_ALPHA_WRITE_ENABLE        24:24
#define NV097_SET_DEPTH_MASK                           0x035Cu
#define NV097_SET_STENCIL_MASK                         0x0360u
#define NV097_SET_STENCIL_FUNC                         0x0364u
#define NV097_SET_STENCIL_FUNC_REF                     0x0368u
#define NV097_SET_STENCIL_FUNC_MASK                    0x036Cu
#define NV097_SET_STENCIL_OP_FAIL                      0x0370u
#define NV097_SET_STENCIL_OP_ZFAIL                     0x0374u
#define NV097_SET_STENCIL_OP_ZPASS                     0x0378u
// (FAIL / ZFAIL / ZPASS values)
#define NV097_SET_STENCIL_OP_V_ZERO                    0x0000u
#define NV097_SET_STENCIL_OP_V_INVERT                  0x150Au
#define NV097_SET_STENCIL_OP_V_KEEP                    0x1E00u
#define NV097_SET_STENCIL_OP_V_REPLACE                 0x1E01u
#define NV097_SET_STENCIL_OP_V_INCRSAT                 0x1E02u
#define NV097_SET_STENCIL_OP_V_DECRSAT                 0x1E03u
#define NV097_SET_STENCIL_OP_V_INCR                    0x8507u
#define NV097_SET_STENCIL_OP_V_DECR                    0x8508u
#define NV097_SET_SHADE_MODE                           0x037Cu
#define NV097_SET_SHADE_MODE_V_FLAT                    0x1D00u
#define NV097_SET_SHADE_MODE_V_SMOOTH                  0x1D01u
#define NV097_SET_LINE_WIDTH                           0x0380u
#define NV097_SET_POLYGON_OFFSET_SCALE_FACTOR          0x0384u
#define NV097_SET_POLYGON_OFFSET_BIAS                  0x0388u
#define NV097_SET_FRONT_POLYGON_MODE                   0x038Cu
#define NV097_SET_FRONT_POLYGON_MODE_V_POINT           0x1B00u
#define NV097_SET_FRONT_POLYGON_MODE_V_LINE            0x1B01u
#define NV097_SET_FRONT_POLYGON_MODE_V_FILL            0x1B02u
#define NV097_SET_BACK_POLYGON_MODE                    0x0390u
#define NV097_SET_CLIP_MIN                             0x0394u
#define NV097_SET_CLIP_MAX                             0x0398u
#define NV097_SET_CULL_FACE                            0x039Cu
#define NV097_SET_CULL_FACE_V_FRONT                    0x0404u
#define NV097_SET_CULL_FACE_V_BACK                     0x0405u
#define NV097_SET_CULL_FACE_V_FRONT_AND_BACK           0x0408u
#define NV097_SET_FRONT_FACE                           0x03A0u
#define NV097_SET_FRONT_FACE_V_CW                      0x0900u
#define NV097_SET_FRONT_FACE_V_CCW                     0x0901u
#define NV097_SET_NORMALIZATION_ENABLE                 0x03A4u
#define NV097_SET_MATERIAL_EMISSION                    0x03A8u
#define NV097_SET_MATERIAL_ALPHA                       0x03B4u
#define NV097_SET_SPECULAR_ENABLE                      0x03B8u
#define NV097_SET_LIGHT_ENABLE_MASK                    0x03BCu
#define NV097_SET_TEXGEN_S                             0x03C0u   // [4 stages][S T R Q]
#define NV097_SET_TEXGEN_S_V_EYE_LINEAR                0x2400u
#define NV097_SET_TEXGEN_S_V_OBJECT_LINEAR             0x2401u
#define NV097_SET_TEXGEN_S_V_SPHERE_MAP                0x2402u
#define NV097_SET_TEXGEN_S_V_NORMAL_MAP                0x8511u
#define NV097_SET_TEXGEN_S_V_REFLECTION_MAP            0x8512u
#define NV097_SET_TEXTURE_MATRIX_ENABLE                0x0420u
#define NV097_SET_POINT_SIZE                           0x043Cu
#define NV097_SET_POINT_SIZE_V                         8:0   // 6.3 fixed point
#define NV097_SET_PROJECTION_MATRIX                    0x0440u
#define NV097_SET_MODEL_VIEW_MATRIX0                   0x0480u
#define NV097_SET_INVERSE_MODEL_VIEW_MATRIX0           0x0580u
#define NV097_SET_COMPOSITE_MATRIX                     0x0680u
#define NV097_SET_TEXTURE_MATRIX0                      0x06C0u
#define NV097_SET_TEXGEN_PLANE_S                       0x0840u
#define NV097_SET_FOG_PARAMS                           0x09C0u   // 3 floats: bias, scale, quadratic
#define NV097_SET_FOG_PARAMS_SCALE                     0x09C4u
#define NV097_SET_FOG_PARAMS_QUADRATIC                 0x09C8u
#define NV097_SET_TEXGEN_VIEW_MODEL                    0x09CCu
#define NV097_SET_FOG_PLANE                            0x09D0u
#define NV097_SET_SPECULAR_PARAMS                      0x09E0u
#define NV097_SET_PROVOKING_VERTEX                     0x09FCu
#define NV097_SET_SCENE_AMBIENT_COLOR                  0x0A10u
#define NV097_SET_VIEWPORT_OFFSET                      0x0A20u
#define NV097_SET_VIEWPORT_OFFSET_Y                    0x0A24u
#define NV097_SET_VIEWPORT_OFFSET_Z                    0x0A28u
#define NV097_SET_POINT_PARAMS                         0x0A30u
#define NV097_SET_POINT_PARAMS_SCALE_B                 0x0A34u   // distance factor (the base is the constant A)
#define NV097_SET_POINT_PARAMS_SCALE_C                 0x0A38u   // squared distance factor
#define NV097_SET_POINT_PARAMS_SIZE_RANGE              0x0A3Cu   // maximum - minimum size
#define NV097_SET_POINT_PARAMS_SIZE_BIAS               0x0A48u   // added to the attenuation
#define NV097_SET_POINT_PARAMS_MIN_SIZE                0x0A4Cu
#define NV097_SET_EYE_POSITION                         0x0A50u
#define NV097_SET_COMBINER_FACTOR0                     0x0A60u
#define NV097_SET_COMBINER_FACTOR1                     0x0A80u
#define NV097_SET_COMBINER_ALPHA_OCW                   0x0AA0u   // [8], the COLOR_OCW fields up to OP
#define NV097_SET_COMBINER_COLOR_ICW                   0x0AC0u   // [8]
#define NV097_SET_COMBINER_COLOR_ICW_D                 7:0   // an input byte (NV097_SET_COMBINER_ICW_*)
#define NV097_SET_COMBINER_COLOR_ICW_C                 15:8
#define NV097_SET_COMBINER_COLOR_ICW_B                 23:16
#define NV097_SET_COMBINER_COLOR_ICW_A                 31:24
// One input byte of COLOR_ICW / ALPHA_ICW (and the final combiner's).
#define NV097_SET_COMBINER_ICW_SOURCE                  3:0   // a register
#define NV097_SET_COMBINER_ICW_ALPHA                   4:4   // RGB: alpha replicated; alpha: alpha, else blue
#define NV097_SET_COMBINER_ICW_MAP                     7:5
#define NV097_SET_COLOR_KEY_COLOR                      0x0AE0u   // + 4 * stage
#define NV097_SET_VIEWPORT_SCALE                       0x0AF0u
#define NV097_SET_VIEWPORT_SCALE_Y                     0x0AF4u
#define NV097_SET_VIEWPORT_SCALE_Z                     0x0AF8u
#define NV097_SET_TRANSFORM_PROGRAM                    0x0B00u   // 32-dword upload window
#define NV097_SET_TRANSFORM_PROGRAM_END                0x0B80u
#define NV097_SET_TRANSFORM_CONSTANT                   0x0B80u   // 32-dword upload window
#define NV097_SET_TRANSFORM_CONSTANT_END               0x0C00u
#define NV097_SET_BACK_LIGHT                           0x0C00u
#define NV097_SET_LIGHT                                0x1000u
#define NV097_SET_LIGHT_INFINITE_HALF_VECTOR           0x1028u   // + NV097_LIGHT_STRIDE * light
#define NV097_SET_LIGHT_SPOT_DIRECTION                 0x104Cu   // + NV097_LIGHT_STRIDE * light
#define NV097_SET_LIGHT_LOCAL_POSITION                 0x105Cu   // + NV097_LIGHT_STRIDE * light
#define NV097_SET_LIGHT_LOCAL_ATTENUATION              0x1068u   // + NV097_LIGHT_STRIDE * light
#define NV097_SET_STIPPLE_CONTROL                      0x147Cu
#define NV097_SET_STIPPLE_PATTERN                      0x1480u   // [32]
#define NV097_SET_VERTEX3F                             0x1500u
#define NV097_SET_VERTEX4F                             0x1518u
#define NV097_SET_VERTEX4S                             0x1528u
#define NV097_SET_NORMAL3F                             0x1530u
#define NV097_SET_NORMAL3S                             0x1540u
#define NV097_SET_DIFFUSE_COLOR4F                      0x1550u
#define NV097_SET_DIFFUSE_COLOR3F                      0x1560u
#define NV097_SET_DIFFUSE_COLOR4UB                     0x156Cu
#define NV097_SET_SPECULAR_COLOR4F                     0x1570u
#define NV097_SET_SPECULAR_COLOR3F                     0x1580u
#define NV097_SET_SPECULAR_COLOR4UB                    0x158Cu
#define NV097_SET_TEXCOORD0_2F                         0x1590u
#define NV097_SET_TEXCOORD0_2S                         0x1598u
#define NV097_SET_TEXCOORD0_4F                         0x15A0u
#define NV097_SET_TEXCOORD0_4S                         0x15B0u
#define NV097_SET_TEXCOORD1_2F                         0x15B8u
#define NV097_SET_TEXCOORD1_2S                         0x15C0u
#define NV097_SET_TEXCOORD1_4F                         0x15C8u
#define NV097_SET_TEXCOORD1_4S                         0x15D8u
#define NV097_SET_TEXCOORD2_2F                         0x15E0u
#define NV097_SET_TEXCOORD2_2S                         0x15E8u
#define NV097_SET_TEXCOORD2_4F                         0x15F0u
#define NV097_SET_TEXCOORD2_4S                         0x1600u
#define NV097_SET_TEXCOORD3_2F                         0x1608u
#define NV097_SET_TEXCOORD3_2S                         0x1610u
#define NV097_SET_TEXCOORD3_4F                         0x1620u
#define NV097_SET_TEXCOORD3_4S                         0x1630u
#define NV097_SET_FOG_COORD                            0x1698u
#define NV097_SET_WEIGHT1F                             0x169Cu
#define NV097_SET_WEIGHT2F                             0x16A0u
#define NV097_SET_WEIGHT3F                             0x16B0u
#define NV097_SET_EDGE_FLAG                            0x16BCu
#define NV097_SET_WEIGHT4F                             0x16C0u
#define NV097_SET_VERTEX_DATA_ARRAY_OFFSET             0x1720u
#define NV097_SET_VERTEX_DATA_ARRAY_OFFSET_ADDRESS     27:0
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT             0x1760u
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE        3:0
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_D3D 0u
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S1     1u
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_F      2u
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_OGL 4u
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S32K   5u
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_CMP    6u
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT_SIZE        7:4
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT_STRIDE      31:8
#define NV097_SET_BACK_SCENE_AMBIENT_COLOR             0x17A0u
#define NV097_SET_BACK_MATERIAL_ALPHA                  0x17ACu
#define NV097_SET_BACK_MATERIAL_EMISSION               0x17B0u
#define NV097_SET_LOGIC_OP_ENABLE                      0x17BCu
#define NV097_SET_LOGIC_OP                             0x17C0u
#define NV097_SET_TWO_SIDE_LIGHT_EN                    0x17C4u
#define NV097_CLEAR_REPORT_VALUE                       0x17C8u
#define NV097_SET_ZPASS_PIXEL_COUNT_ENABLE             0x17CCu
#define NV097_GET_REPORT                               0x17D0u
#define NV097_GET_REPORT_OFFSET                        23:0
#define NV097_GET_REPORT_TYPE                          31:24
#define NV097_SET_EYE_DIRECTION                        0x17E0u
#define NV097_SET_SHADER_CLIP_PLANE_MODE               0x17F8u
#define NV097_SET_BEGIN_END                            0x17FCu
#define NV097_SET_BEGIN_END_OP_END                     0u
#define NV097_SET_BEGIN_END_OP_POINTS                  1u
#define NV097_SET_BEGIN_END_OP_LINES                   2u
#define NV097_SET_BEGIN_END_OP_LINE_LOOP               3u
#define NV097_SET_BEGIN_END_OP_LINE_STRIP              4u
#define NV097_SET_BEGIN_END_OP_TRIANGLES               5u
#define NV097_SET_BEGIN_END_OP_TRIANGLE_STRIP          6u
#define NV097_SET_BEGIN_END_OP_TRIANGLE_FAN            7u
#define NV097_SET_BEGIN_END_OP_QUADS                   8u
#define NV097_SET_BEGIN_END_OP_QUAD_STRIP              9u
#define NV097_SET_BEGIN_END_OP_POLYGON                 10u
#define NV097_ARRAY_ELEMENT16                          0x1800u
#define NV097_ARRAY_ELEMENT16_VERTEX0                  15:0
#define NV097_ARRAY_ELEMENT16_VERTEX1                  31:16
#define NV097_ARRAY_ELEMENT32                          0x1808u
#define NV097_DRAW_ARRAYS                              0x1810u
#define NV097_DRAW_ARRAYS_START_INDEX                  23:0
#define NV097_DRAW_ARRAYS_COUNT                        31:24   // count - 1
#define NV097_INLINE_ARRAY                             0x1818u
#define NV097_SET_EYE_VECTOR                           0x181Cu
#define NV097_SET_EYE_VECTOR_Y                         0x1820u
#define NV097_SET_EYE_VECTOR_Z                         0x1824u
#define NV097_SET_VERTEX_DATA2F_M                      0x1880u
#define NV097_SET_VERTEX_DATA2S                        0x1900u
#define NV097_SET_VERTEX_DATA4UB                       0x1940u
#define NV097_SET_VERTEX_DATA4UB_END                   0x1980u   // after the 16 attributes
#define NV097_SET_VERTEX_DATA4S_M                      0x1980u
#define NV097_SET_VERTEX_DATA4F_M                      0x1A00u
#define NV097_SET_TEXTURE_OFFSET                       0x1B00u
#define NV097_SET_TEXTURE_FORMAT                       0x1B04u
#define NV097_SET_TEXTURE_FORMAT_CONTEXT_DMA           1:0
#define NV097_SET_TEXTURE_FORMAT_CUBEMAP_ENABLE        2:2
#define NV097_SET_TEXTURE_FORMAT_BORDER_SOURCE         3:3   // 1: the texture's colour, 0: bordered
#define NV097_SET_TEXTURE_FORMAT_DIMENSIONALITY        7:4
#define NV097_SET_TEXTURE_FORMAT_COLOR                 15:8
#define NV097_SET_TEXTURE_FORMAT_COLOR_SZ_A8R8G8B8     0x06u
#define NV097_SET_TEXTURE_FORMAT_COLOR_SZ_I8_A8R8G8B8  0x0Bu
#define NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_A8R8G8B8 0x12u
#define NV097_SET_TEXTURE_FORMAT_COLOR_SZ_YB16YA16     0x33u
#define NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_YB16YA16 0x36u
#define NV097_SET_TEXTURE_FORMAT_MIPMAP_LEVELS         19:16
#define NV097_SET_TEXTURE_FORMAT_BASE_SIZE_U           23:20   // log2
#define NV097_SET_TEXTURE_FORMAT_BASE_SIZE_V           27:24
#define NV097_SET_TEXTURE_FORMAT_BASE_SIZE_P           31:28
#define NV097_SET_TEXTURE_ADDRESS                      0x1B08u
#define NV097_SET_TEXTURE_ADDRESS_CYLWRAP_U            4:4
#define NV097_SET_TEXTURE_ADDRESS_U_WRAP               1u      // address mode 1 (each of U [3:0], V [11:8], P [19:16])
#define NV097_SET_TEXTURE_CONTROL0                     0x1B0Cu
#define NV097_SET_TEXTURE_CONTROL0_COLOR_KEY_OPERATION 1:0
#define NV097_SET_TEXTURE_CONTROL0_ALPHA_KILL_ENABLE    2:2
#define NV097_SET_TEXTURE_CONTROL0_MAX_ANISOTROPY      5:4
#define NV097_SET_TEXTURE_CONTROL0_MAX_LOD_CLAMP       17:6   // 4.8 fixed point
#define NV097_SET_TEXTURE_CONTROL0_MIN_LOD_CLAMP       29:18
#define NV097_SET_TEXTURE_CONTROL0_ENABLE              30:30
#define NV097_SET_TEXTURE_CONTROL1                     0x1B10u
#define NV097_SET_TEXTURE_CONTROL1_IMAGE_PITCH         31:16
#define NV097_SET_TEXTURE_FILTER                       0x1B14u
#define NV097_SET_TEXTURE_FILTER_MIPMAP_LOD_BIAS       12:0   // signed 5.8
#define NV097_SET_TEXTURE_FILTER_MIN                   23:16
#define NV097_SET_TEXTURE_FILTER_MAG                   27:24
#define NV097_SET_TEXTURE_FILTER_SIGNED                31:28   // A, R, G, B
#define NV097_SET_TEXTURE_FILTER_RSIGNED               29:29
#define NV097_SET_TEXTURE_IMAGE_RECT                   0x1B1Cu
#define NV097_SET_TEXTURE_IMAGE_RECT_HEIGHT            15:0
#define NV097_SET_TEXTURE_IMAGE_RECT_WIDTH             31:16
#define NV097_SET_TEXTURE_PALETTE                      0x1B20u
#define NV097_SET_TEXTURE_PALETTE_RESERVED             5:4       // (set: a data error)
#define NV097_SET_TEXTURE_BORDER_COLOR                 0x1B24u   // + 64 * stage
#define NV097_SET_TEXTURE_SET_BUMP_ENV_MAT             0x1B28u   // then _SCALE 0x1B38, _OFFSET 0x1B3C
#define NV097_SET_SEMAPHORE_OFFSET                     0x1D6Cu
#define NV097_BACK_END_WRITE_SEMAPHORE_RELEASE         0x1D70u
#define NV097_SET_ZMIN_MAX_CONTROL                     0x1D78u
#define NV097_SET_ZMIN_MAX_CONTROL_CULL_NEAR_FAR_EN    0:0
#define NV097_SET_ZMIN_MAX_CONTROL_ZCLAMP_EN           7:4
#define NV097_SET_ZMIN_MAX_CONTROL_ZCLAMP_EN_CULL      0u
#define NV097_SET_ZMIN_MAX_CONTROL_ZCLAMP_EN_CLAMP     1u
#define NV097_SET_SMOOTHING_CONTROL                    0x1D7Cu
#define NV097_SET_SMOOTHING_CONTROL_MULTISAMPLE_ENABLE 3:0
#define NV097_SET_SMOOTHING_CONTROL_ALPHA_TO_COVERAGE  7:4
#define NV097_SET_SMOOTHING_CONTROL_ALPHA_OPAQUE       11:8
#define NV097_SET_SMOOTHING_CONTROL_SAMPLE_MASKS       31:16
#define NV097_SET_OCCLUDE_ZSTENCIL_EN                  0x1D84u
#define NV097_SET_ZSTENCIL_CLEAR_VALUE                 0x1D8Cu
#define NV097_SET_COLOR_CLEAR_VALUE                    0x1D90u
#define NV097_CLEAR_SURFACE                            0x1D94u
#define NV097_CLEAR_SURFACE_Z                          0:0
#define NV097_CLEAR_SURFACE_ZETA                       1:0   // Z and stencil
#define NV097_CLEAR_SURFACE_STENCIL                    1:1
#define NV097_CLEAR_SURFACE_COLOR                      7:4   // R, G, B, A
#define NV097_SET_CLEAR_RECT_HORIZONTAL                0x1D98u
#define NV097_SET_CLEAR_RECT_HORIZONTAL_XMIN           15:0
#define NV097_SET_CLEAR_RECT_HORIZONTAL_XMAX           31:16   // inclusive
#define NV097_SET_CLEAR_RECT_VERTICAL                  0x1D9Cu
#define NV097_SET_CLEAR_RECT_VERTICAL_YMIN             15:0
#define NV097_SET_CLEAR_RECT_VERTICAL_YMAX             31:16   // inclusive
#define NV097_SET_BEGIN_PATCH0                         0x1DE0u
#define NV097_SET_BEGIN_PATCH1                         0x1DE4u
#define NV097_SET_BEGIN_PATCH2                         0x1DE8u
#define NV097_SET_BEGIN_PATCH3                         0x1DECu
#define NV097_SET_END_PATCH                            0x1DF0u
#define NV097_SET_BEGIN_END_SWATCH                     0x1DF4u
#define NV097_SET_BEGIN_END_CURVE                      0x1DF8u
#define NV097_SET_CURVE_COEFFICIENTS                   0x1E00u
#define NV097_SET_CURVE_COEFFICIENTS_END               0x1E10u
#define NV097_SET_BEGIN_TRANSITION0                    0x1E10u
#define NV097_SET_BEGIN_TRANSITION1                    0x1E14u
#define NV097_SET_BEGIN_TRANSITION2                    0x1E18u
#define NV097_SET_END_TRANSITION                       0x1E1Cu
#define NV097_SET_SPECULAR_FOG_FACTOR                  0x1E20u
#define NV097_SET_SPECULAR_PARAMS_BACK                 0x1E28u
#define NV097_SET_COMBINER_COLOR_OCW                   0x1E40u   // [8]
#define NV097_SET_COMBINER_COLOR_OCW_CD_DST            3:0
#define NV097_SET_COMBINER_COLOR_OCW_AB_DST            7:4
#define NV097_SET_COMBINER_COLOR_OCW_SUM_DST           11:8
#define NV097_SET_COMBINER_COLOR_OCW_CD_DOT_ENABLE     12:12
#define NV097_SET_COMBINER_COLOR_OCW_AB_DOT_ENABLE     13:13
#define NV097_SET_COMBINER_COLOR_OCW_MUX_ENABLE        14:14
#define NV097_SET_COMBINER_COLOR_OCW_OP                17:15
#define NV097_SET_COMBINER_COLOR_OCW_BLUETOALPHA_CD    18:18
#define NV097_SET_COMBINER_COLOR_OCW_BLUETOALPHA_AB    19:19
#define NV097_SET_COMBINER_CONTROL                     0x1E60u
#define NV097_SET_COMBINER_CONTROL_ITERATION_COUNT     7:0
#define NV097_SET_COMBINER_CONTROL_MUX_SELECT          8:8   // 1: MSB
#define NV097_SET_COMBINER_CONTROL_FACTOR0             12:12   // 1: each stage's
#define NV097_SET_COMBINER_CONTROL_FACTOR1             16:16
#define NV097_SET_SHADOW_DEPTH_FUNC                    0x1E6Cu
#define NV097_SET_SHADER_STAGE_PROGRAM                 0x1E70u
#define NV097_SET_SHADER_STAGE_PROGRAM_STAGE2          14:10
#define NV097_SET_SHADER_STAGE_PROGRAM_STAGE2_DOT_ZW    0x0Au
#define NV097_SET_SHADER_STAGE_PROGRAM_STAGE3          19:15
#define NV097_SET_SHADER_STAGE_PROGRAM_STAGE3_DOT_ZW    0x0Au
#define NV097_SET_DOT_RGBMAPPING                       0x1E74u
#define NV097_SET_SHADER_OTHER_STAGE_INPUT             0x1E78u
#define NV097_SET_TRANSFORM_DATA                       0x1E80u   // [4]
#define NV097_LAUNCH_TRANSFORM_PROGRAM                 0x1E90u
#define NV097_SET_TRANSFORM_EXECUTION_MODE             0x1E94u
#define NV097_SET_TRANSFORM_EXECUTION_MODE_MODE        1:0
#define NV097_SET_TRANSFORM_EXECUTION_MODE_MODE_FIXED  0u
#define NV097_SET_TRANSFORM_EXECUTION_MODE_MODE_PROGRAM 2u
#define NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE  31:2
#define NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE_USER 0u
#define NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE_PRIV 1u
#define NV097_SET_TRANSFORM_PROGRAM_CXT_WRITE_EN       0x1E98u
#define NV097_SET_TRANSFORM_PROGRAM_LOAD               0x1E9Cu
#define NV097_SET_TRANSFORM_PROGRAM_START              0x1EA0u
#define NV097_SET_TRANSFORM_CONSTANT_LOAD              0x1EA4u

// --- NV097 arrays -----------------------------------------------------------
#define NV097_TEXTURE_STAGES                         4u
#define NV097_TEXTURE_STRIDE                         0x40u
#define NV097_TEX(m, t)                              ((m) + NV097_TEXTURE_STRIDE * (t))   // method m of stage t
#define NV097_COMBINER_STAGES                        8u
#define NV097_LIGHTS                                 8u
#define NV097_LIGHT_STRIDE                           0x80u
#define NV097_LIGHT_N(m, n)                          ((m) + NV097_LIGHT_STRIDE * (n))     // method m of light n
#define NV097_WINDOW_CLIP_H(i)                       (NV097_SET_WINDOW_CLIP_HORIZONTAL + 4u * (i))   // rectangle i
#define NV097_WINDOW_CLIP_V(i)                       (NV097_SET_WINDOW_CLIP_VERTICAL + 4u * (i))
#define NV097_BACK_LIGHT_STRIDE                      0x40u
#define NV097_BACK_LIGHT_N(m, n)                     ((m) + NV097_BACK_LIGHT_STRIDE * (n))   // back light n's colours
#define NV097_VERTEX_ATTRIBUTES                      16u
#define NV097_ATTR(m, i)                             ((m) + 4u * (i))                     // method m of attribute i
// The attributes (v registers) the fixed function takes its inputs from, and a mask's bit per attribute.
#define NV2A_VA_POSITION                             0u
#define NV2A_VA_WEIGHT                               1u
#define NV2A_VA_NORMAL                               2u
#define NV2A_VA_DIFFUSE                              3u
#define NV2A_VA_SPECULAR                             4u
#define NV2A_VA_FOG                                  5u
#define NV2A_VA_TEXTURE0                             9u                                   // the first of four
#define NV2A_VA_BIT(i)                               (1u << (i))
#define NV2A_VA_ALL                                  ((1u << NV097_VERTEX_ATTRIBUTES) - 1u)


// --- Vertex program instruction (4 words; word 0 unused), by word and bit --
// (xemu vsh_regs.h FLD_*; operand mux: 1 register, 2 input, 3 constant)
#define NV_VSH_W1_A_SWZ                              7:0   // x [7:6] .. w [1:0]
#define NV_VSH_W1_A_NEG                              8:8
#define NV_VSH_W1_V                                  12:9   // input register
#define NV_VSH_MUX_V                                 2u     // operand mux: the input register (W1_V)
#define NV_VSH_W1_CONST                              20:13
#define NV_VSH_W1_MAC                                24:21
#define NV_VSH_W1_ILU                                27:25
#define NV_VSH_W2_C_R_HIGH                           1:0
#define NV_VSH_W2_C_SWZ                              9:2
#define NV_VSH_W2_C_NEG                              10:10
#define NV_VSH_W2_B_MUX                              12:11
#define NV_VSH_W2_B_R                                16:13
#define NV_VSH_W2_B_SWZ                              24:17
#define NV_VSH_W2_B_NEG                              25:25
#define NV_VSH_W2_A_MUX                              27:26
#define NV_VSH_W2_A_R                                31:28
#define NV_VSH_W3_FINAL                              0:0
#define NV_VSH_W3_A0X                                1:1   // relative constant addressing
#define NV_VSH_W3_OUT_MUX                            2:2   // 0: MAC, 1: ILU
#define NV_VSH_W3_OUT_ADDRESS                        10:3
#define NV_VSH_W3_OUT_ORB                            11:11   // 1: output register, 0: constant
#define NV_VSH_W3_OUT_O_MASK                         15:12
#define NV_VSH_W3_OUT_ILU_MASK                       19:16
#define NV_VSH_W3_OUT_R                              23:20
#define NV_VSH_W3_OUT_MAC_MASK                       27:24
#define NV_VSH_W3_C_MUX                              29:28
#define NV_VSH_W3_C_R_LOW                            31:30
// MAC and ILU operations.
#define NV_VSH_MAC_NOP                               0u
#define NV_VSH_MAC_MOV                               1u
#define NV_VSH_MAC_MUL                               2u
#define NV_VSH_MAC_ADD                               3u
#define NV_VSH_MAC_MAD                               4u
#define NV_VSH_MAC_DP3                               5u
#define NV_VSH_MAC_DPH                               6u
#define NV_VSH_MAC_DP4                               7u
#define NV_VSH_MAC_DST                               8u
#define NV_VSH_MAC_MIN                               9u
#define NV_VSH_MAC_MAX                               10u
#define NV_VSH_MAC_SLT                               11u
#define NV_VSH_MAC_SGE                               12u
#define NV_VSH_MAC_ARL                               13u
// The MAC operations (bit = operation code) that read operand A, B, C; and
// the swizzle that leaves an operand as it is (xyzw).
#define NV_VSH_MAC_READS_A                           0x3FFEu
#define NV_VSH_MAC_READS_B                           0x1FF4u
#define NV_VSH_MAC_READS_C                           0x0018u
#define NV_VSH_SWZ_XYZW                              0x1Bu
#define NV_VSH_ILU_NOP                               0u
#define NV_VSH_ILU_MOV                               1u
#define NV_VSH_ILU_RCP                               2u
#define NV_VSH_ILU_RCC                               3u
#define NV_VSH_ILU_RSQ                               4u
#define NV_VSH_ILU_EXP                               5u
#define NV_VSH_ILU_LOG                               6u
#define NV_VSH_ILU_LIT                               7u
#endif // NV2A_REGS_H
