#pragma once
// NV2A tiling alias — RAM mirror at 0x0C000000..0x13FFFFFF.
#include "xbox_constants.hpp"
#include <cstdint>
#include <cstring>

namespace systems::inline microsoft::xbox {

inline uint32_t ram_mirror_read(uint32_t pa, unsigned size, void* user) {
    auto* ram = static_cast<uint8_t*>(user);
    uint32_t off = (pa - RAM_MIRROR_BASE) & (RAM_SIZE_RETAIL - 1);
    uint32_t val = 0;
    memcpy(&val, ram + off, size);
    return val;
}

inline void ram_mirror_write(uint32_t pa, uint32_t val, unsigned size, void* user) {
    auto* ram = static_cast<uint8_t*>(user);
    uint32_t off = (pa - RAM_MIRROR_BASE) & (RAM_SIZE_RETAIL - 1);
    memcpy(ram + off, &val, size);
}

// The NV2A's framebuffer aperture (PCI BAR1, physical 0xF0000000, xemu: an
// alias of RAM): RAM again, up to 128 MB.  The CPU's alias paths serve it
// when paging or the HLE's unpaged aliases are on; this handler serves the
// physical accesses that reach the bus otherwise (an LLE BIOS running with
// paging off, e.g. Cromwell drawing at 0xF3C00000).
struct RamAperture {
    uint8_t* ram  = nullptr;
    uint32_t size = 0;   // bytes of RAM the aperture shows
};

inline uint32_t ram_aperture_read(uint32_t pa, unsigned size, void* user) {
    auto* a = static_cast<RamAperture*>(user);
    const uint32_t off = pa - NV2A_APERTURE_BASE;
    uint32_t val = 0xFFFFFFFFu;
    if (off < a->size && size <= a->size - off) memcpy(&val, a->ram + off, size);
    return val;
}

inline void ram_aperture_write(uint32_t pa, uint32_t val, unsigned size, void* user) {
    auto* a = static_cast<RamAperture*>(user);
    const uint32_t off = pa - NV2A_APERTURE_BASE;
    if (off < a->size && size <= a->size - off) memcpy(a->ram + off, &val, size);
}

} // namespace systems::xbox
