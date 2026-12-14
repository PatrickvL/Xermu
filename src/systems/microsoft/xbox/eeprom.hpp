// ---------------------------------------------------------------------------
// eeprom.hpp — the Xbox's 256-byte configuration EEPROM.
//
//   0x00  security section (encrypted with the BIOS's EEPROM key):
//         HMAC hash [20], then RC4-encrypted: confounder [8], HDD key [16],
//         game region [4]
//   0x30  factory section (plain): checksum, serial [12] @0x34, MAC [6]
//         @0x40, online key [16] @0x48, video standard @0x58
//   0x60  user section (plain): checksum, then XBOX_USER_SETTINGS (time
//         zone, language, video and audio flags, parental control, ...)
//
// Online services (Xbox Live, Insignia) identify a console by its serial,
// MAC and online key, and the HDD key protects what is stored on its hard
// disk, so signing in needs the user's own console's EEPROM (and HDD).  An
// eeprom.bin dump can be imported; nothing of a real console ships here.
// The security section is decrypted only with an EEPROM key the user
// provides (their own BIOS's): hash = HMAC-SHA1(key, confounder..region),
// RC4 key = HMAC-SHA1(key, hash).  Without it the HDD key stays unknown and
// the game region defaults to North America.
// ---------------------------------------------------------------------------
#pragma once

#include "sha1.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace systems::inline microsoft::xbox {

struct XboxEeprom {
    static constexpr size_t SIZE = 256;
    static constexpr size_t KEY_SIZE = 16;
    // Offsets.
    static constexpr size_t HASH = 0x00, CONFOUNDER = 0x14, HDD_KEY = 0x1C, GAME_REGION = 0x2C;
    static constexpr size_t FACTORY_CHECKSUM = 0x30, SERIAL = 0x34, MAC = 0x40, ONLINE_KEY = 0x48;
    static constexpr size_t VIDEO_STANDARD = 0x58, USER = 0x60;
    static constexpr size_t SECURE_LEN = 0x1C;   // confounder + HDD key + region

    uint8_t  raw[SIZE] = {};
    bool     imported = false;        // from the user's file (else: no EEPROM, HLE defaults)
    bool     security_valid = false;  // security section decrypted and its hash verified
    uint8_t  hdd_key[16] = {};
    uint32_t game_region = 1;         // North America unless decrypted
    std::string source;

    const uint8_t* serial() const     { return raw + SERIAL; }
    const uint8_t* mac() const        { return raw + MAC; }
    const uint8_t* online_key() const { return raw + ONLINE_KEY; }
    const uint8_t* user() const       { return raw + USER; }       // 0x60 bytes from the checksum
    uint32_t video_standard() const   { return get32(raw + VIDEO_STANDARD); }

    // The EEPROM's checksum over [p, p + len): 32-bit words added with the
    // carries folded in, inverted.  The fold is an end-around add (add, then
    // adc 0): its own carry goes back in too.
    static uint32_t checksum(const uint8_t* p, size_t len) {
        uint64_t sum = 0;
        for (size_t i = 0; i + 4 <= len; i += 4) sum += get32(p + i);
        const uint32_t high = uint32_t(sum >> 32), low = uint32_t(sum);
        uint32_t s = high + low;
        if (s < low) ++s;
        return ~s;
    }
    bool factory_checksum_ok() const { return get32(raw + FACTORY_CHECKSUM) == checksum(raw + SERIAL, 0x2C); }
    bool user_checksum_ok() const    { return get32(raw + USER) == checksum(raw + USER + 4, 0x5C); }

    // Load a 256-byte dump.  On failure `err` says why.
    bool load(const std::string& path, std::string& err) {
        std::vector<uint8_t> d;
        if (!read_file(path, d)) { err = "cannot read " + path; return false; }
        if (d.size() != SIZE) { err = path + ": an EEPROM dump is 256 bytes (got " + std::to_string(d.size()) + ")"; return false; }
        memcpy(raw, d.data(), SIZE);
        imported = true;
        security_valid = false;
        memset(hdd_key, 0, sizeof hdd_key);
        game_region = 1;
        source = path;
        return true;
    }

    // Decrypt the security section with the user's EEPROM key; false (and
    // nothing changed) when the hash does not verify: another BIOS's key.
    bool decrypt_security(const uint8_t key[KEY_SIZE]) {
        uint8_t secure[SECURE_LEN];
        memcpy(secure, raw + CONFOUNDER, SECURE_LEN);
        uint8_t seed[20];
        sha1_detail::hmac_sha1(key, KEY_SIZE, raw + HASH, 20, nullptr, 0, seed);
        rc4(seed, sizeof seed, secure, SECURE_LEN);
        uint8_t check[20];
        sha1_detail::hmac_sha1(key, KEY_SIZE, secure, SECURE_LEN, nullptr, 0, check);
        if (memcmp(check, raw + HASH, 20) != 0) return false;
        memcpy(hdd_key, secure + (HDD_KEY - CONFOUNDER), 16);
        game_region = get32(secure + (GAME_REGION - CONFOUNDER));
        security_valid = true;
        return true;
    }

    // The built-in EEPROM (no user EEPROM imported): the layout of a real
    // console's (xboxdevwiki "EEPROM"), with valid factory and user section
    // checksums, and the defaults HLE's synthesised image has (XC_MAX_ALL):
    // NTSC-M, game region North America, English, DVD region 1.
    //   0x00-0x2B  security section: zero (no encryption; the game region
    //              at 0x2C stays plain: 1 = North America)
    //   0x30       factory checksum over 0x34-0x5F
    //   0x34       serial [12], 0x40 MAC [6], 0x48 online key [16] (zero),
    //   0x58       video standard (0x00400100 NTSC-M)
    //   0x60       user checksum over 0x64-0xBF
    //   0x90       language (1 English), 0x94 video flags, 0x98 audio flags
    //              (0: stereo), 0x9C-0xA4 parental control (0: none),
    //   0xBC       DVD region (1)
    static void init_default(uint8_t image[SIZE]) {
        memset(image, 0, SIZE);
        image[GAME_REGION] = 0x01;                            // North America
        memcpy(image + SERIAL, "000000000000", 12);
        static const uint8_t mac[6] = { 0x00, 0x50, 0xF2, 0x00, 0x00, 0x01 };
        memcpy(image + MAC, mac, 6);
        put32(image + VIDEO_STANDARD, 0x00400100);            // NTSC-M
        put32(image + 0x90, 1);                               // language: English
        put32(image + 0xBC, 1);                               // DVD region 1
        refresh_checksums(image);
    }
    // The factory and user section checksums.
    static void refresh_checksums(uint8_t image[SIZE]) {
        put32(image + FACTORY_CHECKSUM, checksum(image + SERIAL, 0x2C));
        put32(image + USER, checksum(image + USER + 4, 0x5C));
    }

    // Encrypt a plain security section in place (the inverse of
    // decrypt_security): the built-in EEPROM when a key is given, and test
    // images.
    static void encrypt_security(uint8_t image[SIZE], const uint8_t key[KEY_SIZE]) {
        sha1_detail::hmac_sha1(key, KEY_SIZE, image + CONFOUNDER, SECURE_LEN, nullptr, 0, image + HASH);
        uint8_t seed[20];
        sha1_detail::hmac_sha1(key, KEY_SIZE, image + HASH, 20, nullptr, 0, seed);
        rc4(seed, sizeof seed, image + CONFOUNDER, SECURE_LEN);
    }

    // The EEPROM key from a key file: 16 bytes, or the 32-byte nboxkrnl key
    // file (EEPROM key first).
    static bool load_key(const std::string& path, uint8_t key[KEY_SIZE], std::string& err) {
        std::vector<uint8_t> d;
        if (!read_file(path, d)) { err = "cannot read " + path; return false; }
        if (d.size() != 16 && d.size() != 32) { err = path + ": a key file is 16 or 32 bytes"; return false; }
        memcpy(key, d.data(), KEY_SIZE);
        return true;
    }

    static uint32_t get32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
    static void put32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }

    // Game regions (the EEPROM's and an XBE certificate's allowed set).
    static constexpr uint32_t REGION_NA = 1, REGION_JAPAN = 2, REGION_REST_OF_WORLD = 4;
    // The region a console following the title would report: `current`
    // when the certificate's `allowed` set has it, else the first region it
    // allows (North America, Japan, the rest of the world), else `current`.
    // A real console never switches: this is the opt-in "follow the title"
    // setting's choice.
    static uint32_t region_for_title(uint32_t current, uint32_t allowed) {
        if (allowed & current & 7) return current;
        for (uint32_t r : {REGION_NA, REGION_JAPAN, REGION_REST_OF_WORLD})
            if (allowed & r) return r;
        return current;
    }

private:
    static bool read_file(const std::string& path, std::vector<uint8_t>& out) {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return false;
        uint8_t buf[512];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0 && out.size() < 4096) out.insert(out.end(), buf, buf + n);
        fclose(f);
        return true;
    }
    static void rc4(const uint8_t* key, size_t key_len, uint8_t* data, size_t len) {
        uint8_t s[256];
        for (int i = 0; i < 256; ++i) s[i] = uint8_t(i);
        for (int i = 0, j = 0; i < 256; ++i) {
            j = (j + s[i] + key[size_t(i) % key_len]) & 0xFF;
            uint8_t t = s[i]; s[i] = s[j]; s[j] = t;
        }
        for (size_t n = 0, i = 0, j = 0; n < len; ++n) {
            i = (i + 1) & 0xFF;
            j = (j + s[i]) & 0xFF;
            uint8_t t = s[i]; s[i] = s[j]; s[j] = t;
            data[n] ^= s[(s[i] + s[j]) & 0xFF];
        }
    }
};

} // namespace systems::xbox
