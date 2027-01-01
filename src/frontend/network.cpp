// network.cpp — Network settings helpers (see network.hpp).
#include "frontend/network.hpp"
#include "frontend/paths.hpp"
#include "systems/microsoft/xbox/eeprom.hpp"

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <string>

namespace frontend {

EepromSummary describe_eeprom(const std::string& path, const std::string& key_path) {
    EepromSummary s;
    if (path.empty()) return s;
    systems::xbox::XboxEeprom e;
    std::string err;
    if (!e.load(path, err)) { s.error = err; return s; }
    s.loaded = true;
    s.factory_ok = e.factory_checksum_ok();
    s.user_ok = e.user_checksum_ok();
    for (size_t i = 0; i < 12; ++i) {
        const char c = char(e.raw[systems::xbox::XboxEeprom::SERIAL + i]);
        s.serial += std::isprint(static_cast<unsigned char>(c)) ? c : '?';
    }
    char mac[24];
    const uint8_t* m = e.raw + systems::xbox::XboxEeprom::MAC;
    snprintf(mac, sizeof mac, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    s.mac = mac;
    if (key_path.empty()) {
        s.security = "no key";
    } else {
        uint8_t key[systems::xbox::XboxEeprom::KEY_SIZE];
        if (!systems::xbox::XboxEeprom::load_key(key_path, key, err)) s.security = "key unreadable";
        else if (!e.decrypt_security(key)) s.security = "key does not match";
        else { s.security = "decrypted"; s.security_ok = true; }
    }
    return s;
}

static uintmax_t file_size_or_zero(const std::string& path) {
    std::error_code ec;
    const uintmax_t n = std::filesystem::file_size(path_from_utf8(path), ec);
    return ec ? 0 : n;
}

bool looks_like_eeprom(const std::string& path) {
    if (file_size_or_zero(path) != systems::xbox::XboxEeprom::SIZE) return false;
    systems::xbox::XboxEeprom e;
    std::string err;
    return e.load(path, err) && e.factory_checksum_ok();
}

bool looks_like_eeprom_key(const std::string& path) {
    const uintmax_t n = file_size_or_zero(path);
    if (n == 32) return true;   // nboxkrnl key file
    if (n != systems::xbox::XboxEeprom::KEY_SIZE) return false;
    std::string name = path_to_utf8(path_from_utf8(path).filename());
    for (char& c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
    return name.find("eeprom") != std::string::npos || name.find("key") != std::string::npos;
}

namespace {
const char* const kDot = " \xc2\xb7 ";
std::string with_mac(std::string s, const NetStatusView& v) {
    return v.mac.empty() ? s : s + kDot + "MAC " + v.mac;
}
}  // namespace

std::string format_net_status(const NetStatusView& v) {
    using M = NetStatusView::Mode;
    if (v.mode == M::Off) return with_mac("Not connected (no cable)", v);
    const std::string what = v.mode == M::Nat ? "NAT" : "Bridged to " + v.tap_name;
    if (!v.up) return with_mac(what + ": down" + (v.down_reason.empty() ? "" : " (" + v.down_reason + ")"), v);
    std::string s = what + kDot + (v.link_up ? "Link up" : "Link down");
    if (v.mode == M::Nat) {
        s += v.dhcp_leased ? std::string(kDot) + "DHCP 10.0.2.15" : std::string(kDot) + "no DHCP lease yet";
        if (v.dns_answered) s += kDot + std::string("DNS ok (") + std::to_string(v.dns_answered) + ")";
        else if (v.dns_failed) s += kDot + std::string("DNS failing");
        if (v.tcp_connects || v.udp_out)
            s += kDot + std::to_string(v.udp_out) + " UDP out, " + std::to_string(v.udp_in) + " in, " +
                 std::to_string(v.tcp_connects) + " TCP";
    } else {
        s += kDot + std::to_string(v.frames_out) + " frames out, " + std::to_string(v.frames_in) + " in";
    }
    if (!v.last_error.empty()) s += kDot + std::string("last error: ") + v.last_error;
    return with_mac(s, v);
}

std::string format_net_brief(const NetStatusView& v) {
    using M = NetStatusView::Mode;
    const std::string what = v.mode == M::Nat ? std::string("NAT") : "tap:" + v.tap_name;
    std::string s = "Net: ";
    if (v.mode == M::Off) s += "off";
    else if (!v.up) s += what + " down" + (v.mode == M::Tap && !net_tap_supported() ? " (Linux only so far)" : "");
    else s += what + (v.mode == M::Tap ? " up" : "") + (v.link_up ? ", link up" : ", link down");
    return with_mac(s, v);
}

} // namespace frontend
