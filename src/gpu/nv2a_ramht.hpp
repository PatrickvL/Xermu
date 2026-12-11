// nv2a_ramht.hpp — the RAMHT hash (shaders/nv2a_ramht.glsl) for C++ code
// outside the parser's build.
#pragma once
#include <cstdint>

namespace nv2a_ramht {
using uint = uint32_t;
#define NV2A_RAMHT_FN inline
#include "shaders/nv2a_ramht.glsl"
#undef NV2A_RAMHT_FN

// The instance offset (bytes) of the object `handle` names, or ~0u.
// `read(offset)` reads a dword of instance memory.
template <class Read>
inline uint32_t lookup(uint32_t reg, uint32_t handle, Read&& read) {
    const uint32_t base = nv_ramht_base(reg), mask = nv_ramht_size(reg) - 1u;
    uint32_t o = nv_ramht_first(reg, handle);
    for (uint32_t i = nv_ramht_search(reg); i != 0u; --i, o = (o + 8u) & mask) {
        if (read(base + o) != handle) continue;
        const uint32_t ctx = read(base + o + 4u);
        if (nv_ramht_valid(reg, ctx)) return (ctx & 0xFFFFu) << 4;
    }
    return ~0u;
}
}  // namespace nv2a_ramht
