// test_pci_bars.cpp — PCI BAR relocation on a whole machine (xbox_setup),
// driven through the configuration ports like a guest:
//   - start state: every BAR device decodes at its canonical address with
//     the command register's decode bits set (what a title finds);
//   - I/O BAR moves (IDE bus master, SMBus, the ACPI block) and MMIO BAR
//     moves (USB0, the APU) serve the device at the new address only;
//   - clearing the command register's decode bit stops decoding, setting
//     it again restores it; Linux-style sizing (decode off, all ones,
//     restore, decode on) leaves the device where it was;
//   - refused moves: onto RAM / the mirror, onto another device's MMIO
//     region or I/O ports, onto another BAR; the device stays put;
//   - the GPU's BARs stay fixed;
//   - the ACI's I/O BARs (mixer, bus master) are views of its MMIO
//     registers (what Linux's snd-intel8x0 uses on nForce parts).
// Also the machine-level IDE timing option (XboxOptions::ide_timing):
// accurate by default, instant when asked, accurate while online.
#include "systems/microsoft/xbox/xbox_system.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <memory>

namespace {

int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

struct Machine {
    std::unique_ptr<Executor> exec = make_test_executor();
    std::unique_ptr<systems::xbox::XboxHardware> hw;
    explicit Machine(systems::xbox::IdeTiming ide = systems::xbox::IdeTiming::Accurate) {
        systems::xbox::XboxOptions opts;
        opts.device_threads = false;
        opts.ide_timing = ide;
        hw.reset(systems::xbox::xbox_setup(*exec, opts));
    }
    ~Machine() {
        if (hw) hw->stop_device_threads();
        exec->destroy();
    }
    void sel(int bus, int dev, int fn, int reg) {
        exec->io_write(0xCF8, 0x80000000u | (bus << 16) | (dev << 11) | (fn << 8) | reg, 4);
    }
    uint32_t cfg(int bus, int dev, int fn, int reg) { sel(bus, dev, fn, reg); return exec->io_read(0xCFC, 4); }
    void cfg_w(int bus, int dev, int fn, int reg, uint32_t v) { sel(bus, dev, fn, reg); exec->io_write(0xCFC, v, 4); }
    void cmd_w(int bus, int dev, int fn, uint16_t v) { sel(bus, dev, fn, 4); exec->io_write(0xCFC, v, 2); }
    uint32_t mmio_r(uint32_t pa) { return exec->ctx.mmio->read(pa, 4); }
    void mmio_w(uint32_t pa, uint32_t v) { exec->ctx.mmio->write(pa, v, 4); }
};

void test_start_state() {
    std::printf("start state: decoding enabled, devices at their canonical addresses\n");
    Machine m;
    CHECK((m.cfg(0, 9, 0, 4) & 0x7) == 0x5);     // IDE: I/O + bus master
    CHECK((m.cfg(0, 2, 0, 4) & 0x7) == 0x6);     // USB0: memory + bus master
    CHECK((m.cfg(0, 1, 1, 4) & 0x7) == 0x1);     // SMBus: I/O
    CHECK((m.cfg(0, 1, 0, 4) & 0xF) == 0xF);     // LPC (ACPI): I/O, memory, master, special cycles
    CHECK((m.cfg(1, 0, 0, 4) & 0x7) == 0x7);     // GPU
    uint32_t base = 0;
    CHECK(m.hw->bars.decoded_at(0, 9, 0, 4, &base) && base == 0xFF60);
    CHECK(m.hw->bars.decoded_at(0, 2, 0, 0, &base) && base == systems::xbox::USB0_BASE);
    CHECK(m.hw->bars.decoded_at(0, 1, 0, 0, &base) && base == 0x8000);
    // IDE bus-master status (BMIDE status, offset 2) is a device register.
    m.exec->io_write(0xFF62, 0x60, 1);           // drive DMA-capable bits
    CHECK((m.exec->io_read(0xFF62, 1) & 0x60) == 0x60);
}

void test_io_moves() {
    std::printf("I/O BARs: IDE bus master, SMBus, ACPI block\n");
    Machine m;
    m.exec->io_write(0xFF62, 0x60, 1);
    // IDE BAR4 to 0xF000: the registers answer there, not at 0xFF60.
    m.cfg_w(0, 9, 0, 0x20, 0xF000);
    CHECK(m.cfg(0, 9, 0, 0x20) == 0xF001);
    CHECK((m.exec->io_read(0xF002, 1) & 0x60) == 0x60);
    CHECK(m.exec->io_read(0xFF62, 1) == 0xFFFFFFFFu);
    m.exec->io_write(0xF002, 0x20, 1);           // through the moved BAR
    CHECK((m.exec->io_read(0xF002, 1) & 0x60) == 0x20);
    // Back: the same device state.
    m.cfg_w(0, 9, 0, 0x20, 0xFF60);
    CHECK((m.exec->io_read(0xFF62, 1) & 0x60) == 0x20);
    CHECK(m.exec->io_read(0xF002, 1) == 0xFFFFFFFFu);

    // SMBus BAR1 to 0xC400: the host's status register follows.
    m.exec->io_write(0xC004, 0x55 << 1 | 1, 1);  // address register
    m.cfg_w(0, 1, 1, 0x14, 0xC400);
    CHECK(m.exec->io_read(0xC404, 1) == (0x55u << 1 | 1));
    CHECK(m.exec->io_read(0xC004, 1) == 0xFFFFFFFFu);

    // The ACPI block to 0x9000 (its base register, 0x84; BAR0 reads 0):
    // GPE0_EN (0x22) and the PM timer move.
    const uint32_t en = m.exec->io_read(0x8022, 2);
    m.cfg_w(0, 1, 0, 0x10, 0x9000);
    CHECK(m.cfg(0, 1, 0, 0x10) == 0 && m.exec->io_read(0x8022, 2) == en);
    m.cfg_w(0, 1, 0, 0x84, 0x9000);
    CHECK(m.cfg(0, 1, 0, 0x84) == 0x9001);
    CHECK(m.exec->io_read(0x9022, 2) == en);
    CHECK(m.exec->io_read(0x8022, 2) == 0xFFFFFFFFu);
    for (int i = 0; i < 1000; ++i) systems::xbox::hw_tick_callback(m.hw.get());
    CHECK(m.exec->io_read(0x9008, 4) != 0);
}

void test_mmio_moves() {
    std::printf("MMIO BARs: USB0, APU\n");
    Machine m;
    // OHCI HcInterruptEnable (0x10) holds what is written.
    m.mmio_w(systems::xbox::USB0_BASE + 0x10, 0x3F);
    m.cfg_w(0, 2, 0, 0x10, 0xFE000000u);
    CHECK(m.cfg(0, 2, 0, 0x10) == 0xFE000000u);
    CHECK(m.mmio_r(0xFE000010u) == 0x3Fu);
    CHECK(m.mmio_r(systems::xbox::USB0_BASE + 0x10) == 0xFFFFFFFFu);
    m.mmio_w(0xFE000014u, 0x0A);                 // HcInterruptDisable
    CHECK(m.mmio_r(0xFE000010u) == 0x35u);
    m.cfg_w(0, 2, 0, 0x10, systems::xbox::USB0_BASE);
    CHECK(m.mmio_r(systems::xbox::USB0_BASE + 0x10) == 0x35u);
    // The APU (512 KB BAR) to 0xE0000000.
    uint32_t base = 0;
    m.cfg_w(0, 5, 0, 0x10, 0xE0000000u);
    CHECK(m.hw->bars.decoded_at(0, 5, 0, 0, &base) && base == 0xE0000000u);
}

void test_decode_enable() {
    std::printf("command register: decode off / on, Linux-style sizing\n");
    Machine m;
    m.mmio_w(systems::xbox::USB0_BASE + 0x10, 0x3F);
    m.cmd_w(0, 2, 0, 0x0004);                    // memory decoding off
    CHECK(!m.hw->bars.decoded_at(0, 2, 0, 0, nullptr));
    CHECK(m.mmio_r(systems::xbox::USB0_BASE + 0x10) == 0xFFFFFFFFu);
    m.cmd_w(0, 2, 0, 0x0006);
    CHECK(m.mmio_r(systems::xbox::USB0_BASE + 0x10) == 0x3Fu);
    // Sizing with decoding off, then restore: no move.
    m.cmd_w(0, 9, 0, 0x0004);
    m.cfg_w(0, 9, 0, 0x20, 0xFFFFFFFFu);
    CHECK(m.cfg(0, 9, 0, 0x20) == 0xFFF1u);
    m.cfg_w(0, 9, 0, 0x20, 0xFF60);
    m.cmd_w(0, 9, 0, 0x0005);
    uint32_t base = 0;
    CHECK(m.hw->bars.decoded_at(0, 9, 0, 4, &base) && base == 0xFF60);
    // Sizing with decoding on (a guest that skips the disable): the device
    // decodes at the probe address 0xFFF0 (free ports) until the restore.
    m.cfg_w(0, 9, 0, 0x20, 0xFFFFFFFFu);
    CHECK(m.hw->bars.decoded_at(0, 9, 0, 4, &base) && base == 0xFFF0);
    m.cfg_w(0, 9, 0, 0x20, 0xFF60);
    CHECK(m.hw->bars.decoded_at(0, 9, 0, 4, &base) && base == 0xFF60);
    m.exec->io_write(0xFF62, 0x60, 1);
    CHECK((m.exec->io_read(0xFF62, 1) & 0x60) == 0x60);
}

void test_refused() {
    std::printf("refused moves: RAM, mirror, another device, another BAR; GPU fixed\n");
    Machine m;
    uint32_t base = 0;
    m.mmio_w(systems::xbox::USB0_BASE + 0x10, 0x3F);
    for (uint32_t bad : {0x00100000u, 0x0C000000u, 0x0FFFF000u,      // RAM, mirror
                         systems::xbox::NV2A_BASE + 0x1000, 0xFF000000u,      // NV2A window, flash
                         systems::xbox::USB1_BASE, systems::xbox::APU_BASE}) {         // other BARs
        m.cfg_w(0, 2, 0, 0x10, bad);
        CHECK(m.cfg(0, 2, 0, 0x10) == bad);                          // config shows the write
        CHECK(m.hw->bars.decoded_at(0, 2, 0, 0, &base) && base == systems::xbox::USB0_BASE);
        CHECK(m.mmio_r(systems::xbox::USB0_BASE + 0x10) == 0x3Fu);
    }
    // I/O: onto the PIC, onto the SMBus.
    for (uint32_t bad : {0x0020u, 0xC000u}) {
        m.cfg_w(0, 9, 0, 0x20, bad);
        CHECK(m.hw->bars.decoded_at(0, 9, 0, 4, &base) && base == 0xFF60);
    }
    // The GPU's BARs stay fixed.
    m.cfg_w(1, 0, 0, 0x10, 0xE0000000u);
    CHECK(m.hw->bars.decoded_at(1, 0, 0, 0, &base) && base == systems::xbox::NV2A_BASE);
    m.cfg_w(1, 0, 0, 0x10, systems::xbox::NV2A_BASE);
}

void test_aci_io() {
    std::printf("ACI: I/O BAR0 (mixer) and BAR1 (bus master) mirror MMIO BAR2\n");
    Machine m;
    CHECK(m.cfg(0, 6, 0, 0x10) == (systems::xbox::ACI_NAM_IO | 1u));
    CHECK(m.cfg(0, 6, 0, 0x14) == (systems::xbox::ACI_NABM_IO | 1u));
    CHECK(m.cfg(0, 6, 0, 0x18) == systems::xbox::ACI_BASE);
    // Sizing (decode off, as Linux does): 256 and 128 ports.
    const uint16_t cmd = uint16_t(m.cfg(0, 6, 0, 4));
    m.cmd_w(0, 6, 0, 0);
    m.cfg_w(0, 6, 0, 0x10, 0xFFFFFFFFu);
    CHECK((m.cfg(0, 6, 0, 0x10) & 0xFFFFu) == 0xFF01u);
    m.cfg_w(0, 6, 0, 0x10, systems::xbox::ACI_NAM_IO);
    m.cfg_w(0, 6, 0, 0x14, 0xFFFFFFFFu);
    CHECK((m.cfg(0, 6, 0, 0x14) & 0xFFFFu) == 0xFF81u);
    m.cfg_w(0, 6, 0, 0x14, systems::xbox::ACI_NABM_IO);
    m.cmd_w(0, 6, 0, cmd);
    CHECK((cmd & 0x3) == 0x3);                  // I/O and memory decode on
    // Mixer: the codec's vendor ID (0x7C) reads the same through I/O and MMIO.
    CHECK(m.exec->io_read(systems::xbox::ACI_NAM_IO + 0x7C, 2) == 0x574Du &&
          (m.exec->ctx.mmio->read(systems::xbox::ACI_BASE + 0x7C, 2) & 0xFFFF) == 0x574Du);
    // Bus master: PCM out BDBAR (NABM 0x10) written through MMIO reads back through I/O.
    m.exec->ctx.mmio->write(systems::xbox::ACI_BASE + 0x110, 0x00123450u, 4);
    CHECK(m.exec->io_read(systems::xbox::ACI_NABM_IO + 0x10, 4) == 0x00123450u);
    // Global status (NABM 0x30) answers through I/O.
    CHECK(m.exec->io_read(systems::xbox::ACI_NABM_IO + 0x30, 4) == m.exec->ctx.mmio->read(systems::xbox::ACI_BASE + 0x130, 4));
    // BAR1 moved: the bus master block answers at the new ports only.
    m.cfg_w(0, 6, 0, 0x14, 0xD400);
    CHECK(m.exec->io_read(0xD410, 4) == 0x00123450u);
    CHECK(m.exec->io_read(systems::xbox::ACI_NABM_IO + 0x10, 4) == 0xFFFFFFFFu);
}

} // namespace

void test_ide_timing() {
    std::printf("IDE timing option: accurate by default, instant on request, accurate while online\n");
    CHECK(systems::xbox::XboxOptions{}.ide_timing == systems::xbox::IdeTiming::Accurate || std::getenv("XERMU_IDE_TIMING"));
    { Machine m; CHECK(m.hw->ide_timing == systems::xbox::IdeTiming::Accurate); CHECK(m.hw->ide.primary.bus.clock); }
    { Machine m(systems::xbox::IdeTiming::Instant); CHECK(m.hw->ide_timing == systems::xbox::IdeTiming::Instant); CHECK(!m.hw->ide.primary.bus.clock); }
    {
        systems::xbox::OnlineSession online;   // as a networked machine holds it
        online.begin();
        Machine m(systems::xbox::IdeTiming::Instant);
        CHECK(m.hw->ide_timing == systems::xbox::IdeTiming::Accurate);
        CHECK(m.hw->ide.primary.bus.clock);
    }
    systems::xbox::IdeTiming t{};
    CHECK(systems::xbox::ide_timing_from_name("instant", t) && t == systems::xbox::IdeTiming::Instant);
    CHECK(systems::xbox::ide_timing_from_name("accurate", t) && t == systems::xbox::IdeTiming::Accurate);
    CHECK(!systems::xbox::ide_timing_from_name("fast", t));
}

int main() {
    test_start_state();
    test_io_moves();
    test_mmio_moves();
    test_decode_enable();
    test_refused();
    test_aci_io();
    test_ide_timing();
    if (g_failures) { std::printf("%d failure(s)\n", g_failures); return 1; }
    std::printf("all passed\n");
    return 0;
}
