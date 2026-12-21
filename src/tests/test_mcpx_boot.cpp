// test_mcpx_boot.cpp — the MCPX boot model (src/systems/microsoft/xbox/mcpx_boot.hpp): every
// X-code opcode against a recording bus (chaining, jump offsets, the ROM
// control mask, unknown codes, the step limit), and an LLE boot of an open
// BIOS image built here: X-codes that move the NV2A's BAR0 and use it, poke
// a jump at address 0 and end; the ROM-hide exit runs it; the code at flash
// offset 0x1000 writes RAM and halts.  With XERMU_TEST_CROMWELL set to a
// Cromwell image, its X-codes must run to the end and execution must reach
// Cromwell's main program in RAM (0x03A00000). The EEPROM key hook waits
// for the kernel image before encrypting the EEPROM's security section.
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/mcpx_boot.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace systems::xbox;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

struct Code {
    std::vector<uint8_t> bytes;
    Code& op(uint8_t o, uint32_t a, uint32_t b) {
        bytes.push_back(o);
        for (int i = 0; i < 4; ++i) bytes.push_back(uint8_t(a >> (8 * i)));
        for (int i = 0; i < 4; ++i) bytes.push_back(uint8_t(b >> (8 * i)));
        return *this;
    }
    // Cromwell's assembler macros: jumps count X-codes from this one.
    Code& jne(uint32_t v, int n) { return op(xcode::JNE, v, uint32_t(9 * (n - 1))); }
    Code& jmp(int n) { return op(xcode::JMP, 0, uint32_t(9 * (n - 1))); }
};

struct FakeBus {
    std::vector<uint8_t> code;
    uint32_t base = 0x1000;
    std::map<uint32_t, uint32_t> mem;
    std::map<uint16_t, uint32_t> io_in;
    std::vector<std::string> log;
    uint8_t code_read8(uint32_t pa) { return pa - base < code.size() ? code[pa - base] : 0xEE; }
    uint32_t mem_read32(uint32_t pa) { log.push_back("r" + std::to_string(pa)); return mem[pa]; }
    void mem_write32(uint32_t pa, uint32_t v) { log.push_back("w" + std::to_string(pa) + "=" + std::to_string(v)); mem[pa] = v; }
    uint32_t io_read(uint16_t port, unsigned size) { log.push_back("i" + std::to_string(port) + ":" + std::to_string(size)); return io_in[port]; }
    void io_write(uint16_t port, uint32_t v, unsigned size) {
        log.push_back("o" + std::to_string(port) + "=" + std::to_string(v) + ":" + std::to_string(size));
    }
};

void opcodes() {
    FakeBus b;
    b.mem[0x0F101000] = 0x12345678;
    b.io_in[0xCFC] = 0xABCD0000;
    b.io_in[0xC000] = 0x10;
    Code c;
    c.op(xcode::PEEK, 0xFF101000, 0)            // address masked to 28 bits
     .op(xcode::POKE, 0x100, 0x55)
     .op(xcode::PCI_OUT, 0x80000884, 0x8001)
     .op(xcode::PCI_OUT, xcode::ROM_CTL, 0xFF)  // bit 1 cleared
     .op(xcode::PCI_IN, 0x80000860, 0)          // acc = 0xABCD0000
     .op(xcode::AND_OR, 0xFFFF0000, 0x0400)     // acc = 0xABCD0400
     .op(xcode::CHAIN, xcode::POKE, 0x200)      // mem[0x200] = acc
     .op(xcode::AND_OR_S, 0, 7)                 // scratch = acc = 7
     .op(xcode::CHAIN, xcode::IO_OUT, 0x80)     // outb(0x80, 7)
     .op(xcode::IO_IN, 0xC000, 0)               // acc = 0x10
     .jne(0x10, 3)                              // equal: falls through
     .op(xcode::IO_OUT, 0xE9, 'a')
     .jmp(2)                                    // skips the next one
     .op(xcode::IO_OUT, 0xE9, 'X')
     .op(0x42, 1, 2)                            // unknown: skipped
     .jne(0x11, 2)                              // not equal: skips the next one
     .op(xcode::IO_OUT, 0xE9, 'Y')
     .op(xcode::END, 0x806, 0)
     .op(xcode::IO_OUT, 0xE9, 'Z');
    b.code = c.bytes;
    const XcodeResult r = run_xcodes(b, b.base);
    CHECK(r.ended);
    CHECK(r.steps == 16);
    CHECK(r.pc == b.base + 17 * 9);
    const std::vector<std::string> want = {
        "r252710912",                    // 0x0F101000
        "w256=85",
        "o3320=2147485828:4", "o3324=32769:4",
        "o3320=2147485824:4", "o3324=253:4",
        "o3320=2147485792:4", "i3324:4",
        "w512=2882339840",               // 0xABCD0400
        "o128=7:1",
        "i49152:1",
        "o233=97:1",
    };
    CHECK(b.log == want);
    if (b.log != want) for (auto& s : b.log) printf("    %s\n", s.c_str());

    // A backward jump that never exits stops at the step limit.
    FakeBus loop;
    Code l;
    l.op(xcode::IO_IN, 0xC000, 0).jne(0x10, 0);
    loop.code = l.bytes;
    const XcodeResult lr = run_xcodes(loop, loop.base, 1000);
    CHECK(!lr.ended && lr.steps == 1000);
}

// Our own open BIOS: 256 KB, X-codes at 0x80, entry at 0x1000.
std::vector<uint8_t> open_bios_image() {
    std::vector<uint8_t> img(256 * 1024, 0xFF);
    Code c;
    c.op(xcode::PCI_OUT, 0x80010010, 0x0F000000)   // NV2A BAR0 to 0x0F000000
     .op(xcode::POKE, 0x0F100200, 0x03070103)      // PFB register through it
     .op(xcode::PEEK, 0x0F100200, 0)
     .op(xcode::CHAIN, xcode::POKE, 0x6000)        // RAM[0x6000] = what came back
     .op(xcode::PCI_OUT, 0x80010010, 0xFD000000)   // BAR0 back
     .op(xcode::POKE, 0x00000000, 0xFC1000B8)      // mov eax, 0xFFFC1000
     .op(xcode::POKE, 0x00000004, 0x90E0FFFF)      // jmp eax; nop
     .op(xcode::END, 0x806, 0);
    memcpy(&img[0x80], c.bytes.data(), c.bytes.size());
    const uint8_t entry[] = {
        0xB8, 0x4B, 0x4F, 0x21, 0x00,   // mov eax, 0x00214F4B ("KO!")
        0xA3, 0x00, 0x70, 0x00, 0x00,   // mov [0x7000], eax
        0xF4,                           // hlt
    };
    memcpy(&img[0x1000], entry, sizeof entry);
    return img;
}

std::string write_temp(const std::vector<uint8_t>& img, const char* name) {
    const std::string path = std::string(name);
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return {};
    fwrite(img.data(), 1, img.size(), f);
    fclose(f);
    return path;
}

void open_bios_boot() {
    const std::string path = write_temp(open_bios_image(), "test_mcpx_boot_bios.bin");
    CHECK(!path.empty());
    XboxSystem sys;
    BootConfig cfg;
    cfg.bios_path = path;
    const bool ok = boot_lle(sys, cfg, [](const char*) {});
    remove(path.c_str());
    CHECK(ok);
    if (!ok) return;
    CHECK(sys.entry_eip == 0);
    CHECK(!sys.hw->mcpx_rom.loaded);
    uint32_t v6, v7;
    memcpy(&v6, sys.exec->phys + 0x6000, 4);
    CHECK(v6 == 0x03070103);                       // the NV2A answered through the moved BAR0
    sys.exec->run(sys.entry_eip, 100000);
    memcpy(&v7, sys.exec->phys + 0x7000, 4);
    CHECK(v7 == 0x00214F4B);
    CHECK(sys.exec->ctx.halted);
}

// The EEPROM key hook (bootstrap.hpp lle_eeprom_before_read): EEPROM reads
// before the kernel image is in RAM (a 2BL's) leave the built-in image as it
// is and keep the hook armed; the first read after a kernel exporting its
// EEPROM key (ordinal 321) is at PA 0x10000 encrypts the security section
// with that key. The image here is a minimal made-up PE; the key is arbitrary.
void eeprom_key_hook() {
    const std::string path = write_temp(open_bios_image(), "test_mcpx_boot_bios2.bin");
    XboxSystem sys;
    BootConfig cfg;
    cfg.bios_path = path;
    const bool ok = boot_lle(sys, cfg, [](const char*) {});
    remove(path.c_str());
    CHECK(ok);
    if (!ok) return;
    auto& smb = sys.hw->smbus;
    auto read = [&](uint8_t cmd) {
        uint8_t lo = 0, hi = 0;
        SmbusCycle c{XboxSmbusDevices::DEV_EEPROM, chip::mcpx_smbus::GE_RW_BYTE, cmd, true, lo, hi, nullptr};
        smb.transact(c);
        return lo;
    };
    uint8_t plain[XboxEeprom::SIZE];
    memcpy(plain, smb.eeprom.data, sizeof plain);
    CHECK(smb.eeprom_before_read != nullptr);
    for (int i = 0; i < 3; ++i) read(uint8_t(i));
    CHECK(smb.eeprom_before_read != nullptr && memcmp(smb.eeprom.data, plain, sizeof plain) == 0);

    static const uint8_t KEY[16] = {0x0F, 0x1E, 0x2D, 0x3C, 0x4B, 0x5A, 0x69, 0x78,
                                    0x87, 0x96, 0xA5, 0xB4, 0xC3, 0xD2, 0xE1, 0xF0};
    uint8_t* img = sys.exec->phys + 0x10000;
    auto put32 = [&](uint32_t off, uint32_t v) { memcpy(img + off, &v, 4); };
    img[0] = 'M'; img[1] = 'Z'; put32(0x3C, 0x80);        // DOS header -> PE header
    put32(0x80, 0x00004550);                              // "PE\0\0"
    const uint32_t opt = 0x80 + 4 + 20;                   // after the COFF header
    put32(opt + 0x5C, 16);                                // data directories
    put32(opt + 0x60, 0x200); put32(opt + 0x64, 0x28);    // the export directory
    put32(0x200 + 0x10, 321); put32(0x200 + 0x14, 1);     // ordinal base, one function
    put32(0x200 + 0x1C, 0x240); put32(0x240, 0x300);      // its address table -> the key
    memcpy(img + 0x300, KEY, 16);
    read(0);
    uint8_t expect[XboxEeprom::SIZE];
    memcpy(expect, plain, sizeof expect);
    XboxEeprom::encrypt_security(expect, KEY);
    CHECK(smb.eeprom_before_read == nullptr && memcmp(smb.eeprom.data, expect, sizeof expect) == 0);
}

// Optional: a Cromwell image from XERMU_TEST_CROMWELL.
int cromwell() {
    const char* path = getenv("XERMU_TEST_CROMWELL");
    if (!path || !*path) return 0;
    XboxSystem sys;
    BootConfig cfg;
    cfg.bios_path = path;
    std::string log;
    const bool ok = boot_lle(sys, cfg, [&](const char* m) { log += m; log += '\n'; });
    printf("%s", log.c_str());
    CHECK(ok);
    if (!ok) return 1;
    sys.exec->run(sys.entry_eip, 50'000'000);
    const uint32_t eip = sys.exec->ctx.eip;
    printf("  Cromwell: EIP 0x%08X after 50M steps\n", eip);
    // Its 2BL (copied to 0x00100000) has run and started the main program
    // in its RAM copy at 0x03A00000-0x03AFFFFF (Cromwell's boot/Memorymap.txt).
    CHECK(eip >= 0x03A00000 && eip < 0x03B00000);
    return 1;
}

} // namespace

int main() {
    opcodes();
    open_bios_boot();
    eeprom_key_hook();
    cromwell();
    printf("%s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
