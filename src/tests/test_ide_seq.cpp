// test_ide_seq.cpp — IDE/ATA/ATAPI and bus-master DMA (src/chip/storage/ata/ata_controller.hpp) on the
// register sequences of QEMU's tests/qtest/ide-test.c (used for facts only:
// the registers written, the status and bus-master results expected, which
// follow the ATA specification and the Bus Master IDE programming interface
// rev. 1.0).  QEMU-drive specifics (TRIM, the write-cache IDENTIFY bit,
// READ NATIVE MAX, blkdebug flush timing) are left out: the Xbox drives'
// IDENTIFY data does not advertise them.
#include "chip/storage/ata/ata_controller.hpp"

#include <cstdio>
#include <cmath>
#include <cstring>
#include <vector>

using namespace chip;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

constexpr uint8_t BSY = 0x80, DRDY = 0x40, DF = 0x20, DRQ = 0x08, ERR = 0x01;
[[maybe_unused]] constexpr uint8_t ABRT = 0x04;   // error register bit, kept for reference
constexpr uint8_t DEVBIT = 0x10, LBABIT = 0x40;
constexpr uint8_t BM_START = 0x01, BM_WRITE = 0x08, BM_ACTIVE = 0x01, BM_INTR = 0x04;
constexpr uint32_t PRDT_EOT = 0x80000000u, PRDT_AT = 0x80000;

struct Port {   // a device: its channel's task file, control and bus-master ports, its DEV bit
    uint16_t base, ctl, bm;
    uint8_t dev;
};
constexpr Port PRI = {0x1F0, 0x3F6, 0xFF60, 0};        // hard disk: primary master
constexpr Port DVD = {0x1F0, 0x3F6, 0xFF60, DEVBIT};   // DVD drive: primary slave
constexpr Port SEC = {0x170, 0x376, 0xFF68, 0};        // secondary channel: no devices

struct Rig {
    AtaController ide;
    std::vector<uint8_t> disk = std::vector<uint8_t>(1024 * 512);
    std::vector<uint8_t> disc = std::vector<uint8_t>(64 * 2048);
    std::vector<uint8_t> ram = std::vector<uint8_t>(1 << 20);
    bool irq[2] = {};

    Rig() {
        for (size_t i = 0; i < disc.size(); ++i) disc[i] = uint8_t(i / 2048 * 31 + i * 7);
        ide.hdd.image_data = disk.data();
        ide.hdd.image_size = disk.size();
        ide.dvd.attach_disc(disc.data(), disc.size());
        ide.set_ram({ram.data(), uint32_t(ram.size())});
        ide.set_tick_rate(716'000);
        const auto line = [](void* u, unsigned n, bool level) { static_cast<Rig*>(u)->irq[n] = level; };
        ide.set_irq({line, this, 0}, {line, this, 1});
    }
    uint8_t in8(const Port& p, int reg) { return uint8_t(ide_io_read(uint16_t(p.base + reg), 1, &ide)); }
    uint16_t in16(const Port& p) { return uint16_t(ide_io_read(p.base, 2, &ide)); }
    void out8(const Port& p, int reg, uint8_t v) { ide_io_write(uint16_t(p.base + reg), v, 1, &ide); }
    void out16(const Port& p, uint16_t v) { ide_io_write(p.base, v, 2, &ide); }
    uint8_t bm_in8(const Port& p, int reg) { return uint8_t(ide_bm_read(uint16_t(p.bm + reg), 1, &ide)); }
    void bm_out8(const Port& p, int reg, uint8_t v) { ide_bm_write(uint16_t(p.bm + reg), v, 1, &ide); }
    void bm_out32(const Port& p, int reg, uint32_t v) { ide_bm_write(uint16_t(p.bm + reg), v, 4, &ide); }
    void prd(int i, uint32_t addr, uint32_t size) {
        memcpy(&ram[PRDT_AT + i * 8], &addr, 4);
        memcpy(&ram[PRDT_AT + i * 8 + 4], &size, 4);
    }

    // The qtest's send_dma_request: returns the bus-master status.
    uint8_t dma(const Port& p, uint8_t cmd, uint32_t sector, unsigned nb, bool abort_after_start = false,
                const uint16_t* packet = nullptr) {
        const bool from_dev = cmd == 0xC8 || cmd == 0xA0;
        out8(p, 6, uint8_t(LBABIT | p.dev));
        bm_out8(p, 0, 0);
        bm_out8(p, 2, BM_INTR);
        bm_out32(p, 4, PRDT_AT);
        if (cmd == 0xA0) {
            out8(p, 1, 0x01);                     // DMA
        } else {
            out8(p, 2, uint8_t(nb));
            out8(p, 3, uint8_t(sector));
            out8(p, 4, uint8_t(sector >> 8));
            out8(p, 5, uint8_t(sector >> 16));
        }
        out8(p, 7, cmd);
        if (packet) for (int i = 0; i < 6; ++i) out16(p, packet[i]);
        bm_out8(p, 0, uint8_t(BM_START | (from_dev ? BM_WRITE : 0)));
        if (abort_after_start) bm_out8(p, 0, 0);
        uint8_t st;
        int guard = 0;
        do { st = bm_in8(p, 2); } while ((st & (BM_ACTIVE | BM_INTR)) == BM_ACTIVE && ++guard < 1000);
        const int ch = p.base == PRI.base ? 0 : 1;
        CHECK(irq[ch] == !!(st & BM_INTR));
        const uint8_t s = in8(p, 7);
        if (st & BM_INTR) {
            CHECK((s & DRDY) && !(s & (BSY | DRQ)));
        } else {
            // The table ended before the transfer (the "error condition" of
            // the Bus Master IDE interface): the device is still in its data
            // phase.  (QEMU ends the command instead.)  A software reset
            // recovers it.
            CHECK(s & (BSY | DRQ));
            ide_io_write(p.ctl, 0x04, 1, &ide);
            ide_io_write(p.ctl, 0x00, 1, &ide);
            in8(p, 7);
        }
        CHECK(!irq[ch]);                          // reading STATUS clears INTRQ
        if (st & BM_ACTIVE) bm_out8(p, 0, 0);
        return st;
    }
};

void bmdma_simple_rw() {
    Rig r;
    r.prd(0, 0x1000, 512 | PRDT_EOT);
    memset(&r.ram[0x1000], 0x55, 512);
    CHECK(r.dma(PRI, 0xCA, 0, 1) == BM_INTR);
    CHECK(!(r.in8(PRI, 7) & (DF | ERR)));
    memset(&r.ram[0x1000], 0xAA, 512);
    CHECK(r.dma(PRI, 0xCA, 1, 1) == BM_INTR);
    memset(&r.ram[0x1000], 0, 512);
    CHECK(r.dma(PRI, 0xC8, 0, 1) == BM_INTR);
    bool ok = true;
    for (int i = 0; i < 512; ++i) ok = ok && r.ram[0x1000 + i] == 0x55;
    CHECK(ok);
    CHECK(r.dma(PRI, 0xC8, 1, 1) == BM_INTR);
    ok = true;
    for (int i = 0; i < 512; ++i) ok = ok && r.ram[0x1000 + i] == 0xAA && r.disk[512 + i] == 0xAA;
    CHECK(ok);
}

// PRD smaller than the transfer: neither INTR nor ACTIVE; equal: INTR;
// larger: INTR and ACTIVE.  Stopping right after the start keeps INTR.
void bmdma_various_prdts() {
    int bad = 0;
    for (unsigned sectors = 1; sectors <= 256; sectors *= 2) {
        Rig r;
        for (uint32_t size = 0; size < 65536; size += 256) {
            const uint32_t req = sectors * 512;
            uint32_t prd_size = size & 0xFFFE;
            if (!prd_size) prd_size = 65536;
            uint8_t want, want_abort;
            if (prd_size < req)       { want = 0; want_abort = 0; }
            else if (prd_size == req) { want = BM_INTR; want_abort = BM_INTR; }
            else                      { want = BM_ACTIVE | BM_INTR; want_abort = BM_INTR; }
            r.prd(0, 0, size | PRDT_EOT);
            const uint8_t got = r.dma(PRI, 0xC8, 0, sectors & 0xFF);
            if (got != want || (r.in8(PRI, 7) & (DF | ERR))) {
                if (++bad < 5) printf("  sectors %u prd %u: status %02X, expected %02X\n", sectors, prd_size, got, want);
            }
            const uint8_t got_a = r.dma(PRI, 0xC8, 0, sectors & 0xFF, true);
            if (got_a != want_abort || (r.in8(PRI, 7) & (DF | ERR))) {
                if (++bad < 5) printf("  sectors %u prd %u abort: status %02X, expected %02X\n", sectors, prd_size, got_a, want_abort);
            }
        }
    }
    CHECK(bad == 0);
}

void identify() {
    Rig r;
    r.out8(PRI, 6, 0);
    r.out8(PRI, 7, 0xEC);
    CHECK((r.in8(PRI, 6) & DEVBIT) == 0);
    uint16_t w[256];
    int bad = 0;
    for (int i = 0; i < 256; ++i) {
        const uint8_t s = r.in8(PRI, 7);
        if ((s & (DRDY | DRQ)) != (DRDY | DRQ) || (s & (BSY | DF | ERR))) ++bad;
        w[i] = r.in16(PRI);
    }
    CHECK(bad == 0);
    const uint8_t s = r.in8(PRI, 7);
    CHECK((s & DRDY) && !(s & (BSY | DF | ERR | DRQ)));
    // Serial number (words 10-19) and firmware revision (23-26): ATA strings,
    // two characters per word, high byte first, space padded.
    char serial[21] = {}, fw[9] = {};
    for (int i = 0; i < 10; ++i) { serial[2 * i] = char(w[10 + i] >> 8); serial[2 * i + 1] = char(w[10 + i]); }
    for (int i = 0; i < 4; ++i) { fw[2 * i] = char(w[23 + i] >> 8); fw[2 * i + 1] = char(w[23 + i]); }
    CHECK(serial[19] == ' ' && serial[0] != ' ');
    CHECK(fw[0] != ' ');
}

// EXECUTE DEVICE DIAGNOSTIC runs on both devices whichever is selected,
// and leaves device 0 selected (the qtest issues it with device 1 selected).
void diagnostic() {
    Rig r;
    r.out8(PRI, 6, DEVBIT);
    CHECK(r.in8(PRI, 6) & DEVBIT);
    r.out8(PRI, 7, 0x90);
    CHECK((r.in8(PRI, 6) & DEVBIT) == 0);
    CHECK(r.in8(PRI, 1) == 0x01);                 // device 0 passed, device 1 passed
    CHECK(r.irq[0]);
    const uint8_t s = r.in8(PRI, 7);
    CHECK((s & DRDY) && !(s & (BSY | DRQ | ERR)));
}

void flush() {
    Rig r;
    r.out8(PRI, 6, 0);
    r.out8(PRI, 7, 0xE7);
    const uint8_t s = r.in8(PRI, 7);
    CHECK((s & DRDY) && !(s & (BSY | DRQ | ERR)));
    // No device on the secondary channel: the command goes nowhere, no hang.
    r.out8(SEC, 6, 0);
    r.out8(SEC, 7, 0xE7);
    CHECK(!(r.in8(SEC, 7) & (BSY | DRQ)));
    // The DVD drive (a PACKET device) aborts it.
    r.out8(DVD, 6, DVD.dev);
    r.out8(DVD, 7, 0xE7);
    const uint8_t d = r.in8(DVD, 7);
    CHECK(!(d & (BSY | DRQ)));
}

void read10_packet(uint16_t (&pkt)[6], uint32_t lba, uint16_t nblocks) {
    uint8_t b[12] = {0x28, 0, uint8_t(lba >> 24), uint8_t(lba >> 16), uint8_t(lba >> 8), uint8_t(lba), 0,
                     uint8_t(nblocks >> 8), uint8_t(nblocks), 0, 0, 0};
    for (int i = 0; i < 6; ++i) pkt[i] = uint16_t(b[2 * i] | b[2 * i + 1] << 8);
}

// ATAPI READ(10) by PIO with a byte count limit of 5120: DRQ blocks of the
// limit, an interrupt before each, a final completion interrupt.
void cdrom_pio(unsigned nblocks) {
    Rig r;
    const uint16_t limit = 5120;
    r.out8(DVD, 6, DVD.dev);
    r.out8(DVD, 4, limit & 0xFF);
    r.out8(DVD, 5, limit >> 8);
    r.out8(DVD, 7, 0xA0);
    uint8_t s = r.in8(DVD, 7);
    CHECK((s & (DRQ | DRDY)) == (DRQ | DRDY) && !(s & (ERR | DF | BSY)));
    uint16_t pkt[6];
    read10_packet(pkt, 0, uint16_t(nblocks));
    for (uint16_t w : pkt) r.out16(DVD, w);
    const size_t rxsize = size_t(2048) * nblocks;
    std::vector<uint8_t> rx(rxsize);
    size_t got = 0;
    int blocks = 0;
    while (got < rxsize && blocks < 1000) {
        CHECK(r.irq[0]);
        s = r.in8(DVD, 7);
        CHECK((s & (DRQ | DRDY)) == (DRQ | DRDY) && !(s & (ERR | DF | BSY)));
        const uint16_t bc = uint16_t(r.in8(DVD, 4) | r.in8(DVD, 5) << 8);
        const size_t want = rxsize - got < limit ? rxsize - got : limit;
        CHECK(bc == want);
        for (size_t j = 0; j < want / 2; ++j) {
            const uint16_t v = r.in16(DVD);
            rx[got + 2 * j] = uint8_t(v);
            rx[got + 2 * j + 1] = uint8_t(v >> 8);
        }
        got += want;
        ++blocks;
    }
    CHECK(r.irq[0]);                              // completion
    s = r.in8(DVD, 7);
    CHECK((s & DRDY) && !(s & (DRQ | ERR | DF | BSY)));
    CHECK(memcmp(rx.data(), r.disc.data(), rxsize) == 0);
}

void cdrom_dma() {
    Rig r;
    r.prd(0, 0x2000, 2048 | PRDT_EOT);
    uint16_t pkt[6];
    read10_packet(pkt, 0, 1);
    CHECK(r.dma(DVD, 0xA0, 0, 1, false, pkt) == BM_INTR);
    CHECK(memcmp(&r.ram[0x2000], r.disc.data(), 2048) == 0);
}

} // namespace

// SET FEATURES transfer mode on the DVD drive: kept (the DMA bus time
// follows it) and reported in IDENTIFY PACKET word 88.
void dvd_set_features() {
    Rig r;
    r.out8(DVD, 6, DVD.dev);
    r.out8(DVD, 1, 0x03);                     // set transfer mode
    r.out8(DVD, 2, 0x42);                     // Ultra DMA mode 2
    r.out8(DVD, 7, 0xEF);
    CHECK(r.ide.dvd.xfer_mode == 0x42);
    r.out8(DVD, 7, 0xA1);                     // IDENTIFY PACKET DEVICE
    uint16_t w[256];
    for (int i = 0; i < 256; ++i) w[i] = r.in16(DVD);
    CHECK(w[88] == (0x0007 | 0x0400));
}

// With a device clock, a DMA transfer ends (INTRQ, bus master IRQ, BSY
// clear) when its bus time is up, not when the bus master starts.
void dma_bus_time() {
    Rig r;
    uint64_t clock = 0;
    struct Seen { int device; uint8_t mode; uint32_t bytes; } seen{};
    r.ide.set_dma_timing(&clock, [](void* u, int device, uint8_t mode, uint32_t bytes) -> uint64_t {
        *static_cast<Seen*>(u) = { device, mode, bytes };
        return 100;
    }, &seen, &seen);
    uint16_t pkt[6];
    read10_packet(pkt, 0, 2);                 // READ(10) LBA 0, 2 blocks
    r.prd(0, 0x1000, PRDT_EOT | 4096);
    r.out8(DVD, 6, DVD.dev);
    r.bm_out8(DVD, 2, BM_INTR);
    r.bm_out32(DVD, 4, PRDT_AT);
    r.out8(DVD, 1, 0x01);                     // DMA
    r.out8(DVD, 4, 0x00); r.out8(DVD, 5, 0x10);
    r.out8(DVD, 7, 0xA0);
    for (int i = 0; i < 6; ++i) r.out16(DVD, pkt[i]);
    r.bm_out8(DVD, 0, uint8_t(BM_START | BM_WRITE));
    CHECK(seen.device == 1 && seen.bytes == 4096);
    CHECK(std::memcmp(&r.ram[0x1000], &r.disc[0], 4096) == 0);      // the data is in place
    CHECK((r.bm_in8(DVD, 2) & BM_INTR) == 0 && (r.in8(DVD, 7) & BSY));
    clock = 99;  r.ide.tick(clock);
    CHECK((r.bm_in8(DVD, 2) & BM_INTR) == 0 && !r.irq[0]);
    clock = 100; r.ide.tick(clock);
    CHECK((r.bm_in8(DVD, 2) & BM_INTR) && r.irq[0]);
    const uint8_t st = r.in8(DVD, 7);
    CHECK((st & DRDY) && !(st & (BSY | DRQ | ERR)));
}

// Hard disk mechanics (an approximation from the Seagate ST310014ACE
// manual): a PIO read's DRQ comes after the seek (1.2 + 33.4 d + 2.2 d^2
// ms over the LBA distance d of the capacity), half a revolution at
// 5,400 rpm and the sector's media time at 366 Mbit/s; a read that
// continues the previous one takes the media time only, one in the drive's
// cache (read before) none.
void hdd_mechanics() {
    Rig r;
    uint64_t clock = 0;
    r.ide.set_dma_timing(&clock, [](void*, int, uint8_t, uint32_t) -> uint64_t { return 1; }, nullptr, nullptr);
    r.ide.hdd.mech_model = true;
    auto read1 = [&](uint32_t lba) -> uint64_t {
        r.out8(PRI, 6, uint8_t(LBABIT | ((lba >> 24) & 0x0F)));
        r.out8(PRI, 2, 1);
        r.out8(PRI, 3, uint8_t(lba)); r.out8(PRI, 4, uint8_t(lba >> 8)); r.out8(PRI, 5, uint8_t(lba >> 16));
        r.out8(PRI, 7, 0x20);                     // READ SECTORS
        const uint64_t t0 = clock;
        if (r.ide.hdd.mech_model) CHECK(r.in8(PRI, 7) & BSY);
        while (!(r.in8(PRI, 7) & DRQ) && clock - t0 < 100000) { ++clock; r.ide.tick(clock); }
        for (int i = 0; i < 256; ++i) r.in16(PRI);
        return clock - t0;
    };
    const double tick_ms = 1000.0 / 716000.0;
    const double media = 512 * 8 / 366e6 * 1000, half_rev = 30000.0 / 5400.0;
    auto near = [&](uint64_t ticks, double ms) { return std::fabs(double(ticks) * tick_ms - ms) < 2 * tick_ms; };
    CHECK(near(read1(0), half_rev + media));                          // heads already there
    CHECK(near(read1(1), media));                                     // sequential
    const uint32_t far = r.ide.hdd.capacity / 2;
    const double d = double(far - 2) / r.ide.hdd.capacity;
    CHECK(near(read1(far), 1.2 + 33.4 * d + 2.2 * d * d + half_rev + media));
    // A read of sectors read before is a cache hit: no mechanical time.
    CHECK(read1(0) <= 1);
    // Without the model the data is there at once.
    r.ide.hdd.mech_model = false;
    CHECK(read1(7) == 0);
}

int main() {
    bmdma_simple_rw();
    bmdma_various_prdts();
    identify();
    diagnostic();
    flush();
    cdrom_pio(1);
    cdrom_pio(5120 * 4 / 2048);
    cdrom_dma();
    dvd_set_features();
    dma_bus_time();
    hdd_mechanics();
    printf("%s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
