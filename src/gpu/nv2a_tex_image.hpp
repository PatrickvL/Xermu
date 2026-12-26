#pragma once
// ---------------------------------------------------------------------------
// nv2a_tex_image.hpp — a 2D texture's first level as RGBA8 on the CPU,
// through the texel decode the shaders use (nv2a_texdecode.glsl): for
// pictures outside the emulated GPU (the library's title images).
// ---------------------------------------------------------------------------
#include <cstddef>
#include <cstdint>
#include <vector>

namespace systems::inline microsoft::xbox {

// `format`: a TEXTURE_FORMAT word (its border bit ignored); `bits`: level 0,
// swizzled or DXT (linear, YUV and palette formats are refused).  `rgba`
// per texel, row by row: R in the low byte, A in the high one.  False for a
// refused format, a level over 1024 texels a side, or too few bytes.
bool nv2a_texture_rgba(uint32_t format, const uint8_t* bits, size_t size, std::vector<uint32_t>& rgba,
                       uint32_t& width, uint32_t& height);

} // namespace systems::xbox
