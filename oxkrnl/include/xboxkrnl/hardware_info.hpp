#pragma once
// ---------------------------------------------------------------------------
// hardware_info.hpp — XboxHardwareInfo.Flags as the kernel derives it at boot.
// Measured on the Complex 4627 kernel: flag 0x01 (internal USB hub) is set for
// MCP revisions up to 0xB3, flag 0x40 when PEXTDEV straps bits 25-26 read 0.
// A retail 1.6 (MCP revision 0xD5, kernel 5838; RadWolfie's console) reads
// 0x650: 0x40 and three bits whose source is not known.  They are keyed here
// on that MCP revision, which only the 1.6 boards have (and which only ship
// with kernel 5838 or later); measured on that one console.
// Shared by the HLE kernel and oxkrnl (freestanding: no library calls).
// ---------------------------------------------------------------------------
#include <stdint.h>

namespace xboxkrnl {
constexpr uint32_t HW_FLAG_INTERNAL_USB_HUB = 0x01;
constexpr uint32_t HW_FLAG_STRAPS_40 = 0x40;      // meaning unknown
constexpr uint32_t HW_FLAGS_MCP_D5 = 0x610;       // 0x10, 0x200, 0x400: meaning and source unknown
constexpr uint8_t MCP_REVISION_D5 = 0xD5;         // the 1.6 boards' MCPX

// mcp_revision: PCI revision ID of 0:1.0; straps: NV2A PEXTDEV 0x101000.
constexpr uint32_t hardware_flags(uint8_t mcp_revision, uint32_t straps) {
    return (mcp_revision <= 0xB3 ? HW_FLAG_INTERNAL_USB_HUB : 0u) |
           ((straps & 0x06000000u) == 0 ? HW_FLAG_STRAPS_40 : 0u) |
           (mcp_revision == MCP_REVISION_D5 ? HW_FLAGS_MCP_D5 : 0u);
}
static_assert(hardware_flags(0xB1, 0) == 0x41 && hardware_flags(0xD4, 0) == 0x40 &&
                  hardware_flags(MCP_REVISION_D5, 0) == 0x650,
              "the measured flags");
}  // namespace xboxkrnl
