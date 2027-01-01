#pragma once
// ---------------------------------------------------------------------------
// bios_cert_key.hpp — the console's certificate key (XboxCERTKey), found in
// the user's own BIOS image when they pass one and opt in (off by default:
// BootConfig::cert_key_from_bios, the boot's load_cert_key).
//
// A console's 2BL hands the kernel two 16-byte keys, the EEPROM key and the
// certificate key, from its own data (nboxkrnl takes them in that order at
// its entry, as a 32-byte key file).  In the 2BL of the MCPX 1.0 boot chain
// they sit at fixed offsets of the decrypted 2BL, with the kernel's RC4 key
// after them (public: "Understanding the Xbox boot process / flash
// structures", xbox-scene):
//   +0x6C  EEPROM key      +0x7C  certificate key      +0x8C  kernel key
// The 2BL is the 24 KB below the flash's top 512 bytes, RC4-encrypted with
// the MCPX 1.0 ROM's key; a good decryption has the magic 0x7854794A at
// +0x5FE4, which the MCPX ROM itself checks (xboxdevwiki, Boot Process).
//
// How a candidate is accepted without knowing the key in advance:
//   1. the 2BL region decrypts (or is in plain view) to a 2BL: the magic;
//   2. the certificate key there is not one repeated byte (an erased or
//      NOP-filled field);
//   3. when the user's EEPROM is given too, the EEPROM key beside it must
//      verify that EEPROM's security section (its HMAC-SHA1 hash, the check
//      a kernel makes): the layout is then confirmed on their own console's
//      data.  A key that fails this is not used.
// The RC4 keys tried are the user's own (their MCPX ROM's, an RC4 key file);
// none ships with Xermu.  A 2BL of the MCPX 1.1 chain (decrypted by the FBL
// under another scheme) is not found: the key stays what it was (a key
// file's, else zero).
//
// Read locally, held in memory only: never written, sent or logged.
// ---------------------------------------------------------------------------
#include "eeprom.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace systems::inline microsoft::xbox::bios_cert_key {

constexpr size_t KEY_SIZE = 16;
constexpr size_t BL2_SIZE = 0x6000, BL2_FLASH_END = 0x200;   // the 2BL: 24 KB below the top 512 bytes
constexpr size_t BL2_MAGIC_OFF = 0x5FE4;
constexpr uint32_t BL2_MAGIC = 0x7854794Au;
constexpr size_t EEPROM_KEY_OFF = 0x6C, CERT_KEY_OFF = 0x7C;
constexpr size_t MCPX_KEY_OFF = 0x1A5;                        // the RC4 key in an MCPX 1.0 ROM
using Rc4Key = std::array<uint8_t, KEY_SIZE>;

enum class Result { Found, NoBios, No2bl, Erased, EepromMismatch };

namespace detail {
inline void rc4(const uint8_t* key, size_t key_len, uint8_t* data, size_t len) {
    uint8_t s[256];
    for (int i = 0; i < 256; ++i) s[i] = uint8_t(i);
    for (int i = 0, j = 0; i < 256; ++i) {
        j = (j + s[i] + key[size_t(i) % key_len]) & 0xFF;
        const uint8_t t = s[i]; s[i] = s[j]; s[j] = t;
    }
    for (size_t n = 0, i = 0, j = 0; n < len; ++n) {
        i = (i + 1) & 0xFF;
        j = (j + s[i]) & 0xFF;
        const uint8_t t = s[i]; s[i] = s[j]; s[j] = t;
        data[n] ^= s[(s[i] + s[j]) & 0xFF];
    }
}
inline bool is_2bl(const uint8_t* bl2) {
    uint32_t m;
    memcpy(&m, bl2 + BL2_MAGIC_OFF, 4);
    return m == BL2_MAGIC;
}
inline bool read_file(const std::string& path, std::vector<uint8_t>& out, size_t limit) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0 && out.size() <= limit) out.insert(out.end(), buf, buf + n);
    fclose(f);
    return true;
}
}  // namespace detail

// The 2BL of the flash image `image` (its top bank: the 2BL sits below the
// image's top 512 bytes), in plain view or decrypted with one of `keys`,
// into `bl2` (BL2_SIZE bytes).  False when none gives the magic.
inline bool find_2bl(const uint8_t* image, size_t size, const std::vector<Rc4Key>& keys, uint8_t* bl2) {
    if (!image || size < BL2_SIZE + BL2_FLASH_END) return false;
    const uint8_t* at = image + size - BL2_FLASH_END - BL2_SIZE;
    memcpy(bl2, at, BL2_SIZE);
    if (detail::is_2bl(bl2)) return true;
    for (const Rc4Key& k : keys) {
        memcpy(bl2, at, BL2_SIZE);
        detail::rc4(k.data(), k.size(), bl2, BL2_SIZE);
        if (detail::is_2bl(bl2)) return true;
    }
    memset(bl2, 0, BL2_SIZE);
    return false;
}

// The certificate key in the flash image `image`, checked as the header
// says; `eeprom` (may be null): the user's imported EEPROM, whose security
// section the EEPROM key beside it must verify.
inline Result find(const uint8_t* image, size_t size, const std::vector<Rc4Key>& keys, const XboxEeprom* eeprom,
                   uint8_t out[KEY_SIZE]) {
    std::vector<uint8_t> bl2(BL2_SIZE);
    if (!find_2bl(image, size, keys, bl2.data())) return Result::No2bl;
    const uint8_t* cert = bl2.data() + CERT_KEY_OFF;
    bool varied = false;
    for (size_t i = 1; i < KEY_SIZE; ++i) varied |= cert[i] != cert[0];
    Result r = varied ? Result::Found : Result::Erased;
    if (r == Result::Found && eeprom && eeprom->imported) {
        XboxEeprom check = *eeprom;   // a copy: the caller's stays as it is
        if (!check.decrypt_security(bl2.data() + EEPROM_KEY_OFF)) r = Result::EepromMismatch;
        memset(check.hdd_key, 0, sizeof check.hdd_key);
    }
    if (r == Result::Found) memcpy(out, cert, KEY_SIZE);
    std::fill(bl2.begin(), bl2.end(), uint8_t(0));
    return r;
}

// The certificate key from the BIOS file at `bios_path`, trying the RC4 key
// of the MCPX ROM at `mcpx_path` and the 16-byte key file `rc4_key_path`
// (either may be empty).  `why` says why not, when not Found.
inline Result load(const std::string& bios_path, const std::string& mcpx_path, const std::string& rc4_key_path,
                   const XboxEeprom* eeprom, uint8_t out[KEY_SIZE], std::string& why) {
    if (bios_path.empty()) { why = "no BIOS image given"; return Result::NoBios; }
    std::vector<uint8_t> image;
    if (!detail::read_file(bios_path, image, 16u << 20) || image.empty()) {
        why = "cannot read " + bios_path;
        return Result::NoBios;
    }
    if (image.size() > (16u << 20)) { why = bios_path + " is larger than 16 MB, not a BIOS image"; return Result::NoBios; }
    std::vector<Rc4Key> keys;
    std::vector<uint8_t> d;
    if (!mcpx_path.empty() && detail::read_file(mcpx_path, d, 4096) && d.size() >= MCPX_KEY_OFF + KEY_SIZE) {
        Rc4Key k;
        memcpy(k.data(), d.data() + MCPX_KEY_OFF, KEY_SIZE);
        keys.push_back(k);
    }
    d.clear();
    if (!rc4_key_path.empty() && detail::read_file(rc4_key_path, d, 64) && d.size() == KEY_SIZE) {
        Rc4Key k;
        memcpy(k.data(), d.data(), KEY_SIZE);
        keys.push_back(k);
    }
    std::fill(d.begin(), d.end(), uint8_t(0));
    const Result r = find(image.data(), image.size(), keys, eeprom, out);
    for (Rc4Key& k : keys) k.fill(0);
    std::fill(image.begin(), image.end(), uint8_t(0));
    switch (r) {
    case Result::No2bl:
        why = keys.empty() ? "no 2BL in plain view in the BIOS (give its MCPX 1.0 ROM to decrypt it)"
                           : "the BIOS's 2BL does not decrypt with the MCPX ROM's or the RC4 key file's key "
                             "(an MCPX 1.1 BIOS is not read)";
        break;
    case Result::Erased: why = "the BIOS's 2BL has no certificate key (the field is erased)"; break;
    case Result::EepromMismatch: why = "the BIOS's EEPROM key does not verify the EEPROM given: not this console's BIOS"; break;
    default: why.clear(); break;
    }
    return r;
}

}  // namespace systems::xbox::bios_cert_key
