#pragma once
// ---------------------------------------------------------------------------
// pci.hpp — PCI configuration space via I/O ports 0xCF8/0xCFC.
//
// Two PCI buses (0 and 1): the Xbox device layout (see init_xbox_devices),
// read-only IDs and class codes, and BARs that report their size.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <cstring>

#include "xbox_constants.hpp"
#include "../../../../oxkrnl/include/xboxkrnl/pci_boot.hpp"

namespace systems::inline microsoft::xbox {

// Named PCI config-space offsets (Type 0 header).
namespace pci_cfg {
static constexpr uint8_t VENDOR_ID       = 0x00;  // 16-bit
static constexpr uint8_t DEVICE_ID       = 0x02;  // 16-bit
static constexpr uint8_t COMMAND         = 0x04;  // 16-bit
static constexpr uint8_t STATUS          = 0x06;  // 16-bit
static constexpr uint8_t REVISION        = 0x08;
static constexpr uint8_t PROG_IF         = 0x09;
static constexpr uint8_t SUBCLASS        = 0x0A;
static constexpr uint8_t CLASS_CODE      = 0x0B;
static constexpr uint8_t HEADER_TYPE     = 0x0E;
static constexpr uint8_t BAR0            = 0x10;
static constexpr uint8_t BAR1            = 0x14;
static constexpr uint8_t BAR2            = 0x18;
static constexpr uint8_t BAR3            = 0x1C;
static constexpr uint8_t BAR4            = 0x20;
static constexpr uint8_t BAR5            = 0x24;
static constexpr uint8_t SUBSYSTEM_VID   = 0x2C;  // 16-bit
static constexpr uint8_t SUBSYSTEM_ID    = 0x2E;  // 16-bit
static constexpr uint8_t INTERRUPT_LINE  = 0x3C;
static constexpr uint8_t INTERRUPT_PIN   = 0x3D;
// PCI-PCI bridge (Type 1 header)
static constexpr uint8_t PRIMARY_BUS     = 0x18;
static constexpr uint8_t SECONDARY_BUS   = 0x19;
static constexpr uint8_t SUBORDINATE_BUS = 0x1A;
// HEADER_TYPE values
static constexpr uint8_t HEADER_BRIDGE         = 0x01;
static constexpr uint8_t HEADER_MULTI_FUNCTION = 0x80;   // bit 7: functions 1-7 may exist
} // namespace pci_cfg

// The LPC bridge's ACPI base register: the block's I/O BAR (its BAR0 reads
// 0; the X-codes write 0x8001 here).
static constexpr uint8_t LPC_ACPI_BASE = 0x84;

// Config dwords as two retail consoles read them alike when a title runs
// (kernel 5838: a 1.2/1.3-class board, Emusyne hardware research, raddad772;
// a 1.6, RadWolfie): command and status (capability list, 66 MHz, fast
// back-to-back; the command as the boot leaves it), capability pointers and
// lists (AGP 02h, power management 01h, 08h), the unassigned BARs' type bits,
// interrupt line, pin, MIN_GNT and MAX_LAT (no pin on the legacy-mode IDE
// function, no line on SMBus), and the device-specific registers the boot
// leaves set, meanings unknown apart from the MCPX interrupt routing (0:1.0
// 0x6C).  Not here: what the two consoles read differently (the AGP bridge's
// other header bytes look random), the board's dwords (board_profiles.hpp),
// the RAM-sized ones, the IDE timing (pci_boot.hpp), the NV2A AGP command
// (0x4C: the retail consoles read 1F000114, titles OR in the 1F) and the LPC
// bridge's 0x80 (bit 1 hides the MCPX ROM: the boot sets it, hle_launch_pic_acpi).
struct RetailDword { uint8_t bus, dev, fn, off; uint32_t value; };
inline constexpr RetailDword RETAIL_DWORDS[] = {
    {0, 0, 0, 0x04, 0x00100006}, {0, 0, 0, 0x10, 0x40000008}, {0, 0, 0, 0x34, 0x00000040},
    {0, 0, 0, 0x40, 0x00206002}, {0, 0, 0, 0x44, 0x1F000217}, {0, 0, 0, 0x48, 0x00000014},
    {0, 0, 0, 0x4C, 0x00000001}, {0, 0, 0, 0x54, 0x10000000}, {0, 0, 0, 0x58, 0xFFFFFFFF},
    {0, 0, 0, 0x5C, 0xFFFFFFFF}, {0, 0, 0, 0x60, 0x20010008}, {0, 0, 0, 0x64, 0x88880120},
    {0, 0, 0, 0x68, 0x00000010}, {0, 0, 0, 0x6C, 0x0F0F0F21}, {0, 0, 0, 0x70, 0xFFFFFFFF},
    {0, 0, 0, 0x74, 0xFFFFFFFF}, {0, 0, 0, 0x78, 0xFFFFFFFF}, {0, 0, 0, 0x7C, 0xFFFFFFFF},
    {0, 0, 0, 0x80, 0x00000100}, {0, 0, 0, 0x88, 0x00000001}, {0, 0, 0, 0x8C, 0x3FF6F417},
    {0, 0, 0, 0xB0, 0x00000001}, {0, 0, 0, 0xC0, 0x00033333}, {0, 0, 0, 0xC4, 0x00033333},
    {0, 0, 0, 0xC8, 0x00000013}, {0, 0, 0, 0xD4, 0x00000001}, {0, 0, 0, 0xD8, 0x07F0FFFF},
    {0, 0, 0, 0xE0, 0x00400006}, {0, 0, 0, 0xE4, 0x01FF75B7}, {0, 0, 0, 0xF0, 0xF0000001},
    {0, 0, 3, 0x04, 0x00200000}, {0, 0, 3, 0x40, 0xF0F0C0C0}, {0, 0, 3, 0x68, 0x0000006C},
    {0, 0, 3, 0x6C, 0x01230801},
    {0, 1, 0, 0x04, 0x00B0000F}, {0, 1, 0, 0x34, 0x00000050}, {0, 1, 0, 0x44, 0x20000000},
    {0, 1, 0, 0x48, 0x00000440}, {0, 1, 0, 0x4C, 0x0000FDDE}, {0, 1, 0, 0x50, 0x01E10008},
    {0, 1, 0, 0x54, 0x88880070}, {0, 1, 0, 0x58, 0x000000A0}, {0, 1, 0, 0x60, 0x00000400},
    {0, 1, 0, 0x64, 0x00000B0C}, {0, 1, 0, 0x68, 0x00031000}, {0, 1, 0, 0x6C, 0x0E065491},
    {0, 1, 0, 0x88, 0x0000000F}, {0, 1, 0, 0x8C, 0x48000000}, {0, 1, 0, 0x90, 0x00000080},
    {0, 1, 0, 0x98, 0x811CED04}, {0, 1, 0, 0x9C, 0x871CC707}, {0, 1, 0, 0xA4, 0x01500044},
    {0, 1, 0, 0xA8, 0x00150004}, {0, 1, 0, 0xAC, 0x00070001}, {0, 1, 0, 0xB0, 0x02010000},
    {0, 1, 0, 0xB4, 0x00010F12}, {0, 1, 0, 0xC8, 0x00008F00}, {0, 1, 0, 0xD4, 0x7F7F7F7F},
    {0, 1, 0, 0xD8, 0x00000F7F}, {0, 1, 0, 0xF0, 0x00000F00},
    {0, 1, 1, 0x04, 0x00B00001}, {0, 1, 1, 0x10, 0x00000001}, {0, 1, 1, 0x34, 0x00000044},
    {0, 1, 1, 0x3C, 0x01030100}, {0, 1, 1, 0x44, 0xC0020001},
    {0, 2, 0, 0x04, 0x00B00006}, {0, 2, 0, 0x34, 0x00000044}, {0, 2, 0, 0x3C, 0x01030101},
    {0, 2, 0, 0x44, 0xFE020001}, {0, 2, 0, 0x4C, 0x00000002}, {0, 2, 0, 0x50, 0x0000000F},
    {0, 3, 0, 0x04, 0x00B00006}, {0, 3, 0, 0x34, 0x00000044}, {0, 3, 0, 0x3C, 0x01030109},
    {0, 3, 0, 0x44, 0xFE020001}, {0, 3, 0, 0x4C, 0x00000003}, {0, 3, 0, 0x50, 0x00000030},
    {0, 4, 0, 0x04, 0x00B00007}, {0, 4, 0, 0x34, 0x00000044}, {0, 4, 0, 0x3C, 0x14010104},
    {0, 4, 0, 0x44, 0xFE020001}, {0, 4, 0, 0x4C, 0x00000004},
    {0, 5, 0, 0x04, 0x00B00006}, {0, 5, 0, 0x34, 0x00000044}, {0, 5, 0, 0x3C, 0x0C010105},
    {0, 5, 0, 0x44, 0x06020001}, {0, 5, 0, 0x4C, 0x0000050A},   // 0x50-0xFC: APU_PM_CAP
    {0, 6, 0, 0x04, 0x00B00007}, {0, 6, 0, 0x34, 0x00000044}, {0, 6, 0, 0x3C, 0x05020106},
    {0, 6, 0, 0x44, 0x06020001}, {0, 6, 0, 0x4C, 0x01010106},
    {0, 8, 0, 0x04, 0x00A00000}, {0, 8, 0, 0x1C, 0x02800000}, {0, 8, 0, 0x34, 0x00000044},
    {0, 8, 0, 0x44, 0x00020001}, {0, 8, 0, 0x4C, 0x00000B08}, {0, 8, 0, 0x50, 0x00000D0C},
    {0, 8, 0, 0x54, 0x00000F0E},
    {0, 9, 0, 0x04, 0x00B00005}, {0, 9, 0, 0x34, 0x00000044}, {0, 9, 0, 0x3C, 0x01030000},
    {0, 9, 0, 0x44, 0x00020001}, {0, 9, 0, 0x4C, 0x00000900},
    {0, 30, 0, 0x04, 0x02200007}, {0, 30, 0, 0x1C, 0x02A000F0},   // 0x1C: I/O window closed
    {0, 30, 0, 0x44, 0x80000000}, {0, 30, 0, 0x48, 0x00000014},
    {0, 30, 0, 0x4C, 0x00000001}, {0, 30, 0, 0x54, 0x10000000},
    {1, 0, 0, 0x04, 0x02B00007}, {1, 0, 0, 0x0C, 0x0000F800}, {1, 0, 0, 0x18, 0x00000008},
    {1, 0, 0, 0x34, 0x00000060}, {1, 0, 0, 0x3C, 0x01050103}, {1, 0, 0, 0x44, 0x00200002},
    {1, 0, 0, 0x48, 0x1F000017}, {1, 0, 0, 0x54, 0x00000001}, {1, 0, 0, 0x58, 0x0023D6CE},
    {1, 0, 0, 0x5C, 0x0000000F}, {1, 0, 0, 0x60, 0x00024401}, {1, 0, 0, 0x80, 0x2B16D065},
};
// The APU's power management capability, which reads again at every dword
// from 0x50 on (0x48, 0x4C read as themselves).
inline constexpr uint32_t APU_PM_CAP = 0x06020001;

struct PciState {
    uint32_t config_address = 0;
    // 0xCF9: byte accesses inside the CONFIG_ADDRESS dword.  On PC chipsets
    // the reset control register; whether the MCPX resets on it is not
    // known, so the value is only kept (Cromwell writes it at start-up).
    uint8_t reset_control = 0;
    static constexpr int MAX_DEVS = 32;
    uint8_t config[2][MAX_DEVS][8][256] = {};
    // Per BAR: the address bits a write can set (0 = no BAR there).  A BAR
    // reads back (written value & mask) | its type bits, so writing all
    // ones reads the size mask (PCI 2.2, 6.2.5.1).
    uint32_t bar_mask[2][MAX_DEVS][8][6] = {};
    // Per BAR: its config register when it is not the standard one (0:
    // BAR0 + 4 * index), e.g. the LPC bridge's ACPI base at 0x84.
    uint8_t bar_reg_at[2][MAX_DEVS][8][6] = {};
    // Called after a write that changed a function's command register or
    // one of its BARs (PciBarMap: where the devices decode).
    void (*bars_changed)(void* user, int bus, int dev, int fn) = nullptr;
    void* bars_user = nullptr;

    uint8_t bar_reg(int bus, int dev, int fn, int idx) const {
        const uint8_t r = bar_reg_at[bus][dev][fn][idx];
        return r ? r : uint8_t(pci_cfg::BAR0 + 4 * idx);
    }
    // The BAR whose register holds byte `off`, -1 for none.
    int bar_at(int bus, int dev, int fn, int off) const {
        if ((config[bus][dev][fn][pci_cfg::HEADER_TYPE] & 0x7F) == pci_cfg::HEADER_BRIDGE) return -1;
        for (int i = 0; i < 6; ++i)
            if (unsigned(off - bar_reg(bus, dev, fn, i)) < 4u) return i;
        return -1;
    }
    uint32_t bar_raw(int bus, int dev, int fn, int idx) const {
        uint32_t v;
        memcpy(&v, config[bus][dev][fn] + bar_reg(bus, dev, fn, idx), 4);
        return v;
    }
    // A BAR's address (type bits masked off), size and whether the
    // function's command register enables its kind of decoding.
    uint32_t bar_base(int bus, int dev, int fn, int idx) const {
        const uint32_t v = bar_raw(bus, dev, fn, idx);
        return v & ((v & 1) ? 0xFFFFFFFCu : 0xFFFFFFF0u);
    }
    uint32_t bar_size(int bus, int dev, int fn, int idx) const {
        const uint32_t m = bar_mask[bus][dev][fn][idx];
        return m & (~m + 1);   // the lowest address bit a write can set
    }
    bool decodes(int bus, int dev, int fn, int idx) const {
        const uint8_t cmd = config[bus][dev][fn][pci_cfg::COMMAND];
        return (bar_raw(bus, dev, fn, idx) & 1) ? (cmd & 1) : (cmd & 2);
    }

    void set_id(int bus, int dev, int fn, uint16_t vendor, uint16_t device,
                uint8_t cls, uint8_t subcls, uint8_t progif, uint8_t rev) {
        uint8_t* c = config[bus][dev][fn];
        memcpy(c + 0x00, &vendor, 2);
        memcpy(c + 0x02, &device, 2);
        c[0x08] = rev;
        c[0x09] = progif;
        c[0x0A] = subcls;
        c[0x0B] = cls;
    }

    void set_bar(int bus, int dev, int fn, uint8_t bar_offset, uint32_t value) {
        memcpy(config[bus][dev][fn] + bar_offset, &value, 4);
    }

    // A BAR of 'size' bytes (a power of two) at 'value' (address | type
    // bits: bit 0 I/O; memory bit 3 prefetchable).  I/O BARs decode 16
    // address bits (x86 I/O space).  `reg`: its config register when not
    // the standard one.
    void define_bar(int bus, int dev, int fn, int index, uint32_t value, uint32_t size, uint8_t reg = 0) {
        const bool io = value & 1;
        uint32_t mask = ~(size - 1) & (io ? 0x0000FFFCu : 0xFFFFFFF0u);
        bar_mask[bus][dev][fn][index] = mask;
        bar_reg_at[bus][dev][fn][index] = reg;
        set_bar(bus, dev, fn, bar_reg(bus, dev, fn, index), value);
    }

    // The Xbox's PCI topology: device numbers, IDs, class codes and header
    // types as in a retail 1.6's config dump (RadWolfie, kernel 5838) and
    // the Xbox kernel test suite's HalReadWritePCISpace test; revisions as
    // that 1.6 and a 1.2/1.3-class retail console (Emusyne hardware
    // research) read them alike (the LPC bridge's and the 1.0's: the
    // board's, board_profiles.hpp, set by xbox_apply_board).  0:0.1 and
    // 0:0.2 read as absent here; on that console reading them freezes it
    // (not modelled).  BAR sizes from xemu's device models (APU 512 KB,
    // NVNet 1 KB + 8 ports, ACI 4 KB MMIO, ACPI 256 ports); the rest of the
    // header and the device-specific registers: RETAIL_DWORDS.
    // The addresses are the ones the Xbox kernel uses (fixed; relocating a
    // BAR is not modelled yet: writes change only what config reads see).
    // 'ram_size': the guest RAM (64 MB on a retail console), which two
    // registers show (a retail 1.6 at 64 MB and a Chihiro at 128 MB agree).
    void init_xbox_devices(uint32_t ram_size = 64u << 20) {
        // --- 0:0.0: host bridge; register 0x84: the last RAM address ---
        set_id(0, 0, 0, 0x10DE, 0x02A5, 0x06, 0x00, 0x00, 0xA1);
        config[0][0][0][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_MULTI_FUNCTION;
        const uint32_t ram_top = ram_size - 1;
        memcpy(config[0][0][0] + 0x84, &ram_top, 4);

        // --- 0:0.3: memory controller ---
        // nxdk's QueryPerformanceFrequency reads register 0x6C of 0:0.3
        // (slot 0x60): byte 0 a divider, byte 1 a multiplier of the 16.667
        // MHz crystal, giving the FSB, 133.33 MHz (16.667 / 1 x 8)
        // (RETAIL_DWORDS; the registers boards differ in: the board's,
        // board_profiles.hpp, else 0).
        set_id(0, 0, 3, 0x10DE, 0x02A6, 0x05, 0x00, 0x00, 0xA1);
        config[0][0][3][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_MULTI_FUNCTION;

        // --- 0:1.0: ISA/LPC bridge (multi-function: SMBus at 1.1) ---
        // Revision: the board's (board_profiles.hpp, set by xbox_apply_board);
        // 0xD4, the MCPX of boards 1.1-1.4, until then.  Its BAR0 reads 0:
        // the ACPI block's base is register 0x84.  The kernel derives
        // XboxHardwareInfo's hub flag from it (set up to 0xB3, the 1.0's
        // 0xB2): the 1.0's controllers are behind its internal USB hub
        // (XboxHardware::internal_hub), the later boards' at USB0's root
        // ports.
        set_id(0, 1, 0, 0x10DE, 0x01B2, 0x06, 0x01, 0x00, 0xD4);
        config[0][1][0][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_MULTI_FUNCTION;
        define_bar(0, 1, 0, 0, 0x8001, 0x100, LPC_ACPI_BASE);   // ACPI block, I/O 0x8000

        // --- 0:1.1: SMBus controller ---
        set_id(0, 1, 1, 0x10DE, 0x01B4, 0x0C, 0x05, 0x00, 0xD1);
        config[0][1][1][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_MULTI_FUNCTION;
        define_bar(0, 1, 1, 1, 0xC001, 0x10);            // SMBus host, I/O 0xC000
        define_bar(0, 1, 1, 2, 0xC201, 0x20);            // second host (X-codes: 0xC201)

        // --- 0:2.0 / 0:3.0: USB OHCI #0 / #1 ---
        set_id(0, 2, 0, 0x10DE, 0x01C2, 0x0C, 0x03, 0x10, 0xD4);
        define_bar(0, 2, 0, 0, USB0_BASE, USB0_SIZE);
        set_id(0, 3, 0, 0x10DE, 0x01C2, 0x0C, 0x03, 0x10, 0xD4);
        define_bar(0, 3, 0, 0, USB1_BASE, USB1_SIZE);

        // --- 0:4.0: NVNet Ethernet ---
        set_id(0, 4, 0, 0x10DE, 0x01C3, 0x02, 0x00, 0x00, 0xD2);
        define_bar(0, 4, 0, 0, 0xFEF00000u, 0x400);      // MMIO (1 KB)
        define_bar(0, 4, 0, 1, 0xE001, 0x8);             // I/O 0xE000 (8 ports)

        // --- 0:5.0: MCPX APU ---
        set_id(0, 5, 0, 0x10DE, 0x01B0, 0x04, 0x01, 0x00, 0xD2);
        define_bar(0, 5, 0, 0, APU_BASE, 0x80000);

        // --- 0:6.0: AC'97 controller interface (ACI): mixer and bus master
        //     as I/O (BAR0, BAR1) and both as MMIO (BAR2) ---
        set_id(0, 6, 0, 0x10DE, 0x01B1, 0x04, 0x01, 0x00, 0xD2);
        define_bar(0, 6, 0, 0, ACI_NAM_IO | 1u, ACI_NAM_IO_SIZE);
        define_bar(0, 6, 0, 1, ACI_NABM_IO | 1u, ACI_NABM_IO_SIZE);
        define_bar(0, 6, 0, 2, ACI_BASE, ACI_SIZE);
        config[0][6][0][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_MULTI_FUNCTION;

        // --- 0:6.1: AC'97 modem controller (config space only, no device
        //     behind it): two I/O BARs left unassigned (base 0; their sizes
        //     are not known, so they take no writes), interrupt pin INTB# ---
        set_id(0, 6, 1, 0x10DE, 0x01C1, 0x07, 0x03, 0x00, 0xD1);
        config[0][6][1][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_MULTI_FUNCTION;
        set_bar(0, 6, 1, pci_cfg::BAR0, 1);
        set_bar(0, 6, 1, pci_cfg::BAR1, 1);
        config[0][6][1][pci_cfg::INTERRUPT_PIN] = 2;

        // --- 0:8.0: PCI-PCI bridge, bus numbers left 0 (forwards nothing) ---
        set_id(0, 8, 0, 0x10DE, 0x01B8, 0x06, 0x04, 0x00, 0xD2);
        config[0][8][0][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_BRIDGE;

        // --- 0:9.0: IDE controller (legacy mode; bus master I/O in BAR4) ---
        set_id(0, 9, 0, 0x10DE, 0x01BC, 0x01, 0x01, 0x8A, 0xD4);
        define_bar(0, 9, 0, 4, 0xFF61, 0x10);
        // Timing registers (io_timing.hpp) as the boot leaves them
        // (xboxkrnl/pci_boot.hpp): primary channel on, PIO mode 4 data
        // timing and Ultra DMA mode 2 for every drive; address setup and
        // 8-bit timing at the slowest, 0xFF, which the boot keeps.  Read so
        // on a retail 1.6 and a Chihiro.
        uint8_t* ide = config[0][9][0];
        ide[xboxkrnl::IDE_CONFIG] = xboxkrnl::IDE_CONFIG_PRIMARY;
        memcpy(ide + xboxkrnl::IDE_DRIVE_TIMING, &xboxkrnl::IDE_DRIVE_TIMING_BOOT, 4);
        ide[xboxkrnl::IDE_ADDRESS_SETUP] = ide[xboxkrnl::IDE_8BIT_TIMING] = ide[xboxkrnl::IDE_8BIT_TIMING + 1] = 0xFF;
        memcpy(ide + xboxkrnl::IDE_UDMA_TIMING, &xboxkrnl::IDE_UDMA_TIMING_BOOT, 4);

        // --- 0:1e.0: AGP bridge (type 1 header) to bus 1 ---
        set_id(0, 30, 0, 0x10DE, 0x01B7, 0x06, 0x04, 0x00, 0xA1);
        uint8_t* agp = config[0][30][0];
        agp[pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_BRIDGE;
        agp[pci_cfg::PRIMARY_BUS] = 0;
        agp[pci_cfg::SECONDARY_BUS] = 1;
        agp[pci_cfg::SUBORDINATE_BUS] = 1;
        // Forwarding windows as the retail 1.6 and a Chihiro read them (I/O
        // window closed; the prefetchable one, the RAM aperture, as large as
        // the RAM up to the aperture BAR's size); their other header bytes
        // looked random there and stay 0, and the registers from 0x58 on
        // read all ones.
        const uint16_t mem_base = 0xFD00, mem_limit = 0xFE70;        // 0xFD000000-0xFE7FFFFF
        const uint32_t pf_last = NV2A_APERTURE_BASE + (ram_size < NV2A_APERTURE_SIZE ? ram_size : NV2A_APERTURE_SIZE) - 1;
        const uint16_t pf_base = NV2A_APERTURE_BASE >> 16, pf_limit = uint16_t((pf_last >> 16) & 0xFFF0);
        memcpy(agp + 0x20, &mem_base, 2); memcpy(agp + 0x22, &mem_limit, 2);
        memcpy(agp + 0x24, &pf_base, 2);  memcpy(agp + 0x26, &pf_limit, 2);
        std::memset(agp + 0x58, 0xFF, 256 - 0x58);

        // --- 1:0.0: NV2A GPU ---
        set_id(1, 0, 0, 0x10DE, 0x02A0, 0x03, 0x00, 0x00, 0xA1);
        define_bar(1, 0, 0, 0, NV2A_BASE, NV2A_SIZE);                   // registers
        define_bar(1, 0, 0, 1, NV2A_APERTURE_BASE | 8, NV2A_APERTURE_SIZE); // RAM aperture, prefetchable
        // AGP command as the boot leaves it (xboxkrnl/pci_boot.hpp).
        memcpy(config[1][0][0] + xboxkrnl::NV2A_AGP_COMMAND, &xboxkrnl::NV2A_AGP_COMMAND_BOOT, 4);

        // Command, status, capabilities, interrupt and device-specific
        // registers as a title finds them (RETAIL_DWORDS).
        for (const RetailDword& d : RETAIL_DWORDS) memcpy(config[d.bus][d.dev][d.fn] + d.off, &d.value, 4);
        for (int off = 0x50; off < 0x100; off += 4) memcpy(config[0][5][0] + off, &APU_PM_CAP, 4);
    }

    // Whether a config write may change byte 'off' (the rest is read-only:
    // IDs, class, header type, pin, BAR type bits; status is write-1-to-
    // clear and reads 0 here, so writes to it are dropped).
    bool byte_writable(int bus, int dev, int fn, int off) const {
        if (off >= 0x40) return true;              // device-specific registers
        if (off == 0x04 || off == 0x05 || off == 0x0C || off == 0x0D || off == 0x3C) return true;
        const bool bridge = (config[bus][dev][fn][pci_cfg::HEADER_TYPE] & 0x7F) == 1;
        if (bridge)   // bus numbers, latency, I/O + memory windows, upper I/O, bridge control
            return (off >= 0x18 && off <= 0x1D) || (off >= 0x20 && off <= 0x33) || off == 0x3E || off == 0x3F;
        return false;
    }

    void write(int bus, int dev, int fn, int off, uint32_t val, unsigned size) {
        uint8_t* c = config[bus][dev][fn];
        auto decode_state = [&](uint32_t* s) {   // command, then the BARs
            memcpy(s, c + pci_cfg::COMMAND, 4);
            for (int i = 0; i < 6; ++i) s[1 + i] = bar_raw(bus, dev, fn, i);
        };
        uint32_t before[7], after[7];
        decode_state(before);
        for (unsigned i = 0; i < size; ++i) {
            const int o = off + int(i);
            const uint8_t b = uint8_t(val >> (8 * i));
            if (const int idx = bar_at(bus, dev, fn, o); idx >= 0) {
                const uint8_t reg = bar_reg(bus, dev, fn, idx);
                const int sh = 8 * (o - reg);
                const uint32_t mask = bar_mask[bus][dev][fn][idx];
                const uint32_t cur = bar_raw(bus, dev, fn, idx);
                const uint32_t v = (cur & ~(0xFFu << sh)) | (uint32_t(b) << sh);
                const uint32_t type_bits = (cur & 1) ? 0x3u : 0xFu;
                const uint32_t bar = (v & mask) | (cur & type_bits);
                memcpy(c + reg, &bar, 4);
            } else if (byte_writable(bus, dev, fn, o)) {
                c[o] = b;
            }
        }
        decode_state(after);
        if (bars_changed && memcmp(before, after, sizeof before) != 0) bars_changed(bars_user, bus, dev, fn);
    }
};

// Save states: the configuration spaces (the BAR masks are the machine's).
// A load maps the BARs again (the section's post_load).
template<class Ar> void state(Ar& ar, PciState& p) { ar(p.config_address, p.reset_control, p.config); }

// 0xCF8-0xCFB: configuration mechanism #1 takes only dword accesses at
// 0xCF8 as CONFIG_ADDRESS (bit 31 enable, bits 30:24 reserved, bits 1:0
// read 0); other sizes pass to the bus: 0xCF9 is the reset control byte,
// the rest is open bus.
inline void pci_io_write_cf8(uint16_t port, uint32_t val, unsigned size, void* user) {
    auto* pci = static_cast<PciState*>(user);
    if (port == 0xCF8 && size == 4) pci->config_address = val & 0x80FFFFFCu;
    else if (port == 0xCF9 && size == 1) pci->reset_control = uint8_t(val);
}
inline uint32_t pci_io_read_cf8(uint16_t port, unsigned size, void* user) {
    auto* pci = static_cast<PciState*>(user);
    if (port == 0xCF8 && size == 4) return pci->config_address;
    if (port == 0xCF9 && size == 1) return pci->reset_control;
    return size == 2 ? 0xFFFFu : 0xFFu;
}

inline uint32_t pci_io_read_cfc(uint16_t port, unsigned size, void* user) {
    auto* pci = static_cast<PciState*>(user);
    uint32_t addr = pci->config_address;
    if (!(addr & 0x80000000u)) return 0xFFFFFFFFu;
    int bus = (addr >> 16) & 0xFF;
    int dev = (addr >> 11) & 0x1F;
    int fn  = (addr >>  8) & 0x07;
    int off = (addr & 0xFC) + (port - 0xCFC);
    if (bus > 1 || dev >= PciState::MAX_DEVS || off + (int)size > 256)
        return 0xFFFFFFFFu;
    // Non-existent device: vendor ID 0x0000 means no device present.
    uint16_t vendor = 0;
    memcpy(&vendor, pci->config[bus][dev][fn] + pci_cfg::VENDOR_ID, 2);
    if (vendor == 0) return 0xFFFFFFFFu;
    uint32_t val = 0;
    memcpy(&val, pci->config[bus][dev][fn] + off, size);
    return val;
}

inline void pci_io_write_cfc(uint16_t port, uint32_t val, unsigned size, void* user) {
    auto* pci = static_cast<PciState*>(user);
    uint32_t addr = pci->config_address;
    if (!(addr & 0x80000000u)) return;
    int bus = (addr >> 16) & 0xFF;
    int dev = (addr >> 11) & 0x1F;
    int fn  = (addr >>  8) & 0x07;
    int off = (addr & 0xFC) + (port - 0xCFC);
    if (bus > 1 || dev >= PciState::MAX_DEVS || off + (int)size > 256) return;
    uint16_t vendor = 0;
    memcpy(&vendor, pci->config[bus][dev][fn] + pci_cfg::VENDOR_ID, 2);
    if (vendor == 0) return;   // no device: the write ends in a master abort
    pci->write(bus, dev, fn, off, val, size);
}

} // namespace systems::xbox
