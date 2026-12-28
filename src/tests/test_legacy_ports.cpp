// test_legacy_ports.cpp — the smaller MCPX/LPC port models: the SMBus
// devices (acknowledge or NACK by address, the ADM1032 temperature sensor,
// IRQ 11 only with the interrupt enable bit, the empty second controller),
// the 8237 DMA controllers, the PCI configuration ports' byte accesses
// (0xCF9, 0xCFD-0xCFF), the PCI device layout and BAR sizing, the ACPI
// block's unmodelled registers and the SMC's EXTSMI path to the SCI.
#include "systems/microsoft/xbox/chips.hpp"
#include "chip/io/i8259.hpp"
#include "chip/storage/ata/ata_controller.hpp"
#include "systems/microsoft/xbox/misc_io.hpp"
#include "systems/microsoft/xbox/pci.hpp"
#include "systems/microsoft/xbox/smbus.hpp"

#include <cstdio>
#include <memory>

using namespace systems::xbox;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

// One byte-read transaction: the status, the data in *out.
uint8_t smb_read(SmbusState& s, uint8_t addr7, uint8_t cmd, uint8_t* out, uint8_t control_extra = 0,
                 uint8_t proto = chip::mcpx_smbus::GE_RW_BYTE) {
    SmbusState::io_write(chip::mcpx_smbus::STATUS, 0xFF, 1, &s);
    SmbusState::io_write(chip::mcpx_smbus::ADDRESS, uint8_t(addr7 << 1 | 1), 1, &s);
    SmbusState::io_write(chip::mcpx_smbus::COMMAND, cmd, 1, &s);
    SmbusState::io_write(chip::mcpx_smbus::CONTROL, uint8_t(proto | chip::mcpx_smbus::GE_HOST_STC | control_extra), 1, &s);
    if (out) *out = uint8_t(SmbusState::io_read(chip::mcpx_smbus::DATA, 1, &s));
    return uint8_t(SmbusState::io_read(chip::mcpx_smbus::STATUS, 1, &s));
}
void smb_write(SmbusState& s, uint8_t addr7, uint8_t cmd, uint8_t v) {
    SmbusState::io_write(chip::mcpx_smbus::STATUS, 0xFF, 1, &s);
    SmbusState::io_write(chip::mcpx_smbus::ADDRESS, uint8_t(addr7 << 1), 1, &s);
    SmbusState::io_write(chip::mcpx_smbus::COMMAND, cmd, 1, &s);
    SmbusState::io_write(chip::mcpx_smbus::DATA, v, 1, &s);
    SmbusState::io_write(chip::mcpx_smbus::CONTROL, uint8_t(chip::mcpx_smbus::GE_RW_BYTE | chip::mcpx_smbus::GE_HOST_STC), 1, &s);
}

void test_smbus() {
    printf("SMBus: acknowledge by address, ADM1032, IRQ 11 enable, second controller\n");
    SmbusState s;
    uint8_t v = 0;
    // Present: SMC, EEPROM, temperature sensor, the board's encoder.
    for (uint8_t a : {SmbusState::DEV_SMC, SmbusState::DEV_EEPROM, SmbusState::DEV_TEMP_SENS, SmbusState::DEV_CONEXANT})
        CHECK(smb_read(s, a, 0, &v) == chip::mcpx_smbus::STAT_DONE);
    // Absent: the other encoders and any other address (the kernel test
    // suite's 0xFE and 0x02, as 8-bit addresses).
    for (uint8_t a : {SmbusState::DEV_FOCUS, SmbusState::DEV_XCALIBUR, uint8_t(0xFE >> 1), uint8_t(0x02 >> 1), uint8_t(0x20)})
        CHECK(smb_read(s, a, 0, &v) == chip::mcpx_smbus::STAT_PRERR);

    // ADM1032: board and CPU temperatures as the SMC reports them, the
    // manufacturer ID, limits through their write addresses.
    smb_read(s, SmbusState::DEV_TEMP_SENS, chip::adm1032::LOCAL_TEMP, &v);
    CHECK(v == chip::adm1032::BOARD_C);
    smb_read(s, SmbusState::DEV_TEMP_SENS, chip::adm1032::REMOTE_TEMP, &v);
    CHECK(v == chip::adm1032::CPU_C);
    uint8_t smc_cpu = 0;
    smb_read(s, SmbusState::DEV_SMC, chip::pic16lc_smc::CPU_TEMP, &smc_cpu);
    CHECK(smc_cpu == v);
    smb_read(s, SmbusState::DEV_TEMP_SENS, chip::adm1032::MFR_ID, &v);
    CHECK(v == 0x41);
    smb_read(s, SmbusState::DEV_TEMP_SENS, chip::adm1032::LOCAL_HIGH_R, &v);
    CHECK(v == 85);
    smb_write(s, SmbusState::DEV_TEMP_SENS, chip::adm1032::LOCAL_HIGH_W, 70);
    smb_read(s, SmbusState::DEV_TEMP_SENS, chip::adm1032::LOCAL_HIGH_R, &v);
    CHECK(v == 70);
    smb_write(s, SmbusState::DEV_TEMP_SENS, chip::adm1032::LOCAL_TEMP, 99);    // read-only
    smb_read(s, SmbusState::DEV_TEMP_SENS, chip::adm1032::LOCAL_TEMP, &v);
    CHECK(v == chip::adm1032::BOARD_C);

    // IRQ 11 (slave PIC input 3) only with GE_HCYC_EN.
    PicPair pic;
    s.irq = pic.irq_line(11);
    smb_read(s, SmbusState::DEV_SMC, chip::pic16lc_smc::SMC_VERSION, &v);
    CHECK(!(pic.slave.irr & 0x08));
    smb_read(s, SmbusState::DEV_SMC, chip::pic16lc_smc::SMC_VERSION, &v, chip::mcpx_smbus::GE_HCYC_EN);
    CHECK(pic.slave.irr & 0x08);
    s.irq = {};

    // A cycle runs only on a CONTROL write with the start bit (i2c-amd756:
    // cycle type first, then type | start); the PIC version string ("P05")
    // advances once per cycle, its index reset by a write.
    {
        SmbusState s3;
        smb_write(s3, SmbusState::DEV_SMC, chip::pic16lc_smc::SMC_VERSION, 0);
        SmbusState::io_write(chip::mcpx_smbus::STATUS, 0xFF, 1, &s3);
        SmbusState::io_write(chip::mcpx_smbus::ADDRESS, uint8_t(SmbusState::DEV_SMC << 1 | 1), 1, &s3);
        SmbusState::io_write(chip::mcpx_smbus::COMMAND, chip::pic16lc_smc::SMC_VERSION, 1, &s3);
        SmbusState::io_write(chip::mcpx_smbus::CONTROL, chip::mcpx_smbus::GE_RW_BYTE, 2, &s3);             // type only
        CHECK(SmbusState::io_read(chip::mcpx_smbus::STATUS, 1, &s3) == 0);                     // no cycle
        CHECK(SmbusState::io_read(chip::mcpx_smbus::CONTROL, 1, &s3) == chip::mcpx_smbus::GE_RW_BYTE);
        SmbusState::io_write(chip::mcpx_smbus::CONTROL, SmbusState::io_read(chip::mcpx_smbus::CONTROL, 2, &s3) | chip::mcpx_smbus::GE_HOST_STC, 2, &s3);
        CHECK(SmbusState::io_read(chip::mcpx_smbus::STATUS, 1, &s3) == chip::mcpx_smbus::STAT_DONE);
        CHECK(SmbusState::io_read(chip::mcpx_smbus::DATA, 1, &s3) == 'P');
        CHECK(SmbusState::io_read(chip::mcpx_smbus::CONTROL, 1, &s3) == chip::mcpx_smbus::GE_RW_BYTE);   // start bit not kept
        uint8_t c = 0;
        smb_read(s3, SmbusState::DEV_SMC, chip::pic16lc_smc::SMC_VERSION, &c);
        CHECK(c == '0');
        smb_read(s3, SmbusState::DEV_SMC, chip::pic16lc_smc::SMC_VERSION, &c);
        CHECK(c == '5');
        smb_read(s3, SmbusState::DEV_SMC, chip::pic16lc_smc::SMC_VERSION, &c);
        CHECK(c == 'P');
    }

    // The second controller: nothing answers, the EEPROM included.
    SmbusState s2;
    s2.empty_bus = true;
    CHECK(smb_read(s2, SmbusState::DEV_EEPROM, 0, &v) == chip::mcpx_smbus::STAT_PRERR);
    CHECK(smb_read(s2, SmbusState::DEV_SMC, 1, &v) == chip::mcpx_smbus::STAT_PRERR);
}

void test_extsmi_sci() {
    printf("SMC event -> EXTSMI -> GPE0_STS bit 1 -> SCI (IRQ 12, level) -> acknowledge\n");
    auto s = std::make_unique<SmbusState>();
    auto a = std::make_unique<AcpiState>();
    PicPair pic;
    a->sci = pic.irq_line(12);
    s->smc.extsmi = [](void* u) { static_cast<AcpiState*>(u)->extsmi(); };
    s->smc.extsmi_user = a.get();
    auto line12 = [&] { return (pic.slave.level & 0x10) != 0; };
    uint8_t v = 0xFF;

    // Before the guest enables SMC interrupts: no report.
    CHECK(AcpiState::gpe0_read(0x8022, 2, a.get()) == AcpiState::GPE0_EXTSMI);   // enabled at power-on
    s->smc.event(chip::pic16lc_smc::REASON_TRAY_EJECT);
    CHECK(AcpiState::gpe0_read(0x8020, 2, a.get()) == 0 && !line12());
    smb_read(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::INTERRUPT_REASON, &v);
    CHECK(v == 0);

    // Enabled (nboxkrnl: SMC command 0x1A, 1): the eject button.
    smb_write(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::INTERRUPT_ENABLE, 1);
    s->smc.event(chip::pic16lc_smc::REASON_TRAY_EJECT);
    CHECK(AcpiState::gpe0_read(0x8020, 2, a.get()) == AcpiState::GPE0_EXTSMI);
    CHECK(line12() && (pic.slave.irr & 0x10));
    // The reason reads once.
    smb_read(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::INTERRUPT_REASON, &v);
    CHECK(v == chip::pic16lc_smc::REASON_TRAY_EJECT);
    smb_read(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::INTERRUPT_REASON, &v);
    CHECK(v == 0);
    // The line stays up until GPE0_STS bit 1 is written back (byte write,
    // as nboxkrnl's HalpSciIsr and Xbox Linux's handler do).
    CHECK(line12());
    AcpiState::gpe0_write(0x8020, 0x01, 1, a.get());          // another bit: no effect
    CHECK(line12());
    AcpiState::gpe0_write(0x8020, AcpiState::GPE0_EXTSMI, 1, a.get());
    CHECK(!line12() && AcpiState::gpe0_read(0x8020, 2, a.get()) == 0);

    // GPE0_EN gates the line, the status still latches; enabling it later
    // raises the SCI for the pending status (Xbox Linux writes 0x8022 = 2).
    AcpiState::gpe0_write(0x8022, 0, 2, a.get());
    s->smc.event(chip::pic16lc_smc::REASON_SHUTDOWN | chip::pic16lc_smc::REASON_TRAY_OPENED);
    CHECK(AcpiState::gpe0_read(0x8020, 2, a.get()) == AcpiState::GPE0_EXTSMI && !line12());
    AcpiState::gpe0_write(0x8022, AcpiState::GPE0_EXTSMI, 2, a.get());
    CHECK(line12());
    smb_read(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::INTERRUPT_REASON, &v);
    CHECK(v == (chip::pic16lc_smc::REASON_SHUTDOWN | chip::pic16lc_smc::REASON_TRAY_OPENED));
    AcpiState::gpe0_write(0x8020, 0xFFFF, 2, a.get());
    CHECK(!line12());

    // SMC command 0x1A, 0: events are no longer reported.
    smb_write(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::INTERRUPT_ENABLE, 0);
    s->smc.event(chip::pic16lc_smc::REASON_TRAY_EJECT);
    CHECK(AcpiState::gpe0_read(0x8020, 2, a.get()) == 0 && !line12());
}

void test_smc_tray() {
    printf("SMC DVD tray: state, eject button, TRAY_EJECT open / load, the drive's view; power, AV pack\n");
    auto s = std::make_unique<SmbusState>();
    auto ide = std::make_unique<AtaController>();
    s->smc.disc_present = [](void* u) { return static_cast<AtaController*>(u)->dvd.disc_inserted(); };
    s->smc.tray_moved   = [](void* u, bool open) { static_cast<AtaController*>(u)->dvd.set_tray(open); };
    s->smc.tray_user    = ide.get();
    AtaDevice& dvd = ide->dvd;
    uint8_t v = 0xFF;
    auto reason = [&] { uint8_t r = 0xFF; smb_read(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::INTERRUPT_REASON, &r); return r; };

    smb_read(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::TRAY_STATE, &v);
    CHECK(v == chip::pic16lc_smc::TRAY_NO_MEDIA);
    CHECK(!dvd.atapi_need_media() && dvd.sense_key == chip::ata::scsi::X_SENSE_NOT_READY &&
          dvd.sense_asc == chip::ata::scsi::ASC_MEDIUM_NOT_PRESENT && dvd.sense_ascq == 0x01);   // tray closed
    static uint8_t disc[2048 * 64] = {};
    dvd.attach_disc(disc, sizeof disc);
    smb_read(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::TRAY_STATE, &v);
    CHECK(v == chip::pic16lc_smc::TRAY_MEDIA);
    CHECK(dvd.atapi_need_media());

    smb_write(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::INTERRUPT_ENABLE, 1);
    // The eject button only reports; the tray stays closed.
    s->smc.press_eject();
    CHECK(reason() == chip::pic16lc_smc::REASON_TRAY_EJECT);
    smb_read(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::TRAY_STATE, &v);
    CHECK(v == chip::pic16lc_smc::TRAY_MEDIA);
    // The kernel's answer: TRAY_EJECT 0 opens it.
    smb_write(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::TRAY_EJECT, chip::pic16lc_smc::EJECT_OPEN);
    smb_read(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::TRAY_STATE, &v);
    CHECK(v == chip::pic16lc_smc::TRAY_OPEN);
    CHECK(reason() == chip::pic16lc_smc::REASON_TRAY_OPENED);
    CHECK(!dvd.media_present());
    CHECK(!dvd.atapi_need_media() && dvd.sense_key == chip::ata::scsi::X_SENSE_NOT_READY && dvd.sense_ascq == 0x02);
    smb_write(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::TRAY_EJECT, chip::pic16lc_smc::EJECT_OPEN);   // already open: no event
    CHECK(reason() == 0);
    // TRAY_EJECT 1 closes it: the disc is detected, the drive reports the
    // change once.
    smb_write(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::TRAY_EJECT, chip::pic16lc_smc::EJECT_LOAD);
    smb_read(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::TRAY_STATE, &v);
    CHECK(v == chip::pic16lc_smc::TRAY_MEDIA);
    CHECK(reason() == chip::pic16lc_smc::REASON_TRAY_DETECTED);
    CHECK(!dvd.atapi_need_media() && dvd.sense_key == chip::ata::scsi::X_SENSE_UNIT_ATTENTION &&
          dvd.sense_asc == chip::ata::scsi::ASC_MEDIUM_CHANGED);
    CHECK(dvd.atapi_need_media());

    s->smc.press_power();
    CHECK(reason() == chip::pic16lc_smc::REASON_SHUTDOWN);
    smb_read(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::AV_PACK, &v);
    CHECK(v == chip::pic16lc_smc::AVPACK_HDTV);
    s->smc.set_av_pack(chip::pic16lc_smc::AVPACK_NONE);
    CHECK(reason() == chip::pic16lc_smc::REASON_NO_AV_PACK);
    smb_read(*s, SmbusState::DEV_SMC, chip::pic16lc_smc::AV_PACK, &v);
    CHECK(v == chip::pic16lc_smc::AVPACK_NONE);
    s->smc.set_av_pack(chip::pic16lc_smc::AVPACK_COMPOSITE);
    CHECK(reason() == chip::pic16lc_smc::REASON_NEW_AV_PACK);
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

static uint32_t cfg_rd(PciState& p, int bus, int dev, int fn, int reg) {
    pci_io_write_cf8(0xCF8, 0x80000000u | (bus << 16) | (dev << 11) | (fn << 8) | reg, 4, &p);
    return pci_io_read_cfc(0xCFC, 4, &p);
}
static void cfg_wr(PciState& p, int bus, int dev, int fn, int reg, uint32_t v) {
    pci_io_write_cf8(0xCF8, 0x80000000u | (bus << 16) | (dev << 11) | (fn << 8) | reg, 4, &p);
    pci_io_write_cfc(0xCFC, v, 4, &p);
}

void test_pci_layout() {
    printf("PCI: Xbox device layout, read-only IDs, BAR sizing\n");
    auto p = std::make_unique<PciState>();
    p->init_xbox_devices();
    // The kernel test suite's HalReadWritePCISpace table.
    struct { int bus, dev, fn; uint32_t id, cls; } devs[] = {
        {0, 0, 0, 0x02A510DE, 0x0600}, {0, 0, 3, 0x02A610DE, 0x0500}, {0, 1, 0, 0x01B210DE, 0x0601},
        {0, 1, 1, 0x01B410DE, 0x0C05}, {0, 2, 0, 0x01C210DE, 0x0C03}, {0, 3, 0, 0x01C210DE, 0x0C03},
        {0, 4, 0, 0x01C310DE, 0x0200}, {0, 5, 0, 0x01B010DE, 0x0401}, {0, 6, 0, 0x01B110DE, 0x0401},
        {0, 6, 1, 0x01C110DE, 0x0703}, {0, 8, 0, 0x01B810DE, 0x0604}, {0, 9, 0, 0x01BC10DE, 0x0101},
        {0, 30, 0, 0x01B710DE, 0x0604}, {1, 0, 0, 0x02A010DE, 0x0300},
    };
    for (auto& d : devs) {
        CHECK(cfg_rd(*p, d.bus, d.dev, d.fn, 0) == d.id);
        CHECK(cfg_rd(*p, d.bus, d.dev, d.fn, 8) >> 16 == d.cls);
    }
    for (int dev : {7, 10, 31}) CHECK(cfg_rd(*p, 0, dev, 0, 0) == 0xFFFFFFFFu);
    CHECK(cfg_rd(*p, 1, 1, 0, 0) == 0xFFFFFFFFu);
    // Header types (retail 1.6 dump): multi-function devices 0, 1 and 6, so a
    // scan that stops at single-function devices finds 0:0.3, 0:1.1, 0:6.1.
    for (int dev : {0, 1, 6}) CHECK((cfg_rd(*p, 0, dev, 0, 0x0C) >> 16 & 0xFF) == 0x80);
    for (int dev : {2, 3, 4, 5, 9}) CHECK((cfg_rd(*p, 0, dev, 0, 0x0C) >> 16 & 0xFF) == 0x00);
    CHECK((cfg_rd(*p, 0, 8, 0, 0x0C) >> 16 & 0xFF) == 0x01);  // PCI bridge
    CHECK((cfg_rd(*p, 0, 8, 0, 0x18) & 0xFFFFFF) == 0);       // its bus numbers: unassigned
    CHECK(cfg_rd(*p, 0, 6, 1, 0x10) == 1 && cfg_rd(*p, 0, 6, 1, 0x14) == 1);   // modem: I/O BARs at 0
    cfg_wr(*p, 0, 6, 1, 0x10, 0xFFFFFFFFu);
    CHECK(cfg_rd(*p, 0, 6, 1, 0x10) == 1);
    CHECK((cfg_rd(*p, 0, 6, 1, 0x3C) >> 8 & 0xFF) == 2);      // INTB#
    CHECK((cfg_rd(*p, 0, 1, 0, 8) & 0xFF) == 0xD4);          // LPC: MCPX of boards 1.1-1.4
    CHECK((cfg_rd(*p, 0, 30, 0, 0x0C) >> 16 & 0xFF) == 0x01); // AGP: bridge header
    // Interrupt lines (MCPX routing / AGP PIRQ; the legacy-mode IDE function has none).
    struct { int bus, dev; uint8_t irq; } irqs[] = {{0, 2, 1}, {0, 3, 9}, {0, 4, 4}, {0, 5, 5},
                                                    {0, 6, 6}, {0, 9, 0}, {1, 0, 3}};
    for (auto& q : irqs) CHECK((cfg_rd(*p, q.bus, q.dev, 0, 0x3C) & 0xFF) == q.irq);
    // IDs are read-only.
    cfg_wr(*p, 0, 4, 0, 0, 0x12345678u);
    CHECK(cfg_rd(*p, 0, 4, 0, 0) == 0x01C310DEu);
    // BAR sizing: all ones reads the size mask with the type bits, then the
    // address is restored.
    struct { int bus, dev, fn, reg; uint32_t addr, mask; } bars[] = {
        {0, 1, 0, 0x84, 0x00008001u, 0x0000FF01u},   // ACPI, 256 ports (base register 0x84)
        {0, 1, 1, 0x14, 0x0000C001u, 0x0000FFF1u},   // SMBus, 16 ports
        {0, 2, 0, 0x10, 0xFED00000u, 0xFFFFF000u},   // USB0, 4 KB
        {0, 4, 0, 0x10, 0xFEF00000u, 0xFFFFFC00u},   // NIC MMIO, 1 KB
        {0, 4, 0, 0x14, 0x0000E001u, 0x0000FFF9u},   // NIC I/O, 8 ports
        {0, 5, 0, 0x10, 0xFE800000u, 0xFFF80000u},   // APU, 512 KB
        {0, 6, 0, 0x18, 0xFEC00000u, 0xFFFFF000u},   // ACI, 4 KB
        {0, 9, 0, 0x20, 0x0000FF61u, 0x0000FFF1u},   // IDE bus master, 16 ports
        {1, 0, 0, 0x10, 0xFD000000u, 0xFF000000u},   // NV2A registers, 16 MB
        {1, 0, 0, 0x14, 0xF0000008u, 0xF8000008u},   // NV2A aperture, 128 MB prefetchable
    };
    for (auto& b : bars) {
        CHECK(cfg_rd(*p, b.bus, b.dev, b.fn, b.reg) == b.addr);
        cfg_wr(*p, b.bus, b.dev, b.fn, b.reg, 0xFFFFFFFFu);
        CHECK(cfg_rd(*p, b.bus, b.dev, b.fn, b.reg) == b.mask);
        cfg_wr(*p, b.bus, b.dev, b.fn, b.reg, b.addr);
        CHECK(cfg_rd(*p, b.bus, b.dev, b.fn, b.reg) == b.addr);
    }
    // Unimplemented BARs and the expansion ROM stay 0.
    cfg_wr(*p, 0, 2, 0, 0x14, 0xFFFFFFFFu);
    CHECK(cfg_rd(*p, 0, 2, 0, 0x14) == 0);
    cfg_wr(*p, 0, 2, 0, 0x30, 0xFFFFFFFFu);
    CHECK(cfg_rd(*p, 0, 2, 0, 0x30) == 0);
    // Byte writes into a BAR (the X-codes' style) keep the type bits.
    pci_io_write_cf8(0xCF8, 0x80000000u | (1 << 8) | (1 << 11) | 0x18, 4, p.get());
    pci_io_write_cfc(0xCFC, 0x00, 1, p.get());
    CHECK(cfg_rd(*p, 0, 1, 1, 0x18) == 0xC201u);
    // The AGP bridge's windows as the retail 1.6 reads them.
    CHECK(cfg_rd(*p, 0, 30, 0, 0x20) == 0xFE70FD00u);
    CHECK(cfg_rd(*p, 0, 30, 0, 0x24) == 0xF3F0F000u);
    CHECK((cfg_rd(*p, 0, 30, 0, 0x18) & 0xFFFFFF) == 0x010100);
    CHECK(cfg_rd(*p, 0, 30, 0, 0x58) == 0xFFFFFFFFu && cfg_rd(*p, 0, 30, 0, 0xFC) == 0xFFFFFFFFu);
    CHECK(cfg_rd(*p, 0, 0, 0, 0x84) == 0x03FFFFFFu);          // host bridge: last RAM address
    // IDE timing and NV2A AGP command as the boot leaves them (both dumps).
    CHECK(cfg_rd(*p, 0, 9, 0, 0x50) == 0x2 && cfg_rd(*p, 0, 9, 0, 0x58) == 0x20202020u &&
          cfg_rd(*p, 0, 9, 0, 0x5C) == 0xFFFF00FFu && cfg_rd(*p, 0, 9, 0, 0x60) == 0xC0C0C0C0u);
    CHECK(cfg_rd(*p, 1, 0, 0, 0x4C) == 0x114u);
    // At 128 MB (a Chihiro's dump): RAM top and the aperture window follow.
    auto q = std::make_unique<PciState>();
    q->init_xbox_devices(128u << 20);
    CHECK(cfg_rd(*q, 0, 0, 0, 0x84) == 0x07FFFFFFu && cfg_rd(*q, 0, 30, 0, 0x24) == 0xF7F0F000u);
    CHECK(cfg_rd(*p, 0, 1, 0, 0x10) == 0);                  // LPC BAR0: none
    CHECK(cfg_rd(*p, 0, 5, 0, 0x44) == 0x06020001u && cfg_rd(*p, 0, 5, 0, 0xFC) == 0x06020001u);   // APU PM cap
    CHECK(cfg_rd(*p, 1, 0, 0, 0x04) == 0x02B00007u);        // GPU command and status
    cfg_wr(*p, 1, 0, 0, 0x04, 0xFFFF0007u);                  // status is not written
    CHECK(cfg_rd(*p, 1, 0, 0, 0x04) == 0x02B00007u);
    // Device-specific registers keep what is written (LPC 0x80: ROM hide).
    cfg_wr(*p, 0, 1, 0, 0x80, 0x2);
    CHECK(cfg_rd(*p, 0, 1, 0, 0x80) == 0x2);
}

void test_acpi_other() {
    printf("ACPI block: unmodelled registers keep their values\n");
    AcpiState a;
    AcpiState::other_write(0x8049, 0x08, 1, &a);                  // the X-codes' writes
    AcpiState::other_write(0x8026, 0x01, 1, &a);
    AcpiState::other_write(0x8028, 0xBEEF, 2, &a);
    AcpiState::other_write(0x80B4, 0x12345678u, 4, &a);
    CHECK(AcpiState::other_read(0x8049, 1, &a) == 0x08);
    CHECK(AcpiState::other_read(0x8026, 1, &a) == 0x01);
    CHECK(AcpiState::other_read(0x8028, 2, &a) == 0xBEEF);
    CHECK(AcpiState::other_read(0x8029, 1, &a) == 0xBE);
    CHECK(AcpiState::other_read(0x80B4, 4, &a) == 0x12345678u);
    CHECK(open_bus_read(0x2E, 1, nullptr) == 0xFF);
}

} // namespace

int main() {
    test_smbus();
    test_extsmi_sci();
    test_smc_tray();
    test_dma8237();
    test_pci_ports();
    test_pci_layout();
    test_acpi_other();
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
