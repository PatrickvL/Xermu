#pragma once
// ---------------------------------------------------------------------------
// hardware_info.hpp — XboxHardwareInfo.Flags as the kernel derives it at boot.
// Measured on the Complex 4627 kernel: flag 0x01 (internal USB hub) is set for
// MCP revisions up to 0xB3, flag 0x40 when PEXTDEV straps bits 25-26 read 0.
// Shared by the HLE kernel and oxkrnl (freestanding: no library calls).
// ---------------------------------------------------------------------------
#include <stdint.h>

namespace xboxkrnl {
constexpr uint32_t HW_FLAG_INTERNAL_USB_HUB = 0x01;
constexpr uint32_t HW_FLAG_STRAPS_40 = 0x40;   // meaning unknown

// mcp_revision: PCI revision ID of 0:1.0; straps: NV2A PEXTDEV 0x101000.
constexpr uint32_t hardware_flags(uint8_t mcp_revision, uint32_t straps) {
    return (mcp_revision <= 0xB3 ? HW_FLAG_INTERNAL_USB_HUB : 0u) |
           ((straps & 0x06000000u) == 0 ? HW_FLAG_STRAPS_40 : 0u);
}
static_assert(hardware_flags(0xB1, 0) == 0x41 && hardware_flags(0xD4, 0) == 0x40, "the measured flags");
}  // namespace xboxkrnl
