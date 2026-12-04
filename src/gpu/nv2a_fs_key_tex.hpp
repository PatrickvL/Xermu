#pragma once
// ---------------------------------------------------------------------------
// nv2a_fs_key_tex.hpp — the texture stages' part of the draw fragment
// shader's key (Nv2aFsKey): a stage's class word, specialization constant
// 17 + stage (layout: shaders/nv2a_tex_key.glsl; 0 = generic).
// ---------------------------------------------------------------------------
#include <cstdint>

namespace xbox {

// Stage `stage`'s class word for a draw: `ds` its state snapshot (128
// dwords), `ext` its extension record (64 dwords, EXT_*).  Pure: the state
// words only.
uint32_t nv2a_tex_stage_key(const uint32_t* ds, const uint32_t* ext, unsigned stage);

} // namespace xbox
