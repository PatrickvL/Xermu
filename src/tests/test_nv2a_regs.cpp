// test_nv2a_regs.cpp — the NV2A register header (gpu/shaders/nv2a_regs.h)
// in C++: the field wrappers on known words.  Its GLSL twin,
// nv2a_regs_check.comp.glsl, makes the same checks at compile time (ctest
// nv2a_regs_glsl compiles it with glslang).
#include "gpu/shaders/nv2a_regs.h"
#include <cstdint>
#include <cstdio>

// 0x00090115: colour 5, zeta 1, type 1, width 9.
static_assert(NV_GET(0x00090115u, NV097_SET_SURFACE_FORMAT_COLOR) == 5u);
static_assert(NV_GET(0x00090115u, NV097_SET_SURFACE_FORMAT_ZETA) == NV097_SET_SURFACE_FORMAT_ZETA_Z16);
static_assert(NV_DRF(0x00090115u, NV097_SET_SURFACE_FORMAT, TYPE) == NV097_SET_SURFACE_FORMAT_TYPE_PITCH);
static_assert(NV_IS(0x00090115u, NV097_SET_SURFACE_FORMAT_TYPE, PITCH));
static_assert(!NV_IS(0x00090115u, NV097_SET_SURFACE_FORMAT_TYPE, SWIZZLE));
static_assert(NV_GET(0x00090115u, NV097_SET_SURFACE_FORMAT_WIDTH) == 9u);
static_assert(NV_GET(0xAB000000u, NV097_SET_SURFACE_FORMAT_HEIGHT) == 0xABu);           // a top field
static_assert(NV_SET(0xFFFFFFFFu, NV097_SET_SURFACE_FORMAT_ZETA, 2u) == 0xFFFFFF2Fu);
static_assert(NV_SET(0u, NV097_SET_SURFACE_FORMAT_ZETA, 0x12u) == 0x20u);              // x masked to the field
static_assert(NV_FIELD(NV_DMA_CMD_SUBCHANNEL, 5u) == 0xA000u);
static_assert(NV_PLACE(NV097_CLEAR_SURFACE_COLOR) == 0xF0u);
static_assert(NV_TEST(0x10u, NV097_CLEAR_SURFACE_COLOR) && !NV_TEST(0x03u, NV097_CLEAR_SURFACE_COLOR));
static_assert(NV_GET(0xFFFFFFFFu, NV097_SET_TEXTURE_CONTROL0_ENABLE) == 1u);            // a one-bit field
static_assert(NV_GET(0x02C40004u, NV_DMA_CMD_COUNT) == 0xB1u);                         // a method header
static_assert(NV_GET(0x0003FFFFu, NV_DMA_CMD_COUNT) == 0u);
static_assert(NV097_TEX(NV097_SET_TEXTURE_CONTROL0, 2u) == 0x1B8Cu);
static_assert(NV097_LIGHT_N(NV097_SET_LIGHT, 1u) == 0x1080u);
static_assert(NV097_ATTR(NV097_SET_VERTEX_DATA_ARRAY_FORMAT, 15u) == 0x179Cu);

int main() {
    // The same at run time (non-constant operands).
    volatile uint32_t fmt = 0x00090115u, hdr = 0x0004E1A0u;
    int fail = 0;
    if (NV_GET(fmt, NV097_SET_SURFACE_FORMAT_ZETA) != 1u) fail++;
    if (NV_SET(fmt, NV097_SET_SURFACE_FORMAT_ZETA, 2u) != 0x00090125u) fail++;
    if (NV_GET(hdr, NV_DMA_CMD_SUBCHANNEL) != 7u || (hdr & NV_DMA_CMD_METHOD_OFFSET) != 0x1A0u || NV_GET(hdr, NV_DMA_CMD_COUNT) != 1u) fail++;
    std::printf("nv2a_regs: %s\n", fail ? "FAIL" : "ok");
    return fail ? 1 : 0;
}
