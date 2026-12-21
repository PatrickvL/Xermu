// nv2a_xf_class.hpp -- a draw's transform class, from the state buffer.
//
// The class says which parts of the vertex transform a draw needs
// (shaders/nv2a_xform.glsl, "Transform classes"): bit 0 the vertex program
// interpreter, bit 1 the fixed function (a draw without a program, or with
// LIGHTING_ENABLE in its vertex state version: a lit program's colours are
// the fixed function's).  The renderer picks the draw's pre-transform /
// vertex shader pipeline by it.  nv2a_xf_class() is the shader source's
// xf_draw_class() (test_nv2a_xform compares the two).
#pragma once
#include <cstddef>
#include <cstdint>
#include "nv2a_draw_record.hpp"
#include "shaders/nv2a_regs.h"
#include "shaders/nv2a_slots.h"

namespace systems::inline microsoft::xbox {

// The state buffer's layout (GpuBufferLayout, nv2a_common.glsl; the
// renderer asserts these against GpuBufferLayout).
struct Nv2aXfLayout {
    static constexpr uint32_t DRAW_EXT_DW = 0xC0000 / 4, DRAW_EXT_DWORDS = nv2a_rec::DRAW_EXT_DWORDS;
    static constexpr uint32_t VSTATE_DW = 0x600000 / 4, MAX_VSTATE = 256;
    static constexpr uint32_t VSTATE_FIRST_METHOD = NV097_SET_COMBINER_ALPHA_ICW + 4 * NV097_COMBINER_STAGES;   // 0x0280
    static constexpr uint32_t VSTATE_FIRST = VSTATE_FIRST_METHOD / 4;   // the block's first slot
    static constexpr uint32_t VSTATE_REG_DWORDS = (NV097_SET_COMBINER_COLOR_OCW - VSTATE_FIRST_METHOD) / 4;     // 1776
};

// `state`: the state buffer's dwords.  3 (every part) for a vertex state
// version out of range.
inline uint32_t nv2a_xf_class(const uint32_t* state, uint32_t draw) {
    using L = Nv2aXfLayout;
    const uint32_t* ext = state + L::DRAW_EXT_DW + size_t(draw) * L::DRAW_EXT_DWORDS;
    if ((ext[nv2a_rec::EXT_TRANSFORM_MODE] & 3u) != 2u) return 2u;
    const uint32_t version = ext[nv2a_rec::EXT_VSTATE] & 0xFFFFu;
    if (version >= L::MAX_VSTATE) return 3u;
    // (nv2a_common.glsl vstate_base(): the registers by slot, from VSTATE_FIRST.)
    const uint32_t* regs = state + L::VSTATE_DW + size_t(version) * L::VSTATE_REG_DWORDS;
    return regs[NV097_SET_LIGHTING_ENABLE_SLOT - L::VSTATE_FIRST] != 0u ? 3u : 1u;
}

} // namespace systems::xbox
