// test_ide_atapi.cpp — the DVD drive, the primary IDE slave
// (src/chip/storage/ata/ata_controller.hpp): the ATAPI PACKET protocol, the command set a kernel
// uses to read a disc (TEST UNIT READY, REQUEST SENSE, INQUIRY, READ
// CAPACITY, READ(10)/(12), MODE SENSE/SELECT), PIO data phases limited by the
// byte count, bus-master DMA, and a tiny synthetic XDVDFS image read back
// from memory and from a file.
#include "chip/storage/ata/ata_controller.hpp"
#include "systems/microsoft/xbox/media/disc.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace chip;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

constexpr uint16_t DATA = 0x1F0, ERR = 0x1F1, FEAT = 0x1F1, IREASON = 0x1F2, BC_LO = 0x1F4, BC_HI = 0x1F5,
                   DEV = 0x1F6, STATUS = 0x1F7, CMD = 0x1F7, CTL = 0x3F6;
constexpr uint16_t BM_CMD = 0xFF60, BM_STATUS = 0xFF62, BM_PRDT = 0xFF64;
constexpr uint32_t DVD_SECTOR = 2048;

void put32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }
uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// A tiny XDVDFS image: the volume descriptor at sector 32, the root
// directory at sector 33 with one file, default.xbe, at sectors 34-35.
std::vector<uint8_t> make_xdvdfs() {
    std::vector<uint8_t> img(36 * DVD_SECTOR, 0);
    uint8_t* vd = &img[32 * DVD_SECTOR];
    memcpy(vd, "MICROSOFT*XBOX*MEDIA", 20);
    put32(vd + 20, 33);              // root directory sector
    put32(vd + 24, DVD_SECTOR);      // root directory size
    memcpy(vd + 0x7EC, "MICROSOFT*XBOX*MEDIA", 20);
    uint8_t* dir = &img[33 * DVD_SECTOR];
    memset(dir, 0xFF, DVD_SECTOR);   // unused directory space
    dir[0] = dir[1] = dir[2] = dir[3] = 0;   // no left / right subtrees
    put32(dir + 4, 34);              // start sector
    put32(dir + 8, 3000);            // size
    dir[12] = 0x80;                  // FILE_ATTRIBUTE_NORMAL
    dir[13] = 11;
    memcpy(dir + 14, "default.xbe", 11);
    for (uint32_t i = 0; i < 3000; ++i) img[34 * DVD_SECTOR + i] = (uint8_t)(i * 13 + 7);
    memcpy(&img[34 * DVD_SECTOR], "XBEH", 4);
    return img;
}

struct Rig {
    AtaController ide;
    std::vector<uint8_t> disc = make_xdvdfs();
    std::vector<uint8_t> ram = std::vector<uint8_t>(1 << 20);
    bool irq = false;
    int  irq_edges = 0;

    explicit Rig(bool media = true) {
        if (media) ide.dvd.attach_disc(disc.data(), disc.size());
        ide.set_ram({ram.data(), (uint32_t)ram.size()});
        ide.set_tick_rate(716'000);
        ide.set_irq({[](void* u, unsigned, bool level) {
            auto* r = static_cast<Rig*>(u);
            if (level && !r->irq) ++r->irq_edges;
            r->irq = level;
        }, this, 14}, {});
        out8(DEV, 0xB0);                 // the DVD drive: device 1
    }
    uint8_t  in8(uint16_t p)  { return (uint8_t)ide_io_read(p, 1, &ide); }
    uint16_t in16(uint16_t p) { return (uint16_t)ide_io_read(p, 2, &ide); }
    void out8(uint16_t p, uint8_t v)   { ide_io_write(p, v, 1, &ide); }
    void out16(uint16_t p, uint16_t v) { ide_io_write(p, v, 2, &ide); }
    uint8_t bm_in8(uint16_t p) { return (uint8_t)ide_bm_read(p, 1, &ide); }
    void bm_out8(uint16_t p, uint8_t v) { ide_bm_write(p, v, 1, &ide); }
    void bm_out32(uint16_t p, uint32_t v) { ide_bm_write(p, v, 4, &ide); }
    uint16_t byte_count() { return (uint16_t)(in8(BC_LO) | in8(BC_HI) << 8); }

    // Issue PACKET and send the 12-byte packet.
    void packet(const uint8_t (&cdb)[12], uint16_t limit = 0xFFFE, bool use_dma = false) {
        out8(DEV, 0xB0);
        out8(FEAT, use_dma ? chip::ata::atapi::FEAT_DMA : 0);
        out8(BC_LO, (uint8_t)limit);
        out8(BC_HI, (uint8_t)(limit >> 8));
        out8(CMD, chip::ata::cmd::PACKET);
        CHECK(!irq);                                       // DRQ type 00: no INTRQ for the packet
        CHECK(in8(CTL) == chip::ata::status::DRDY_DSC_DRQ);
        CHECK(in8(IREASON) == chip::ata::atapi::IR_COD);
        for (int i = 0; i < 12; i += 2) out16(DATA, (uint16_t)(cdb[i] | cdb[i + 1] << 8));
    }

    // Run the PIO data-in phase: every DRQ block, INTRQ and byte count
    // checked.  Returns the data; `blocks` gets the number of DRQ blocks.
    std::vector<uint8_t> data_in(uint16_t limit, int* blocks = nullptr) {
        std::vector<uint8_t> out;
        int n = 0;
        for (;;) {
            CHECK(irq);
            uint8_t st = in8(STATUS);
            if (!(st & chip::ata::status::DRQ)) break;
            CHECK(in8(IREASON) == chip::ata::atapi::IR_IO);
            const uint16_t bc = byte_count();
            CHECK(bc > 0 && bc <= limit);
            for (uint32_t i = 0; i < bc; i += 2) {
                uint16_t w = in16(DATA);
                out.push_back((uint8_t)w);
                if (i + 1 < bc) out.push_back((uint8_t)(w >> 8));
            }
            ++n;
        }
        CHECK(in8(IREASON) == (chip::ata::atapi::IR_IO | chip::ata::atapi::IR_COD));
        if (blocks) *blocks = n;
        return out;
    }

    // The command ended with CHECK CONDITION: returns the sense key/ASC.
    std::pair<uint8_t, uint8_t> sense() {
        CHECK(irq);
        CHECK(in8(STATUS) == chip::ata::status::DRDY_DSC_ERR);
        const uint8_t key = (uint8_t)(in8(ERR) >> 4);
        const uint8_t cdb[12] = {chip::ata::scsi::REQUEST_SENSE, 0, 0, 0, 18};
        packet(cdb);
        std::vector<uint8_t> s = data_in(0xFFFE);
        CHECK(s.size() == 18);
        CHECK(s.size() >= 14 && s[0] == 0x70 && (s[2] & 0x0F) == key);
        return {key, s.size() >= 14 ? s[12] : 0};
    }

    void ok() {
        CHECK(irq);
        CHECK(in8(STATUS) == chip::ata::status::DRDY_DSC);
        CHECK(in8(IREASON) == (chip::ata::atapi::IR_IO | chip::ata::atapi::IR_COD));
    }
};

void cdb_read10(uint8_t (&c)[12], uint32_t lba, uint16_t count) {
    memset(c, 0, 12);
    c[0] = chip::ata::scsi::READ_10;
    c[2] = (uint8_t)(lba >> 24); c[3] = (uint8_t)(lba >> 16); c[4] = (uint8_t)(lba >> 8); c[5] = (uint8_t)lba;
    c[7] = (uint8_t)(count >> 8); c[8] = (uint8_t)count;
}

void test_identify_and_signature() {
    printf("IDENTIFY PACKET DEVICE, signature, DEVICE RESET\n");
    Rig r;
    CHECK(r.in8(BC_LO) == chip::ata::atapi::SIGNATURE_MID && r.in8(BC_HI) == chip::ata::atapi::SIGNATURE_HIGH);
    r.out8(CMD, chip::ata::cmd::IDENTIFY_PACKET);
    CHECK(r.irq);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_DRQ);
    uint16_t w[256];
    for (int i = 0; i < 256; ++i) w[i] = r.in16(DATA);
    CHECK((w[0] & 0xC000) == 0x8000);                      // ATAPI
    CHECK(((w[0] >> 8) & 0x1F) == 0x05);                   // CD/DVD
    CHECK((w[0] & 0x0003) == 0);                           // 12-byte packets
    CHECK(w[49] & 0x0100);                                 // DMA
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    // ATA read commands: aborted, with the signature.
    r.out8(BC_LO, 0); r.out8(BC_HI, 0);
    r.out8(CMD, chip::ata::cmd::READ_SECTORS);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_ERR);
    CHECK(r.in8(BC_LO) == chip::ata::atapi::SIGNATURE_MID && r.in8(BC_HI) == chip::ata::atapi::SIGNATURE_HIGH);
    r.out8(BC_LO, 0); r.out8(BC_HI, 0);
    r.out8(CMD, chip::ata::cmd::DEVICE_RESET);
    CHECK(r.in8(BC_LO) == chip::ata::atapi::SIGNATURE_MID && r.in8(BC_HI) == chip::ata::atapi::SIGNATURE_HIGH);
    CHECK(!(r.in8(STATUS) & (chip::ata::status::BSY | chip::ata::status::DRQ | chip::ata::status::ERR)));
}

// The hard disk (device 0) and the DVD drive (device 1) share the primary
// channel: register reads, commands and INTRQ follow the DEV bit; the
// diagnostic and a software reset run on both, then device 0 is selected.
void test_shared_channel() {
    printf("primary channel: hard disk master, DVD drive slave\n");
    Rig r;
    r.out8(DEV, 0xA0);                                     // hard disk
    CHECK(r.in8(BC_LO) == 0x00 && r.in8(BC_HI) == 0x00);   // ATA signature
    r.out8(DEV, 0xB0);                                     // DVD drive
    CHECK(r.in8(BC_LO) == chip::ata::atapi::SIGNATURE_MID && r.in8(BC_HI) == chip::ata::atapi::SIGNATURE_HIGH);
    // The secondary channel has no devices: everything reads 0.
    for (uint16_t p = 0x171; p <= 0x177; ++p) CHECK(r.in8(p) == 0x00);
    CHECK(r.in8(0x376) == 0x00);

    // IDENTIFY DEVICE on the hard disk, IDENTIFY PACKET DEVICE on the drive.
    r.out8(DEV, 0xA0);
    r.out8(CMD, chip::ata::cmd::IDENTIFY_DEVICE);
    CHECK(r.irq);
    r.out8(DEV, 0xB0);                                     // INTRQ follows the selection
    CHECK(!r.irq);
    CHECK(r.in8(CTL) == chip::ata::status::DRDY_DSC);             // the drive's status
    r.out8(DEV, 0xA0);
    CHECK(r.irq);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_DRQ);
    CHECK(!r.irq);
    CHECK(r.in16(DATA) == 0x0040);                         // hard disk word 0
    for (int i = 1; i < 256; ++i) r.in16(DATA);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    r.out8(DEV, 0xB0);
    r.out8(CMD, chip::ata::cmd::IDENTIFY_PACKET);
    CHECK(r.irq);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_DRQ);
    CHECK((r.in16(DATA) & 0xC000) == 0x8000);              // ATAPI word 0
    for (int i = 1; i < 256; ++i) r.in16(DATA);

    // Task-file writes reach both devices.
    r.out8(0x1F3, 0x5A);
    r.out8(DEV, 0xA0);
    CHECK(r.in8(0x1F3) == 0x5A);

    // EXECUTE DEVICE DIAGNOSTIC: both signatures, device 0 selected and
    // reporting "device 0 passed, device 1 passed".
    r.out8(DEV, 0xB0);
    r.out8(CMD, chip::ata::cmd::EXEC_DIAGNOSTIC);
    CHECK(r.irq);
    CHECK((r.in8(DEV) & 0x10) == 0);
    CHECK(r.in8(ERR) == 0x01);
    CHECK(r.in8(BC_LO) == 0x00 && r.in8(BC_HI) == 0x00);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    CHECK(!r.irq);
    r.out8(DEV, 0xB0);
    CHECK(!r.irq);                                         // the drive raised none
    CHECK(r.in8(ERR) == 0x01);
    CHECK(r.in8(BC_LO) == chip::ata::atapi::SIGNATURE_MID && r.in8(BC_HI) == chip::ata::atapi::SIGNATURE_HIGH);

    // Software reset: both busy, then both signatures with device 0 selected.
    r.out8(CTL, chip::ata::ctl::SRST);
    CHECK(r.in8(CTL) & chip::ata::status::BSY);
    r.out8(CTL, 0);
    CHECK((r.in8(DEV) & 0x10) == 0);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    r.out8(DEV, 0xB0);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC);
    CHECK(r.in8(BC_LO) == chip::ata::atapi::SIGNATURE_MID && r.in8(BC_HI) == chip::ata::atapi::SIGNATURE_HIGH);

    // A drive command with the hard disk selected afterwards: the drive's
    // pending INTRQ shows again once it is selected.
    const uint8_t inq[12] = {chip::ata::scsi::INQUIRY, 0, 0, 0, 36};
    r.packet(inq);
    CHECK(r.irq);
    r.out8(DEV, 0xA0);
    CHECK(!r.irq);
    r.out8(DEV, 0xB0);
    CHECK(r.irq);
    auto d = r.data_in(0xFFFE);
    CHECK(d.size() == 36 && d[0] == chip::ata::scsi::INQ_TYPE_CDROM);
}

void test_no_media() {
    printf("no disc: NOT READY, MEDIUM NOT PRESENT\n");
    Rig r(false);
    const uint8_t tur[12] = {chip::ata::scsi::TEST_UNIT_READY};
    r.packet(tur);
    auto s = r.sense();
    CHECK(s.first == chip::ata::scsi::X_SENSE_NOT_READY && s.second == chip::ata::scsi::ASC_MEDIUM_NOT_PRESENT);
    // REQUEST SENSE cleared it; INQUIRY works without a disc.
    const uint8_t rs[12] = {chip::ata::scsi::REQUEST_SENSE, 0, 0, 0, 18};
    r.packet(rs);
    std::vector<uint8_t> d = r.data_in(0xFFFE);
    CHECK(d.size() == 18 && d[2] == 0);
    uint8_t c[12];
    cdb_read10(c, 0, 1);
    r.packet(c);
    s = r.sense();
    CHECK(s.first == chip::ata::scsi::X_SENSE_NOT_READY && s.second == chip::ata::scsi::ASC_MEDIUM_NOT_PRESENT);
}

void test_inquiry_capacity() {
    printf("TEST UNIT READY, INQUIRY, READ CAPACITY\n");
    Rig r;
    const uint8_t tur[12] = {chip::ata::scsi::TEST_UNIT_READY};
    r.packet(tur);
    r.ok();
    const uint8_t inq[12] = {chip::ata::scsi::INQUIRY, 0, 0, 0, 36};
    r.packet(inq);
    std::vector<uint8_t> d = r.data_in(0xFFFE);
    CHECK(d.size() == 36);
    CHECK(d[0] == chip::ata::scsi::INQ_TYPE_CDROM && d[1] == chip::ata::scsi::INQ_REMOVABLE);
    // The allocation length cuts the reply (odd length: last word half used).
    const uint8_t inq5[12] = {chip::ata::scsi::INQUIRY, 0, 0, 0, 5};
    r.packet(inq5);
    d = r.data_in(0xFFFE);
    CHECK(d.size() == 5 && d[4] == 31);
    const uint8_t cap[12] = {chip::ata::scsi::READ_CAPACITY};
    r.packet(cap);
    d = r.data_in(0xFFFE);
    CHECK(d.size() == 8);
    CHECK(be32(&d[0]) == 35);                              // last LBA
    CHECK(be32(&d[4]) == DVD_SECTOR);
}

void test_read_xdvdfs() {
    printf("READ(10)/READ(12) of a synthetic XDVDFS image, byte-count-limited PIO\n");
    Rig r;
    uint8_t c[12];
    // The volume descriptor.
    cdb_read10(c, 32, 1);
    r.packet(c);
    int blocks = 0;
    std::vector<uint8_t> vd = r.data_in(0xFFFE, &blocks);
    CHECK(vd.size() == DVD_SECTOR && blocks == 1);
    CHECK(memcmp(vd.data(), "MICROSOFT*XBOX*MEDIA", 20) == 0);
    uint32_t root_sector;
    memcpy(&root_sector, &vd[20], 4);
    CHECK(root_sector == 33);

    // The root directory and the file with READ(12), in DRQ blocks of at
    // most 3000 bytes (not a sector multiple: blocks straddle sectors).
    const uint8_t r12[12] = {chip::ata::scsi::READ_12, 0, 0, 0, 0, 33, 0, 0, 0, 3, 0, 0};
    r.irq_edges = 0;
    r.packet(r12, 3000);
    std::vector<uint8_t> d = r.data_in(3000, &blocks);
    CHECK(d.size() == 3 * DVD_SECTOR);
    CHECK(blocks == 3);                                    // 3000 + 3000 + 144
    CHECK(r.irq_edges == 4);                               // 3 blocks + completion
    CHECK(memcmp(d.data(), &r.disc[33 * DVD_SECTOR], d.size()) == 0);
    // Walk the directory entry to the file.
    const uint8_t* e = d.data();
    CHECK(e[13] == 11 && memcmp(e + 14, "default.xbe", 11) == 0);
    uint32_t start, size;
    memcpy(&start, e + 4, 4);
    memcpy(&size, e + 8, 4);
    CHECK(start == 34 && size == 3000);
    CHECK(memcmp(&d[DVD_SECTOR], "XBEH", 4) == 0);

    // A byte count limit of 0 is taken as the largest; READ of 0 sectors
    // is a no-data command.
    cdb_read10(c, 0, 0);
    r.packet(c, 0);
    r.ok();
    // Past the end: ILLEGAL REQUEST, LBA OUT OF RANGE.
    cdb_read10(c, 35, 2);
    r.packet(c);
    auto s = r.sense();
    CHECK(s.first == chip::ata::scsi::X_SENSE_ILLEGAL_REQUEST && s.second == chip::ata::scsi::ASC_LBA_OUT_OF_RANGE);
}

void test_read_dma() {
    printf("READ(10) through the bus master\n");
    Rig r;
    // Two sectors into 1 KB + 3 KB regions.
    uint32_t prd[4] = {0x10000, 1024, 0x20000, 3072 | chip::ata::bm::PRD_EOT};
    memcpy(&r.ram[0x1000], prd, sizeof prd);
    r.bm_out32(BM_PRDT, 0x1000);
    uint8_t c[12];
    cdb_read10(c, 33, 2);
    r.packet(c, 0xFFFE, true);
    CHECK(!r.irq);                                         // waiting for the bus master
    r.bm_out8(BM_CMD, chip::ata::bm::CMD_WRITE | chip::ata::bm::CMD_START);
    r.ok();
    CHECK(memcmp(&r.ram[0x10000], &r.disc[33 * DVD_SECTOR], 1024) == 0);
    CHECK(memcmp(&r.ram[0x20000], &r.disc[33 * DVD_SECTOR + 1024], 3072) == 0);
    const uint8_t bm = r.bm_in8(BM_STATUS);
    CHECK((bm & chip::ata::bm::STAT_IRQ) && !(bm & (chip::ata::bm::STAT_ACTIVE | chip::ata::bm::STAT_ERROR)));
    r.bm_out8(BM_CMD, 0);

    // A reply (INQUIRY) by DMA too.
    r.bm_out8(BM_STATUS, 0x66);
    uint32_t prd2[2] = {0x30000, 36 | chip::ata::bm::PRD_EOT};
    memcpy(&r.ram[0x1000], prd2, sizeof prd2);
    r.bm_out8(BM_CMD, chip::ata::bm::CMD_WRITE | chip::ata::bm::CMD_START);
    const uint8_t inq[12] = {chip::ata::scsi::INQUIRY, 0, 0, 0, 36};
    r.packet(inq, 0xFFFE, true);
    r.ok();
    CHECK(r.ram[0x30000] == chip::ata::scsi::INQ_TYPE_CDROM);
}

void test_mode_pages() {
    printf("MODE SENSE(10): capabilities, Xbox security page; MODE SELECT(10)\n");
    Rig r;
    const uint8_t caps[12] = {chip::ata::scsi::MODE_SENSE_10, 0, 0x2A, 0, 0, 0, 0, 0, 0xFF};
    r.packet(caps);
    std::vector<uint8_t> d = r.data_in(0xFFFE);
    CHECK(d.size() >= 10);
    CHECK(d.size() >= 10 && (size_t)((d[0] << 8 | d[1]) + 2) == d.size());
    CHECK(d.size() >= 10 && d[8] == 0x2A);

    // The authentication page of an Xbox disc reads as authenticated.
    const uint8_t sec[12] = {chip::ata::scsi::MODE_SENSE_10, 0, 0x3E, 0, 0, 0, 0, 0, 28};
    r.packet(sec);
    d = r.data_in(0xFFFE);
    CHECK(d.size() == 28);
    CHECK(d.size() == 28 && d[8] == 0x3E && d[9] == 0x12);
    CHECK(d.size() == 28 && d[10] == 1 && d[11] == 1 && d[12] == 1);   // partition, CDF valid, authenticated

    // A disc without XDVDFS (not an Xbox game disc): no CDF.
    std::vector<uint8_t> plain(16 * DVD_SECTOR, 0);
    r.ide.dvd.attach_disc(plain.data(), plain.size());
    r.packet(sec);
    d = r.data_in(0xFFFE);
    CHECK(d.size() == 28 && d[11] == 0 && d[12] == 0);

    // Saved values: not supported.  Unknown page: invalid field.
    const uint8_t saved[12] = {chip::ata::scsi::MODE_SENSE_10, 0, 0xFE, 0, 0, 0, 0, 0, 28};
    r.packet(saved);
    auto s = r.sense();
    CHECK(s.first == chip::ata::scsi::X_SENSE_ILLEGAL_REQUEST && s.second == chip::ata::scsi::ASC_SAVING_NOT_SUPPORTED);
    const uint8_t bad[12] = {chip::ata::scsi::MODE_SENSE_10, 0, 0x05, 0, 0, 0, 0, 0, 28};
    r.packet(bad);
    s = r.sense();
    CHECK(s.first == chip::ata::scsi::X_SENSE_ILLEGAL_REQUEST && s.second == chip::ata::scsi::ASC_INVALID_FIELD);

    // MODE SELECT(10): the parameter list is taken (data out) and the
    // command completes.
    const uint8_t sel[12] = {chip::ata::scsi::MODE_SELECT_10, 0x10, 0, 0, 0, 0, 0, 0, 28};
    r.packet(sel);
    CHECK(r.irq);
    CHECK(r.in8(STATUS) == chip::ata::status::DRDY_DSC_DRQ);
    CHECK(r.in8(IREASON) == 0);                            // data to the device
    CHECK(r.byte_count() == 28);
    for (int i = 0; i < 14; ++i) r.out16(DATA, 0);
    r.ok();

    // READ DVD STRUCTURE (the security sector read the kernel sends at
    // boot): a known command, refused as an invalid field.
    const uint8_t dvds[12] = {chip::ata::scsi::READ_DVD_STRUCTURE, 0, 0xFF, 0x02, 0xFD, 0xFF, 0xFE, 0, 0x06, 0x64};
    r.packet(dvds);
    s = r.sense();
    CHECK(s.first == chip::ata::scsi::X_SENSE_ILLEGAL_REQUEST && s.second == chip::ata::scsi::ASC_INVALID_FIELD);

    // An unknown command.
    const uint8_t unk[12] = {0xEE};
    r.packet(unk);
    s = r.sense();
    CHECK(s.first == chip::ata::scsi::X_SENSE_ILLEGAL_REQUEST && s.second == chip::ata::scsi::ASC_INVALID_OPCODE);
}

void test_file_disc() {
    printf("a disc image file\n");
    std::vector<uint8_t> img = make_xdvdfs();
    const std::string path = "test_ide_atapi_disc.iso";
    FILE* f = fopen(path.c_str(), "wb");
    CHECK(f != nullptr);
    if (!f) return;
    fwrite(img.data(), 1, img.size(), f);
    fclose(f);
    Rig r(false);
    std::string err;
    vfs::FilePtr disc = systems::xbox::media::open_disc_image(path, err);
    CHECK(disc != nullptr);
    r.ide.dvd.insert_disc(disc);
    CHECK(r.ide.dvd.xbox_disc);
    uint8_t c[12];
    cdb_read10(c, 34, 1);
    r.packet(c);
    std::vector<uint8_t> d = r.data_in(0xFFFE);
    CHECK(d.size() == DVD_SECTOR && memcmp(d.data(), &img[34 * DVD_SECTOR], DVD_SECTOR) == 0);
    r.ide.dvd.close_disc();
    CHECK(!systems::xbox::media::open_disc_image("does-not-exist.iso", err));
    remove(path.c_str());
}

} // namespace

int main() {
    test_identify_and_signature();
    test_shared_channel();
    test_no_media();
    test_inquiry_capacity();
    test_read_xdvdfs();
    test_read_dma();
    test_mode_pages();
    test_file_disc();
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
