#pragma once
// Xbox physical address map constants.
#include <cstdint>

namespace systems::inline microsoft::xbox {

static constexpr uint32_t RAM_SIZE_RETAIL   = 64u * 1024u * 1024u;   // 64 MB
static constexpr uint32_t RAM_SIZE_DEVKIT   = 128u * 1024u * 1024u;  // 128 MB

// The drives' IDENTIFY strings; the HLE kernel's HalDiskModelNumber and
// HalDiskSerialNumber hold the hard disk's, as the retail kernel reads them.
static constexpr char HDD_MODEL[]  = "XBOX HDD";
static constexpr char HDD_SERIAL[] = "0123456789";
static constexpr char DVD_MODEL[]  = "XBOX DVD";

static constexpr uint32_t RAM_MIRROR_BASE   = 0x0C000000u;
static constexpr uint32_t RAM_MIRROR_SIZE   = 0x08000000u;  // 128 MB

// The NV2A's framebuffer aperture (PCI BAR1): RAM again, up to 128 MB.
static constexpr uint32_t NV2A_APERTURE_BASE = 0xF0000000u;
static constexpr uint32_t NV2A_APERTURE_SIZE = 0x08000000u;

static constexpr uint32_t NV2A_BASE         = 0xFD000000u;
static constexpr uint32_t NV2A_SIZE         = 0x01000000u;  // 16 MB

static constexpr uint32_t APU_BASE          = 0xFE800000u;
static constexpr uint32_t APU_SIZE          = 0x00400000u;  // 4 MB

static constexpr uint32_t ACI_BASE          = 0xFEC00000u;  // AC'97 controller (MMIO)
static constexpr uint32_t ACI_SIZE          = 0x00001000u;  // 4 KB
// The ACI's I/O BARs (as on an ICH and the nForce ACI): BAR0 the mixer (NAM,
// 256 ports) and BAR1 the bus master block (NABM, 128 ports), the same
// registers as MMIO 0x000 and 0x100.  Linux's snd-intel8x0 takes the mixer
// from BAR2 (MMIO) and the bus master block from BAR1 on nForce parts.
// Base ports as listed for the Xbox by Xbox Linux (lspci); relocatable.
static constexpr uint16_t ACI_NAM_IO        = 0xD000u;
static constexpr uint16_t ACI_NAM_IO_SIZE   = 0x100u;
static constexpr uint16_t ACI_NABM_IO       = 0xD200u;
static constexpr uint16_t ACI_NABM_IO_SIZE  = 0x80u;

static constexpr uint32_t USB0_BASE         = 0xFED00000u;
static constexpr uint32_t USB0_SIZE         = 0x00001000u;  // 4 KB
static constexpr uint32_t USB1_BASE         = 0xFED08000u;
static constexpr uint32_t USB1_SIZE         = 0x00001000u;  // 4 KB

static constexpr uint32_t BIOS_BASE         = 0xFF000000u;
static constexpr uint32_t BIOS_SIZE         = 0x01000000u;  // 16 MB (1 MB flash mirrored)

} // namespace systems::xbox
