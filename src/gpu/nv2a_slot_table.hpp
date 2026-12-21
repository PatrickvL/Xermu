// ---------------------------------------------------------------------------
// nv2a_slot_table.hpp — the Kelvin registers the emulation reads by name,
// and where each is stored: its slot, a dword of the parser's register
// file.  The source of two generated tables:
//   gpu/shaders/nv2a_slots.h          NAME_SLOT for every register here
//                                     (NAME_VS: from a vertex state
//                                     version's start) and the blocks
//                                     (test_nv2a_slots --print, checked);
//   gpu/shaders/nv2a_method_code.glsl the slot in every Kelvin method's
//                                     entry (NV_METHOD_CODE), which the
//                                     parser's stores go by
//                                     (test_nv2a_method_code --print).
//
// The register file, in slots:
//   the open draw record   the registers a draw's state and extension
//                          records hold, at the records' own dwords
//                          (nv2a_draw_record.glsl: DS_x, REC_EXT_SLOT +
//                          EXT_x), among the fields the parser fills per
//                          draw: a draw's records are a copy of the block;
//   the vertex state       the registers a vertex state version holds, in
//                          the version's order (then the current
//                          attributes): a version is a copy of the block;
//   the parser's own       registers only the parser reads;
//   unread                 versioned methods nothing reads by name: the
//                          parser compares a write with the value stored,
//                          to tell whether the vertex state changed;
//   the sink               one slot for every other method's value.
//
// Nothing on a hot path looks a slot or a method up in this table; its
// slot -> method direction is for tests and debug dumps.
// ---------------------------------------------------------------------------
#pragma once
#include <cstdint>
#include <vector>
#include "nv2a_draw_record.hpp"
#include "shaders/nv2a_regs.h"
#include "shaders/nv2a_slots.h"

namespace systems::inline microsoft::xbox {

// D(name, n, DS_x) / E(name, n, EXT_x): a register of n consecutive dwords
//     held by the draw's state / extension record, at that field.
// V(name, n): one held by the vertex state.     P(name, n): the parser's own.
// TD / TE / TV(name[, field]): a texture stage's register, the four stages'
//     dwords one after the other (TEX_SLOT()).
// B(name, EXT_x): a texture stage's six bump environment dwords; the record
//     holds stages 1-3 (stage 0 has no bump mapping: the sink).
// A(name, of, i): another name for dword i of the register `of`.
#define NV2A_SLOT_LIST(D, E, V, P, TD, TE, TV, B, A) \
    /* the draw's state record */ \
    D(NV097_SET_SURFACE_FORMAT, 1, DS_SURFACE_FORMAT) D(NV097_SET_COMBINER_ALPHA_ICW, 8, DS_ALPHA_ICW) \
    D(NV097_SET_COMBINER_SPECULAR_FOG_CW0, 2, DS_SPEC_FOG_CW0) D(NV097_SET_FOG_COLOR, 1, DS_FOG_COLOR) \
    D(NV097_SET_BLEND_ENABLE, 1, DS_BLEND_ENABLE) D(NV097_SET_DEPTH_TEST_ENABLE, 1, DS_DEPTH_TEST) \
    D(NV097_SET_BLEND_FUNC_SFACTOR, 2, DS_BLEND_SFACTOR) \
    A(NV097_SET_BLEND_FUNC_DFACTOR, NV097_SET_BLEND_FUNC_SFACTOR, 1) \
    D(NV097_SET_BLEND_EQUATION, 1, DS_BLEND_EQUATION) D(NV097_SET_DEPTH_FUNC, 1, DS_DEPTH_FUNC) \
    D(NV097_SET_COLOR_MASK, 1, DS_COLOR_MASK) D(NV097_SET_DEPTH_MASK, 1, DS_DEPTH_MASK) \
    D(NV097_SET_VIEWPORT_OFFSET, 4, DS_VIEWPORT_OFFSET) A(NV097_SET_VIEWPORT_OFFSET_Y, NV097_SET_VIEWPORT_OFFSET, 1) \
    A(NV097_SET_VIEWPORT_OFFSET_Z, NV097_SET_VIEWPORT_OFFSET, 2) D(NV097_SET_COMBINER_FACTOR0, 8, DS_FACTOR0) \
    D(NV097_SET_COMBINER_FACTOR1, 8, DS_FACTOR1) D(NV097_SET_COMBINER_ALPHA_OCW, 8, DS_ALPHA_OCW) \
    D(NV097_SET_COMBINER_COLOR_ICW, 8, DS_COLOR_ICW) D(NV097_SET_VIEWPORT_SCALE, 4, DS_VIEWPORT_SCALE) \
    A(NV097_SET_VIEWPORT_SCALE_Y, NV097_SET_VIEWPORT_SCALE, 1) \
    A(NV097_SET_VIEWPORT_SCALE_Z, NV097_SET_VIEWPORT_SCALE, 2) D(NV097_SET_STIPPLE_CONTROL, 1, DS_STIPPLE_CONTROL) \
    D(NV097_SET_VERTEX_DATA_ARRAY_OFFSET, 16, DS_ATTR_OFFSET) \
    D(NV097_SET_VERTEX_DATA_ARRAY_FORMAT, 16, DS_ATTR_FORMAT) TD(NV097_SET_TEXTURE_OFFSET, DS_TEX_OFFSET) \
    TD(NV097_SET_TEXTURE_FORMAT, DS_TEX_FORMAT) TD(NV097_SET_TEXTURE_CONTROL0, DS_TEX_CONTROL0) \
    TD(NV097_SET_TEXTURE_FILTER, DS_TEX_FILTER) TD(NV097_SET_TEXTURE_IMAGE_RECT, DS_TEX_IMAGE_RECT) \
    D(NV097_SET_ZMIN_MAX_CONTROL, 1, DS_ZMIN_MAX_CONTROL) D(NV097_SET_COMBINER_COLOR_OCW, 8, DS_COLOR_OCW) \
    D(NV097_SET_COMBINER_CONTROL, 1, DS_COMBINER_CONTROL) \
    /* the draw's extension record */ \
    E(NV097_SET_CONTROL0, 1, EXT_CONTROL0) E(NV097_SET_ALPHA_TEST_ENABLE, 1, EXT_ALPHA_TEST) \
    E(NV097_SET_CULL_FACE_ENABLE, 1, EXT_CULL_ENABLE) E(NV097_SET_STENCIL_TEST_ENABLE, 1, EXT_STENCIL_TEST) \
    E(NV097_SET_ALPHA_FUNC, 2, EXT_ALPHA_FUNC) A(NV097_SET_ALPHA_REF, NV097_SET_ALPHA_FUNC, 1) \
    E(NV097_SET_BLEND_COLOR, 1, EXT_BLEND_COLOR) E(NV097_SET_STENCIL_MASK, 7, EXT_STENCIL_MASK) \
    E(NV097_SET_FRONT_POLYGON_MODE, 1, EXT_POLYGON_MODE) E(NV097_SET_CULL_FACE, 2, EXT_CULL_FACE) \
    A(NV097_SET_FRONT_FACE, NV097_SET_CULL_FACE, 1) E(NV097_SET_SHADER_CLIP_PLANE_MODE, 1, EXT_CLIP_PLANE_MODE) \
    E(NV097_SET_EYE_VECTOR, 3, EXT_EYE_VECTOR) A(NV097_SET_EYE_VECTOR_Y, NV097_SET_EYE_VECTOR, 1) \
    A(NV097_SET_EYE_VECTOR_Z, NV097_SET_EYE_VECTOR, 2) TE(NV097_SET_TEXTURE_ADDRESS, EXT_TEX_ADDRESS) \
    TE(NV097_SET_TEXTURE_CONTROL1, EXT_TEX_CONTROL1) TE(NV097_SET_TEXTURE_PALETTE, EXT_TEX_PALETTE) \
    E(NV097_SET_SPECULAR_FOG_FACTOR, 2, EXT_SPEC_FOG_FACTOR) E(NV097_SET_SHADOW_DEPTH_FUNC, 1, EXT_SHADOW_FUNC) \
    E(NV097_SET_SHADER_STAGE_PROGRAM, 1, EXT_SHADER_STAGES) E(NV097_SET_DOT_RGBMAPPING, 2, EXT_DOT_MAPPING) \
    E(NV097_SET_TRANSFORM_EXECUTION_MODE, 1, EXT_TRANSFORM_MODE) \
    E(NV097_SET_TRANSFORM_PROGRAM_START, 1, EXT_PROGRAM_START) B(NV097_SET_TEXTURE_SET_BUMP_ENV_MAT, EXT_BUMP_ENV) \
    /* the vertex state */ \
    V(NV097_SET_WINDOW_CLIP_HORIZONTAL, 8) V(NV097_SET_WINDOW_CLIP_VERTICAL, 8) V(NV097_SET_LIGHT_CONTROL, 1) \
    V(NV097_SET_COLOR_MATERIAL, 1) V(NV097_SET_FOG_MODE, 1) V(NV097_SET_FOG_GEN_MODE, 1) \
    A(NV097_SET_FOG_GEN_MODE_P, NV097_SET_FOG_GEN_MODE, 0) V(NV097_SET_FOG_ENABLE, 1) \
    A(NV097_SET_FOG_ENABLE_P, NV097_SET_FOG_ENABLE, 0) V(NV097_SET_WINDOW_CLIP_TYPE, 1) \
    V(NV097_SET_DITHER_ENABLE, 1) V(NV097_SET_LIGHTING_ENABLE, 1) V(NV097_SET_POINT_PARAMS_ENABLE, 1) \
    V(NV097_SET_POINT_SMOOTH_ENABLE, 1) V(NV097_SET_LINE_SMOOTH_ENABLE, 1) V(NV097_SET_POLY_SMOOTH_ENABLE, 1) \
    V(NV097_SET_SKIN_MODE, 1) V(NV097_SET_POLYGON_OFFSET_POINT_ENABLE, 1) V(NV097_SET_POLYGON_OFFSET_LINE_ENABLE, 1) \
    V(NV097_SET_POLYGON_OFFSET_FILL_ENABLE, 1) V(NV097_SET_SHADE_MODE, 1) V(NV097_SET_LINE_WIDTH, 1) \
    V(NV097_SET_POLYGON_OFFSET_SCALE_FACTOR, 1) V(NV097_SET_POLYGON_OFFSET_BIAS, 1) \
    V(NV097_SET_BACK_POLYGON_MODE, 1) V(NV097_SET_CLIP_MIN, 1) V(NV097_SET_CLIP_MAX, 1) \
    V(NV097_SET_NORMALIZATION_ENABLE, 1) V(NV097_SET_MATERIAL_EMISSION, 3) V(NV097_SET_MATERIAL_ALPHA, 1) \
    V(NV097_SET_SPECULAR_ENABLE, 1) V(NV097_SET_LIGHT_ENABLE_MASK, 1) V(NV097_SET_TEXGEN_S, 16) \
    V(NV097_SET_TEXTURE_MATRIX_ENABLE, 4) V(NV097_SET_POINT_SIZE, 1) V(NV097_SET_MODEL_VIEW_MATRIX0, 64) \
    V(NV097_SET_INVERSE_MODEL_VIEW_MATRIX0, 64) V(NV097_SET_COMPOSITE_MATRIX, 16) V(NV097_SET_TEXTURE_MATRIX0, 64) \
    V(NV097_SET_TEXGEN_PLANE_S, 64) V(NV097_SET_FOG_PARAMS, 3) \
    A(NV097_SET_FOG_PARAMS_SCALE, NV097_SET_FOG_PARAMS, 1) V(NV097_SET_TEXGEN_VIEW_MODEL, 1) \
    V(NV097_SET_FOG_PLANE, 4) V(NV097_SET_SPECULAR_PARAMS, 6) V(NV097_SET_PROVOKING_VERTEX, 1) \
    V(NV097_SET_SCENE_AMBIENT_COLOR, 3) V(NV097_SET_POINT_PARAMS, 8) \
    A(NV097_SET_POINT_PARAMS_SCALE_B, NV097_SET_POINT_PARAMS, 1) \
    A(NV097_SET_POINT_PARAMS_SCALE_C, NV097_SET_POINT_PARAMS, 2) \
    A(NV097_SET_POINT_PARAMS_SIZE_RANGE, NV097_SET_POINT_PARAMS, 3) \
    A(NV097_SET_POINT_PARAMS_SIZE_BIAS, NV097_SET_POINT_PARAMS, 6) \
    A(NV097_SET_POINT_PARAMS_MIN_SIZE, NV097_SET_POINT_PARAMS, 7) V(NV097_SET_EYE_POSITION, 4) \
    V(NV097_SET_COLOR_KEY_COLOR, 4) V(NV097_SET_BACK_LIGHT, 128) V(NV097_SET_LIGHT, 256) \
    V(NV097_SET_STIPPLE_PATTERN, 32) V(NV097_SET_BACK_SCENE_AMBIENT_COLOR, 3) V(NV097_SET_BACK_MATERIAL_ALPHA, 1) \
    V(NV097_SET_BACK_MATERIAL_EMISSION, 3) V(NV097_SET_LOGIC_OP_ENABLE, 1) V(NV097_SET_LOGIC_OP, 1) \
    TV(NV097_SET_TEXTURE_BORDER_COLOR) V(NV097_SET_SMOOTHING_CONTROL, 1) V(NV097_SET_SPECULAR_PARAMS_BACK, 6) \
    /* the parser's own */ \
    P(NV097_SET_CONTEXT_DMA_COLOR, 1) P(NV097_SET_CONTEXT_DMA_ZETA, 1) P(NV097_SET_CONTEXT_DMA_REPORT, 1) \
    P(NV097_SET_SURFACE_CLIP_HORIZONTAL, 1) P(NV097_SET_SURFACE_CLIP_VERTICAL, 1) P(NV097_SET_SURFACE_PITCH, 1) \
    P(NV097_SET_SURFACE_COLOR_OFFSET, 1) P(NV097_SET_SURFACE_ZETA_OFFSET, 1) P(NV097_SET_TWO_SIDE_LIGHT_EN, 1) \
    P(NV097_SET_ZPASS_PIXEL_COUNT_ENABLE, 1) P(NV097_SET_BEGIN_END, 1) P(NV097_SET_ZSTENCIL_CLEAR_VALUE, 1) \
    P(NV097_SET_COLOR_CLEAR_VALUE, 1) P(NV097_SET_CLEAR_RECT_HORIZONTAL, 1) P(NV097_SET_CLEAR_RECT_VERTICAL, 1) \
    P(NV097_SET_BEGIN_PATCH0, 1) P(NV097_SET_BEGIN_PATCH2, 1) P(NV097_SET_BEGIN_PATCH3, 1) \
    P(NV097_SET_BEGIN_TRANSITION2, 1) P(NV097_SET_TRANSFORM_DATA, 4) P(NV097_SET_TRANSFORM_PROGRAM_CXT_WRITE_EN, 1)

struct Nv2aSlot {
    enum Kind : uint8_t { RECORD, VSTATE, PARSER, BUMP, ALIAS };
    const char* name;
    uint32_t method;   // the register's first method
    uint32_t count;    // its dwords (per stage, for a texture register)
    uint32_t stages;   // 1, or the texture stages
    Kind     kind;
    uint32_t at;       // RECORD / BUMP: its dword in the open record; ALIAS: its register's entry
    uint32_t of_i;     // ALIAS: the dword of that register
    uint32_t slot;     // NAME_SLOT as nv2a_slots.h has it (BUMP: none)
};
namespace nv2a_slot_detail {
enum Index : uint32_t {
#define X(m, ...) I_##m,
    NV2A_SLOT_LIST(X, X, X, X, X, X, X, X, X)
#undef X
};
constexpr uint32_t TS = NV097_TEXTURE_STAGES, EXT = nv2a_rec::DRAW_STATE_DWORDS;
}
inline constexpr Nv2aSlot NV2A_SLOTS[] = {
#define D(m, n, f)  {#m, m, n, 1, Nv2aSlot::RECORD, nv2a_rec::f, 0, m##_SLOT},
#define E(m, n, f)  {#m, m, n, 1, Nv2aSlot::RECORD, nv2a_slot_detail::EXT + nv2a_rec::f, 0, m##_SLOT},
#define V(m, n)     {#m, m, n, 1, Nv2aSlot::VSTATE, 0, 0, m##_SLOT},
#define P(m, n)     {#m, m, n, 1, Nv2aSlot::PARSER, 0, 0, m##_SLOT},
#define TD(m, f)    {#m, m, 1, nv2a_slot_detail::TS, Nv2aSlot::RECORD, nv2a_rec::f, 0, m##_SLOT},
#define TE(m, f)    {#m, m, 1, nv2a_slot_detail::TS, Nv2aSlot::RECORD, nv2a_slot_detail::EXT + nv2a_rec::f, 0, m##_SLOT},
#define TV(m)       {#m, m, 1, nv2a_slot_detail::TS, Nv2aSlot::VSTATE, 0, 0, m##_SLOT},
#define B(m, f)     {#m, m, 6, nv2a_slot_detail::TS, Nv2aSlot::BUMP, nv2a_slot_detail::EXT + nv2a_rec::f, 0, 0},
#define A(m, of, i) {#m, m, 1, 1, Nv2aSlot::ALIAS, nv2a_slot_detail::I_##of, i, m##_SLOT},
    NV2A_SLOT_LIST(D, E, V, P, TD, TE, TV, B, A)
#undef D
#undef E
#undef V
#undef P
#undef TD
#undef TE
#undef TV
#undef B
#undef A
};
constexpr uint32_t NV2A_SLOT_NAMES = sizeof(NV2A_SLOTS) / sizeof(NV2A_SLOTS[0]);
constexpr uint32_t NV2A_METHODS = 0x2000 / 4;   // Kelvin method dwords

// The layout the list gives: each entry's slot, the blocks' bounds, and
// every method's slot.  `versioned(method)`: the parser compares a write
// of the method with its stored value (nv2a_method_code.glsl: the
// *_VERSIONED codes), so it needs a slot of its own.
struct Nv2aSlotLayout {
    uint32_t entry[NV2A_SLOT_NAMES];
    uint32_t rec_ext, rec_end, vs_first, vs_end, attr, parser, unread, sink, slots;
    uint16_t method[NV2A_METHODS];
};
template <class Versioned>
Nv2aSlotLayout nv2a_slot_layout(Versioned versioned) {
    constexpr uint32_t NONE = 0xFFFF;
    Nv2aSlotLayout l = {};
    for (uint16_t& m : l.method) m = NONE;
    const auto place = [&l](uint32_t i, uint32_t slot) {
        const Nv2aSlot& e = NV2A_SLOTS[i];
        l.entry[i] = slot;
        for (uint32_t t = 0; t < e.stages; t++)
            for (uint32_t k = 0; k < e.count; k++)
                l.method[e.method / 4u + t * (NV097_TEXTURE_STRIDE / 4u) + k] = uint16_t(slot + t * e.count + k);
    };
    l.rec_ext = nv2a_rec::DRAW_STATE_DWORDS;
    l.rec_end = l.vs_first = l.rec_ext + nv2a_rec::DRAW_EXT_DWORDS;
    uint32_t next = l.vs_first;
    for (uint32_t i = 0; i < NV2A_SLOT_NAMES; i++) {
        const Nv2aSlot& e = NV2A_SLOTS[i];
        if (e.kind == Nv2aSlot::RECORD) place(i, e.at);
        else if (e.kind == Nv2aSlot::BUMP) place(i, e.at - e.count);   // (stage 1 at the field)
        else if (e.kind == Nv2aSlot::VSTATE) { place(i, next); next += e.count * e.stages; }
    }
    l.vs_end = l.attr = (next + 3u) & ~3u;
    l.parser = next = l.attr + 64u;
    for (uint32_t i = 0; i < NV2A_SLOT_NAMES; i++)
        if (NV2A_SLOTS[i].kind == Nv2aSlot::PARSER) { place(i, next); next += NV2A_SLOTS[i].count * NV2A_SLOTS[i].stages; }
    for (uint32_t i = 0; i < NV2A_SLOT_NAMES; i++)
        if (NV2A_SLOTS[i].kind == Nv2aSlot::ALIAS) l.entry[i] = l.entry[NV2A_SLOTS[i].at] + NV2A_SLOTS[i].of_i;
    l.unread = next;
    for (uint32_t m = 0; m < NV2A_METHODS; m++)
        if (l.method[m] == NONE && versioned(m * 4u)) l.method[m] = uint16_t(next++);
    l.sink = next++;
    for (uint32_t i = 0; i < NV2A_SLOT_NAMES; i++)   // (stage 0's bump environment)
        if (NV2A_SLOTS[i].kind == Nv2aSlot::BUMP)
            for (uint32_t k = 0; k < NV2A_SLOTS[i].count; k++) l.method[NV2A_SLOTS[i].method / 4u + k] = uint16_t(l.sink);
    for (uint16_t& m : l.method) if (m == NONE) m = uint16_t(l.sink);
    l.slots = (next + 3u) & ~3u;
    return l;
}

// The register file as the methods' values: view[method / 4] for every
// method with a slot of its own, 0 for the others.  `method_slot`: the
// methods' slots (Nv2aSlotLayout::method).
inline std::vector<uint32_t> nv2a_register_view(const uint32_t* file, const uint16_t* method_slot, uint32_t sink) {
    std::vector<uint32_t> view(NV2A_METHODS);
    for (uint32_t m = 0; m < NV2A_METHODS; m++) view[m] = method_slot[m] == sink ? 0u : file[method_slot[m]];
    return view;
}

} // namespace systems::inline microsoft::xbox
