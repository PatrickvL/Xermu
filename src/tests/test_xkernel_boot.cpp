// test_xkernel_boot.cpp — boot the open Xbox kernel (oxkrnl/, doc/design/oxkrnl.md)
// under the emulator and check its debug output (COM1) for milestones.
//
//   test_xkernel_boot [--kernel xboxkrnl.exe] [--xbe title.xbe | --dvd disc.iso | --selftest | --quick-reboot]
//                     [--steps N] [--device-ticks N] [--ram MB] [--encoder conexant|focus|xcalibur] [--expect text]... [--expect-frames N]
//
// Without --xbe it builds a small XBE that calls a few kernel exports and
// HalReturnToFirmware, and checks the whole path: kernel start-up, the
// clock, the memory manager, the XBE loader, implemented exports and a
// stub.  With --xbe it boots that title, prints the kernel's output and
// passes once the title's entry point is called and every --expect text
// appeared.  --dvd puts a disc image in the DVD drive; without --xbe the
// kernel loads the disc's default.xbe itself.  --selftest runs the
// kernel's own tests (threads, waits, timers, DPCs, APCs, exceptions, the
// file systems) and passes when all of them do.  --quick-reboot boots a
// disc whose XBE persists a launch data page naming itself and a saved
// frame buffer, then quick-reboots (HalReturnToFirmware(2)); it passes when
// the kernel starts again, loads the XBE from the disc and the page and the
// frame buffer kept their addresses and contents.  --expect-frames N also
// requires the title to present N frames: N writes of the NV2A's scan-out
// address (PCRTC_START, which D3D's vblank handler sets on every present,
// to the same buffer when the title copies instead of flipping; the
// display mode set counts as one), and stops once it has; it then also
// checks that the GPU pusher's view of instance memory (from guest RAM, as
// its shader reads it) agrees with the PRAMIN window's, over the whole MB:
// a title that runs here on the CPU pusher can otherwise stall on the GPU
// pusher, whose RAMHT and DMA objects would not be where D3D wrote them.  --ram sets the RAM size (64 or 128 MB; default 64, a retail
// console's).  --press S:B[:N] holds controller 1's button B from million
// instruction S for N million (default 10), as xermu_capture's --press
// with its default step size: a b x y black white lt rt up down left right
// start back lthumb rthumb; repeatable.

#include "systems/microsoft/xbox/xkernel_boot.hpp"
#include "../../oxkrnl/include/xboxkrnl/xbe.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

struct Press { uint64_t from, to; int analog; uint16_t buttons; };
// The front panel and the A/V connector at a step: eject, power, av=PACK.
struct Panel { uint64_t at; std::string action; bool done; };

// "S:B[:N]" (S and N in millions of instructions).
bool parse_press(const std::string& v, Press& p) {
    static const struct { const char* name; int analog; uint16_t buttons; } kButtons[] = {
        {"a", 0, 0}, {"b", 1, 0}, {"x", 2, 0}, {"y", 3, 0}, {"black", 4, 0}, {"white", 5, 0},
        {"lt", 6, 0}, {"rt", 7, 0},
        {"up", -1, device::usb::XPAD_DPAD_UP}, {"down", -1, device::usb::XPAD_DPAD_DOWN},
        {"left", -1, device::usb::XPAD_DPAD_LEFT}, {"right", -1, device::usb::XPAD_DPAD_RIGHT},
        {"start", -1, device::usb::XPAD_START}, {"back", -1, device::usb::XPAD_BACK},
        {"lthumb", -1, device::usb::XPAD_LEFT_THUMB}, {"rthumb", -1, device::usb::XPAD_RIGHT_THUMB},
    };
    const size_t c1 = v.find(':');
    if (c1 == std::string::npos) return false;
    const size_t c2 = v.find(':', c1 + 1);
    const std::string name = v.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1);
    const uint64_t step = strtoull(v.substr(0, c1).c_str(), nullptr, 10);
    const uint64_t len = c2 == std::string::npos ? 10u : strtoull(v.substr(c2 + 1).c_str(), nullptr, 10);
    p.from = step * 1'000'000;
    p.to = (step + len) * 1'000'000;
    for (const auto& b : kButtons)
        if (name == b.name) { p.analog = b.analog; p.buttons = b.buttons; return true; }
    return false;
}

}  // namespace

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

// The quick reboot test's XBE (same layout).  Without a launch data page it
// allocates one naming the disc's default.xbe (itself), with a mark in its
// data, persists it, saves a frame buffer with a mark (AvSetSavedDataAddress)
// and quick-reboots; started again with a launch data page, it prints the
// page, its mark, the saved frame buffer and its mark, and halts.
std::vector<uint8_t> make_reboot_test_xbe() {
    std::vector<uint8_t> f = make_test_xbe();
    constexpr uint32_t THUNKS = 0x11800, PATH = 0x11900, STR1 = 0x11940, STR2 = 0x11980, STR3 = 0x119C0;
    // DbgPrint, HalReturnToFirmware, MmAllocateContiguousMemory, LaunchDataPage,
    // MmPersistContiguousMemory, AvSetSavedDataAddress, AvGetSavedDataAddress.
    const uint32_t ords[] = {8, 49, 165, 164, 178, 4, 1, 0};
    for (int i = 0; i < 8; ++i) put32(f, 0x1800 + 4 * i, ords[i] ? (0x80000000u | ords[i]) : 0);
    memset(&f[0x1900], 0, 0x700);
    const char* strs[] = {"\\Device\\CdRom0;default.xbe", "xbe: launch data page %08x, frame buffer %08x\n",
                          "xbe: relaunched, launch data page %08x data %08x\n",
                          "xbe: saved frame buffer %08x holds %08x\n"};
    const uint32_t at[] = {PATH, STR1, STR2, STR3};
    for (int i = 0; i < 4; ++i) memcpy(&f[at[i] - 0x10000], strs[i], strlen(strs[i]) + 1);

    std::vector<uint8_t> code;
    auto b = [&](std::initializer_list<uint8_t> bytes) { code.insert(code.end(), bytes); };
    auto d = [&](uint32_t x) { for (int i = 0; i < 4; ++i) code.push_back((uint8_t)(x >> (8 * i))); };
    auto call_thunk = [&](int i) { b({0xFF, 0x15}); d(THUNKS + 4 * i); };
    b({0xA1}); d(THUNKS + 12); b({0x8B, 0x00});            // mov eax, [&LaunchDataPage]; mov eax, [eax]
    b({0x85, 0xC0, 0x0F, 0x85}); const size_t jnz = code.size(); d(0);   // test eax, eax; jnz relaunched
    b({0x68}); d(0x1000); call_thunk(2); b({0x89, 0xC3});   // ebx = MmAllocateContiguousMemory(0x1000)
    b({0x8B, 0x0D}); d(THUNKS + 12); b({0x89, 0x19});        // LaunchDataPage = ebx
    b({0xC7, 0x83}); d(0x400); d(0xC0FFEE01);                // [ebx + 0x400] = mark (LaunchData)
    b({0xFC, 0x8D, 0x7B, 0x08, 0xBE}); d(PATH);              // cld; edi = ebx + 8 (szLaunchPath); esi = path
    b({0xB9}); d((uint32_t)strlen(strs[0]) + 1); b({0xF3, 0xA4});   // rep movsb
    b({0x6A, 0x01, 0x68}); d(0x1000); b({0x53}); call_thunk(4);     // MmPersistContiguousMemory(ebx, 0x1000, TRUE)
    b({0x68}); d(0x2000); call_thunk(2); b({0x89, 0xC6});   // esi = MmAllocateContiguousMemory(0x2000)
    b({0xC7, 0x06}); d(0xFB0000FB);                          // [esi] = mark
    b({0x56}); call_thunk(5);                                // AvSetSavedDataAddress(esi)
    b({0x56, 0x53, 0x68}); d(STR1); call_thunk(0); b({0x83, 0xC4, 0x0C});   // DbgPrint(STR1, ebx, esi)
    b({0x6A, 0x02}); call_thunk(1); b({0xEB, 0xFE});         // HalReturnToFirmware(2)
    const uint32_t rel = (uint32_t)(code.size() - (jnz + 4));
    memcpy(&code[jnz], &rel, 4);
    b({0x89, 0xC3, 0xFF, 0xB3}); d(0x400); b({0x53, 0x68}); d(STR2); call_thunk(0); b({0x83, 0xC4, 0x0C});
    call_thunk(6); b({0xFF, 0x30, 0x50, 0x68}); d(STR3); call_thunk(0); b({0x83, 0xC4, 0x0C});
    b({0x6A, 0x00}); call_thunk(1); b({0xEB, 0xFE});         // HalReturnToFirmware(0)
    memset(&f[0x1000], 0, 0x800);
    memcpy(&f[0x1000], code.data(), code.size());
    return f;
}

// The SMC events test's XBE (same layout).  It registers a shutdown
// notification (which prints a line), then every 10 ms reads
// HalReadSMCTrayState and AvSendTVEncoderOption(AV_QUERY_AV_CAPABILITIES)
// and prints the three values whenever one of them changed.
std::vector<uint8_t> make_smc_test_xbe() {
    std::vector<uint8_t> f = make_test_xbe();
    constexpr uint32_t THUNKS = 0x11800, STR_EV = 0x11900, STR_SD = 0x11940, STATE = 0x11A00, COUNT = 0x11A04,
                       AV = 0x11A08, PREV = 0x11A0C /* 3 dwords */, INTERVAL = 0x11A18, REG = 0x11A20;
    // DbgPrint, HalReadSMCTrayState, AvSendTVEncoderOption, KeDelayExecutionThread,
    // HalRegisterShutdownNotification.
    const uint32_t ords[] = {8, 9, 2, 99, 47, 0};
    memset(&f[0x1800], 0, 0x800);
    for (int i = 0; i < 6; ++i) put32(f, 0x1800 + 4 * i, ords[i] ? (0x80000000u | ords[i]) : 0);
    const char* ev = "xbe: smc tray %02x count %u av %08x\n";
    const char* sd = "xbe: shutdown notification\n";
    memcpy(&f[STR_EV - 0x10000], ev, strlen(ev) + 1);
    memcpy(&f[STR_SD - 0x10000], sd, strlen(sd) + 1);
    memset(&f[PREV - 0x10000], 0xFF, 12);                    // nothing printed yet
    put32(f, INTERVAL - 0x10000, uint32_t(-100000));         // 10 ms, relative
    put32(f, INTERVAL - 0x10000 + 4, 0xFFFFFFFFu);

    std::vector<uint8_t> code;
    auto b = [&](std::initializer_list<uint8_t> bytes) { code.insert(code.end(), bytes); };
    auto d = [&](uint32_t x) { for (int i = 0; i < 4; ++i) code.push_back((uint8_t)(x >> (8 * i))); };
    auto call_thunk = [&](int i) { b({0xFF, 0x15}); d(THUNKS + 4 * i); };
    auto jcc8 = [&](uint8_t op) { b({op, 0}); return code.size() - 1; };   // patched by `here`
    auto here = [&](size_t at) { code[at] = (uint8_t)(code.size() - (at + 1)); };
    const uint32_t vars[3] = {STATE, COUNT, AV};
    b({0x6A, 0x01, 0x68}); d(REG); call_thunk(4);             // HalRegisterShutdownNotification(&reg, TRUE)
    const size_t loop = code.size();
    b({0x68}); d(COUNT); b({0x68}); d(STATE); call_thunk(1);  // HalReadSMCTrayState(&state, &count)
    b({0x68}); d(AV); b({0x6A, 0x00, 0x6A, 0x06, 0x6A, 0x00}); call_thunk(2);   // AvSendTVEncoderOption(0, 6, 0, &av)
    size_t to_print[2];
    for (int i = 0; i < 3; ++i) {                             // any value changed?
        b({0xA1}); d(vars[i]); b({0x3B, 0x05}); d(PREV + 4 * i);
        if (i < 2) to_print[i] = jcc8(0x75);                  // jne print
    }
    const size_t to_delay = jcc8(0x74);                       // je delay
    here(to_print[0]); here(to_print[1]);
    b({0xFF, 0x35}); d(AV); b({0xFF, 0x35}); d(COUNT); b({0xFF, 0x35}); d(STATE);
    b({0x68}); d(STR_EV); call_thunk(0); b({0x83, 0xC4, 0x10});   // DbgPrint(ev, state, count, av)
    for (int i = 0; i < 3; ++i) { b({0xA1}); d(vars[i]); b({0xA3}); d(PREV + 4 * i); }
    here(to_delay);
    b({0x68}); d(INTERVAL); b({0x6A, 0x00, 0x6A, 0x00}); call_thunk(3);   // KeDelayExecutionThread(KernelMode, FALSE, &10 ms)
    b({0xE9}); d((uint32_t)(loop - (code.size() + 4)));       // jmp loop
    const uint32_t routine = 0x11000 + (uint32_t)code.size();  // the notification: DbgPrint(sd); ret 4
    b({0x68}); d(STR_SD); call_thunk(0); b({0x83, 0xC4, 0x04, 0xC2, 0x04, 0x00});
    put32(f, REG - 0x10000, routine);                         // HAL_SHUTDOWN_REGISTRATION: routine, priority 0
    memset(&f[0x1000], 0, 0x800);
    memcpy(&f[0x1000], code.data(), code.size());
    return f;
}

// An XDVDFS disc holding one file, default.xbe.
std::vector<uint8_t> make_xbe_disc(const std::vector<uint8_t>& xbe) {
    constexpr uint32_t SECTOR = 2048, FILE_SECTOR = 34;
    std::vector<uint8_t> disc(FILE_SECTOR * SECTOR + ((xbe.size() + SECTOR - 1) / SECTOR) * SECTOR, 0);
    const char* magic = "MICROSOFT*XBOX*MEDIA";
    const size_t vd = 32 * SECTOR, root = 33 * SECTOR;
    memcpy(&disc[vd], magic, 20);
    put32(disc, vd + 20, 33);
    put32(disc, vd + 24, SECTOR);
    memcpy(&disc[vd + 0x7EC], magic, 20);
    memset(&disc[root], 0xFF, SECTOR);
    const char* name = "default.xbe";
    memset(&disc[root], 0, 4);   // no left or right subtree
    put32(disc, root + 4, FILE_SECTOR);
    put32(disc, root + 8, (uint32_t)xbe.size());
    disc[root + 12] = 0x20;
    disc[root + 13] = (uint8_t)strlen(name);
    memcpy(&disc[root + 14], name, strlen(name));
    memcpy(&disc[FILE_SECTOR * SECTOR], xbe.data(), xbe.size());
    return disc;
}

bool contains(const char* s) { return g_out.find(s) != std::string::npos; }
// What the kernel prints when it panics (oxkrnl/src/debug.cpp).  Not just
// "panic": the kernel test suite's first test is called "panic".
constexpr const char* KERNEL_PANIC = "xboxkrnl panic:";
size_t count(const char* s) {
    size_t n = 0;
    for (size_t p = g_out.find(s); p != std::string::npos; p = g_out.find(s, p + 1)) ++n;
    return n;
}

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

// A small XDVDFS disc for the self-test (48 sectors of 2048 bytes): the
// volume descriptor at sector 32, the root directory at 33 with
//   media\        directory at sector 34, holding readme.txt (sector 40, 7 bytes)
//   big.bin       5000 bytes at sector 41, byte i = (i * 7 + 3) & 0xFF
//   test.txt      "Hello, XDVDFS!\n" at sector 44
// Directories are binary trees: "MEDIA" is the root node, "BIG.BIN" its left
// child, "TEST.TXT" its right one (entries compare upper-cased).
std::vector<uint8_t> make_xdvdfs_disc(const char* test_txt = "Hello, XDVDFS!\n") {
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
    memcpy(&disc[44 * SECTOR], test_txt, 15);
    return disc;
}

}  // namespace

int main(int argc, char** argv) {
    std::string kernel = XERMU_KERNEL_IMAGE, xbe, dvd;
    uint64_t steps = 400'000'000;
    uint64_t stop_ticks = 0;
    bool selftest = false, quick_reboot = false, smc_events = false;
    std::vector<Panel> panel;
    std::vector<std::string> expect;
    uint32_t expect_frames = 0, ram_mb = 0, tlb_entries = 0;
    systems::xbox::Board board = systems::xbox::Board::Auto;
    long long boot_unix = 0;   // --boot-time
    const char* ram_dump = nullptr;   // --ram-dump
    systems::xbox::VideoEncoder encoder = systems::xbox::VideoEncoder::Conexant;
    std::vector<Press> presses;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--kernel") && i + 1 < argc) kernel = argv[++i];
        else if (!strcmp(argv[i], "--xbe") && i + 1 < argc) xbe = argv[++i];
        else if (!strcmp(argv[i], "--dvd") && i + 1 < argc) dvd = argv[++i];
        else if (!strcmp(argv[i], "--steps") && i + 1 < argc) steps = strtoull(argv[++i], nullptr, 0);
        // Stop once device time reaches N ticks (checked per slice, within the
        // step budget): runs compared at the same guest time, not the same steps.
        else if (!strcmp(argv[i], "--device-ticks") && i + 1 < argc) stop_ticks = strtoull(argv[++i], nullptr, 0);
        else if (!strcmp(argv[i], "--tlb-entries") && i + 1 < argc) tlb_entries = uint32_t(strtoul(argv[++i], nullptr, 0));
        else if (!strcmp(argv[i], "--selftest")) selftest = true;
        else if (!strcmp(argv[i], "--quick-reboot")) quick_reboot = true;
        else if (!strcmp(argv[i], "--smc-events")) smc_events = true;
        else if (!strcmp(argv[i], "--panel") && i + 1 < argc) {
            const std::string v = argv[++i];
            const size_t c = v.find(':');
            uint8_t pack = 0;
            if (c == std::string::npos ||
                !(v.substr(c + 1) == "eject" || v.substr(c + 1) == "power" ||
                  (v.compare(c + 1, 3, "av=") == 0 && chip::pic16lc_smc::av_pack_from_name(v.c_str() + c + 4, pack)))) {
                fprintf(stderr, "bad --panel %s\n", v.c_str());
                return 2;
            }
            panel.push_back({strtoull(v.substr(0, c).c_str(), nullptr, 10) * 1'000'000, v.substr(c + 1), false});
        }
        else if (!strcmp(argv[i], "--expect") && i + 1 < argc) expect.push_back(argv[++i]);
        else if (!strcmp(argv[i], "--expect-frames") && i + 1 < argc) expect_frames = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ram") && i + 1 < argc) ram_mb = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--board") && i + 1 < argc) {
            if (!systems::xbox::parse_board(argv[++i], board)) { fprintf(stderr, "bad --board\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--boot-time") && i + 1 < argc) boot_unix = strtoll(argv[++i], nullptr, 10);
        else if (!strcmp(argv[i], "--ram-dump") && i + 1 < argc) ram_dump = argv[++i];
        else if (!strcmp(argv[i], "--press") && i + 1 < argc) {
            Press p{};
            if (!parse_press(argv[++i], p)) { fprintf(stderr, "bad --press %s\n", argv[i]); return 2; }
            presses.push_back(p);
        }
        else if (!strcmp(argv[i], "--encoder") && i + 1 < argc) {
            const char* e = argv[++i];
            if (!strcmp(e, "focus")) encoder = systems::xbox::VideoEncoder::Focus;
            else if (!strcmp(e, "xcalibur")) encoder = systems::xbox::VideoEncoder::Xcalibur;
            else encoder = systems::xbox::VideoEncoder::Conexant;
        }
        else {
            fprintf(stderr, "usage: %s [--kernel xboxkrnl.exe] [--xbe title.xbe | --dvd disc.iso | --selftest | --quick-reboot] [--steps N] [--device-ticks N] "
                            "[--ram MB] [--boot-time UNIX] [--ram-dump FILE] [--encoder conexant|focus|xcalibur] [--expect text]... [--expect-frames N] [--press S:B[:N]]... [--smc-events] [--panel S:eject|power|av=PACK]...\n",
                    argv[0]);
            return 2;
        }
    }
    if (kernel.empty()) {
        printf("no kernel image (configure with the kernel build on)\n");
        return 77;
    }
    std::string tmp_dvd;
    if (quick_reboot) {   // the reboot test's XBE as default.xbe of a disc
        tmp_dvd = "test_xkernel_quick_reboot.iso";
        const std::vector<uint8_t> disc = make_xbe_disc(make_reboot_test_xbe());
        FILE* fp = fopen(tmp_dvd.c_str(), "wb");
        if (!fp || fwrite(disc.data(), 1, disc.size(), fp) != disc.size()) { printf("cannot write %s\n", tmp_dvd.c_str()); return 1; }
        fclose(fp);
        dvd = tmp_dvd;
        xbe.clear();
        selftest = false;
    }
    if (smc_events) {   // the SMC events test's XBE as default.xbe of a disc
        tmp_dvd = "test_xkernel_smc_events.iso";
        const std::vector<uint8_t> disc = make_xbe_disc(make_smc_test_xbe());
        FILE* fp = fopen(tmp_dvd.c_str(), "wb");
        if (!fp || fwrite(disc.data(), 1, disc.size(), fp) != disc.size()) { printf("cannot write %s\n", tmp_dvd.c_str()); return 1; }
        fclose(fp);
        dvd = tmp_dvd;
        xbe.clear();
        selftest = false;
        if (panel.empty())   // eject (open), eject (close), A/V pack swaps, power
            // (The title polls from before 10M; 3M steps are ~50 ms of guest time.)
            for (auto [at, what] : {std::pair<uint64_t, const char*>{10, "eject"}, {13, "eject"}, {16, "av=composite"},
                                    {19, "av=none"}, {22, "av=vga"}, {25, "power"}})
                panel.push_back({at * 1'000'000, what, false});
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

    systems::xbox::XboxSystem sys;
    systems::xbox::BootConfig cfg;
    cfg.kernel_path = kernel;
    cfg.xbe_path = xbe;
    cfg.dvd_path = dvd;
    cfg.board = board;
    cfg.options.video_encoder = encoder;
    cfg.options.ram_size = ram_mb << 20;   // 0: the loader's default (64 MB)   // without --xbe the kernel starts the disc's default.xbe
    if (!systems::xbox::boot_xkernel(sys, cfg)) return 1;
    // (A/B timing of the soft TLB size from one binary.)
    if (tlb_entries) sys.exec->set_tlb_entries(tlb_entries);
    sys.hw->uart.sink = uart_sink;
    // --boot-time: the RTC starts at that wall time, not the host's (runs
    // that must repeat exactly).
    if (boot_unix > 0)
        sys.hw->cmos.set_boot_time(uint64_t(boot_unix + 11644473600ll) * 10'000'000ull);
    std::vector<uint8_t> fatx_disk, dvd_disc, second_disc;
    int swap_step = 0;   // the self-test's disc swap: 0 waiting, 1 tray opening, 2 done
    systems::xbox::XkernelDisk title_disk;
    if (selftest) {   // XkBootInfo at EBX
        XkBootInfo bi;
        const uint32_t info = sys.exec->ctx.gp[GP_EBX];
        memcpy(&bi, sys.exec->ram + info, sizeof bi);
        bi.flags |= XK_BOOT_SELFTEST;
        // A test EEPROM key, and the EEPROM's security section encrypted with
        // it (HDD key A0..AF, game region Japan): the kernel must decrypt it.
        static const uint8_t test_key[16] = {0x5E, 0x11, 0xF7, 0x3A, 0x90, 0x2C, 0x4B, 0xD8,
                                             0x61, 0x07, 0xAE, 0x35, 0xC9, 0x8D, 0x12, 0x7F};
        memcpy(bi.eeprom_key, test_key, sizeof test_key);
        bi.flags |= XK_BOOT_HAVE_KEYS;
        memcpy(sys.exec->ram + info, &bi, sizeof bi);
        uint8_t* ee = sys.hw->smbus.eeprom.data;
        for (int i = 0; i < 8; ++i) ee[systems::xbox::XboxEeprom::CONFOUNDER + i] = (uint8_t)(0x31 * i + 7);
        for (int i = 0; i < 16; ++i) ee[systems::xbox::XboxEeprom::HDD_KEY + i] = (uint8_t)(0xA0 + i);
        const uint32_t japan = 2;
        memcpy(ee + systems::xbox::XboxEeprom::GAME_REGION, &japan, 4);
        systems::xbox::XboxEeprom::encrypt_security(ee, test_key);
        expect.push_back("[hal] EEPROM security section decrypted: game region 00000002");

        // Attach a FATX disk for the file-system self-test.
        fatx_disk = make_fatx_disk();
        sys.hw->ide.hdd.image_data = fatx_disk.data();
        sys.hw->ide.hdd.image_size = fatx_disk.size();
        // And an XDVDFS disc in the DVD drive for the CD-ROM self-test.
        dvd_disc = make_xdvdfs_disc();
        sys.hw->ide.dvd.attach_disc(dvd_disc.data(), dvd_disc.size());
        second_disc = make_xdvdfs_disc("Second disc!!!\n");   // for the disc swap test
    } else if (!synthetic) {
        // A title: give it a formatted hard disk to mount its drives on.
        title_disk = systems::xbox::xkernel_title_disk(systems::xbox::xkernel_cache_mb_from_env());   // XERMU_XKERNEL_CACHE_MB
        if (!cfg.xbe_path.empty() &&
            !systems::xbox::xkernel_disk_put_launch_files(title_disk, cfg.xbe_path, [](const char* m) { printf("%s\n", m); })) {
            printf("[test] FAIL: the hard disk files could not be placed\n");
            return 1;
        }
        sys.hw->ide.hdd.image_data = title_disk.data();
        sys.hw->ide.hdd.image_size = title_disk.size();
    }

    // Run until the kernel stops (HLT with interrupts off) or the budget ends.
    uint64_t done = 0;
    constexpr uint64_t SLICE = 2'000'000;   // well below a frame (about 24M instructions)
    uint32_t frames = 0;
    const bool progress = getenv("XERMU_XKERNEL_PROGRESS") != nullptr;   // a line every 10M steps
    bool powered_off = false;
    uint64_t power_pressed = 0;
    while (done < steps) {
        if (selftest && swap_step < 2) {   // eject, the other disc in the open tray, eject again
            auto& smb = sys.hw->smbus;
            if (swap_step == 0 && contains("[selftest] disc swap: press eject")) {
                smb.smc.press_eject();
                swap_step = 1;
            } else if (swap_step == 1 && smb.smc.tray_state() == chip::pic16lc_smc::TRAY_OPEN) {
                sys.hw->ide.dvd.attach_disc(second_disc.data(), second_disc.size());
                smb.smc.press_eject();
                swap_step = 2;
                printf("\n[test] disc swapped at %llu M steps\n", (unsigned long long)(done / 1'000'000));
            }
        }
        if (selftest) {   // the A/V pack the self-test asks for
            static size_t av_seen = 0;
            const char* tag = "[selftest] av pack: ";
            for (size_t p = g_out.find(tag, av_seen); p != std::string::npos; p = g_out.find(tag, av_seen)) {
                const size_t e = g_out.find('\n', p);
                if (e == std::string::npos) break;
                const std::string name = g_out.substr(p + strlen(tag), e - p - strlen(tag));
                uint8_t pack = 0;
                if (chip::pic16lc_smc::av_pack_from_name(name.c_str(), pack)) sys.hw->smbus.smc.set_av_pack(pack);
                av_seen = e;
            }
        }
        for (Panel& p : panel) {   // the front panel as the script says
            if (p.done || done < p.at) continue;
            p.done = true;
            auto& smb = sys.hw->smbus;
            if (p.action == "eject") smb.smc.press_eject();
            else if (p.action == "power") { smb.smc.press_power(); power_pressed = done; }
            else { uint8_t pack = 0; chip::pic16lc_smc::av_pack_from_name(p.action.c_str() + 3, pack); smb.smc.set_av_pack(pack); }
            printf("\n[test] panel at %llu M: %s; tray state %02X\n", (unsigned long long)(done / 1'000'000),
                   p.action.c_str(), smb.smc.tray_state());
        }
        if (!presses.empty()) {   // controller 1 as the script says
            device::usb::XboxPadInput& pad = sys.hw->pads[0];
            pad.buttons = 0;
            std::fill(std::begin(pad.analog), std::end(pad.analog), uint8_t(0));
            for (const auto& p : presses) {
                if (done < p.from || done >= p.to) continue;
                if (p.analog >= 0) pad.analog[p.analog] = 0xFF;
                else pad.buttons |= p.buttons;
            }
        }
        sys.exec->ctx.halted = false;
        RunExit why = sys.exec->run(sys.exec->ctx.eip, SLICE);
        done += SLICE;
        if (sys.hw->smbus.smc.power_request.load() & chip::pic16lc_smc::POWER_SHUTDOWN) {   // the SMC powered off
            powered_off = true;
            break;
        }
        if (why == RunExit::halted && !sys.exec->ctx.virtual_if) break;
        // (A quick reboot does not stop the kernel: it starts the next image.)
        if (contains("): halting") || contains(KERNEL_PANIC) || contains("[selftest] done")) break;
        frames = sys.hw->nv2a.diag_scanouts;
        if (progress && done % 10'000'000 == 0)
            printf("[test] %llu M steps: %u frames, %u overlay frames, device time %llu, EIP %08X\n",
                   (unsigned long long)(done / 1'000'000), frames, sys.hw->nv2a.diag_overlay_frames,
                   (unsigned long long)sys.hw->device_time, sys.exec->ctx.eip);
        if (expect_frames && frames >= expect_frames) break;
        if (stop_ticks && sys.hw->device_time >= stop_ticks) break;
    }
    uint32_t pramin_mismatch = 0, pramin_first = 0;
    if (expect_frames) {
        auto& nv = sys.hw->nv2a;
        for (uint32_t off = 0; off < systems::xbox::Nv2aState::PRAMIN_SIZE; off += 4) {
            const uint32_t window = systems::xbox::nv2a_read(systems::xbox::NV2A_BASE + 0x700000 + off, 4, &nv);
            if (window != nv.pramin_gpu_read32(off) && !pramin_mismatch++) pramin_first = off;
        }
    }
    printf("\n[test] stopped at EIP=%08X after <= %llu steps, %u frames presented\n", sys.exec->ctx.eip,
           (unsigned long long)done, frames);
    if (!xbe.empty() || !dvd.empty()) {
        // Where the GPU and the interrupt lines stand (a pusher stalled at a
        // trap or FLIP_STALL, a lost interrupt).
        const auto& nv = sys.hw->nv2a;
        const auto& pic = sys.hw->pic;
        namespace pf = systems::xbox::pfifo;
        namespace pg = systems::xbox::pgraph_ctl;
        printf("[test] PMC INTR %08X EN %08X; PGRAPH INTR %08X EN %08X FIFO %08X SURFACE %08X; PCRTC INTR %08X EN "
               "%08X; trap pending %d\n",
               nv.pmc_regs[systems::xbox::pmc::INTR_0 / 4], nv.pmc_regs[systems::xbox::pmc::INTR_EN / 4], nv.pgraph_regs[pg::INTR / 4],
               nv.pgraph_regs[pg::INTR_EN / 4], nv.pgraph_regs[pg::FIFO / 4], nv.pgraph_regs[pg::SURFACE / 4],
               nv.pcrtc_regs[systems::xbox::pcrtc::INTR / 4], nv.pcrtc_regs[systems::xbox::pcrtc::INTR_EN / 4], nv.pgraph_trap_pending);
        printf("[test] CACHE1 PUSH0 %08X DMA_PUSH %08X GET %08X PUT %08X; run left %u; %u methods\n",
               nv.pfifo_regs[pf::CACHE1_PUSH0 / 4], nv.pfifo_regs[pf::CACHE1_DMA_PUSH / 4],
               nv.pfifo_regs[pf::CACHE1_DMA_GET / 4], nv.pfifo_regs[pf::CACHE1_DMA_PUT / 4], nv.fifo_run.left,
               nv.diag_methods);
        uint8_t irql = 0xFF;
        const uint32_t pcr = sys.exec->ctx.fs_base & 0x0FFFFFFF;   // KPCR.Irql at 0x24
        if (pcr + 0x24 < sys.exec->ram_size) irql = sys.exec->phys[pcr + 0x24];
        printf("[test] CPU IF %d EFLAGS %08X IRQL %u; device time %llu, vblank counter %u/%u\n",
               sys.exec->ctx.virtual_if, sys.exec->ctx.eflags, irql, (unsigned long long)sys.hw->device_time,
               nv.vblank_counter, nv.vblank_period());
        {   // The guest state at the stop, for A/B runs that must not move it
            // (as test_runner's --state-hash): registers and a hash of RAM.
            const auto& ex = *sys.exec;
            uint64_t r = 1469598103934665603ull, h = r;
            for (uint32_t g : ex.ctx.gp) r = (r ^ g) * 1099511628211ull;
            for (uint32_t i = 0; i + 8 <= ex.ram_size; i += 8) {
                uint64_t w; memcpy(&w, ex.phys + i, 8);
                h = (h ^ w) * 1099511628211ull;
            }
            printf("[test] state eip %08X regs %016llx ram %016llx\n", ex.ctx.eip, (unsigned long long)r,
                   (unsigned long long)h);
            printf("[test] skipped iterations: delay %llu, counter %llu, poll %llu\n",
                   (unsigned long long)ex.countdown_skipped, (unsigned long long)ex.counter_loop_skipped,
                   (unsigned long long)ex.poll_skipped);
            // --ram-dump: the RAM at the stop, to find where two runs differ.
            if (ram_dump)
                if (FILE* f = fopen(ram_dump, "wb")) { fwrite(ex.phys, 1, ex.ram_size, f); fclose(f); }
        }
        printf("[test] PIC master IRR %02X ISR %02X IMR %02X ELCR %02X level %02X; slave IRR %02X ISR %02X IMR %02X "
               "ELCR %02X level %02X\n",
               pic.master.irr, pic.master.isr, pic.master.imr, pic.master.elcr, pic.master.level, pic.slave.irr,
               pic.slave.isr, pic.slave.imr, pic.slave.elcr, pic.slave.level);
    }
    const unsigned sys_power_request = sys.hw->smbus.smc.power_request.load();
    sys.shutdown();
    if (!tmp_xbe.empty()) remove(tmp_xbe.c_str());
    if (!tmp_dvd.empty()) remove(tmp_dvd.c_str());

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
    if (pramin_mismatch) {
        printf("[test] the GPU pusher sees other instance memory than the PRAMIN window: %u dwords differ, first at "
               "offset 0x%X\n", pramin_mismatch, pramin_first);
        ++failed;
    }
    if (quick_reboot) {
        // The kernel booted twice, the second time from the launch path, and
        // the persisted page and the saved frame buffer kept their place and
        // their contents.
        unsigned ldp1 = 0, fb1 = 0, ldp2 = 0, mark = 0, fb2 = 0, fbmark = 0;
        size_t p1 = g_out.find("xbe: launch data page "), p2 = g_out.find("xbe: relaunched, launch data page "),
               p3 = g_out.find("xbe: saved frame buffer ");
        const bool parsed =
            p1 != std::string::npos && p2 != std::string::npos && p3 != std::string::npos &&
            sscanf(g_out.c_str() + p1, "xbe: launch data page %x, frame buffer %x", &ldp1, &fb1) == 2 &&
            sscanf(g_out.c_str() + p2, "xbe: relaunched, launch data page %x data %x", &ldp2, &mark) == 2 &&
            sscanf(g_out.c_str() + p3, "xbe: saved frame buffer %x holds %x", &fb2, &fbmark) == 2;
        if (!parsed) { printf("[test] the reboot test's lines are missing\n"); ++failed; }
        else if (ldp1 != ldp2 || mark != 0xC0FFEE01u || fb1 != fb2 || fbmark != 0xFB0000FBu) {
            printf("[test] quick reboot lost memory: page %08X -> %08X (mark %08X), frame buffer %08X -> %08X (mark %08X)\n",
                   ldp1, ldp2, mark, fb1, fb2, fbmark);
            ++failed;
        }
        if (count("[ki] GDT, IDT and TSS loaded") != 2) { printf("[test] the kernel did not start twice\n"); ++failed; }
        if (!contains("[hal] HalReturnToFirmware(2): quick reboot into \\Device\\CdRom0\\default.xbe") ||
            !contains("[hal] quick reboot 1: ") || !contains("[hal] HalReturnToFirmware(0): power off through the SMC")) {
            printf("[test] the quick reboot's kernel lines are missing\n");
            ++failed;
        }
    }
    if (smc_events) {
        // What the title saw, change by change: the tray (state, count) and the
        // A/V pack (AV_QUERY_AV_CAPABILITIES' low byte, AV_PACK_*).
        struct Seen { unsigned tray, count, pack; };
        std::vector<Seen> seen;
        for (size_t p = g_out.find("xbe: smc tray "); p != std::string::npos; p = g_out.find("xbe: smc tray ", p + 1)) {
            unsigned t = 0, c = 0, av = 0;
            if (sscanf(g_out.c_str() + p, "xbe: smc tray %x count %u av %x", &t, &c, &av) == 3) seen.push_back({t, c, av & 0xFF});
        }
        // HDTV at boot; eject: open (0x10), eject: closed with the disc (0x60);
        // then composite (AV_PACK_STANDARD 1), none (0), VGA (5).
        const Seen want[] = {{0x60, 0, 4}, {0x10, 1, 4}, {0x60, 2, 4}, {0x60, 2, 1}, {0x60, 2, 0}, {0x60, 2, 5}};
        bool same = seen.size() == std::size(want);
        for (size_t i = 0; same && i < seen.size(); ++i)
            same = seen[i].tray == want[i].tray && seen[i].count == want[i].count && seen[i].pack == want[i].pack;
        if (!same) {
            printf("[test] the title saw other SMC changes than expected:");
            for (const Seen& v : seen) printf(" (%02X %u %u)", v.tray, v.count, v.pack);
            printf("\n");
            ++failed;
        }
        const size_t notified = g_out.find("xbe: shutdown notification"),
                     off = g_out.find("[hal] HalReturnToFirmware(0): power off through the SMC");
        if (notified == std::string::npos || off == std::string::npos || notified > off) {
            printf("[test] the power button did not run the shutdown notification before the power-off\n");
            ++failed;
        }
        if (!powered_off || sys_power_request != chip::pic16lc_smc::POWER_SHUTDOWN) {
            printf("[test] the SMC was not told to power off (POWER_OFF %02X)\n", sys_power_request);
            ++failed;
        } else {
            printf("[test] powered off %llu M steps after the power button\n",
                   (unsigned long long)((done - power_pressed) / 1'000'000));
        }
        if (contains(KERNEL_PANIC)) { printf("[test] kernel panic\n"); ++failed; }
    }
    if (frames < expect_frames) { printf("[test] %u frames presented, expected %u\n", frames, expect_frames); ++failed; }
    if (selftest && (!contains("[selftest] done") || !contains(" passed, 0 failed") || contains(KERNEL_PANIC))) {
        printf("[test] the self-test did not pass\n");
        ++failed;
    }
    if (synthetic) {
        for (const char* m : milestones_synthetic)
            if (!contains(m)) { printf("[test] missing: %s\n", m); ++failed; }
        // The clock must have ticked while start-up waited for it.
        size_t p = g_out.find("KeTickCount=");
        if (p == std::string::npos || atoi(g_out.c_str() + p + 12) < 10) { printf("[test] the clock did not tick\n"); ++failed; }
        if (contains(KERNEL_PANIC)) { printf("[test] kernel panic\n"); ++failed; }
    }
    printf("[test] %s\n", failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
