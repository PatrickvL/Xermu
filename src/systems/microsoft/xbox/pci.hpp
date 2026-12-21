#pragma once
// ---------------------------------------------------------------------------
// pci.hpp — PCI configuration space via I/O ports 0xCF8/0xCFC.
//
// Two PCI buses (0 and 1): the Xbox device layout (see init_xbox_devices),
// read-only IDs and class codes, and BARs that report their size.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <cstring>
#include <utility>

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
    // Called after a write that changed a function's command register or
    // one of its BARs (PciBarMap: where the devices decode).
    void (*bars_changed)(void* user, int bus, int dev, int fn) = nullptr;
    void* bars_user = nullptr;

    uint32_t bar_raw(int bus, int dev, int fn, int idx) const {
        uint32_t v;
        memcpy(&v, config[bus][dev][fn] + pci_cfg::BAR0 + 4 * idx, 4);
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
    // address bits (x86 I/O space).
    void define_bar(int bus, int dev, int fn, int index, uint32_t value, uint32_t size) {
        const bool io = value & 1;
        uint32_t mask = ~(size - 1) & (io ? 0x0000FFFCu : 0xFFFFFFF0u);
        bar_mask[bus][dev][fn][index] = mask;
        set_bar(bus, dev, fn, uint8_t(pci_cfg::BAR0 + 4 * index), value);
    }

    void set_irq(int bus, int dev, int fn, uint8_t line, uint8_t pin) {
        config[bus][dev][fn][pci_cfg::INTERRUPT_LINE] = line;
        config[bus][dev][fn][pci_cfg::INTERRUPT_PIN]  = pin;
    }

    void set_subsystem(int bus, int dev, int fn, uint16_t svid, uint16_t sid) {
        memcpy(config[bus][dev][fn] + pci_cfg::SUBSYSTEM_VID, &svid, 2);
        memcpy(config[bus][dev][fn] + pci_cfg::SUBSYSTEM_ID, &sid, 2);
    }

    // The Xbox's PCI topology: device numbers, IDs, class codes and header
    // types as in a retail 1.6's config dump (RadWolfie, kernel 5838) and
    // the Xbox kernel test suite's HalReadWritePCISpace test; revisions B1
    // where no console's are known (a board's own: board_profiles.hpp, set
    // by xbox_apply_board; a Chihiro reads B2 at 0:1.0 and B1 at the other
    // MCPX functions, a hint for the early boards, not applied to them).  0:0.1 and 0:0.2 read as absent here; on that
    // console reading them freezes it (not modelled).  BAR sizes from xemu's device models
    // (APU 512 KB, NVNet 1 KB + 8 ports, ACI 4 KB MMIO, ACPI 256 ports);
    // interrupt lines from the MCPX routing register 0x0E065491 (USB0 1,
    // USB1 9, NIC 4, APU 5, ACI 6, IDE 14) and the AGP PIRQ routing (GPU 3).
    // The addresses are the ones the Xbox kernel uses (fixed; relocating a
    // BAR is not modelled yet: writes change only what config reads see).
    // 'ram_size': the guest RAM (64 MB on a retail console), which two
    // registers show (a retail 1.6 at 64 MB and a Chihiro at 128 MB agree).
    void init_xbox_devices(uint32_t ram_size = 64u << 20) {
        // --- 0:0.0: host bridge; register 0x84: the last RAM address ---
        set_id(0, 0, 0, 0x10DE, 0x02A5, 0x06, 0x00, 0x00, 0xB1);
        config[0][0][0][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_MULTI_FUNCTION;
        const uint32_t ram_top = ram_size - 1;
        memcpy(config[0][0][0] + 0x84, &ram_top, 4);

        // --- 0:0.3: memory controller ---
        // nxdk's QueryPerformanceFrequency reads register 0x6C of 0:0.3
        // (slot 0x60): byte 0 a divider, byte 1 a multiplier of the 16.667
        // MHz crystal, giving the FSB, 133.33 MHz (16.667 / 1 x 8).  The
        // registers a retail 1.6 and a Chihiro read alike (meanings unknown
        // apart from those FSB bytes); the revision and the registers they
        // differ in: the board's (board_profiles.hpp), else 0.
        set_id(0, 0, 3, 0x10DE, 0x02A6, 0x05, 0x00, 0x00, 0x00);
        config[0][0][3][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_MULTI_FUNCTION;
        for (auto [off, v] : {std::pair{0x40, 0xF0F0C0C0u}, {0x68, 0x0000006Cu}, {0x6C, 0x01230801u}})
            memcpy(config[0][0][3] + off, &v, 4);

        // --- 0:1.0: ISA/LPC bridge (multi-function: SMBus at 1.1) ---
        // Revision: the board's (board_profiles.hpp, set by xbox_apply_board);
        // 0xD4, the MCPX of boards 1.1-1.4, until then.  The kernel derives
        // XboxHardwareInfo's hub flag from it (set up to 0xB3, the 1.0's
        // 0xB2): the 1.0's controllers are behind its internal USB hub
        // (XboxHardware::internal_hub), the later boards' at USB0's root
        // ports.
        set_id(0, 1, 0, 0x10DE, 0x01B2, 0x06, 0x01, 0x00, 0xD4);
        config[0][1][0][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_MULTI_FUNCTION;
        define_bar(0, 1, 0, 0, 0x8001, 0x100);           // ACPI block, I/O 0x8000

        // --- 0:1.1: SMBus controller ---
        set_id(0, 1, 1, 0x10DE, 0x01B4, 0x0C, 0x05, 0x00, 0xB1);
        config[0][1][1][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_MULTI_FUNCTION;
        define_bar(0, 1, 1, 1, 0xC001, 0x10);            // SMBus host, I/O 0xC000
        define_bar(0, 1, 1, 2, 0xC201, 0x20);            // second host (X-codes: 0xC201)
        set_irq(0, 1, 1, 11, 1);

        // --- 0:2.0 / 0:3.0: USB OHCI #0 / #1 ---
        set_id(0, 2, 0, 0x10DE, 0x01C2, 0x0C, 0x03, 0x10, 0xB1);
        define_bar(0, 2, 0, 0, USB0_BASE, USB0_SIZE);
        set_irq(0, 2, 0, 1, 1);
        set_id(0, 3, 0, 0x10DE, 0x01C2, 0x0C, 0x03, 0x10, 0xB1);
        define_bar(0, 3, 0, 0, USB1_BASE, USB1_SIZE);
        set_irq(0, 3, 0, 9, 1);

        // --- 0:4.0: NVNet Ethernet ---
        set_id(0, 4, 0, 0x10DE, 0x01C3, 0x02, 0x00, 0x00, 0xB1);
        define_bar(0, 4, 0, 0, 0xFEF00000u, 0x400);      // MMIO (1 KB)
        define_bar(0, 4, 0, 1, 0xE001, 0x8);             // I/O 0xE000 (8 ports)
        set_irq(0, 4, 0, 4, 1);

        // --- 0:5.0: MCPX APU ---
        set_id(0, 5, 0, 0x10DE, 0x01B0, 0x04, 0x01, 0x00, 0xB1);
        define_bar(0, 5, 0, 0, APU_BASE, 0x80000);
        set_irq(0, 5, 0, 5, 1);

        // --- 0:6.0: AC'97 controller interface (ACI): mixer and bus master
        //     as I/O (BAR0, BAR1) and both as MMIO (BAR2) ---
        set_id(0, 6, 0, 0x10DE, 0x01B1, 0x04, 0x01, 0x00, 0xB1);
        define_bar(0, 6, 0, 0, ACI_NAM_IO | 1u, ACI_NAM_IO_SIZE);
        define_bar(0, 6, 0, 1, ACI_NABM_IO | 1u, ACI_NABM_IO_SIZE);
        define_bar(0, 6, 0, 2, ACI_BASE, ACI_SIZE);
        set_irq(0, 6, 0, 6, 1);
        config[0][6][0][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_MULTI_FUNCTION;

        // --- 0:6.1: AC'97 modem controller (config space only, no device
        //     behind it): two I/O BARs left unassigned (base 0; their sizes
        //     are not known, so they take no writes), interrupt pin INTB# ---
        set_id(0, 6, 1, 0x10DE, 0x01C1, 0x07, 0x03, 0x00, 0xB1);
        config[0][6][1][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_MULTI_FUNCTION;
        set_bar(0, 6, 1, pci_cfg::BAR0, 1);
        set_bar(0, 6, 1, pci_cfg::BAR1, 1);
        set_irq(0, 6, 1, 0, 2);

        // --- 0:8.0: PCI-PCI bridge, bus numbers left 0 (forwards nothing) ---
        set_id(0, 8, 0, 0x10DE, 0x01B8, 0x06, 0x04, 0x00, 0xB1);
        config[0][8][0][pci_cfg::HEADER_TYPE] = pci_cfg::HEADER_BRIDGE;

        // --- 0:9.0: IDE controller (legacy mode; bus master I/O in BAR4) ---
        set_id(0, 9, 0, 0x10DE, 0x01BC, 0x01, 0x01, 0x8A, 0xB1);
        define_bar(0, 9, 0, 4, 0xFF61, 0x10);
        set_irq(0, 9, 0, 14, 1);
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
        set_id(0, 30, 0, 0x10DE, 0x01B7, 0x06, 0x04, 0x00, 0xB1);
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
        agp[0x1C] = 0xF0; agp[0x1D] = 0x00;                          // I/O base > limit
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
        set_irq(1, 0, 0, 3, 1);
        // AGP command as the boot leaves it (xboxkrnl/pci_boot.hpp).
        memcpy(config[1][0][0] + xboxkrnl::NV2A_AGP_COMMAND, &xboxkrnl::NV2A_AGP_COMMAND_BOOT, 4);

        // Command registers as a title finds them: the MCPX, the X-codes
        // and the kernel leave decoding enabled (HLE runs no firmware, so
        // this is the start state).  I/O and memory decoding where the
        // function has such BARs, bus mastering for the DMA devices.  The
        // exact values are not read from a console.
        for (int bus = 0; bus < 2; ++bus)
            for (int dev = 0; dev < MAX_DEVS; ++dev)
                for (int fn = 0; fn < 8; ++fn) {
                    uint16_t cmd = 0;
                    for (int i = 0; i < 6; ++i)
                        if (bar_mask[bus][dev][fn][i]) cmd |= (bar_raw(bus, dev, fn, i) & 1) ? 0x1 : 0x2;
                    config[bus][dev][fn][pci_cfg::COMMAND] = uint8_t(cmd);
                }
        for (auto [bus, dev] : {std::pair{0, 2}, {0, 3}, {0, 4}, {0, 5}, {0, 6}, {0, 9}, {1, 0}})
            config[bus][dev][0][pci_cfg::COMMAND] |= 0x04;      // bus master
        config[0][30][0][pci_cfg::COMMAND] = 0x07;              // AGP bridge: forwards I/O, memory, masters
        config[0][0][0][pci_cfg::COMMAND]  = 0x06;              // host bridge: memory, master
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
        uint8_t before[0x28];
        memcpy(before, c, sizeof before);
        for (unsigned i = 0; i < size; ++i) {
            const int o = off + int(i);
            const uint8_t b = uint8_t(val >> (8 * i));
            const bool bridge = (c[pci_cfg::HEADER_TYPE] & 0x7F) == 1;
            if (!bridge && o >= pci_cfg::BAR0 && o < pci_cfg::BAR0 + 24) {
                const int idx = (o - pci_cfg::BAR0) >> 2, sh = 8 * (o & 3);
                const uint32_t mask = bar_mask[bus][dev][fn][idx];
                uint32_t cur;
                memcpy(&cur, c + pci_cfg::BAR0 + 4 * idx, 4);
                const uint32_t v = (cur & ~(0xFFu << sh)) | (uint32_t(b) << sh);
                const uint32_t type_bits = (cur & 1) ? 0x3u : 0xFu;
                const uint32_t bar = (v & mask) | (cur & type_bits);
                memcpy(c + pci_cfg::BAR0 + 4 * idx, &bar, 4);
            } else if (byte_writable(bus, dev, fn, o)) {
                c[o] = b;
            }
        }
        if (bars_changed && memcmp(before, c, sizeof before) != 0) bars_changed(bars_user, bus, dev, fn);
    }
};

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
