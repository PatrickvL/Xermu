#pragma once
// ---------------------------------------------------------------------------
// io_timing.hpp — guest time of one port I/O access on the Xbox.
//
// An IN or OUT stalls the CPU until the bus cycle completes (I/O writes are
// not posted on x86).  The cost is in device clock steps (Executor
// tick_period = 1024 of them per 1/716000 s device tick, so one step is
// about one 733 MHz CPU cycle, 1.364 ns); the run loop moves the device
// clock on by it after each access (Executor::io_cost, charge in the run
// loop), INS/OUTS once per element.
//
// Classes (estimates: no measurement on a console yet):
// - LPC: the ISA-compatible devices of the MCPX south bridge (8254 PIT,
//   8259 PICs, port 0x61, RTC/CMOS, 8237 DMA and page registers, port 0x92,
//   ELCR, POST port 0x80), the ACPI block of the LPC bridge function 0:1.0,
//   the debug kits' LPC SuperIO / UART, and ports no device claims (the
//   bridge forwards them to LPC, where the cycle times out).  1 us: the
//   figure Linux builds its fast PIT calibration on ("each IO is going to
//   take about 1us on real hardware", quick_pit_calibrate in
//   arch/x86/kernel/tsc.c; an ISA I/O cycle at 8.33 MHz takes about that).
// - PCI: I/O ports of the MCPX's PCI functions (SMBus 0:1.1, ACI 0:6,
//   IDE 0:9 task file, control and bus master ports) and the configuration
//   mechanism (0xCF8 / 0xCFC).  0.25 us: a non-posted 33 MHz PCI I/O
//   transaction of about 8 clocks (address, decode, turnaround, data) with
//   the host link around it.  The IDE data port in PIO mode is at least as
//   fast as this (ATA PIO mode 4 cycle: 120 ns), so it takes the same.
//   Except the IDE task file and control ports: ide_pio_cost below.
// - Emulator ports (Bochs debug console 0xE9, nboxkrnl host calls): 0.
// ---------------------------------------------------------------------------
#include <cstdint>

namespace systems::inline microsoft::xbox {

static constexpr uint32_t IO_STEPS_PER_US = 733;        // 1024 * 716000 / 1e6 = 733.2
static constexpr uint32_t IO_COST_LPC  = IO_STEPS_PER_US;          // 1 us
static constexpr uint32_t IO_COST_PCI  = IO_STEPS_PER_US / 4;      // 0.25 us
static constexpr uint32_t IO_COST_HOST = 0;                        // emulator-only ports

// MMIO (Executor run loop, MmioMap region costs): the MCPX's PCI functions
// (APU, ACI, USB, NIC): a read is a non-posted PCI transaction like an I/O
// read (0.25 us); a write is posted by the host bridge, the CPU goes on after
// the front-side bus cycle (0.06 us).  Estimates.  Not charged: the NV2A
// registers (the north bridge decodes them itself, no PCI transaction; no
// latency figure known yet), the flash (code fetches read it without time),
// RAM mirrors and the AGP aperture.
static constexpr uint32_t MMIO_COST_PCI_READ  = IO_COST_PCI;            // 0.25 us
static constexpr uint32_t MMIO_COST_PCI_WRITE = IO_STEPS_PER_US * 6 / 100;   // 0.06 us

// IDE (0:9) PIO: an access to a drive's task file or control port runs an
// IDE bus cycle as the controller's timing registers say, in 33 MHz PCI
// clocks, after the PCI transaction that carries it (IDE_PCI_STEPS: about
// 4 clocks, an estimate).  The register block is the AMD-756's at config
// 0x50 for nVidia parts (Linux amd74xx / pata_amd: offset 0x50):
//   0x58 + (3 - dn)  drive timing for the 16-bit data port:
//                    (active - 1) << 4 | (recovery - 1)
//   0x5C             address setup, 2 bits (setup - 1) at (3 - dn) * 2
//   0x5E + (1 - ch)  8-bit timing (the other registers), as drive timing
// dn = channel * 2 + device.  Power-up values as the VIA VT82C586B / AMD-756
// data sheets give for this block (0xA8 drive timing, 0xFF address setup
// and 8-bit timing: 720 ns and 1.08 us cycles, slower than ATA PIO mode 0);
// not checked on an MCPX.  A 32-bit data access is two 16-bit cycles.
static constexpr uint32_t IDE_TIMING     = 0x50;
static constexpr uint32_t IDE_PCI_STEPS  = 88;    // ~120 ns
static constexpr uint32_t PCI_CLOCK_STEPS = 22;   // 30 ns (33.3 MHz) = 21.99 steps
inline uint32_t ide_pio_cost(const uint8_t* cfg, int channel, int device, bool data, unsigned size) {
    const int dn = channel * 2 + device;
    const uint8_t t = data ? cfg[IDE_TIMING + 0x08 + (3 - dn)] : cfg[IDE_TIMING + 0x0E + (1 - channel)];
    const uint32_t setup = ((cfg[IDE_TIMING + 0x0C] >> ((3 - dn) * 2)) & 3) + 1;
    const uint32_t clocks = setup + (t >> 4) + 1 + (t & 15) + 1;
    const uint32_t cycles = data && size == 4 ? 2 : 1;
    return IDE_PCI_STEPS + cycles * clocks * PCI_CLOCK_STEPS;
}

// IDE DMA: the bus time of one 16-bit word.  Ultra DMA mode n (the drive's
// SET FEATURES transfer mode 0x40 | n): its cycle (ATA: 120, 80, 60, 45, 30,
// 20, 15 ns for modes 0-6, 16.7-133 MB/s), or the controller's UDMA timing
// for the drive when that is enabled and slower.  The controller's byte is
// at config 0x50 + 0x10 + (3 - dn) (Linux pata_amd, nVidia parts): 0x03 off
// (the power-up value), else 0xC0 | v with v from amd_cyc2udma: 2, 1, 0, 4,
// 5, 6, 7 for modes 0-6 (3: a cycle slower than mode 0, taken as 135 ns).
// Otherwise multiword DMA, timed by the controller's drive timing register
// (as PIO data, ide_pio_cost) and no faster than the drive's multiword mode
// (0x20 | n: 480, 150, 120 ns); no DMA mode selected counts as multiword
// mode 0.  Power-up timing: 600 ns a word (3.3 MB/s).  Not modelled: the
// drive's own speed (seek, rotation, the DVD's media read rate) and
// per-command overhead.
inline uint32_t ide_dma_word_ns(const uint8_t* cfg, int channel, int device, uint8_t xfer_mode) {
    static const uint32_t udma_ns[8]  = { 120, 80, 60, 45, 30, 20, 15, 15 };
    static const uint32_t ctl_udma_ns[8] = { 60, 80, 120, 135, 45, 30, 20, 15 };   // by v
    static const uint32_t mwdma_ns[3] = { 480, 150, 120 };
    const int dn = channel * 2 + device;
    if ((xfer_mode & 0xF8) == 0x40) {
        const uint32_t drive_ns = udma_ns[xfer_mode & 7];
        const uint8_t u = cfg[IDE_TIMING + 0x10 + (3 - dn)];
        if ((u & 0xC0) == 0xC0) {
            const uint32_t ctl_ns = ctl_udma_ns[u & 7];
            return ctl_ns > drive_ns ? ctl_ns : drive_ns;
        }
        return drive_ns;
    }
    const uint8_t t = cfg[IDE_TIMING + 0x08 + (3 - dn)];
    const uint32_t ctl_ns = ((t >> 4) + 1 + (t & 15) + 1) * 30;
    const uint32_t mode = (xfer_mode & 0xF8) == 0x20 && (xfer_mode & 7) < 3 ? (xfer_mode & 7) : 0;
    return ctl_ns > mwdma_ns[mode] ? ctl_ns : mwdma_ns[mode];
}

} // namespace systems::xbox
