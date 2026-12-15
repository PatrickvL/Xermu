#pragma once
// ---------------------------------------------------------------------------
// nv2a_texdecode_cpp.hpp — the NV2A texel decode (shaders/nv2a_texdecode.glsl)
// compiled as C++: the body of struct glsl::TexDecode, over a guest RAM
// image (ram_read32()).  The texture cache uses its layout; the decode is
// test_nv2a_texdecode's.
// ---------------------------------------------------------------------------
#include "nv2a_glsl_cpp.hpp"

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-attributes"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wattributes"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 5030)    // attribute is not recognized ([[dont_unroll]])
#pragma warning(disable : 5222)    // unscoped attribute names are reserved
#endif

// (The shared source's macros, as the other C++ includers define them.)
#ifndef CONST_ARRAY
#define CONST_ARRAY(T, name, n) static constexpr T name[n] = {
#define CONST_ARRAY_END }
#endif

namespace systems::inline microsoft::xbox {
namespace glsl {

struct TexDecode {
    const uint* ram = nullptr;   // guest RAM dwords (none: reads 0)
    uint ram_mask = 0u;          // its size in bytes - 1 (a power of two)
    TexDecode() = default;
    TexDecode(const void* r, uint bytes) : ram(static_cast<const uint*>(r)), ram_mask(bytes - 1u) {}
    uint ram_read32(uint addr) const { return ram ? ram[(addr & ram_mask) >> 2] : 0u; }

#include "shaders/nv2a_convert.glsl"   // (nv_u8())
#include "shaders/nv2a_texdecode.glsl"
};

} // namespace glsl
} // namespace systems::xbox

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif
