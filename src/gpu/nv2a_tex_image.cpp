// nv2a_tex_image.cpp — a texture's first level as RGBA8 (nv2a_tex_image.hpp).
#include "nv2a_tex_image.hpp"
#include "nv2a_texdecode_cpp.hpp"

#include <cstring>

namespace systems::inline microsoft::xbox {

bool nv2a_texture_rgba(uint32_t format, const uint8_t* bits, size_t size, std::vector<uint32_t>& rgba,
                       uint32_t& width, uint32_t& height) {
    using NvTex = glsl::TexDecode::NvTex;
    using glsl::uvec4;
    glsl::TexDecode probe;
    const NvTex t = probe.nv_tex_setup(format | NV_PLACE(NV097_SET_TEXTURE_FORMAT_BORDER_SOURCE), 0u, 0u, 0u, 0u);
    if (t.lin || t.cube || t.dims != 2u || t.cf == NV097_SET_TEXTURE_FORMAT_COLOR_SZ_I8_A8R8G8B8 || probe.nv_fmt_yuv(t.cf) ||
        t.sx > 1024u || t.sy > 1024u)
        return false;
    const uvec4 s = probe.nv_level_size(t, 0u);
    const uint32_t bytes = probe.nv_level_bytes(t, 0u);
    if (size < bytes) return false;
    uint32_t pow2 = 4;
    while (pow2 < bytes) pow2 <<= 1;
    std::vector<uint32_t> ram(pow2 / 4u, 0u);
    std::memcpy(ram.data(), bits, bytes);
    glsl::TexDecode d(ram.data(), pow2);
    width = t.sx;
    height = t.sy;
    rgba.resize(size_t(width) * height);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width; ++x) {
            const uvec4 c = t.dxt ? d.nv_texel_packed_bytes(t, 0u, x, y, 0u, s) : d.nv_texel_bytes(t, d.nv_texel_raw(t, 0u, x, y, 0u, s));
            rgba[size_t(y) * width + x] = c.x | c.y << 8 | c.z << 16 | c.w << 24;
        }
    return true;
}

} // namespace systems::xbox
