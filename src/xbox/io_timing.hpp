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
// - Emulator ports (Bochs debug console 0xE9, nboxkrnl host calls): 0.
// ---------------------------------------------------------------------------
#include <cstdint>

namespace xbox {

static constexpr uint32_t IO_STEPS_PER_US = 733;        // 1024 * 716000 / 1e6 = 733.2
static constexpr uint32_t IO_COST_LPC  = IO_STEPS_PER_US;          // 1 us
static constexpr uint32_t IO_COST_PCI  = IO_STEPS_PER_US / 4;      // 0.25 us
static constexpr uint32_t IO_COST_HOST = 0;                        // emulator-only ports

} // namespace xbox
