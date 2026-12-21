#pragma once
// ---------------------------------------------------------------------------
// pci_boot.hpp — PCI configuration registers the boot programs.
// Seen as config writes when the Complex 4627 BIOS boots under Xermu: after
// the X-codes (which write none of them) and the MTRR / microcode MSR writes,
// the IDE function's and the NV2A's device-specific dwords from 0x40 up are
// rewritten (whether by the 2BL or the kernel is not separated).  The values
// match a retail 1.6 (kernel 5838) and a Chihiro.  The same boot sets both
// drives to PIO mode 4 and Ultra DMA mode 2 (SET FEATURES 0x03: 0x0C, 0x42);
// whether other kernels choose other modes is not known.
// Shared by the emulated PCI bus (the start state a title finds under the
// HLE kernel) and oxkrnl (freestanding: no library calls).
// ---------------------------------------------------------------------------
#include <stdint.h>

namespace xboxkrnl {
// IDE 0:9.0, the AMD-756-style timing block at 0x50 (io_timing.hpp).
constexpr uint8_t IDE_CONFIG = 0x50;                 // enables: bit 1 primary channel, bit 0 secondary
constexpr uint8_t IDE_CONFIG_PRIMARY = 0x02;
constexpr uint8_t IDE_DRIVE_TIMING = 0x58;           // a byte per drive: (active - 1) << 4 | (recovery - 1)
constexpr uint32_t IDE_DRIVE_TIMING_BOOT = 0x20202020;   // active 3, recovery 1 clocks: PIO mode 4
constexpr uint8_t IDE_ADDRESS_SETUP = 0x5C;          // 2 bits per drive: setup - 1 (the boot keeps 0xFF)
constexpr uint8_t IDE_8BIT_TIMING = 0x5E;            // a byte per channel, as drive timing (kept: 0xFF)
constexpr uint8_t IDE_UDMA_TIMING = 0x60;            // a byte per drive: 0xC0 | cycle code
constexpr uint32_t IDE_UDMA_TIMING_BOOT = 0xC0C0C0C0;    // Ultra DMA mode 2 for all four drives
constexpr uint8_t ATA_XFER_PIO4 = 0x0C;              // SET FEATURES transfer modes
constexpr uint8_t ATA_XFER_UDMA2 = 0x42;

// NV2A 1:0.0 AGP command (capability at 0x44, status at 0x48): AGP on
// (bit 8), fast writes (bit 4), 4x (rate 4).  The request depth (bits
// 24-31) stays 0: the Chihiro dump reads 0 there, the retail 1.6 dump 0x1F,
// which titles write (Galleon ORs it in).
constexpr uint8_t NV2A_AGP_COMMAND = 0x4C;
constexpr uint32_t NV2A_AGP_COMMAND_BOOT = 0x00000114;
}  // namespace xboxkrnl
