// ---------------------------------------------------------------------------
// nv2a_slot_table.hpp — the Kelvin registers the emulation reads by name,
// and where each is stored: its slot, a dword of the parser's register file
// (and of a vertex state version, for a versioned register).  The source of
// gpu/shaders/nv2a_slots.h, whose NAME_SLOT constants the shaders and the
// C++ code index with: test_nv2a_slots prints that header from this list
// (--print) and checks the committed one against it.
//
// The table also maps a slot back to its method.  That is for tests and
// debug dumps only: nothing on a hot path looks a slot or a method up here.
//
// Slots now: a register's method / 4, the register file being indexed by
// method.
// ---------------------------------------------------------------------------
#pragma once
#include <cstdint>
#include "shaders/nv2a_regs.h"
#include "shaders/nv2a_slots.h"

namespace systems::inline microsoft::xbox {

// R(name, n): a register of n consecutive dwords (an array, a matrix, a
//             group of registers the code reads as one run).
// T(name, n): a texture stage's register of n dwords, once per stage,
//             TEX_SLOT_STRIDE slots apart (TEX_SLOT()).
// A(name, of, i): another name for dword i of the register `of`.
#define NV2A_SLOT_LIST(R, T, A) \
    R(NV097_SET_CONTEXT_DMA_COLOR, 1) R(NV097_SET_CONTEXT_DMA_ZETA, 1) R(NV097_SET_CONTEXT_DMA_REPORT, 1) \
    R(NV097_SET_SURFACE_CLIP_HORIZONTAL, 1) R(NV097_SET_SURFACE_CLIP_VERTICAL, 1) R(NV097_SET_SURFACE_FORMAT, 1) \
    R(NV097_SET_SURFACE_PITCH, 1) R(NV097_SET_SURFACE_COLOR_OFFSET, 1) R(NV097_SET_SURFACE_ZETA_OFFSET, 1) \
    R(NV097_SET_COMBINER_ALPHA_ICW, 8) R(NV097_SET_COMBINER_SPECULAR_FOG_CW0, 2) \
    R(NV097_SET_CONTROL0, 1) R(NV097_SET_LIGHT_CONTROL, 1) R(NV097_SET_COLOR_MATERIAL, 1) R(NV097_SET_FOG_MODE, 1) \
    R(NV097_SET_FOG_GEN_MODE, 1) A(NV097_SET_FOG_GEN_MODE_P, NV097_SET_FOG_GEN_MODE, 0) \
    R(NV097_SET_FOG_ENABLE, 1) A(NV097_SET_FOG_ENABLE_P, NV097_SET_FOG_ENABLE, 0) \
    R(NV097_SET_FOG_COLOR, 1) R(NV097_SET_WINDOW_CLIP_TYPE, 1) \
    R(NV097_SET_WINDOW_CLIP_HORIZONTAL, 8) R(NV097_SET_WINDOW_CLIP_VERTICAL, 8) \
    R(NV097_SET_ALPHA_TEST_ENABLE, 1) R(NV097_SET_BLEND_ENABLE, 1) R(NV097_SET_CULL_FACE_ENABLE, 1) \
    R(NV097_SET_DEPTH_TEST_ENABLE, 1) R(NV097_SET_DITHER_ENABLE, 1) R(NV097_SET_LIGHTING_ENABLE, 1) \
    R(NV097_SET_POINT_PARAMS_ENABLE, 1) R(NV097_SET_POINT_SMOOTH_ENABLE, 1) R(NV097_SET_LINE_SMOOTH_ENABLE, 1) \
    R(NV097_SET_POLY_SMOOTH_ENABLE, 1) R(NV097_SET_SKIN_MODE, 1) R(NV097_SET_STENCIL_TEST_ENABLE, 1) \
    R(NV097_SET_POLYGON_OFFSET_POINT_ENABLE, 1) R(NV097_SET_POLYGON_OFFSET_LINE_ENABLE, 1) \
    R(NV097_SET_POLYGON_OFFSET_FILL_ENABLE, 1) \
    R(NV097_SET_ALPHA_FUNC, 2) A(NV097_SET_ALPHA_REF, NV097_SET_ALPHA_FUNC, 1) \
    R(NV097_SET_BLEND_FUNC_SFACTOR, 2) A(NV097_SET_BLEND_FUNC_DFACTOR, NV097_SET_BLEND_FUNC_SFACTOR, 1) \
    R(NV097_SET_BLEND_COLOR, 1) R(NV097_SET_BLEND_EQUATION, 1) R(NV097_SET_DEPTH_FUNC, 1) \
    R(NV097_SET_COLOR_MASK, 1) R(NV097_SET_DEPTH_MASK, 1) \
    R(NV097_SET_STENCIL_MASK, 7) /* mask, func, ref, func mask, the three ops */ \
    R(NV097_SET_SHADE_MODE, 1) R(NV097_SET_LINE_WIDTH, 1) \
    R(NV097_SET_POLYGON_OFFSET_SCALE_FACTOR, 1) R(NV097_SET_POLYGON_OFFSET_BIAS, 1) \
    R(NV097_SET_FRONT_POLYGON_MODE, 1) R(NV097_SET_BACK_POLYGON_MODE, 1) \
    R(NV097_SET_CLIP_MIN, 1) R(NV097_SET_CLIP_MAX, 1) \
    R(NV097_SET_CULL_FACE, 2) A(NV097_SET_FRONT_FACE, NV097_SET_CULL_FACE, 1) \
    R(NV097_SET_NORMALIZATION_ENABLE, 1) R(NV097_SET_MATERIAL_EMISSION, 3) R(NV097_SET_MATERIAL_ALPHA, 1) \
    R(NV097_SET_SPECULAR_ENABLE, 1) R(NV097_SET_LIGHT_ENABLE_MASK, 1) \
    R(NV097_SET_TEXGEN_S, 16) R(NV097_SET_TEXTURE_MATRIX_ENABLE, 4) R(NV097_SET_POINT_SIZE, 1) \
    R(NV097_SET_MODEL_VIEW_MATRIX0, 64) R(NV097_SET_INVERSE_MODEL_VIEW_MATRIX0, 64) \
    R(NV097_SET_COMPOSITE_MATRIX, 16) R(NV097_SET_TEXTURE_MATRIX0, 64) R(NV097_SET_TEXGEN_PLANE_S, 64) \
    R(NV097_SET_FOG_PARAMS, 3) A(NV097_SET_FOG_PARAMS_SCALE, NV097_SET_FOG_PARAMS, 1) \
    R(NV097_SET_TEXGEN_VIEW_MODEL, 1) R(NV097_SET_FOG_PLANE, 4) \
    R(NV097_SET_SPECULAR_PARAMS, 6) R(NV097_SET_PROVOKING_VERTEX, 1) R(NV097_SET_SCENE_AMBIENT_COLOR, 3) \
    R(NV097_SET_VIEWPORT_OFFSET, 4) A(NV097_SET_VIEWPORT_OFFSET_Y, NV097_SET_VIEWPORT_OFFSET, 1) \
    A(NV097_SET_VIEWPORT_OFFSET_Z, NV097_SET_VIEWPORT_OFFSET, 2) \
    R(NV097_SET_POINT_PARAMS, 8) A(NV097_SET_POINT_PARAMS_SCALE_B, NV097_SET_POINT_PARAMS, 1) \
    A(NV097_SET_POINT_PARAMS_SCALE_C, NV097_SET_POINT_PARAMS, 2) A(NV097_SET_POINT_PARAMS_SIZE_RANGE, NV097_SET_POINT_PARAMS, 3) \
    A(NV097_SET_POINT_PARAMS_SIZE_BIAS, NV097_SET_POINT_PARAMS, 6) A(NV097_SET_POINT_PARAMS_MIN_SIZE, NV097_SET_POINT_PARAMS, 7) \
    R(NV097_SET_EYE_POSITION, 4) R(NV097_SET_COMBINER_FACTOR0, 8) R(NV097_SET_COMBINER_FACTOR1, 8) \
    R(NV097_SET_COMBINER_ALPHA_OCW, 8) R(NV097_SET_COMBINER_COLOR_ICW, 8) R(NV097_SET_COLOR_KEY_COLOR, 4) \
    R(NV097_SET_VIEWPORT_SCALE, 4) A(NV097_SET_VIEWPORT_SCALE_Y, NV097_SET_VIEWPORT_SCALE, 1) \
    A(NV097_SET_VIEWPORT_SCALE_Z, NV097_SET_VIEWPORT_SCALE, 2) \
    R(NV097_SET_TRANSFORM_PROGRAM, 32) \
    R(NV097_SET_BACK_LIGHT, 128) /* 8 lights x BACK_LIGHT_SLOT_STRIDE */ \
    R(NV097_SET_LIGHT, 256)      /* 8 lights x LIGHT_SLOT_STRIDE */ \
    R(NV097_SET_STIPPLE_CONTROL, 1) R(NV097_SET_STIPPLE_PATTERN, 32) \
    R(NV097_SET_VERTEX_DATA_ARRAY_OFFSET, 16) R(NV097_SET_VERTEX_DATA_ARRAY_FORMAT, 16) \
    R(NV097_SET_BACK_SCENE_AMBIENT_COLOR, 3) R(NV097_SET_BACK_MATERIAL_ALPHA, 1) R(NV097_SET_BACK_MATERIAL_EMISSION, 3) \
    R(NV097_SET_LOGIC_OP_ENABLE, 1) R(NV097_SET_LOGIC_OP, 1) R(NV097_SET_TWO_SIDE_LIGHT_EN, 1) \
    R(NV097_SET_ZPASS_PIXEL_COUNT_ENABLE, 1) R(NV097_SET_SHADER_CLIP_PLANE_MODE, 1) R(NV097_SET_BEGIN_END, 1) \
    R(NV097_SET_EYE_VECTOR, 3) A(NV097_SET_EYE_VECTOR_Y, NV097_SET_EYE_VECTOR, 1) \
    A(NV097_SET_EYE_VECTOR_Z, NV097_SET_EYE_VECTOR, 2) \
    T(NV097_SET_TEXTURE_OFFSET, 1) T(NV097_SET_TEXTURE_FORMAT, 1) T(NV097_SET_TEXTURE_ADDRESS, 1) \
    T(NV097_SET_TEXTURE_CONTROL0, 1) T(NV097_SET_TEXTURE_CONTROL1, 1) T(NV097_SET_TEXTURE_FILTER, 1) \
    T(NV097_SET_TEXTURE_IMAGE_RECT, 1) T(NV097_SET_TEXTURE_PALETTE, 1) T(NV097_SET_TEXTURE_BORDER_COLOR, 1) \
    T(NV097_SET_TEXTURE_SET_BUMP_ENV_MAT, 6) /* matrix, scale, offset */ \
    R(NV097_SET_ZMIN_MAX_CONTROL, 1) R(NV097_SET_SMOOTHING_CONTROL, 1) \
    R(NV097_SET_ZSTENCIL_CLEAR_VALUE, 1) R(NV097_SET_COLOR_CLEAR_VALUE, 1) \
    R(NV097_SET_CLEAR_RECT_HORIZONTAL, 1) R(NV097_SET_CLEAR_RECT_VERTICAL, 1) \
    R(NV097_SET_BEGIN_PATCH0, 1) R(NV097_SET_BEGIN_PATCH2, 1) R(NV097_SET_BEGIN_PATCH3, 1) \
    R(NV097_SET_BEGIN_TRANSITION2, 1) \
    R(NV097_SET_SPECULAR_FOG_FACTOR, 2) R(NV097_SET_SPECULAR_PARAMS_BACK, 6) \
    R(NV097_SET_COMBINER_COLOR_OCW, 8) R(NV097_SET_COMBINER_CONTROL, 1) R(NV097_SET_SHADOW_DEPTH_FUNC, 1) \
    R(NV097_SET_SHADER_STAGE_PROGRAM, 1) R(NV097_SET_DOT_RGBMAPPING, 2) /* and the other-stage inputs */ \
    R(NV097_SET_TRANSFORM_DATA, 4) R(NV097_SET_TRANSFORM_EXECUTION_MODE, 1) \
    R(NV097_SET_TRANSFORM_PROGRAM_CXT_WRITE_EN, 1) R(NV097_SET_TRANSFORM_PROGRAM_START, 1)

struct Nv2aSlot {
    const char* name;
    uint32_t method;   // the register's first method
    uint32_t count;    // its dwords (per stage, for a texture register)
    uint32_t stages;   // 1, or the texture stages
    uint32_t slot;     // NAME_SLOT, as nv2a_slots.h has it
    int32_t  of;       // an alias: dword `of_i` of entry `of` of NV2A_SLOTS; else -1
    uint32_t of_i;
};
namespace nv2a_slot_detail {
enum Index : int32_t {
#define R(m, n) I_##m,
#define T(m, n) I_##m,
#define A(m, of, i) I_##m,
    NV2A_SLOT_LIST(R, T, A)
#undef R
#undef T
#undef A
};
}
inline constexpr Nv2aSlot NV2A_SLOTS[] = {
#define R(m, n) {#m, m, n, 1, m##_SLOT, -1, 0},
#define T(m, n) {#m, m, n, NV097_TEXTURE_STAGES, m##_SLOT, -1, 0},
#define A(m, of, i) {#m, m, 1, 1, m##_SLOT, nv2a_slot_detail::I_##of, i},
    NV2A_SLOT_LIST(R, T, A)
#undef R
#undef T
#undef A
};

// The slot the layout gives entry `e` (what nv2a_slots.h must say).
constexpr uint32_t nv2a_slot_of(const Nv2aSlot& e) { return e.method / 4u; }
constexpr uint32_t NV2A_TEX_SLOT_STRIDE = NV097_TEXTURE_STRIDE / 4u;
constexpr uint32_t NV2A_LIGHT_SLOT_STRIDE = NV097_LIGHT_STRIDE / 4u;
constexpr uint32_t NV2A_BACK_LIGHT_SLOT_STRIDE = NV097_BACK_LIGHT_STRIDE / 4u;

// The method stored at `slot`, or ~0 for a slot no listed register has.
// (Tests and debug dumps.)
inline uint32_t nv2a_slot_method(uint32_t slot) {
    for (const Nv2aSlot& e : NV2A_SLOTS) {
        if (e.of >= 0) continue;
        for (uint32_t t = 0; t < e.stages; t++) {
            const uint32_t first = e.slot + t * TEX_SLOT_STRIDE;
            if (slot >= first && slot < first + e.count) return e.method + t * NV097_TEXTURE_STRIDE + (slot - first) * 4u;
        }
    }
    return ~0u;
}

} // namespace systems::inline microsoft::xbox
