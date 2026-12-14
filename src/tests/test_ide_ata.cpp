// test_ide_ata.cpp — the hard disk on the primary IDE channel (src/chip/storage/ata/ata_controller.hpp),
// driven through its registers the way a driver does: PIO READ/WRITE SECTORS
// and READ/WRITE MULTIPLE with several sectors (DRQ, status, INTRQ, sector
// count and LBA per block), bus-master READ/WRITE DMA, and the device control
// port (nIEN, SRST).
#include "chip/storage/ata/ata_controller.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace chip;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

constexpr uint16_t DATA = 0x1F0, ERR = 0x1F1, FEAT = 0x1F1, COUNT = 0x1F2, LBA0 = 0x1F3, LBA1 = 0x1F4,
                   LBA2 = 0x1F5, DEV = 0x1F6, STATUS = 0x1F7, CMD = 0x1F7, CTL = 0x3F6;
constexpr uint16_t BM_CMD = 0xFF60, BM_STATUS = 0xFF62, BM_PRDT = 0xFF64;

struct Rig {
    AtaController ide;
    std::vector<uint8_t> disk = std::vector<uint8_t>(64 * 512);
    std::vector<uint8_t> ram = std::vector<uint8_t>(1 << 20);
    bool irq = false;
    int  irq_edges = 0;

    Rig() {
        for (size_t i = 0; i < disk.size(); ++i) disk[i] = (uint8_t)(i / 512 * 7 + i);
        ide.hdd.image_data = disk.data();
        ide.hdd.image_size = disk.size();
        ide.set_ram({ram.data(), (uint32_t)ram.size()});
        ide.set_tick_rate(716'000);
        ide.set_irq({[](void* u, unsigned, bool level) {
            auto* r = static_cast<Rig*>(u);
            if (level && !r->irq) ++r->irq_edges;
            r->irq = level;
        }, this, 14}, {});
    }
    uint8_t  in8(uint16_t p)  { return (uint8_t)ide_io_read(p, 1, &ide); }
    uint16_t in16(uint16_t p) { return (uint16_t)ide_io_read(p, 2, &ide); }
    uint32_t in32(uint16_t p) { return ide_io_read(p, 4, &ide); }
    void out8(uint16_t p, uint8_t v)   { ide_io_write(p, v, 1, &ide); }
    void out16(uint16_t p, uint16_t v) { ide_io_write(p, v, 2, &ide); }
    uint8_t bm_in8(uint16_t p) { return (uint8_t)ide_bm_read(p, 1, &ide); }
    void bm_out8(uint16_t p, uint8_t v) { ide_bm_write(p, v, 1, &ide); }
    void bm_out32(uint16_t p, uint32_t v) { ide_bm_write(p, v, 4, &ide); }

    void task(uint32_t lba, uint8_t count) {
        out8(DEV, (uint8_t)(0xE0 | ((lba >> 24) & 0x0F)));
        out8(COUNT, count);
        out8(LBA0, (uint8_t)lba);
        out8(LBA1, (uint8_t)(lba >> 8));
        out8(LBA2, (uint8_t)(lba >> 16));
    }
    uint32_t lba() { return in8(LBA0) | in8(LBA1) << 8 | in8(LBA2) << 16 | (in8(DEV) & 0x0F) << 24; }
    // Read one sector's words from the data port into `dst`.
    void read_sector(uint8_t* dst) {
        for (int i = 0; i < 256; ++i) { uint16_t w = in16(DATA); memcpy(dst + 2 * i, &w, 2); }
    }
    void write_sector(const uint8_t* src) {
        for (int i = 0; i < 256; ++i) { uint16_t w; memcpy(&w, src + 2 * i, 2); out16(DATA, w); }
    }
    void put_prd(uint32_t at, uint32_t addr, uint32_t bytes, bool eot) {
        uint32_t ctl = (bytes & 0xFFFF) | (eot ? chip::ata::bm::PRD_EOT : 0);
        memcpy(&ram[at], &addr, 4);
        memcpy(&ram[at + 4], &ctl, 4);
    }
};

void test_read_sectors() {
    printf("READ SECTORS, 3 sectors\n");
    Rig r;
    r.task(5, 3);
    r.out8(CMD, chip::ata::cmd::READ_SECTORS);
    std::vector<uint8_t> got(3 * 512);
    for (int s = 0; s < 3; ++s) {
        CHECK(r.irq);                                   // INTRQ with each block's DRQ
        CHECK(r.in8(CTL) == chip::ata::status::DRDY_DSC_DRQ);  // alternate status: no acknowledge
        CHECK(r.irq);
        CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_DRQ);
        CHECK(!r.irq);                                  // status read acknowledges
        CHECK(r.in8(COUNT) == 3 - s);
        CHECK(r.lba() == 5u + s);
        r.read_sector(&got[s * 512]);
    }
    CHECK(memcmp(got.data(), &r.disk[5 * 512], got.size()) == 0);
    CHECK(r.irq_edges == 3);
    CHECK(!r.irq);                                      // none after the last block
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    CHECK(r.in8(COUNT) == 0);
    CHECK(r.lba() == 7);                                // the last sector transferred
    CHECK(r.in16(DATA) == 0);                           // no data phase
}

void test_read_256() {
    printf("READ SECTORS, count 0 = 256 sectors\n");
    Rig r;
    r.disk.assign(300 * 512, 0);
    for (size_t i = 0; i < r.disk.size(); i += 512) r.disk[i] = (uint8_t)(i / 512);
    r.ide.hdd.image_data = r.disk.data();
    r.ide.hdd.image_size = r.disk.size();
    r.task(10, 0);
    r.out8(CMD, chip::ata::cmd::READ_SECTORS);
    int sectors = 0;
    uint8_t sec[512];
    while (r.in8(STATUS) & chip::ata::status::DRQ) {
        r.read_sector(sec);
        CHECK(sec[0] == (uint8_t)(10 + sectors));
        ++sectors;
    }
    CHECK(sectors == 256);
    CHECK(r.irq_edges == 256);
    CHECK(r.lba() == 10 + 255);
}

void test_read_dword_port() {
    printf("READ SECTORS through 32-bit data port reads\n");
    Rig r;
    r.task(1, 2);
    r.out8(CMD, chip::ata::cmd::READ_SECTORS);
    std::vector<uint8_t> got(1024);
    for (int i = 0; i < 256; ++i) { uint32_t d = r.in32(DATA); memcpy(&got[4 * i], &d, 4); }
    CHECK(memcmp(got.data(), &r.disk[512], 1024) == 0);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
}

void test_write_sectors() {
    printf("WRITE SECTORS, 3 sectors\n");
    Rig r;
    uint8_t src[3][512];
    for (int s = 0; s < 3; ++s) for (int i = 0; i < 512; ++i) src[s][i] = (uint8_t)(0xA0 + s + i * 3);
    r.task(20, 3);
    r.out8(CMD, chip::ata::cmd::WRITE_SECTORS);
    CHECK(!r.irq);                                      // no INTRQ before the first block
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_DRQ);
    for (int s = 0; s < 3; ++s) {
        CHECK(r.in8(COUNT) == 3 - s);
        CHECK(r.lba() == 20u + s);
        r.write_sector(src[s]);
        CHECK(r.irq);                                   // INTRQ after every block
        CHECK(memcmp(&r.disk[(20 + s) * 512], src[s], 512) == 0);
        uint8_t st = r.in8(STATUS);
        CHECK(st == (s < 2 ? chip::ata::status::DRDY_DSC_DRQ : chip::ata::status::DRDY_DSC));
    }
    CHECK(r.irq_edges == 3);
    CHECK(r.in8(COUNT) == 0);
    CHECK(r.lba() == 22);
}

void test_multiple() {
    printf("SET MULTIPLE MODE, READ/WRITE MULTIPLE\n");
    Rig r;
    // Without SET MULTIPLE MODE: aborted.
    r.task(0, 2);
    r.out8(CMD, chip::ata::cmd::READ_MULTIPLE);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_ERR);
    CHECK(r.in8(ERR) == chip::ata::err::ABRT);
    // Not a power of two / above the maximum: aborted.
    r.out8(COUNT, 3);
    r.out8(CMD, chip::ata::cmd::SET_MULTIPLE);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_ERR);
    r.out8(COUNT, 32);
    r.out8(CMD, chip::ata::cmd::SET_MULTIPLE);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_ERR);
    r.out8(COUNT, 4);
    r.out8(CMD, chip::ata::cmd::SET_MULTIPLE);
    CHECK(r.irq);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    // IDENTIFY word 59 reports the setting.
    r.out8(CMD, chip::ata::cmd::IDENTIFY_DEVICE);
    uint8_t id[512];
    r.read_sector(id);
    uint16_t w59, w47;
    memcpy(&w59, id + 2 * 59, 2);
    memcpy(&w47, id + 2 * 47, 2);
    CHECK(w59 == 0x0104);
    CHECK((w47 & 0xFF) == 16);

    // 6 sectors: a block of 4 then a block of 2, INTRQ per block.
    r.irq_edges = 0;
    r.task(8, 6);
    r.out8(CMD, chip::ata::cmd::READ_MULTIPLE);
    std::vector<uint8_t> got(6 * 512);
    for (int s = 0; s < 6; ++s) {
        if (s == 0 || s == 4) { CHECK(r.irq); r.in8(STATUS); }
        else CHECK(!r.irq);                              // inside a block: DRQ, no INTRQ
        CHECK(r.in8(CTL) == chip::ata::status::DRDY_DSC_DRQ);
        r.read_sector(&got[s * 512]);
    }
    CHECK(memcmp(got.data(), &r.disk[8 * 512], got.size()) == 0);
    CHECK(r.irq_edges == 2);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);

    // WRITE MULTIPLE, 5 sectors: blocks of 4 and 1.
    r.irq_edges = 0;
    std::vector<uint8_t> src(5 * 512);
    for (size_t i = 0; i < src.size(); ++i) src[i] = (uint8_t)(i * 5 + 1);
    r.task(30, 5);
    r.out8(CMD, chip::ata::cmd::WRITE_MULTIPLE);
    CHECK(!r.irq);
    for (int s = 0; s < 5; ++s) {
        r.write_sector(&src[s * 512]);
        if (s == 3) { CHECK(r.irq); CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_DRQ); }
        else if (s < 3) CHECK(!r.irq);
    }
    CHECK(r.irq);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    CHECK(r.irq_edges == 2);
    CHECK(memcmp(&r.disk[30 * 512], src.data(), src.size()) == 0);
}

void test_idnf() {
    printf("IDNF past the capacity\n");
    Rig r;
    r.ide.hdd.capacity = 64;
    r.task(64, 1);
    r.out8(CMD, chip::ata::cmd::READ_SECTORS);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_ERR);
    CHECK(r.in8(ERR) == chip::ata::err::IDNF);
    // A transfer that runs off the end stops at the boundary.
    r.task(63, 2);
    r.out8(CMD, chip::ata::cmd::READ_SECTORS);
    uint8_t sec[512];
    r.read_sector(sec);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_ERR);
    CHECK(r.in8(ERR) == chip::ata::err::IDNF);
}

void test_control() {
    printf("device control: nIEN, SRST; device 1 absent\n");
    Rig r;
    r.out8(CTL, chip::ata::ctl::NIEN);
    r.task(0, 1);
    r.out8(CMD, chip::ata::cmd::READ_SECTORS);
    CHECK(!r.irq);                                      // masked by nIEN
    r.out8(CTL, 0);
    CHECK(r.irq);                                       // still pending
    r.in8(STATUS);
    CHECK(!r.irq);
    uint8_t sec[512];
    r.read_sector(sec);

    // Software reset: BSY while SRST is set, then the signature.
    r.task(0x123456, 9);
    r.out8(CTL, chip::ata::ctl::SRST);
    CHECK(r.in8(CTL) == chip::ata::status::BSY);
    r.out8(CTL, 0);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    CHECK(r.in8(ERR) == 0x01);
    CHECK(r.in8(COUNT) == 1 && r.in8(LBA0) == 1 && r.in8(LBA1) == 0 && r.in8(LBA2) == 0);
    // A reset in the middle of a transfer ends it.
    r.task(0, 2);
    r.out8(CMD, chip::ata::cmd::READ_SECTORS);
    r.out8(CTL, chip::ata::ctl::SRST);
    r.out8(CTL, 0);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    CHECK(r.in16(DATA) == 0);

    // Device 1 is the DVD drive: a command there leaves the disk alone.
    r.out8(DEV, 0xF0);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    r.out8(CMD, chip::ata::cmd::IDENTIFY_DEVICE);              // aborted by the drive
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_ERR);
    r.out8(DEV, 0xE0);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
}

void test_read_dma() {
    printf("READ DMA through the bus master\n");
    Rig r;
    // 3 sectors into two regions: 512 bytes at 0x10000, 1024 at 0x20000.
    r.put_prd(0x1000, 0x10000, 512, false);
    r.put_prd(0x1008, 0x20000, 1024, true);
    r.bm_out32(BM_PRDT, 0x1000);
    r.task(2, 3);
    r.out8(CMD, chip::ata::cmd::READ_DMA);
    CHECK(!r.irq);
    CHECK(r.in8(CTL) & chip::ata::status::DRQ);                // waiting for the bus master
    r.bm_out8(BM_CMD, chip::ata::bm::CMD_WRITE | chip::ata::bm::CMD_START);
    CHECK(memcmp(&r.ram[0x10000], &r.disk[2 * 512], 512) == 0);
    CHECK(memcmp(&r.ram[0x20000], &r.disk[3 * 512], 1024) == 0);
    CHECK(r.irq);
    CHECK(r.bm_in8(BM_STATUS) == (chip::ata::bm::STAT_DMA0_CAP | chip::ata::bm::STAT_DMA1_CAP | chip::ata::bm::STAT_IRQ));
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    CHECK(r.in8(COUNT) == 0);
    CHECK(r.lba() == 4);
    r.bm_out8(BM_CMD, 0);
    r.bm_out8(BM_STATUS, chip::ata::bm::STAT_IRQ | chip::ata::bm::STAT_DMA0_CAP | chip::ata::bm::STAT_DMA1_CAP);
    CHECK(r.bm_in8(BM_STATUS) == (chip::ata::bm::STAT_DMA0_CAP | chip::ata::bm::STAT_DMA1_CAP));

    // Bus master started first, then the command; the table is larger
    // than the transfer: interrupt with ACTIVE still set.
    r.put_prd(0x1000, 0x30000, 0, true);                // 64 KB
    r.bm_out8(BM_CMD, chip::ata::bm::CMD_WRITE | chip::ata::bm::CMD_START);
    r.task(9, 1);
    r.out8(CMD, chip::ata::cmd::READ_DMA);
    CHECK(memcmp(&r.ram[0x30000], &r.disk[9 * 512], 512) == 0);
    CHECK((r.bm_in8(BM_STATUS) & (chip::ata::bm::STAT_ACTIVE | chip::ata::bm::STAT_IRQ)) ==
          (chip::ata::bm::STAT_ACTIVE | chip::ata::bm::STAT_IRQ));
    r.bm_out8(BM_CMD, 0);
    CHECK(!(r.bm_in8(BM_STATUS) & chip::ata::bm::STAT_ACTIVE));

    // A table outside RAM: bus-master error.
    r.bm_out8(BM_STATUS, 0x66);
    r.bm_out32(BM_PRDT, 0xFFFFFF00u);
    r.task(0, 1);
    r.out8(CMD, chip::ata::cmd::READ_DMA);
    r.bm_out8(BM_CMD, chip::ata::bm::CMD_WRITE | chip::ata::bm::CMD_START);
    CHECK(r.bm_in8(BM_STATUS) & chip::ata::bm::STAT_ERROR);
    CHECK(r.in8(STATUS) & chip::ata::status::ERR);
}

void test_write_dma() {
    printf("WRITE DMA through the bus master\n");
    Rig r;
    for (int i = 0; i < 1024; ++i) r.ram[0x40000 + i] = (uint8_t)(i ^ 0x5A);
    r.put_prd(0x2000, 0x40000, 1024, true);
    r.bm_out32(BM_PRDT, 0x2000);
    r.task(40, 2);
    r.out8(CMD, chip::ata::cmd::WRITE_DMA);
    r.bm_out8(BM_CMD, chip::ata::bm::CMD_START);
    CHECK(memcmp(&r.disk[40 * 512], &r.ram[0x40000], 1024) == 0);
    CHECK(r.irq);
    CHECK(!(r.bm_in8(BM_STATUS) & chip::ata::bm::STAT_ACTIVE));
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
}

void test_misc() {
    printf("IDENTIFY, READ VERIFY, CHECK POWER MODE, SET FEATURES\n");
    Rig r;
    r.out8(CMD, chip::ata::cmd::IDENTIFY_DEVICE);
    CHECK(r.irq);
    uint8_t id[512];
    r.read_sector(id);
    uint16_t w[256];
    memcpy(w, id, 512);
    CHECK(w[0] == 0x0040);
    CHECK((w[49] & 0x0300) == 0x0300);                  // LBA, DMA
    CHECK((w[60] | (uint32_t)w[61] << 16) == AtaDevice::DEFAULT_CAPACITY);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);

    r.task(3, 4);
    r.out8(CMD, chip::ata::cmd::READ_VERIFY);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    CHECK(r.lba() == 6);

    r.out8(CMD, chip::ata::cmd::CHECK_POWER_MODE);
    CHECK(r.in8(COUNT) == 0xFF);

    // UDMA mode 2 selected: IDENTIFY word 88 shows it.
    r.out8(FEAT, chip::ata::feat::SET_TRANSFER_MODE);
    r.out8(COUNT, 0x42);
    r.out8(CMD, chip::ata::cmd::SET_FEATURES);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    CHECK(r.in8(ERR) == 0);                             // the features write is not the error register
    r.out8(CMD, chip::ata::cmd::IDENTIFY_DEVICE);
    r.read_sector(id);
    memcpy(w, id, 512);
    CHECK(w[88] == 0x043F);

    // The DVD drive (primary slave) aborts IDENTIFY DEVICE and shows the
    // PACKET signature.
    r.out8(DEV, 0xB0);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    r.out8(CMD, chip::ata::cmd::IDENTIFY_DEVICE);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_ERR);
    CHECK(r.in8(LBA1) == chip::ata::atapi::SIGNATURE_MID);
    CHECK(r.in8(LBA2) == chip::ata::atapi::SIGNATURE_HIGH);
}

} // namespace

int main() {
    test_read_sectors();
    test_read_256();
    test_read_dword_port();
    test_write_sectors();
    test_multiple();
    test_idnf();
    test_control();
    test_read_dma();
    test_write_dma();
    test_misc();
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
