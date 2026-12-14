// Copy mode's RAM mirror (Nv2aVkRenderer::ram_mirror): what the GPU wrote,
// back into RAM, when its dirty list overflowed.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace systems::inline microsoft::xbox {

// `ref` holds the mirror as it was last copied from or to RAM: the bytes
// where the mirror differs from it are the GPU's, and only those go to RAM
// (one byte store each), so a store the guest made meanwhile -- the render
// thread runs beside it -- stays.  `ref` follows.
inline void nv2a_write_back_changed(uint8_t* ram, uint8_t* ref, const uint8_t* mirror, size_t bytes) {
    constexpr size_t CHUNK = 256;   // (compared whole first: most are equal)
    for (size_t p = 0; p < bytes; p += CHUNK) {
        const size_t end = std::min(bytes, p + CHUNK);
        if (std::memcmp(mirror + p, ref + p, end - p) == 0) continue;
        size_t i = p;
        for (; i + 8 <= end; i += 8) {
            uint64_t m, r;
            std::memcpy(&m, mirror + i, 8);
            std::memcpy(&r, ref + i, 8);
            const uint64_t x = m ^ r;
            if (!x) continue;
            std::memcpy(ref + i, &m, 8);
            // Every byte changed (no zero byte in x): one store.
            if (((x - 0x0101010101010101ull) & ~x & 0x8080808080808080ull) == 0) { std::memcpy(ram + i, &m, 8); continue; }
            for (size_t k = 0; k < 8; ++k)
                if (uint8_t(x >> (8 * k))) ram[i + k] = uint8_t(m >> (8 * k));
        }
        for (; i < end; ++i)
            if (mirror[i] != ref[i]) ram[i] = ref[i] = mirror[i];
    }
}

}  // namespace systems::xbox
