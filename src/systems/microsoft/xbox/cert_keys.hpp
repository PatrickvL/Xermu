#pragma once
// cert_keys.hpp — XboxCERTKey and the per-title keys derived from it.
//
// A title's certificate carries a LAN key (offset 0xB0), a signature key
// (0xC0) and 16 alternate signature keys (0xD0..0x1CF).  The kernel hands
// the title HMAC-SHA1 of each under XboxCERTKey, its first 16 bytes, as
// XboxLANKey, XboxSignatureKey and XboxAlternateSignatureKeys (save game
// signatures and system link use them).  The certificate key comes from
// the 2BL on a console; Xermu ships none.  It is the user's own: a 16-byte
// file (BootConfig::cert_key_path, else XERMU_CERT_KEY), else the second
// half of a 32-byte key file given as the EEPROM key (EEPROM key, then
// certificate key, as nboxkrnl takes them).  Else the boot looks for it in
// the user's own BIOS when one is passed (bios_cert_key.hpp; the boot's
// load_cert_key).  Without one the key is zero, as oxkrnl's without one
// from the loader, so the keys match no console.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "systems/microsoft/xbox/sha1.hpp"

namespace systems::inline microsoft::xbox::cert_keys {

constexpr size_t KEY_SIZE = 16;
constexpr uint32_t LAN_KEY = 0xB0, SIGNATURE_KEY = 0xC0, ALT_KEYS = 0xD0, ALT_COUNT = 16;
constexpr uint32_t CERT_MIN_SIZE = ALT_KEYS + ALT_COUNT * KEY_SIZE;   // 0x1D0

namespace detail {
inline bool read_small_file(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    uint8_t buf[64];
    const size_t n = std::fread(buf, 1, sizeof buf, f);
    std::fclose(f);
    out.assign(buf, buf + n);
    return true;
}
}  // namespace detail

// The user's certificate key: `cert_key_path` (else XERMU_CERT_KEY), a
// 16-byte file, else the last 16 bytes of a 32-byte `eeprom_key_path` (else
// XERMU_EEPROM_KEY).  False when none is given or a file is unusable; `how`
// says which file, or why not.
inline bool load_user_cert_key(const std::string& cert_key_path, const std::string& eeprom_key_path,
                               uint8_t out[KEY_SIZE], std::string& how) {
    const char* cenv = std::getenv("XERMU_CERT_KEY");
    const std::string cert = !cert_key_path.empty() ? cert_key_path : cenv && *cenv ? std::string(cenv) : "";
    std::vector<uint8_t> d;
    if (!cert.empty()) {
        if (!detail::read_small_file(cert, d)) { how = "cannot read " + cert; return false; }
        if (d.size() != KEY_SIZE) { how = cert + ": a certificate key file is 16 bytes"; return false; }
        std::memcpy(out, d.data(), KEY_SIZE);
        how = cert;
        return true;
    }
    const char* eenv = std::getenv("XERMU_EEPROM_KEY");
    const std::string ek = !eeprom_key_path.empty() ? eeprom_key_path : eenv && *eenv ? std::string(eenv) : "";
    if (!ek.empty() && detail::read_small_file(ek, d) && d.size() == 2 * KEY_SIZE) {
        std::memcpy(out, d.data() + KEY_SIZE, KEY_SIZE);
        how = ek + " (its certificate half)";
        return true;
    }
    how = "no certificate key given";
    return false;
}

struct TitleKeys {
    uint8_t lan[KEY_SIZE];
    uint8_t signature[KEY_SIZE];
    uint8_t alternate[ALT_COUNT][KEY_SIZE];
};

// The keys of the certificate at `cert` (`len` bytes there), under
// `cert_key`.  False, nothing derived, when the certificate's size field
// or `len` leaves no room for the alternate keys.
inline bool derive(const uint8_t cert_key[KEY_SIZE], const uint8_t* cert, size_t len, TitleKeys& out) {
    if (len < CERT_MIN_SIZE) return false;
    uint32_t size;
    std::memcpy(&size, cert, 4);
    if (size < CERT_MIN_SIZE) return false;
    uint8_t digest[20];
    auto one = [&](uint32_t off, uint8_t* dst) {
        sha1_detail::hmac_sha1(cert_key, KEY_SIZE, cert + off, KEY_SIZE, nullptr, 0, digest);
        std::memcpy(dst, digest, KEY_SIZE);
    };
    one(LAN_KEY, out.lan);
    one(SIGNATURE_KEY, out.signature);
    for (uint32_t i = 0; i < ALT_COUNT; ++i) one(ALT_KEYS + i * KEY_SIZE, out.alternate[i]);
    return true;
}

}  // namespace systems::xbox::cert_keys
