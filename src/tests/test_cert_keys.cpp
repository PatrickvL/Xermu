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
#include "systems/microsoft/xbox/bios_cert_key.hpp"
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/xbox_system.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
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
bool run(const fs::path& dir, const std::string& cert_key_path, uint8_t lan_first, uint8_t out[48],
         const std::function<void(BootConfig&)>& tweak = {}, std::string* log = nullptr) {
    const std::vector<uint8_t> xbe = keys_xbe(lan_first);
    std::ofstream(dir / "default.xbe", std::ios::binary)
        .write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));
    BootConfig cfg;
    cfg.xbe_path = (dir / "default.xbe").string();
    cfg.hdd_dir = (dir / "hdd").string();
    cfg.cert_key_path = cert_key_path;
    if (tweak) tweak(cfg);
    XboxSystem sys;
    if (!boot_hle(sys, cfg, [&](const char* m) { if (log) { *log += m; *log += '\n'; } })) return false;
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

// A synthetic BIOS (no real key material): a 256 KB image of made-up
// bytes whose 2BL region (24 KB below the top 512 bytes) holds a made-up
// 2BL: the magic at +0x5FE4, a made-up EEPROM key at +0x6C and certificate
// key at +0x7C, RC4-encrypted with a made-up "MCPX" key; and a made-up MCPX
// ROM with that key at 0x1A5.
namespace synth {
constexpr size_t IMAGE = 0x40000;
const uint8_t MCPX_KEY[16] = {0x3C, 0x91, 0x07, 0xE5, 0x5A, 0x12, 0xC8, 0x6F, 0x44, 0xB0, 0x29, 0xD3, 0x8E, 0x71, 0x16, 0xFA};
const uint8_t EEPROM_KEY[16] = {0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x6B, 0x6C, 0x6D, 0x6E, 0x6F, 0x70};
const uint8_t CERT_KEY[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};

std::vector<uint8_t> bios(bool encrypt, const uint8_t* cert_key = CERT_KEY) {
    std::vector<uint8_t> img(IMAGE);
    uint32_t x = 0x2545F491u;
    for (uint8_t& b : img) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; b = uint8_t(x); }
    uint8_t* bl2 = img.data() + IMAGE - bios_cert_key::BL2_FLASH_END - bios_cert_key::BL2_SIZE;
    const uint32_t magic = bios_cert_key::BL2_MAGIC;
    std::memcpy(bl2 + bios_cert_key::BL2_MAGIC_OFF, &magic, 4);
    std::memcpy(bl2 + bios_cert_key::EEPROM_KEY_OFF, EEPROM_KEY, 16);
    std::memcpy(bl2 + bios_cert_key::CERT_KEY_OFF, cert_key, 16);
    if (encrypt) bios_cert_key::detail::rc4(MCPX_KEY, 16, bl2, bios_cert_key::BL2_SIZE);
    return img;
}
std::vector<uint8_t> mcpx_rom(const uint8_t* key = MCPX_KEY) {
    std::vector<uint8_t> rom(512, 0x90);
    std::memcpy(rom.data() + bios_cert_key::MCPX_KEY_OFF, key, 16);
    return rom;
}
// A made-up console's EEPROM, its security section under `eeprom_key`.
std::vector<uint8_t> eeprom(const uint8_t* eeprom_key) {
    std::vector<uint8_t> e(XboxEeprom::SIZE);
    XboxEeprom::init_default(e.data());
    XboxEeprom::encrypt_security(e.data(), eeprom_key);
    return e;
}
void save(const fs::path& p, const std::vector<uint8_t>& d) {
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
}
}  // namespace synth

static void test_bios_cert_key() {
    std::printf("The certificate key in the user's BIOS (synthetic image)\n");
    using bios_cert_key::Result;
    using K = bios_cert_key::Rc4Key;
    K mcpx, wrong;
    std::memcpy(mcpx.data(), synth::MCPX_KEY, 16);
    wrong = mcpx;
    wrong[0] ^= 1;
    uint8_t key[16];
    const std::vector<uint8_t> enc = synth::bios(true), plain = synth::bios(false);
    check(bios_cert_key::find(enc.data(), enc.size(), {mcpx}, nullptr, key) == Result::Found &&
              !std::memcmp(key, synth::CERT_KEY, 16), "found in the 2BL its MCPX key decrypts");
    check(bios_cert_key::find(plain.data(), plain.size(), {}, nullptr, key) == Result::Found &&
              !std::memcmp(key, synth::CERT_KEY, 16), "found in a 2BL in plain view");
    std::vector<uint8_t> bank2(plain.size() * 2);   // a 512 KB image: the top bank boots
    std::memcpy(bank2.data() + plain.size(), plain.data(), plain.size());
    check(bios_cert_key::find(bank2.data(), bank2.size(), {}, nullptr, key) == Result::Found, "in the top bank of a bigger image");
    check(bios_cert_key::find(enc.data(), enc.size(), {}, nullptr, key) == Result::No2bl, "no key to decrypt it: no 2BL");
    check(bios_cert_key::find(enc.data(), enc.size(), {wrong}, nullptr, key) == Result::No2bl, "another key: no 2BL (no magic)");
    check(bios_cert_key::find(enc.data(), 1000, {mcpx}, nullptr, key) == Result::No2bl, "an image too small");
    const uint8_t erased[16] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
    const std::vector<uint8_t> nop = synth::bios(true, erased);
    check(bios_cert_key::find(nop.data(), nop.size(), {mcpx}, nullptr, key) == Result::Erased, "a NOP-filled field is no key");

    // The user's EEPROM: the EEPROM key beside it must verify it.
    XboxEeprom mine, other;
    const std::vector<uint8_t> e1 = synth::eeprom(synth::EEPROM_KEY);
    uint8_t other_key[16];
    std::memcpy(other_key, synth::EEPROM_KEY, 16);
    other_key[15] ^= 0x80;
    const std::vector<uint8_t> e2 = synth::eeprom(other_key);
    std::memcpy(mine.raw, e1.data(), XboxEeprom::SIZE);
    mine.imported = true;
    std::memcpy(other.raw, e2.data(), XboxEeprom::SIZE);
    other.imported = true;
    check(bios_cert_key::find(enc.data(), enc.size(), {mcpx}, &mine, key) == Result::Found,
          "the EEPROM key beside it verifies the user's EEPROM: taken");
    check(bios_cert_key::find(enc.data(), enc.size(), {mcpx}, &other, key) == Result::EepromMismatch,
          "another console's EEPROM: not taken");
    check(!mine.security_valid, "the caller's EEPROM is left as it was");

    // From files: the MCPX ROM's key, or an RC4 key file; the reasons.
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_test_bios_cert_" + std::to_string(std::random_device{}()) + "_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    synth::save(dir / "bios.bin", enc);
    synth::save(dir / "mcpx.bin", synth::mcpx_rom());
    synth::save(dir / "rc4.bin", std::vector<uint8_t>(synth::MCPX_KEY, synth::MCPX_KEY + 16));
    std::string why;
    std::memset(key, 0, 16);
    check(bios_cert_key::load((dir / "bios.bin").string(), (dir / "mcpx.bin").string(), "", nullptr, key, why) ==
              Result::Found && !std::memcmp(key, synth::CERT_KEY, 16), "load: with the MCPX ROM");
    check(bios_cert_key::load((dir / "bios.bin").string(), "", (dir / "rc4.bin").string(), nullptr, key, why) ==
              Result::Found, "load: with an RC4 key file");
    check(bios_cert_key::load((dir / "bios.bin").string(), "", "", nullptr, key, why) == Result::No2bl &&
              why.find("MCPX") != std::string::npos, "load: no key, and why");
    check(bios_cert_key::load("", "", "", nullptr, key, why) == Result::NoBios, "load: no BIOS");
    check(bios_cert_key::load((dir / "missing.bin").string(), "", "", nullptr, key, why) == Result::NoBios, "load: unreadable");
    fs::remove_all(dir);
}

// A title under HLE reads the keys under the BIOS's certificate key; a key
// file wins over it; without the MCPX ROM, zero.
static void test_guest_bios_key() {
    std::printf("A title's keys under the certificate key of the user's BIOS (HLE)\n");
#ifdef _WIN32
    _putenv_s("XERMU_KEY_BIOS", "");
    _putenv_s("XERMU_EEPROM", "");
    _putenv_s("XERMU_CERT_KEY_BIOS", "");
#else
    unsetenv("XERMU_KEY_BIOS");
    unsetenv("XERMU_EEPROM");
    unsetenv("XERMU_CERT_KEY_BIOS");
#endif
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_test_bios_title_keys_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "hdd");
    synth::save(dir / "bios.bin", synth::bios(true));
    synth::save(dir / "mcpx.bin", synth::mcpx_rom());
    // opt_in: the switch (BootConfig::cert_key_from_bios); off by default.
    auto with_bios = [&](bool rom, bool opt_in = true) {
        return [&, rom, opt_in](BootConfig& c) {
            c.bios_path = (dir / "bios.bin").string();
            if (rom) c.mcpx_path = (dir / "mcpx.bin").string();
            c.cert_key_from_bios = opt_in;
        };
    };
    uint8_t cert[cert_keys::CERT_MIN_SIZE] = {};
    const std::vector<uint8_t> xbe = guest::keys_xbe(0xA0);
    std::memcpy(cert, xbe.data() + guest::CERT, sizeof cert);
    cert_keys::TitleKeys under_bios, under_zero, under_file;
    const uint8_t zero[16] = {};
    uint8_t file_key[16];
    for (int i = 0; i < 16; ++i) file_key[i] = uint8_t(0xC0 + i);
    cert_keys::derive(synth::CERT_KEY, cert, sizeof cert, under_bios);
    cert_keys::derive(zero, cert, sizeof cert, under_zero);
    cert_keys::derive(file_key, cert, sizeof cert, under_file);
    uint8_t out[48];
    std::string log;
    check(guest::run(dir, "", 0xA0, out, with_bios(true), &log) && !std::memcmp(out, under_bios.lan, 16) &&
              !std::memcmp(out + 16, under_bios.signature, 16) && !std::memcmp(out + 32, under_bios.alternate[15], 16),
          "XboxLANKey, XboxSignatureKey, alternate key 15 under the BIOS's key");
    check(log.find("[boot] certificate key: from BIOS") != std::string::npos, "logged: from BIOS");
    // Not opted in: the BIOS and its MCPX ROM there, still the zero key.
    log.clear();
    check(guest::run(dir, "", 0xA0, out, with_bios(true, false), &log) && !std::memcmp(out, under_zero.lan, 16) &&
              !std::memcmp(out + 16, under_zero.signature, 16), "not opted in: the zero key, BIOS or not");
    check(log.find("[boot] certificate key: zero\n") != std::string::npos && log.find("from BIOS") == std::string::npos &&
              log.find("not taken from") == std::string::npos, "logged: zero, and nothing of the BIOS");
    // Not opted in, the BIOS is not read for the key: an unreadable one says nothing.
    log.clear();
    check(guest::run(dir, "", 0xA0, out, [&](BootConfig& c) { c.bios_path = (dir / "missing.bin").string(); }, &log) &&
              log.find("certificate key not taken") == std::string::npos &&
              log.find("[boot] certificate key: zero\n") != std::string::npos,
          "not opted in: no BIOS read for the key");
    // As the frontend boots a title with the switch on: the BIOS files it
    // found for BIOS boots in cert_bios_path / cert_mcpx_path (no
    // bios_path: not a BIOS boot).
    log.clear();
    check(guest::run(dir, "", 0xA0, out,
                     [&](BootConfig& c) {
                         c.cert_key_from_bios = true;
                         c.cert_bios_path = (dir / "bios.bin").string();
                         c.cert_mcpx_path = (dir / "mcpx.bin").string();
                     },
                     &log) &&
              !std::memcmp(out, under_bios.lan, 16) && log.find("[boot] certificate key: from BIOS") != std::string::npos,
          "the frontend's found BIOS files (cert_bios_path, cert_mcpx_path): from the BIOS");
    // XERMU_CERT_KEY_BIOS=1 opts in too.
#ifdef _WIN32
    _putenv_s("XERMU_CERT_KEY_BIOS", "1");
#else
    setenv("XERMU_CERT_KEY_BIOS", "1", 1);
#endif
    check(guest::run(dir, "", 0xA0, out, with_bios(true, false)) && !std::memcmp(out, under_bios.lan, 16),
          "XERMU_CERT_KEY_BIOS=1: from the BIOS");
#ifdef _WIN32
    _putenv_s("XERMU_CERT_KEY_BIOS", "");
#else
    unsetenv("XERMU_CERT_KEY_BIOS");
#endif
    synth::save(dir / "cert.bin", std::vector<uint8_t>(file_key, file_key + 16));
    log.clear();
    check(guest::run(dir, (dir / "cert.bin").string(), 0xA0, out, with_bios(true), &log) &&
              !std::memcmp(out, under_file.lan, 16), "a certificate key file wins over the BIOS");
    check(log.find("[boot] certificate key: from file") != std::string::npos, "logged: from file");
    log.clear();
    check(guest::run(dir, "", 0xA0, out, with_bios(false), &log) && !std::memcmp(out, under_zero.lan, 16),
          "the BIOS's 2BL without its MCPX ROM: zero");
    check(log.find("[boot] certificate key: zero") != std::string::npos &&
              log.find("not taken from the BIOS") != std::string::npos, "logged: zero, and why");
    std::error_code ec;
    fs::remove_all(dir, ec);
}

int main() {
    test_derive();
    test_load();
    test_guest_reads_keys();
    test_bios_cert_key();
    test_guest_bios_key();
    std::printf(failures ? "FAILED (%d)\n" : "PASS\n", failures);
    return failures ? 1 : 0;
}
