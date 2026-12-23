#pragma once
// ---------------------------------------------------------------------------
// nv2a_fs_key_tex.hpp — the texture stages' part of the draw fragment
// shader's key (Nv2aFsKey): a stage's class word, specialization constant
// 17 + stage (layout: shaders/nv2a_tex_key.glsl; 0 = generic).
// ---------------------------------------------------------------------------
#include <cstdint>

namespace systems::inline microsoft::xbox {

// Stage `stage`'s class word for a draw: `ds` its state snapshot (128
// dwords), `ext` its extension record (64 dwords, EXT_*).  Pure: the state
// words only.  `host_image`: the stage's texture has a host image this batch
// (Nv2aTexCache::host_mask()); bit 9 is then set where the stage's state
// allows the device's sampler (nv_tex_host_ok()).
uint32_t nv2a_tex_stage_key(const uint32_t* ds, const uint32_t* ext, unsigned stage, bool host_image = false);

// Whether stage `stage` of a draw samples its texture (nv_tex_samples()): a
// stage that does not reads no texel, whatever texture it has enabled.
bool nv2a_tex_samples(const uint32_t* ds, const uint32_t* ext, unsigned stage);

// Whether stage `stage` of a draw samples a host image when its texture has
// one (class bit 9, nv_tex_host_ok()).
bool nv2a_tex_host_class(const uint32_t* ds, const uint32_t* ext, unsigned stage);

// Whether the lean pipeline draws a stage of class word `w` as the generic
// one does (shaders/nv2a_tex_key.glsl nv_tex_lean_ok()).
bool nv2a_tex_lean_ok(uint32_t w);

} // namespace systems::xbox
