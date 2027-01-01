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

// Zero `n` bytes at `p` in a way the compiler keeps (volatile stores): key
// material, before its buffer is reused or freed.
inline void secure_wipe(void* p, size_t n) {
    volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
    while (n--) *v++ = 0;
}
// A vector over its whole capacity (what a shrink left behind too), then
// emptied; its storage stays allocated until it goes.
inline void secure_wipe(std::vector<uint8_t>& v) {
    v.resize(v.capacity());   // no reallocation: within the capacity
    if (!v.empty()) secure_wipe(v.data(), v.size());
    v.clear();
}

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
    secure_wipe(s, sizeof s);   // the key's state
}
inline bool is_2bl(const uint8_t* bl2) {
    uint32_t m;
    memcpy(&m, bl2 + BL2_MAGIC_OFF, 4);
    return m == BL2_MAGIC;
}
enum class Read { Ok, Fail, TooBig };
// The whole file into `out`, sized once up front (no regrowth leaves
// copies behind) and read straight into it (no staging buffer).
inline Read read_file(const std::string& path, std::vector<uint8_t>& out, size_t limit) {
    out.clear();
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return Read::Fail;
    long size = -1;
    if (fseek(f, 0, SEEK_END) == 0) size = ftell(f);
    if (size < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return Read::Fail; }
    if (size_t(size) > limit) { fclose(f); return Read::TooBig; }
    out.resize(size_t(size));
    const size_t got = size ? fread(out.data(), 1, out.size(), f) : 0;
    fclose(f);
    if (got != out.size()) { secure_wipe(out); return Read::Fail; }
    return Read::Ok;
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
    secure_wipe(bl2, BL2_SIZE);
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
        secure_wipe(check.hdd_key, sizeof check.hdd_key);
    }
    if (r == Result::Found) memcpy(out, cert, KEY_SIZE);
    secure_wipe(bl2);
    return r;
}

// The certificate key from the BIOS file at `bios_path`, trying the RC4 key
// of the MCPX ROM at `mcpx_path` and the 16-byte key file `rc4_key_path`
// (either may be empty).  `why` says why not, when not Found.
inline Result load(const std::string& bios_path, const std::string& mcpx_path, const std::string& rc4_key_path,
                   const XboxEeprom* eeprom, uint8_t out[KEY_SIZE], std::string& why) {
    if (bios_path.empty()) { why = "no BIOS image given"; return Result::NoBios; }
    std::vector<uint8_t> image;
    const detail::Read got = detail::read_file(bios_path, image, 16u << 20);
    if (got == detail::Read::TooBig) { why = bios_path + " is larger than 16 MB, not a BIOS image"; return Result::NoBios; }
    if (got != detail::Read::Ok || image.empty()) { why = "cannot read " + bios_path; return Result::NoBios; }
    std::vector<Rc4Key> keys;
    keys.reserve(2);   // no regrowth: no unwiped copy of a key
    std::vector<uint8_t> d;
    if (!mcpx_path.empty() && detail::read_file(mcpx_path, d, 4096) == detail::Read::Ok && d.size() >= MCPX_KEY_OFF + KEY_SIZE) {
        keys.emplace_back();
        memcpy(keys.back().data(), d.data() + MCPX_KEY_OFF, KEY_SIZE);
    }
    secure_wipe(d);   // the whole ROM, its key with it
    if (!rc4_key_path.empty() && detail::read_file(rc4_key_path, d, 64) == detail::Read::Ok && d.size() == KEY_SIZE) {
        keys.emplace_back();
        memcpy(keys.back().data(), d.data(), KEY_SIZE);
    }
    secure_wipe(d);
    const Result r = find(image.data(), image.size(), keys, eeprom, out);
    const bool had_keys = !keys.empty();
    for (Rc4Key& k : keys) secure_wipe(k.data(), k.size());
    secure_wipe(image);
    switch (r) {
    case Result::No2bl:
        why = !had_keys ? "no 2BL in plain view in the BIOS (give its MCPX 1.0 ROM to decrypt it)"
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
