#pragma once
// ---------------------------------------------------------------------------
// nv2a_draw_record.hpp — the fields of a draw's state records (DS_*, EXT_*,
// dword offsets) for the C++ code: the shaders' own list
// (shaders/nv2a_draw_record.glsl), compiled as constants of namespace
// nv2a_rec.
// ---------------------------------------------------------------------------
#include <cstdint>

namespace systems::inline microsoft::xbox::nv2a_rec {
using uint = uint32_t;
#pragma push_macro("CONST")
#undef CONST
#define CONST inline constexpr
#include "shaders/nv2a_draw_record.glsl"
#pragma pop_macro("CONST")
// The 4-word reads of the fragment shader (nv2a_draw.frag.glsl g_d0, g_e0,
// e12, e28, ds4()): each group in one aligned quadruple, in this order.
static_assert(DS_SURFACE_FORMAT < 4 && DS_PRIMITIVE < 4 && DS_STIPPLE_CONTROL < 4 && DS_ZMIN_MAX_CONTROL < 4 &&
              EXT_VSTATE < 4 && EXT_SHADER_STAGES < 4 && EXT_CULL_ENABLE < 4 && EXT_POLYGON_MODE < 4);
static_assert(EXT_ALPHA_TEST % 4 == 0 && EXT_ALPHA_FUNC == EXT_ALPHA_TEST + 1 && EXT_ALPHA_REF == EXT_ALPHA_TEST + 2 &&
              EXT_STENCIL_TEST == EXT_ALPHA_TEST + 3);
static_assert(EXT_CULL_FACE % 4 == 0 && EXT_FRONT_FACE == EXT_CULL_FACE + 1 && EXT_CONTROL0 == EXT_CULL_FACE + 2 &&
              EXT_ZETA_KIND == EXT_CULL_FACE + 3);
static_assert(DS_BLEND_ENABLE % 4 == 0 && DS_BLEND_EQUATION == DS_BLEND_ENABLE + 3 && DS_DEPTH_TEST % 4 == 0 &&
              DS_COLOR_MASK == DS_DEPTH_TEST + 3);
} // namespace systems::xbox::nv2a_rec
