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
//   - the GPU's BARs stay fixed.
#include "xbox/setup.hpp"

#include <cstdio>
#include <memory>

namespace {

int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

struct Machine {
    std::unique_ptr<Executor> exec = std::make_unique<Executor>();
    std::unique_ptr<xbox::XboxHardware> hw;
    Machine() {
        xbox::XboxOptions opts;
        opts.device_threads = false;
        hw.reset(xbox::xbox_setup(*exec, opts));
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
    CHECK((m.cfg(0, 1, 0, 4) & 0x7) == 0x1);     // LPC (ACPI): I/O
    CHECK((m.cfg(1, 0, 0, 4) & 0x7) == 0x6);     // GPU
    uint32_t base = 0;
    CHECK(m.hw->bars.decoded_at(0, 9, 0, 4, &base) && base == 0xFF60);
    CHECK(m.hw->bars.decoded_at(0, 2, 0, 0, &base) && base == xbox::USB0_BASE);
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

    // The ACPI block to 0x9000: GPE0_EN (0x22) and the PM timer move.
    const uint32_t en = m.exec->io_read(0x8022, 2);
    m.cfg_w(0, 1, 0, 0x10, 0x9000);
    CHECK(m.exec->io_read(0x9022, 2) == en);
    CHECK(m.exec->io_read(0x8022, 2) == 0xFFFFFFFFu);
    for (int i = 0; i < 1000; ++i) xbox::hw_tick_callback(m.hw.get());
    CHECK(m.exec->io_read(0x9008, 4) != 0);
}

void test_mmio_moves() {
    std::printf("MMIO BARs: USB0, APU\n");
    Machine m;
    // OHCI HcInterruptEnable (0x10) holds what is written.
    m.mmio_w(xbox::USB0_BASE + 0x10, 0x3F);
    m.cfg_w(0, 2, 0, 0x10, 0xFE000000u);
    CHECK(m.cfg(0, 2, 0, 0x10) == 0xFE000000u);
    CHECK(m.mmio_r(0xFE000010u) == 0x3Fu);
    CHECK(m.mmio_r(xbox::USB0_BASE + 0x10) == 0xFFFFFFFFu);
    m.mmio_w(0xFE000014u, 0x0A);                 // HcInterruptDisable
    CHECK(m.mmio_r(0xFE000010u) == 0x35u);
    m.cfg_w(0, 2, 0, 0x10, xbox::USB0_BASE);
    CHECK(m.mmio_r(xbox::USB0_BASE + 0x10) == 0x35u);
    // The APU (512 KB BAR) to 0xE0000000.
    uint32_t base = 0;
    m.cfg_w(0, 5, 0, 0x10, 0xE0000000u);
    CHECK(m.hw->bars.decoded_at(0, 5, 0, 0, &base) && base == 0xE0000000u);
}

void test_decode_enable() {
    std::printf("command register: decode off / on, Linux-style sizing\n");
    Machine m;
    m.mmio_w(xbox::USB0_BASE + 0x10, 0x3F);
    m.cmd_w(0, 2, 0, 0x0004);                    // memory decoding off
    CHECK(!m.hw->bars.decoded_at(0, 2, 0, 0, nullptr));
    CHECK(m.mmio_r(xbox::USB0_BASE + 0x10) == 0xFFFFFFFFu);
    m.cmd_w(0, 2, 0, 0x0006);
    CHECK(m.mmio_r(xbox::USB0_BASE + 0x10) == 0x3Fu);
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
    m.mmio_w(xbox::USB0_BASE + 0x10, 0x3F);
    for (uint32_t bad : {0x00100000u, 0x0C000000u, 0x0FFFF000u,      // RAM, mirror
                         xbox::NV2A_BASE + 0x1000, 0xFF000000u,      // NV2A window, flash
                         xbox::USB1_BASE, xbox::APU_BASE}) {         // other BARs
        m.cfg_w(0, 2, 0, 0x10, bad);
        CHECK(m.cfg(0, 2, 0, 0x10) == bad);                          // config shows the write
        CHECK(m.hw->bars.decoded_at(0, 2, 0, 0, &base) && base == xbox::USB0_BASE);
        CHECK(m.mmio_r(xbox::USB0_BASE + 0x10) == 0x3Fu);
    }
    // I/O: onto the PIC, onto the SMBus.
    for (uint32_t bad : {0x0020u, 0xC000u}) {
        m.cfg_w(0, 9, 0, 0x20, bad);
        CHECK(m.hw->bars.decoded_at(0, 9, 0, 4, &base) && base == 0xFF60);
    }
    // The GPU's BARs stay fixed.
    m.cfg_w(1, 0, 0, 0x10, 0xE0000000u);
    CHECK(m.hw->bars.decoded_at(1, 0, 0, 0, &base) && base == xbox::NV2A_BASE);
    m.cfg_w(1, 0, 0, 0x10, xbox::NV2A_BASE);
}

} // namespace

int main() {
    test_start_state();
    test_io_moves();
    test_mmio_moves();
    test_decode_enable();
    test_refused();
    if (g_failures) { std::printf("%d failure(s)\n", g_failures); return 1; }
    std::printf("all passed\n");
    return 0;
}
