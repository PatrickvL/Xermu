// test_eeprom.cpp — importing an EEPROM dump (src/systems/microsoft/xbox/eeprom.hpp): a
// synthetic image (made-up serial, MAC, keys and settings, encrypted with an
// arbitrary test key, not any real console's or BIOS's) is written, loaded,
// checksummed and its security section decrypted.
#include "systems/microsoft/xbox/eeprom.hpp"
#include "systems/microsoft/xbox/smbus.hpp"

#include <cstdio>
#include <cstring>
#include <string>

using namespace systems::xbox;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static const uint8_t TEST_KEY[16] = {0x10, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0xFE,
                                     0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};
static const uint8_t HDD_KEY[16]  = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7,
                                     0xA8, 0xA9, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF};
static const uint8_t MAC[6]       = {0x00, 0x50, 0xF2, 0xAA, 0xBB, 0xCC};

static void put32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }

static void build_image(uint8_t img[XboxEeprom::SIZE]) {
    memset(img, 0, XboxEeprom::SIZE);
    memcpy(img + XboxEeprom::CONFOUNDER, "CONFOUND", 8);
    memcpy(img + XboxEeprom::HDD_KEY, HDD_KEY, 16);
    put32(img + XboxEeprom::GAME_REGION, 4);                        // Europe
    memcpy(img + XboxEeprom::SERIAL, "123456789012", 12);
    memcpy(img + XboxEeprom::MAC, MAC, 6);
    for (int i = 0; i < 16; ++i) img[XboxEeprom::ONLINE_KEY + i] = uint8_t(0x40 + i);
    put32(img + XboxEeprom::VIDEO_STANDARD, 0x00800300);            // PAL-I
    put32(img + XboxEeprom::FACTORY_CHECKSUM, XboxEeprom::checksum(img + XboxEeprom::SERIAL, 0x2C));
    put32(img + XboxEeprom::USER + 0x30, 2);                        // language
    put32(img + XboxEeprom::USER, XboxEeprom::checksum(img + XboxEeprom::USER + 4, 0x5C));
    XboxEeprom::encrypt_security(img, TEST_KEY);
}

static std::string write_file(const char* name, const void* data, size_t n) {
    std::string path = std::string("test_eeprom_") + name;
    FILE* f = fopen(path.c_str(), "wb");
    if (f) { fwrite(data, 1, n, f); fclose(f); }
    return path;
}

int main() {
    // The checksum's fold is an end-around add (add eax, ebx; adc eax, 0):
    // FFFFFFFF + FFFFFFFF + 1 = 1:FFFFFFFF, folded 1 + FFFFFFFF = 0 carry 1,
    // so 1, inverted FFFFFFFE (dropping the fold's carry gave FFFFFFFF).
    {
        const uint8_t words[12] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 1, 0, 0, 0 };
        CHECK(XboxEeprom::checksum(words, 12) == 0xFFFFFFFEu);
        const uint8_t plain[8] = { 1, 0, 0, 0, 2, 0, 0, 0 };   // no carries: ~3
        CHECK(XboxEeprom::checksum(plain, 8) == ~3u);
    }
    // The built-in EEPROM, encrypted with a key as boot_xkernel does when one
    // is given, decrypts to its plain values: North America, HDD key zero.
    {
        systems::xbox::SmbusState smb;
        XboxEeprom e;
        XboxEeprom::encrypt_security(smb.eeprom.data, TEST_KEY);
        memcpy(e.raw, smb.eeprom.data, XboxEeprom::SIZE);
        static const uint8_t zero[16] = {};
        CHECK(e.decrypt_security(TEST_KEY) && e.game_region == XboxEeprom::REGION_NA &&
              memcmp(e.hdd_key, zero, 16) == 0);
    }
    uint8_t img[XboxEeprom::SIZE];
    build_image(img);
    CHECK(memcmp(img + XboxEeprom::HDD_KEY, HDD_KEY, 16) != 0);     // encrypted at rest
    std::string path = write_file("eeprom.bin", img, sizeof img);

    printf("load\n");
    XboxEeprom e;
    std::string err;
    CHECK(e.load(path, err));
    CHECK(e.imported && !e.security_valid);
    CHECK(e.factory_checksum_ok());
    CHECK(e.user_checksum_ok());
    CHECK(memcmp(e.serial(), "123456789012", 12) == 0);
    CHECK(memcmp(e.mac(), MAC, 6) == 0);
    CHECK(e.online_key()[0] == 0x40 && e.online_key()[15] == 0x4F);
    CHECK(e.video_standard() == 0x00800300);
    CHECK(XboxEeprom::get32(e.user() + 0x30) == 2);
    CHECK(e.game_region == 1);                                      // unknown until decrypted

    printf("security section\n");
    uint8_t wrong[16];
    memcpy(wrong, TEST_KEY, 16);
    wrong[0] ^= 1;
    CHECK(!e.decrypt_security(wrong));
    CHECK(!e.security_valid && e.game_region == 1);
    CHECK(e.decrypt_security(TEST_KEY));
    CHECK(e.security_valid);
    CHECK(memcmp(e.hdd_key, HDD_KEY, 16) == 0);
    CHECK(e.game_region == 4);

    printf("key files\n");
    uint8_t key[16], key32[32] = {};
    memcpy(key32, TEST_KEY, 16);
    CHECK(XboxEeprom::load_key(write_file("key16.bin", TEST_KEY, 16), key, err));
    CHECK(memcmp(key, TEST_KEY, 16) == 0);
    memset(key, 0, 16);
    CHECK(XboxEeprom::load_key(write_file("key32.bin", key32, 32), key, err));
    CHECK(memcmp(key, TEST_KEY, 16) == 0);
    CHECK(!XboxEeprom::load_key(write_file("key20.bin", key32, 20), key, err));

    printf("bad dumps\n");
    XboxEeprom bad;
    CHECK(!bad.load(write_file("short.bin", img, 255), err));
    CHECK(!bad.imported);
    CHECK(!bad.load("test_eeprom_missing.bin", err));
    img[XboxEeprom::SERIAL] ^= 1;                                   // a damaged factory section
    XboxEeprom damaged;
    CHECK(damaged.load(write_file("damaged.bin", img, sizeof img), err));
    CHECK(!damaged.factory_checksum_ok());

    printf("region following the title\n");
    using E = XboxEeprom;
    CHECK(E::region_for_title(E::REGION_NA, 0x80000007) == E::REGION_NA);          // allowed: kept
    CHECK(E::region_for_title(E::REGION_NA, E::REGION_JAPAN) == E::REGION_JAPAN);  // a Japanese title
    CHECK(E::region_for_title(E::REGION_JAPAN, E::REGION_NA | E::REGION_REST_OF_WORLD) == E::REGION_NA);
    CHECK(E::region_for_title(E::REGION_REST_OF_WORLD, E::REGION_REST_OF_WORLD) == E::REGION_REST_OF_WORLD);
    CHECK(E::region_for_title(E::REGION_JAPAN, 0x80000000) == E::REGION_JAPAN);    // none of the three: kept

    for (const char* n : {"eeprom.bin", "key16.bin", "key32.bin", "key20.bin", "short.bin", "damaged.bin"})
        remove((std::string("test_eeprom_") + n).c_str());
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
