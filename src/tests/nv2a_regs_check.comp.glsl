#version 450
// nv2a_regs_check.comp.glsl — test_nv2a_regs.cpp's checks in GLSL, at compile
// time: a failed check is a negative array size (ctest nv2a_regs_glsl).
#extension GL_GOOGLE_include_directive : require
layout(local_size_x = 1) in;
#include "../gpu/shaders/nv2a_regs.h"
#define CHECK(n, c) const uint n[(c) ? 1 : -1] = uint[](0u);
CHECK(c0, NV_GET(0x00090115u, NV097_SET_SURFACE_FORMAT_COLOR) == 5u)
CHECK(c1, NV_DRF(0x00090115u, NV097_SET_SURFACE_FORMAT, TYPE) == NV097_SET_SURFACE_FORMAT_TYPE_PITCH)
CHECK(c2, NV_IS(0x00090115u, NV097_SET_SURFACE_FORMAT_TYPE, PITCH))
CHECK(c3, NV_GET(0xAB000000u, NV097_SET_SURFACE_FORMAT_HEIGHT) == 0xABu)
CHECK(c4, NV_SET(0xFFFFFFFFu, NV097_SET_SURFACE_FORMAT_ZETA, 2u) == 0xFFFFFF2Fu)
CHECK(c5, NV_FIELD(NV_DMA_CMD_SUBCHANNEL, 5u) == 0xA000u)
CHECK(c6, NV_TEST(0x10u, NV097_CLEAR_SURFACE_COLOR))
CHECK(c7, NV_GET(0x02C40004u, NV_DMA_CMD_COUNT) == 0xB1u)
CHECK(c8, NV097_TEX(NV097_SET_TEXTURE_CONTROL0, 2u) == 0x1B8Cu)
void main() {}
