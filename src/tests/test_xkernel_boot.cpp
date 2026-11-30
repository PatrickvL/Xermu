// test_xkernel_boot.cpp — boot the open Xbox kernel (oxkrnl/, doc/KERNEL.md)
// under the emulator and check its debug output (COM1) for milestones.
//
//   test_xkernel_boot [--kernel xboxkrnl.exe] [--xbe title.xbe | --dvd disc.iso | --selftest]
//                     [--steps N] [--expect text]...
//
// Without --xbe it builds a small XBE that calls a few kernel exports and
// HalReturnToFirmware, and checks the whole path: kernel start-up, the
// clock, the memory manager, the XBE loader, implemented exports and a
// stub.  With --xbe it boots that title, prints the kernel's output and
// passes once the title's entry point is called and every --expect text
// appeared.  --dvd puts a disc image in the DVD drive; without --xbe the
// kernel loads the disc's default.xbe itself.  --selftest runs the
// kernel's own tests (threads, waits, timers, DPCs, APCs, exceptions, the
// file systems) and passes when all of them do.

#include "xbox/xkernel_boot.hpp"
#include "../../oxkrnl/include/xboxkrnl/xbe.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifndef XERMU_KERNEL_IMAGE
#define XERMU_KERNEL_IMAGE ""
#endif

namespace {

std::string g_out;
bool g_echo = false;

void uart_sink(char c, void*) {
    if (c == '\r') return;
    g_out += c;
    if (g_echo) { putchar(c); fflush(stdout); }
}

void put32(std::vector<uint8_t>& v, size_t off, uint32_t x) { memcpy(&v[off], &x, 4); }

// A minimal retail XBE: headers at 0x10000, one section at 0x11000 with the
// code, the kernel thunk table (0x11800) and strings (0x11900).
std::vector<uint8_t> make_test_xbe() {
    constexpr uint32_t BASE = 0x10000, TEXT = 0x11000, THUNKS = 0x11800, STR1 = 0x11900, STR2 = 0x11940;
    std::vector<uint8_t> f(0x2000, 0);
    put32(f, 0x000, XBE_MAGIC);
    put32(f, 0x104, BASE);
    put32(f, 0x108, 0x1000);           // size of headers
    put32(f, 0x10C, 0x2000);           // size of image
    put32(f, 0x110, 0x178);            // size of image header
    put32(f, 0x118, BASE + 0x300);     // certificate (zeros)
    put32(f, 0x11C, 1);                // sections
    put32(f, 0x120, BASE + 0x180);     // section headers
    put32(f, 0x128, TEXT ^ XBE_XOR_EP_RETAIL);
    put32(f, 0x158, THUNKS ^ XBE_XOR_KT_RETAIL);
    // Section header.
    put32(f, 0x180 + 0x00, XBE_SECTION_PRELOAD | XBE_SECTION_EXECUTABLE | XBE_SECTION_WRITABLE);
    put32(f, 0x180 + 0x04, TEXT);
    put32(f, 0x180 + 0x08, 0x1000);
    put32(f, 0x180 + 0x0C, 0x1000);    // file offset
    put32(f, 0x180 + 0x10, 0x1000);
    put32(f, 0x180 + 0x14, BASE + 0x200);
    memcpy(&f[0x200], ".text", 6);

    // Kernel thunks: DbgPrint, KeQueryPerformanceCounter, XProfpGetData (a
    // profiling export that stays a stub), HalReturnToFirmware,
    // MmAllocateContiguousMemory.
    const uint32_t ords[] = {8, 126, 371, 49, 165, 0};
    for (int i = 0; i < 6; ++i) put32(f, 0x1800 + 4 * i, ords[i] ? (0x80000000u | ords[i]) : 0);
    const char* s1 = "xbe: hello from the title\n";
    const char* s2 = "xbe: contiguous memory at %08x\n";
    memcpy(&f[0x1900], s1, strlen(s1) + 1);
    memcpy(&f[0x1940], s2, strlen(s2) + 1);

    std::vector<uint8_t> code;
    auto b = [&](std::initializer_list<uint8_t> bytes) { code.insert(code.end(), bytes); };
    auto d = [&](uint32_t x) { for (int i = 0; i < 4; ++i) code.push_back((uint8_t)(x >> (8 * i))); };
    auto call_thunk = [&](int i) { b({0xFF, 0x15}); d(THUNKS + 4 * i); };
    b({0x68}); d(STR1); call_thunk(0); b({0x83, 0xC4, 0x04});   // DbgPrint(s1)
    call_thunk(1);                                                  // KeQueryPerformanceCounter()
    call_thunk(2);                                                  // XProfpGetData()
    b({0x68}); d(0x1000); call_thunk(4);                            // MmAllocateContiguousMemory(0x1000)
    b({0x50}); b({0x68}); d(STR2); call_thunk(0); b({0x83, 0xC4, 0x08});   // DbgPrint(s2, eax)
    b({0x6A, 0x02}); call_thunk(3);                                 // HalReturnToFirmware(2)
    b({0xEB, 0xFE});                                                // jmp $
    memcpy(&f[0x1000], code.data(), code.size());
    return f;
}

bool contains(const char* s) { return g_out.find(s) != std::string::npos; }

// A small FATX disk for the self-test: sector 0 holds a ****PARTINFO**** table
// and partition 1 (at LBA 8, 1 MiB) is a FATX volume with 512-byte clusters
// holding one file, "test.txt" = "Hello, FATX!\n".  Layout matches the kernel's
// FATX reader (superblock 0x1000, FAT16 padded to 0x1000, data at 0x2000).
std::vector<uint8_t> make_fatx_disk() {
    constexpr uint32_t PART_LBA = 8, PART_SECTORS = 2048;
    constexpr uint64_t PART_OFF = (uint64_t)PART_LBA * 512;   // 0x1000
    constexpr uint32_t CLUSTER_BYTES = 512, DATA_OFF = 0x2000;
    // The whole partition: the self-test writes all over it (writes past the end
    // of the image would be lost).
    std::vector<uint8_t> disk(PART_OFF + (uint64_t)PART_SECTORS * 512, 0);

    memcpy(&disk[0], "****PARTINFO****", 16);
    size_t e = 48;                                    // Magic[16] + Res0[32]
    memcpy(&disk[e], "XBOX DATA       ", 16);
    put32(disk, e + 16, 0x80000000u);                 // Flags = PE_PARTFLAGS_IN_USE
    put32(disk, e + 20, PART_LBA);
    put32(disk, e + 24, PART_SECTORS);
    put32(disk, e + 28, 0);

    // Superblock.
    put32(disk, PART_OFF + 0, 0x58544146u);           // 'FATX'
    put32(disk, PART_OFF + 4, 0x12345678u);           // VolumeID
    put32(disk, PART_OFF + 8, 1);                     // ClusterSize (sectors) -> 512-byte clusters
    put32(disk, PART_OFF + 12, 1);                    // RootDirCluster
    // FAT16 at partition offset 0x1000.
    auto fat16 = [&](uint32_t idx, uint16_t v) { memcpy(&disk[PART_OFF + 0x1000 + idx * 2], &v, 2); };
    fat16(0, 0xFFF8);                                 // reserved
    fat16(1, 0xFFFF);                                 // root dir: one cluster
    fat16(2, 0xFFFF);                                 // test.txt: one cluster
    // Root directory at cluster 1 (partition offset DATA_OFF).
    uint8_t* d = &disk[PART_OFF + DATA_OFF];
    d[0] = 8;                                         // name length
    d[1] = 0x20;                                      // FILE_ATTRIBUTE_ARCHIVE
    memcpy(&d[2], "test.txt", 8);
    for (int i = 10; i < 44; ++i) d[i] = 0xFF;        // pad the name field
    put32(disk, PART_OFF + DATA_OFF + 0x2C, 2);       // first cluster
    put32(disk, PART_OFF + DATA_OFF + 0x30, 13);      // file size
    // File data at cluster 2 (partition offset DATA_OFF + one cluster).
    memcpy(&disk[PART_OFF + DATA_OFF + CLUSTER_BYTES], "Hello, FATX!\n", 13);
    return disk;
}

// A hard disk for titles booted from a disc: the five partitions of a
// retail disk (1 data E:, 2 shell C:, 3-5 cache X: Y: Z:), small (16 MiB
// each) and freshly formatted FATX with 16 KiB clusters, as retail disks
// have (XAPI checks the cluster size), and empty roots.
std::vector<uint8_t> make_title_disk() {
    constexpr uint32_t PARTS = 5, PART_SECTORS = 32768, FIRST_LBA = 8, CLUSTER = 16384;
    constexpr uint32_t CLUSTERS = (PART_SECTORS * 512 - 0x1000) / CLUSTER;
    constexpr uint32_t FAT_BYTES = (CLUSTERS * 2 + 0xFFF) & ~0xFFFu;   // FAT16, padded to 4 KiB
    std::vector<uint8_t> disk((uint64_t)(FIRST_LBA + PARTS * PART_SECTORS) * 512, 0);
    memcpy(&disk[0], "****PARTINFO****", 16);
    const char* names[PARTS] = {"XBOX DATA       ", "XBOX SHELL      ", "XBOX GAME SWAP 1", "XBOX GAME SWAP 2",
                                "XBOX GAME SWAP 3"};
    for (uint32_t p = 0; p < PARTS; ++p) {
        const uint32_t lba = FIRST_LBA + p * PART_SECTORS;
        const size_t e = 48 + p * 32;
        memcpy(&disk[e], names[p], 16);
        put32(disk, e + 16, 0x80000000u);   // PE_PARTFLAGS_IN_USE
        put32(disk, e + 20, lba);
        put32(disk, e + 24, PART_SECTORS);
        const size_t off = (size_t)lba * 512;
        put32(disk, off + 0, 0x58544146u);   // 'FATX'
        put32(disk, off + 4, 0x10000000u + p);
        put32(disk, off + 8, CLUSTER / 512);
        put32(disk, off + 12, 1);            // root directory at cluster 1
        const uint16_t fat[2] = {0xFFF8, 0xFFFF};
        memcpy(&disk[off + 0x1000], fat, sizeof fat);
        memset(&disk[off + 0x1000 + FAT_BYTES], 0xFF, CLUSTER);   // empty root directory
    }
    return disk;
}

// A small XDVDFS disc for the self-test (48 sectors of 2048 bytes): the
// volume descriptor at sector 32, the root directory at 33 with
//   media\        directory at sector 34, holding readme.txt (sector 40, 7 bytes)
//   big.bin       5000 bytes at sector 41, byte i = (i * 7 + 3) & 0xFF
//   test.txt      "Hello, XDVDFS!\n" at sector 44
// Directories are binary trees: "MEDIA" is the root node, "BIG.BIN" its left
// child, "TEST.TXT" its right one (entries compare upper-cased).
std::vector<uint8_t> make_xdvdfs_disc() {
    constexpr uint32_t SECTOR = 2048, SECTORS = 48;
    std::vector<uint8_t> disc((size_t)SECTORS * SECTOR, 0);
    auto put16 = [&](size_t off, uint16_t v) { memcpy(&disc[off], &v, 2); };
    const char* magic = "MICROSOFT*XBOX*MEDIA";
    const size_t vd = 32 * SECTOR;
    memcpy(&disc[vd], magic, 20);
    put32(disc, vd + 20, 33);              // root directory sector
    put32(disc, vd + 24, SECTOR);          // root directory size
    put32(disc, vd + 28, 0x2A3B4C5Du);     // timestamp (FILETIME), low
    put32(disc, vd + 32, 0x01C0FFEEu);     // high
    memcpy(&disc[vd + 0x7EC], magic, 20);
    // One directory entry at `off`; returns the offset after it (4-aligned).
    auto dirent = [&](size_t off, uint16_t left, uint16_t right, uint32_t sector, uint32_t size, uint8_t attr,
                      const char* name) {
        const size_t n = strlen(name);
        put16(off, left);
        put16(off + 2, right);
        put32(disc, off + 4, sector);
        put32(disc, off + 8, size);
        disc[off + 12] = attr;
        disc[off + 13] = (uint8_t)n;
        memcpy(&disc[off + 14], name, n);
        return (off + 14 + n + 3) & ~(size_t)3;
    };
    const size_t root = 33 * SECTOR, media = 34 * SECTOR;
    memset(&disc[root], 0xFF, SECTOR);
    memset(&disc[media], 0xFF, SECTOR);
    dirent(root + 0, 20 / 4, 44 / 4, 34, SECTOR, 0x10, "media");   // 20 bytes
    dirent(root + 20, 0, 0, 41, 5000, 0x20, "big.bin");            // 24 bytes
    dirent(root + 44, 0, 0, 44, 15, 0x20, "test.txt");
    dirent(media + 0, 0, 0, 40, 7, 0x01, "readme.txt");
    memcpy(&disc[40 * SECTOR], "Readme\n", 7);
    for (uint32_t i = 0; i < 5000; ++i) disc[41 * SECTOR + i] = (uint8_t)((i * 7 + 3) & 0xFF);
    memcpy(&disc[44 * SECTOR], "Hello, XDVDFS!\n", 15);
    return disc;
}

}  // namespace

int main(int argc, char** argv) {
    std::string kernel = XERMU_KERNEL_IMAGE, xbe, dvd;
    uint64_t steps = 400'000'000;
    bool selftest = false;
    std::vector<std::string> expect;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--kernel") && i + 1 < argc) kernel = argv[++i];
        else if (!strcmp(argv[i], "--xbe") && i + 1 < argc) xbe = argv[++i];
        else if (!strcmp(argv[i], "--dvd") && i + 1 < argc) dvd = argv[++i];
        else if (!strcmp(argv[i], "--steps") && i + 1 < argc) steps = strtoull(argv[++i], nullptr, 0);
        else if (!strcmp(argv[i], "--selftest")) selftest = true;
        else if (!strcmp(argv[i], "--expect") && i + 1 < argc) expect.push_back(argv[++i]);
        else {
            fprintf(stderr, "usage: %s [--kernel xboxkrnl.exe] [--xbe title.xbe | --dvd disc.iso | --selftest] [--steps N] "
                            "[--expect text]...\n",
                    argv[0]);
            return 2;
        }
    }
    if (kernel.empty()) {
        printf("no kernel image (configure with the kernel build on)\n");
        return 77;
    }
    const bool synthetic = xbe.empty() && dvd.empty() && !selftest;
    std::string tmp_xbe;
    if (synthetic) {
        tmp_xbe = "test_xkernel_boot.xbe";
        std::vector<uint8_t> f = make_test_xbe();
        FILE* fp = fopen(tmp_xbe.c_str(), "wb");
        if (!fp || fwrite(f.data(), 1, f.size(), fp) != f.size()) { printf("cannot write %s\n", tmp_xbe.c_str()); return 1; }
        fclose(fp);
        xbe = tmp_xbe;
    }
    g_echo = true;

    xbox::XboxSystem sys;
    xbox::BootConfig cfg;
    cfg.kernel_path = kernel;
    cfg.xbe_path = xbe;
    cfg.dvd_path = dvd;   // without --xbe the kernel starts the disc's default.xbe
    if (!xbox::boot_xkernel(sys, cfg)) return 1;
    sys.hw->uart.sink = uart_sink;
    std::vector<uint8_t> fatx_disk, dvd_disc;
    if (selftest) {   // XkBootInfo.flags, at EBX
        uint32_t info = sys.exec->ctx.gp[GP_EBX], flags;
        memcpy(&flags, sys.exec->ram + info + 12, 4);
        flags |= XK_BOOT_SELFTEST;
        memcpy(sys.exec->ram + info + 12, &flags, 4);

        // Attach a FATX disk for the file-system self-test.
        fatx_disk = make_fatx_disk();
        sys.hw->ide.primary.image_data = fatx_disk.data();
        sys.hw->ide.primary.image_size = fatx_disk.size();
        // And an XDVDFS disc in the DVD drive for the CD-ROM self-test.
        dvd_disc = make_xdvdfs_disc();
        sys.hw->ide.secondary.attach_disc(dvd_disc.data(), dvd_disc.size());
    } else if (!synthetic) {
        // A title: give it a formatted hard disk to mount its drives on.
        fatx_disk = make_title_disk();
        sys.hw->ide.primary.image_data = fatx_disk.data();
        sys.hw->ide.primary.image_size = fatx_disk.size();
    }

    // Run until the kernel stops (HLT with interrupts off) or the budget ends.
    uint64_t done = 0;
    constexpr uint64_t SLICE = 2'000'000;
    while (done < steps) {
        sys.exec->ctx.halted = false;
        RunExit why = sys.exec->run(sys.exec->ctx.eip, SLICE);
        done += SLICE;
        if (why == RunExit::halted && !sys.exec->ctx.virtual_if) break;
        if (contains("HalReturnToFirmware") || contains("panic") || contains("[selftest] done")) break;
    }
    printf("\n[test] stopped at EIP=%08X after <= %llu steps\n", sys.exec->ctx.eip, (unsigned long long)done);
    sys.shutdown();
    if (!tmp_xbe.empty()) remove(tmp_xbe.c_str());

    const char* milestones_title[] = {
        "xboxkrnl: open Xbox kernel", "debug output on COM1", "[ki] GDT, IDT and TSS loaded", " MB RAM, ",
        "[hal] pci 0:", "[ke] clock running",
    };
    const char* milestones_synthetic[] = {
        "[xe] retail XBE: entry 00011000, 5 kernel thunks resolved, 0 unknown",
        "xbe: hello from the title",
        "xboxkrnl: unimplemented 371 XProfpGetData",
        "xbe: contiguous memory at 8",
        "[hal] HalReturnToFirmware(2)",
    };
    int failed = 0;
    for (const char* m : milestones_title)
        if (!contains(m)) { printf("[test] missing: %s\n", m); ++failed; }
    if (!selftest && !contains("[xe] calling XBE entry point")) { printf("[test] missing: the XBE entry point\n"); ++failed; }
    for (const std::string& m : expect)
        if (!contains(m.c_str())) { printf("[test] missing: %s\n", m.c_str()); ++failed; }
    if (selftest && (!contains("[selftest] done") || !contains(" passed, 0 failed") || contains("panic"))) {
        printf("[test] the self-test did not pass\n");
        ++failed;
    }
    if (synthetic) {
        for (const char* m : milestones_synthetic)
            if (!contains(m)) { printf("[test] missing: %s\n", m); ++failed; }
        // The clock must have ticked while start-up waited for it.
        size_t p = g_out.find("KeTickCount=");
        if (p == std::string::npos || atoi(g_out.c_str() + p + 12) < 10) { printf("[test] the clock did not tick\n"); ++failed; }
        if (contains("panic")) { printf("[test] kernel panic\n"); ++failed; }
    }
    printf("[test] %s\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
