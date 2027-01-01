// test_cert_keys.cpp — the title keys under XboxCERTKey (cert_keys.hpp):
// HMAC-SHA1 of the certificate's LAN, signature and alternate keys, first
// 16 bytes, where the user's certificate key is read from, and what a title
// booted under HLE reads through its kernel imports XboxLANKey (353),
// XboxSignatureKey (325) and XboxAlternateSignatureKeys (354): the keys
// system link (XNet) and save signatures start from.
//
// The expected digests were computed with Python's hmac/hashlib (key
// 00..0F; LAN key A0..AF, signature key 50..5F, alternate key j: j*16..j*16+15).
#include "systems/microsoft/xbox/cert_keys.hpp"
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/xbox_system.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

namespace fs = std::filesystem;
using namespace systems::xbox;

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("  %s: %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++failures;
}

static void hex16(const char* s, uint8_t out[16]) {
    for (int i = 0; i < 16; ++i) {
        unsigned v = 0;
        std::sscanf(s + 2 * i, "%2x", &v);
        out[i] = uint8_t(v);
    }
}

static void test_derive() {
    std::printf("The certificate's keys under the certificate key\n");
    uint8_t key[16], cert[0x1D0] = {};
    for (int i = 0; i < 16; ++i) key[i] = uint8_t(i);
    const uint32_t size = sizeof cert;
    std::memcpy(cert, &size, 4);
    for (int i = 0; i < 16; ++i) {
        cert[0xB0 + i] = uint8_t(0xA0 + i);
        cert[0xC0 + i] = uint8_t(0x50 + i);
    }
    for (int j = 0; j < 16; ++j)
        for (int i = 0; i < 16; ++i) cert[0xD0 + 16 * j + i] = uint8_t(j * 16 + i);
    cert_keys::TitleKeys k;
    check(cert_keys::derive(key, cert, sizeof cert, k), "a full certificate derives");
    uint8_t lan[16], sig[16], alt15[16];
    hex16("e01f5e4c3eaf6ddbd6ac4c6dc9e76e84", lan);
    hex16("6e668e799c3476621a75d714fff4b4ea", sig);
    hex16("5d96c7b40a9615e71077c7c2a75ae676", alt15);
    check(!std::memcmp(k.lan, lan, 16), "XboxLANKey");
    check(!std::memcmp(k.signature, sig, 16), "XboxSignatureKey");
    check(!std::memcmp(k.alternate[15], alt15, 16), "XboxAlternateSignatureKeys[15]");

    const uint32_t small = 0x1CF;
    std::memcpy(cert, &small, 4);
    check(!cert_keys::derive(key, cert, sizeof cert, k), "a certificate too small for the alternate keys does not");
    std::memcpy(cert, &size, 4);
    check(!cert_keys::derive(key, cert, 0x1CF, k), "nor one cut short in the file");
}

static void write_file(const fs::path& p, size_t n, uint8_t first) {
    FILE* f = std::fopen(p.string().c_str(), "wb");
    for (size_t i = 0; i < n; ++i) std::fputc(int(uint8_t(first + i)), f);
    std::fclose(f);
}

static void test_load() {
    std::printf("Where the certificate key comes from\n");
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_test_cert_keys_" + std::to_string(std::random_device{}()) + "_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const fs::path k16 = dir / "cert.bin", k32 = dir / "keys.bin", bad = dir / "bad.bin";
    write_file(k16, 16, 0x10);
    write_file(k32, 32, 0x40);
    write_file(bad, 20, 0);
#ifdef _WIN32
    _putenv_s("XERMU_CERT_KEY", "");
    _putenv_s("XERMU_EEPROM_KEY", "");
#else
    unsetenv("XERMU_CERT_KEY");
    unsetenv("XERMU_EEPROM_KEY");
#endif
    uint8_t key[16];
    std::string how;
    check(!cert_keys::load_user_cert_key("", "", key, how) && how == "no certificate key given", "none given");
    check(cert_keys::load_user_cert_key(k16.string(), "", key, how) && key[0] == 0x10 && key[15] == 0x1F,
          "a 16-byte certificate key file");
    check(cert_keys::load_user_cert_key("", k32.string(), key, how) && key[0] == 0x50 && key[15] == 0x5F,
          "the second half of a 32-byte key file given as the EEPROM key");
    check(cert_keys::load_user_cert_key(k16.string(), k32.string(), key, how) && key[0] == 0x10,
          "the certificate key file before the key file's half");
    check(!cert_keys::load_user_cert_key("", k16.string(), key, how), "a 16-byte EEPROM key holds no certificate key");
    check(!cert_keys::load_user_cert_key(bad.string(), "", key, how), "a certificate key file of another size is refused");
    fs::remove_all(dir);
}

// A generated XBE (headers only, a 64 KB image at 0x10000) with a made-up
// certificate; its code copies the three key exports through its kernel
// thunk table, as XNet and the save code read them, then sets a flag.
namespace guest {
constexpr uint32_t BASE = 0x10000, ENTRY = 0x900, THUNKS = 0xA00, CERT = 0x300, RESULTS = 0xC00;
constexpr uint32_t ORD_LAN = 353, ORD_SIGNATURE = 325, ORD_ALTERNATE = 354;

std::vector<uint8_t> keys_xbe(uint8_t lan_first) {
    std::vector<uint8_t> f(0x1000, 0);
    auto put = [&](uint32_t off, uint32_t v) { std::memcpy(&f[off], &v, 4); };
    std::memcpy(f.data(), "XBEH", 4);
    put(0x104, BASE);
    put(0x108, 0x1000);                          // size of headers
    put(0x10C, 0x10000);                         // size of image
    put(0x110, 0x178);
    put(0x118, BASE + CERT);                     // certificate
    put(0x120, BASE + 0x800);                    // section headers (none)
    put(0x128, (BASE + ENTRY) ^ 0xA8FC57ABu);    // entry point (retail key)
    put(0x130, 0x10000);                         // stack
    put(0x158, (BASE + THUNKS) ^ 0x5B6D40B6u);   // kernel thunk table
    put(CERT, cert_keys::CERT_MIN_SIZE);
    put(CERT + 0xA0, 7);                         // game regions: all
    for (int i = 0; i < 16; ++i) {
        f[CERT + cert_keys::LAN_KEY + i] = uint8_t(lan_first + i);
        f[CERT + cert_keys::SIGNATURE_KEY + i] = uint8_t(0x50 + i);
    }
    for (int j = 0; j < 16; ++j)
        for (int i = 0; i < 16; ++i) f[CERT + cert_keys::ALT_KEYS + 16 * j + i] = uint8_t(j * 16 + i);
    const uint32_t ords[] = {ORD_LAN, ORD_SIGNATURE, ORD_ALTERNATE};
    for (int i = 0; i < 3; ++i) put(THUNKS + 4 * i, 0x80000000u | ords[i]);
    put(THUNKS + 12, 0);
    std::vector<uint8_t> code;
    auto imm = [&](uint32_t v) { for (int i = 0; i < 4; ++i) code.push_back(uint8_t(v >> (8 * i))); };
    for (uint32_t i = 0; i < 3; ++i) {
        code.insert(code.end(), {0x8B, 0x35}); imm(BASE + THUNKS + 4 * i);       // mov esi, [thunk]
        if (i == 2) { code.insert(code.end(), {0x81, 0xC6}); imm(15 * 16); }    // add esi, key 15
        code.push_back(0xBF); imm(BASE + RESULTS + 16 * i);                         // mov edi, out
        code.push_back(0xB9); imm(4);                                           // mov ecx, 4
        code.insert(code.end(), {0xF3, 0xA5});                                  // rep movsd
    }
    code.insert(code.end(), {0xC7, 0x05}); imm(BASE + RESULTS + 48); imm(1);         // mov [done], 1
    code.insert(code.end(), {0xEB, 0xFE});                                      // jmp $
    std::memcpy(&f[ENTRY], code.data(), code.size());
    return f;
}

// Boots it under HLE (cert_key_path: a key file, or none) and returns the
// 48 bytes the title copied: LAN, signature, alternate key 15.
bool run(const fs::path& dir, const std::string& cert_key_path, uint8_t lan_first, uint8_t out[48]) {
    const std::vector<uint8_t> xbe = keys_xbe(lan_first);
    std::ofstream(dir / "default.xbe", std::ios::binary)
        .write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));
    BootConfig cfg;
    cfg.xbe_path = (dir / "default.xbe").string();
    cfg.hdd_dir = (dir / "hdd").string();
    cfg.cert_key_path = cert_key_path;
    XboxSystem sys;
    if (!boot_hle(sys, cfg)) return false;
    uint32_t done = 0;
    for (int i = 0; i < 100000 && !done; ++i) {
        run_step(sys, 10000);
        std::memcpy(&done, sys.exec->phys + xbe::hle_ram_pa(sys.exec->ctx, BASE + RESULTS + 48), 4);
    }
    std::memcpy(out, sys.exec->phys + xbe::hle_ram_pa(sys.exec->ctx, BASE + RESULTS), 48);
    sys.shutdown();
    return done == 1;
}
}  // namespace guest

static void test_guest_reads_keys() {
    std::printf("A title reads its keys through its kernel imports (HLE)\n");
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_test_title_keys_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "hdd");
    const fs::path key_file = dir / "cert.bin";
    write_file(key_file, 16, 0x00);   // made-up certificate key 00..0F
    uint8_t out[48], lan[16], sig[16], alt15[16];
    hex16("e01f5e4c3eaf6ddbd6ac4c6dc9e76e84", lan);
    hex16("6e668e799c3476621a75d714fff4b4ea", sig);
    hex16("5d96c7b40a9615e71077c7c2a75ae676", alt15);
    check(guest::run(dir, key_file.string(), 0xA0, out), "the title ran and copied the keys");
    check(!std::memcmp(out, lan, 16), "XboxLANKey (353) is the certificate's LAN key under the user's key");
    check(!std::memcmp(out + 16, sig, 16), "XboxSignatureKey (325)");
    check(!std::memcmp(out + 32, alt15, 16), "XboxAlternateSignatureKeys[15] (354)");

    // Without a certificate key: under a zero key, the same on every
    // instance (two copies of Xermu agree; no console does).
    const uint8_t zero[16] = {};
    uint8_t cert[cert_keys::CERT_MIN_SIZE] = {};
    const std::vector<uint8_t> xbe = guest::keys_xbe(0xA0);
    std::memcpy(cert, xbe.data() + guest::CERT, sizeof cert);
    cert_keys::TitleKeys k;
    cert_keys::derive(zero, cert, sizeof cert, k);
    check(guest::run(dir, "", 0xA0, out) && !std::memcmp(out, k.lan, 16) && std::memcmp(out, lan, 16),
          "no certificate key: XboxLANKey is the LAN key under a zero key");
    uint8_t other[48];
    check(guest::run(dir, "", 0xB0, other) && std::memcmp(out, other, 16),
          "another title's LAN key gives another XboxLANKey");
    std::error_code ec;
    fs::remove_all(dir, ec);
}

int main() {
    test_derive();
    test_load();
    test_guest_reads_keys();
    std::printf(failures ? "FAILED (%d)\n" : "PASS\n", failures);
    return failures ? 1 : 0;
}
