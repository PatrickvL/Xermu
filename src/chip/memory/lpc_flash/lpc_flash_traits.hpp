#pragma once
// lpc_flash_traits.hpp — the flash parts LpcFlash models, one trait each:
// identity and the IDs the READ_ID command returns.
#include "chip/chip_link.hpp"
#include <cstdint>

namespace chip {
inline namespace memory {


struct Sst49lf040 {
    static constexpr ChipInfo INFO = {"SST49LF040", "SST", "SST49LF040-compatible flash"};
    static constexpr uint8_t MFG_ID = 0xBF;   // SST
    static constexpr uint8_t DEV_ID = 0x52;   // SST49LF040
};

} // namespace memory
} // namespace chip
