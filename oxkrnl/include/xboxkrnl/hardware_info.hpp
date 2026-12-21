#pragma once
// ---------------------------------------------------------------------------
// hardware_info.hpp — XboxHardwareInfo.Flags as the kernel derives it at boot.
// From the boot routine of the retail kernels 4034, 4817, 5101 and 5838 and
// the Complex 4627 kernel (disassembled; booted in Xermu with a write watch):
//   0x200  the kernel's initial value: 4817, 5101 and 5838 start with it,
//          4034 and 4627 with 0; no code sets or clears it.
//   0x10   the BIOS version byte (flash offset 0x78) is >= 0x80 (5838; 5101:
//          0x80 or 0x90; 4627 and 4817: 0x80).
//   0x400  that byte is 0x90 (5838 only).
//   0x20   that byte set 0x10 but is not 0x90, and GPIO port 0x80CE bit 5
//          reads 1 (what hardware returns there is not known; Xermu: 0).
//   0x40   NV2A PEXTDEV straps bits 25-26 read 0.
//   0x01   the MCP revision (PCI 0:1.0) is <= 0xB3.
//   (0x80  coded behind a straps test that can never pass: never set.)
// The retail 4034 only sets 0x01, unconditionally.  The flash byte in the
// stock BIOS images: 0x60 (3944, 4034), 0x70 (4817), 0x80 (5101, 5530, 5713),
// 0x90 (5838).  This models the 5838 routine, which gives the same flags as
// 4627, 4817 and 5101 for their own images' bytes; 0x200 and the 4034 case
// follow the kernel build (held to the board's: board_kernel).  3944, 4036
// and 4972 are untested (4972's byte is assumed 0x70).
// Shared by the HLE kernel and oxkrnl (freestanding: no library calls).
// ---------------------------------------------------------------------------
#include <stdint.h>

namespace xboxkrnl {
constexpr uint32_t HW_FLAG_INTERNAL_USB_HUB = 0x01;
constexpr uint32_t HW_FLAG_BIOS_80 = 0x10;        // meaning unknown: BIOS byte >= 0x80
constexpr uint32_t HW_FLAG_GPIO_CE = 0x20;        // meaning unknown
constexpr uint32_t HW_FLAG_STRAPS_40 = 0x40;      // meaning unknown
constexpr uint32_t HW_FLAG_INITIAL_200 = 0x200;   // meaning unknown
constexpr uint32_t HW_FLAG_BIOS_90 = 0x400;       // meaning unknown: BIOS byte 0x90
constexpr uint32_t BIOS_VERSION_OFFSET = 0x78;    // in the flash (physical 0xFFF00078 in the kernel)
constexpr uint16_t GPIO_CE_PORT = 0x80CE;

// The BIOS version byte of a kernel build's own BIOS image, for a machine
// whose flash holds none (reads 0xFF, erased).
constexpr uint8_t bios_version_of_kernel(uint16_t build) {
    return build >= 5838 ? 0x90 : build >= 5101 ? 0x80 : build >= 4817 ? 0x70 : 0x60;
}
// The build whose boot routine and BIOS give the flags: `build`, held to the
// newest retail kernel the board shipped with (by MCP revision: 4627 for a
// 1.0, 5713 for a 1.1-1.5, which share 0xD4; a 1.6 has 0xD5).  An emulator
// choice for a kernel reporting a newer build than its board had, not a
// kernel rule.
constexpr uint16_t board_kernel(uint16_t build, uint8_t mcp_revision) {
    const uint16_t last = mcp_revision <= 0xB3 ? 4627 : mcp_revision < 0xD5 ? 5713 : 0xFFFF;
    return build < last ? build : last;
}

// build: the kernel build; bios: the flash's byte at BIOS_VERSION_OFFSET (0xFF:
// none); gpio_ce: GPIO_CE_PORT; mcp_revision: PCI revision ID of 0:1.0;
// straps: NV2A PEXTDEV 0x101000.
constexpr uint32_t hardware_flags(uint16_t build, uint8_t bios, uint8_t gpio_ce, uint8_t mcp_revision,
                                  uint32_t straps) {
    build = board_kernel(build, mcp_revision);
    if (build <= 4034) return HW_FLAG_INTERNAL_USB_HUB;
    if (bios == 0xFF) bios = bios_version_of_kernel(build);
    uint32_t f = build >= 4817 ? HW_FLAG_INITIAL_200 : 0u;
    if (bios >= 0x80)
        f |= HW_FLAG_BIOS_80 | (bios == 0x90 ? HW_FLAG_BIOS_90 : (gpio_ce & 0x20) ? HW_FLAG_GPIO_CE : 0u);
    if ((straps & 0x06000000u) == 0) f |= HW_FLAG_STRAPS_40;
    if (mcp_revision <= 0xB3) f |= HW_FLAG_INTERNAL_USB_HUB;
    return f;
}
// As the kernels gave them in Xermu (1.0: MCP 0xB2, 1.1+: 0xD4, 1.6: 0xD5;
// straps 0) and the retail 1.6 console (5838: 0x650).
static_assert(hardware_flags(4034, 0x60, 0, 0xB2, 0) == 0x01 && hardware_flags(4627, 0x60, 0, 0xB2, 0) == 0x41 &&
                  hardware_flags(4817, 0x70, 0, 0xD4, 0) == 0x240 &&
                  hardware_flags(5101, 0x80, 0, 0xD4, 0) == 0x250 &&
                  hardware_flags(5838, 0x90, 0, 0xD5, 0) == 0x650 && hardware_flags(5838, 0xFF, 0, 0xD5, 0) == 0x650 &&
                  hardware_flags(5838, 0xFF, 0, 0xB2, 0) == 0x41 && hardware_flags(5838, 0xFF, 0, 0xD4, 0) == 0x250,
              "the measured flags");
}  // namespace xboxkrnl
