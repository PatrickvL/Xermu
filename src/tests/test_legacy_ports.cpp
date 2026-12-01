// test_legacy_ports.cpp — the smaller MCPX/LPC port models: the SMBus
// devices (acknowledge or NACK by address, the ADM1032 temperature sensor,
// IRQ 11 only with the interrupt enable bit, the empty second controller),
// the 8237 DMA controllers, the PCI configuration ports' byte accesses
// (0xCF9, 0xCFD-0xCFF) and the ACPI block's unmodelled registers.
#include "xbox/acpi.hpp"
#include "xbox/misc_io.hpp"
#include "xbox/pci.hpp"
#include "xbox/smbus.hpp"

#include <cstdio>

using namespace xbox;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

// One byte-read transaction: the status, the data in *out.
uint8_t smb_read(SmbusState& s, uint8_t addr7, uint8_t cmd, uint8_t* out, uint8_t control_extra = 0,
                 uint8_t proto = smbus::GE_RW_BYTE) {
    smbus_io_write(smbus::STATUS, 0xFF, 1, &s);
    smbus_io_write(smbus::ADDRESS, uint8_t(addr7 << 1 | 1), 1, &s);
    smbus_io_write(smbus::COMMAND, cmd, 1, &s);
    smbus_io_write(smbus::CONTROL, uint8_t(proto | smbus::GE_HOST_STC | control_extra), 1, &s);
    if (out) *out = uint8_t(smbus_io_read(smbus::DATA, 1, &s));
    return uint8_t(smbus_io_read(smbus::STATUS, 1, &s));
}
void smb_write(SmbusState& s, uint8_t addr7, uint8_t cmd, uint8_t v) {
    smbus_io_write(smbus::STATUS, 0xFF, 1, &s);
    smbus_io_write(smbus::ADDRESS, uint8_t(addr7 << 1), 1, &s);
    smbus_io_write(smbus::COMMAND, cmd, 1, &s);
    smbus_io_write(smbus::DATA, v, 1, &s);
    smbus_io_write(smbus::CONTROL, uint8_t(smbus::GE_RW_BYTE | smbus::GE_HOST_STC), 1, &s);
}

void test_smbus() {
    printf("SMBus: acknowledge by address, ADM1032, IRQ 11 enable, second controller\n");
    SmbusState s;
    uint8_t v = 0;
    // Present: SMC, EEPROM, temperature sensor, the board's encoder.
    for (uint8_t a : {smbus::DEV_SMC, smbus::DEV_EEPROM, smbus::DEV_TEMP_SENS, smbus::DEV_CONEXANT})
        CHECK(smb_read(s, a, 0, &v) == smbus::STAT_DONE);
    // Absent: the other encoders and any other address (the kernel test
    // suite's 0xFE and 0x02, as 8-bit addresses).
    for (uint8_t a : {smbus::DEV_FOCUS, smbus::DEV_XCALIBUR, uint8_t(0xFE >> 1), uint8_t(0x02 >> 1), uint8_t(0x20)})
        CHECK(smb_read(s, a, 0, &v) == smbus::STAT_PRERR);

    // ADM1032: board and CPU temperatures as the SMC reports them, the
    // manufacturer ID, limits through their write addresses.
    smb_read(s, smbus::DEV_TEMP_SENS, adm1032::LOCAL_TEMP, &v);
    CHECK(v == adm1032::BOARD_C);
    smb_read(s, smbus::DEV_TEMP_SENS, adm1032::REMOTE_TEMP, &v);
    CHECK(v == adm1032::CPU_C);
    uint8_t smc_cpu = 0;
    smb_read(s, smbus::DEV_SMC, smc::CPU_TEMP, &smc_cpu);
    CHECK(smc_cpu == v);
    smb_read(s, smbus::DEV_TEMP_SENS, adm1032::MFR_ID, &v);
    CHECK(v == 0x41);
    smb_read(s, smbus::DEV_TEMP_SENS, adm1032::LOCAL_HIGH_R, &v);
    CHECK(v == 85);
    smb_write(s, smbus::DEV_TEMP_SENS, adm1032::LOCAL_HIGH_W, 70);
    smb_read(s, smbus::DEV_TEMP_SENS, adm1032::LOCAL_HIGH_R, &v);
    CHECK(v == 70);
    smb_write(s, smbus::DEV_TEMP_SENS, adm1032::LOCAL_TEMP, 99);    // read-only
    smb_read(s, smbus::DEV_TEMP_SENS, adm1032::LOCAL_TEMP, &v);
    CHECK(v == adm1032::BOARD_C);

    // IRQ 11 (slave PIC input 3) only with GE_HCYC_EN.
    PicPair pic;
    s.pic = &pic;
    smb_read(s, smbus::DEV_SMC, smc::SMC_VERSION, &v);
    CHECK(!(pic.slave.irr & 0x08));
    smb_read(s, smbus::DEV_SMC, smc::SMC_VERSION, &v, smbus::GE_HCYC_EN);
    CHECK(pic.slave.irr & 0x08);
    s.pic = nullptr;

    // The second controller: nothing answers, the EEPROM included.
    SmbusState s2;
    s2.empty_bus = true;
    CHECK(smb_read(s2, smbus::DEV_EEPROM, 0, &v) == smbus::STAT_PRERR);
    CHECK(smb_read(s2, smbus::DEV_SMC, 1, &v) == smbus::STAT_PRERR);
}

void test_dma8237() {
    printf("8237 DMA: flip-flop, master clear, masks, status\n");
    DmaState d;
    dma1_write(0x0C, 0, 1, &d);                 // clear the flip-flop
    dma1_write(0x02, 0x34, 1, &d);              // channel 1 address, low then high
    dma1_write(0x02, 0x12, 1, &d);
    dma1_write(0x03, 0xFF, 1, &d);              // channel 1 count
    dma1_write(0x03, 0x01, 1, &d);
    CHECK(dma1_read(0x02, 1, &d) == 0x34 && dma1_read(0x02, 1, &d) == 0x12);
    CHECK(dma1_read(0x03, 1, &d) == 0xFF && dma1_read(0x03, 1, &d) == 0x01);
    CHECK(dma1_read(0x08, 1, &d) == 0);         // status: nothing ever transfers
    CHECK(d.dma1.mask == 0x0F);                 // masked at reset
    dma1_write(0x0A, 0x01, 1, &d);              // unmask channel 1
    CHECK(d.dma1.mask == 0x0D);
    dma1_write(0x0D, 0, 1, &d);                 // master clear
    CHECK(d.dma1.mask == 0x0F && !d.dma1.flipflop);
    // DMA2: register n at 0xC0 + 2n (Cromwell writes 0xD0, 0xD4, 0xD6).
    dma2_write(0xD6, 0x58, 1, &d);              // mode, channel 4
    CHECK(d.dma2.mode[0] == 0x58);
    dma2_write(0xD4, 0x00, 1, &d);              // single mask: unmask channel 4
    CHECK(d.dma2.mask == 0x0E);
    CHECK(dma2_read(0xC1, 1, &d) == 0xFF);      // odd ports: not decoded
    CHECK(dma1_read(0x0B, 1, &d) == 0xFF);      // write-only register
}

void test_pci_ports() {
    printf("PCI: CONFIG_ADDRESS dword only, 0xCF9, config data bytes 0xCFD-0xCFF\n");
    PciState p;
    p.init_xbox_devices();
    pci_io_write_cf8(0xCF8, 0x80000000u, 4, &p);           // 0:0.0, register 0
    CHECK(pci_io_read_cf8(0xCF8, 4, &p) == 0x80000000u);
    pci_io_write_cf8(0xCF9, 0x06, 1, &p);                   // reset control byte
    CHECK(p.config_address == 0x80000000u);                 // CONFIG_ADDRESS untouched
    CHECK(pci_io_read_cf8(0xCF9, 1, &p) == 0x06);
    CHECK(pci_io_read_cf8(0xCFB, 1, &p) == 0xFF);
    // Bytes of the vendor/device dword: 10DE:02A5.
    CHECK(pci_io_read_cfc(0xCFC, 1, &p) == 0xDE);
    CHECK(pci_io_read_cfc(0xCFD, 1, &p) == 0x10);
    CHECK(pci_io_read_cfc(0xCFE, 2, &p) == 0x02A5);
    CHECK(pci_io_read_cfc(0xCFF, 1, &p) == 0x02);
    pci_io_write_cf8(0xCF8, 0x80000003u, 4, &p);            // bits 1:0 read 0
    CHECK(pci_io_read_cf8(0xCF8, 4, &p) == 0x80000000u);
}

void test_acpi_other() {
    printf("ACPI block: unmodelled registers keep their values\n");
    AcpiState a;
    acpi_other_write(0x8049, 0x08, 1, &a);                  // the X-codes' writes
    acpi_other_write(0x8026, 0x01, 1, &a);
    acpi_other_write(0x8028, 0xBEEF, 2, &a);
    acpi_other_write(0x80B4, 0x12345678u, 4, &a);
    CHECK(acpi_other_read(0x8049, 1, &a) == 0x08);
    CHECK(acpi_other_read(0x8026, 1, &a) == 0x01);
    CHECK(acpi_other_read(0x8028, 2, &a) == 0xBEEF);
    CHECK(acpi_other_read(0x8029, 1, &a) == 0xBE);
    CHECK(acpi_other_read(0x80B4, 4, &a) == 0x12345678u);
    CHECK(open_bus_read(0x2E, 1, nullptr) == 0xFF);
}

} // namespace

int main() {
    test_smbus();
    test_dma8237();
    test_pci_ports();
    test_acpi_other();
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
