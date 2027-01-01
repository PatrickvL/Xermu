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

    printf("MAC address\n");
    {
        // The built-in EEPROM: the fixed default MAC, checksums valid.
        uint8_t def[XboxEeprom::SIZE];
        XboxEeprom::init_default(def);
        XboxEeprom d;
        memcpy(d.raw, def, sizeof def);
        CHECK(memcmp(d.mac(), XboxEeprom::DEFAULT_MAC, 6) == 0 && d.factory_checksum_ok() && d.user_checksum_ok());
        // set_mac: the address and the factory checksum; nothing else.
        const uint8_t m[6] = {0x02, 0x12, 0x34, 0x56, 0x78, 0x9A};
        uint8_t before[XboxEeprom::SIZE];
        memcpy(before, d.raw, sizeof before);
        XboxEeprom::set_mac(d.raw, m);
        CHECK(memcmp(d.mac(), m, 6) == 0 && d.factory_checksum_ok() && d.user_checksum_ok());
        for (size_t i = 0; i < XboxEeprom::SIZE; ++i)
            if ((i < XboxEeprom::FACTORY_CHECKSUM || i >= XboxEeprom::FACTORY_CHECKSUM + 4) &&
                (i < XboxEeprom::MAC || i >= XboxEeprom::MAC + 6))
                CHECK(d.raw[i] == before[i]);
        CHECK(XboxEeprom::get32(d.raw + XboxEeprom::FACTORY_CHECKSUM) ==
              XboxEeprom::checksum(d.raw + XboxEeprom::SERIAL, 0x2C));
        // Parse and format: ':' or '-', either case; round trip in the canonical form.
        uint8_t p[6] = {};
        CHECK(XboxEeprom::parse_mac("02:12:34:56:78:9a", p) && memcmp(p, m, 6) == 0);
        CHECK(XboxEeprom::parse_mac("02-12-34-56-78-9A", p) && memcmp(p, m, 6) == 0);
        CHECK(XboxEeprom::format_mac(p) == "02:12:34:56:78:9A");
        CHECK(XboxEeprom::parse_mac("00:50:F2:00:00:01", p) && memcmp(p, XboxEeprom::DEFAULT_MAC, 6) == 0);
        // Rejected, `out` unchanged: multicast or broadcast, all zero, malformed.
        for (const char* t : {"01:00:5E:00:00:01", "FF:FF:FF:FF:FF:FF", "00:00:00:00:00:00", "02:12:34:56:78",
                              "02:12:34:56:78:9G", "02:12-34:56:78:9A", "0212:34:56:78:9A:", "", "02:12:34:56:78:9A0"}) {
            uint8_t q[6] = {9, 9, 9, 9, 9, 9};
            CHECK(!XboxEeprom::parse_mac(t, q) && q[0] == 9 && q[5] == 9);
        }
        // Generated: locally administered unicast, whatever the draws (all
        // ones, all zeros, a counter), and different from draw to draw.
        struct Fixed { uint32_t v; uint32_t operator()() { return v; } };
        for (uint32_t v : {0u, ~0u, 0x01010101u, 0xFEFEFEFEu}) {
            Fixed f{v};
            uint8_t g[6];
            XboxEeprom::random_mac(f, g);
            CHECK((g[0] & 0x03) == 0x02 && XboxEeprom::mac_usable(g));
            uint8_t back[6];
            CHECK(XboxEeprom::parse_mac(XboxEeprom::format_mac(g), back) && memcmp(back, g, 6) == 0);
        }
        struct Counter { uint32_t n = 0x12345678; uint32_t operator()() { return n += 0x9E3779B9u; } } c;
        uint8_t g1[6], g2[6];
        XboxEeprom::random_mac(c, g1);
        XboxEeprom::random_mac(c, g2);
        CHECK(memcmp(g1, g2, 6) != 0);
        const std::string r1 = XboxEeprom::random_mac(), r2 = XboxEeprom::random_mac();   // the host's source
        uint8_t h[6];
        CHECK(XboxEeprom::parse_mac(r1, h) && (h[0] & 0x03) == 0x02 && r1 != r2);
    }

    for (const char* n : {"eeprom.bin", "key16.bin", "key32.bin", "key20.bin", "short.bin", "damaged.bin"})
        remove((std::string("test_eeprom_") + n).c_str());
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
