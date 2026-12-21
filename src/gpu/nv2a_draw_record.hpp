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
} // namespace systems::xbox::nv2a_rec
