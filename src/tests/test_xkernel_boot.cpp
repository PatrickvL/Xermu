// test_xkernel_boot.cpp — boot the open Xbox kernel (kernel/, doc/KERNEL.md)
// under the emulator and check its debug output (COM1) for milestones.
//
//   test_xkernel_boot [--kernel xboxkrnl.exe] [--xbe title.xbe] [--steps N]
//
// Without --xbe it builds a small XBE that calls a few kernel exports and
// HalReturnToFirmware, and checks the whole path: kernel start-up, the
// clock, the memory manager, the XBE loader, implemented exports and a
// stub.  With --xbe it boots that title, prints the kernel's output and
// passes once the title's entry point is called.

#include "xbox/xkernel_boot.hpp"
#include "../../kernel/include/xboxkrnl/xbe.h"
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

    // Kernel thunks: DbgPrint, KeQueryPerformanceCounter, AvGetSavedDataAddress
    // (a stub), HalReturnToFirmware, MmAllocateContiguousMemory.
    const uint32_t ords[] = {8, 126, 1, 49, 165, 0};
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
    call_thunk(2);                                                  // AvGetSavedDataAddress()
    b({0x68}); d(0x1000); call_thunk(4);                            // MmAllocateContiguousMemory(0x1000)
    b({0x50}); b({0x68}); d(STR2); call_thunk(0); b({0x83, 0xC4, 0x08});   // DbgPrint(s2, eax)
    b({0x6A, 0x02}); call_thunk(3);                                 // HalReturnToFirmware(2)
    b({0xEB, 0xFE});                                                // jmp $
    memcpy(&f[0x1000], code.data(), code.size());
    return f;
}

bool contains(const char* s) { return g_out.find(s) != std::string::npos; }

}  // namespace

int main(int argc, char** argv) {
    std::string kernel = XERMU_KERNEL_IMAGE, xbe;
    uint64_t steps = 400'000'000;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--kernel") && i + 1 < argc) kernel = argv[++i];
        else if (!strcmp(argv[i], "--xbe") && i + 1 < argc) xbe = argv[++i];
        else if (!strcmp(argv[i], "--steps") && i + 1 < argc) steps = strtoull(argv[++i], nullptr, 0);
        else { fprintf(stderr, "usage: %s [--kernel xboxkrnl.exe] [--xbe title.xbe] [--steps N]\n", argv[0]); return 2; }
    }
    if (kernel.empty()) {
        printf("no kernel image (configure with the kernel build on)\n");
        return 77;
    }
    const bool synthetic = xbe.empty();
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
    if (!xbox::boot_xkernel(sys, cfg)) return 1;
    sys.hw->uart.sink = uart_sink;

    // Run until the kernel stops (HLT with interrupts off) or the budget ends.
    uint64_t done = 0;
    constexpr uint64_t SLICE = 2'000'000;
    while (done < steps) {
        sys.exec->ctx.halted = false;
        RunExit why = sys.exec->run(sys.exec->ctx.eip, SLICE);
        done += SLICE;
        if (why == RunExit::halted && !sys.exec->ctx.virtual_if) break;
        if (contains("HalReturnToFirmware") || contains("panic")) break;
    }
    printf("\n[test] stopped at EIP=%08X after <= %llu steps\n", sys.exec->ctx.eip, (unsigned long long)done);
    sys.shutdown();
    if (!tmp_xbe.empty()) remove(tmp_xbe.c_str());

    const char* milestones_title[] = {
        "xboxkrnl: open Xbox kernel", "debug output on COM1", "[ki] GDT, IDT and TSS loaded", "[mm] 64 MB RAM",
        "[hal] pci 0:", "[ke] clock running", "[xe] calling XBE entry point",
    };
    const char* milestones_synthetic[] = {
        "[xe] retail XBE: entry 00011000, 5 kernel thunks resolved, 0 unknown",
        "xbe: hello from the title",
        "xboxkrnl: unimplemented 1 AvGetSavedDataAddress",
        "xbe: contiguous memory at 8",
        "[hal] HalReturnToFirmware(2)",
    };
    int failed = 0;
    for (const char* m : milestones_title)
        if (!contains(m)) { printf("[test] missing: %s\n", m); ++failed; }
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
