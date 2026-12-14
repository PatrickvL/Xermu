// test_cert_keys.cpp — the title keys under XboxCERTKey (cert_keys.hpp):
// HMAC-SHA1 of the certificate's LAN, signature and alternate keys, first
// 16 bytes, and where the user's certificate key is read from.
//
// The expected digests were computed with Python's hmac/hashlib (key
// 00..0F; LAN key A0..AF, signature key 50..5F, alternate key j: j*16..j*16+15).
#include "systems/microsoft/xbox/cert_keys.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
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

int main() {
    test_derive();
    test_load();
    std::printf(failures ? "FAILED (%d)\n" : "PASS\n", failures);
    return failures ? 1 : 0;
}
