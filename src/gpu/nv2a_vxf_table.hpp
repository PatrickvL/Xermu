// nv2a_vxf_table.hpp — the vertex pre-transform pass's dispatch table
// (shaders/nv2a_vxf_table.glsl) for the renderer, which fills it.
// Vulkan-free (test_nv2a_vxf_table).
#pragma once
#include <cstdint>

namespace nv2a_vxf {
using uint = uint32_t;
#pragma push_macro("CONST")
#undef CONST
#define CONST inline constexpr
#define NV2A_VXF_TABLE_FN inline
#include "shaders/nv2a_vxf_table.glsl"
#undef NV2A_VXF_TABLE_FN
#pragma pop_macro("CONST")

// Adds draw `draw`'s entry and its workgroups' words to table `t` (a slot's,
// VXF_TABLE_DWORDS), at word `used`; false (nothing written) when they do not fit.
inline bool table_add(uint32_t* t, uint32_t& used, uint32_t draw, uint32_t header, uint32_t count, uint32_t index_base) {
    const uint32_t n = vxf_workgroups(count);
    if (draw >= VXF_TABLE_DRAWS || n > VXF_WG_MAX - used) return false;
    uint32_t* e = t + VXF_ENTRY_DW + draw * 4u;
    e[0] = header;
    e[1] = count;
    e[2] = index_base;
    for (uint32_t k = 0; k < n; ++k) t[VXF_WG_DW + used + k] = vxf_wg_word(draw, k);
    used += n;
    return true;
}
}  // namespace nv2a_vxf
