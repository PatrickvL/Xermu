#pragma once
// ---------------------------------------------------------------------------
// network.hpp — the SDL-free parts of the frontend's Network settings: what
// an EEPROM dump is (checksums, serial, MAC, whether the key decrypts it),
// whether a dropped file looks like one, and the status line for the
// guest's network.  Unit tested in test_frontend.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <string>

namespace frontend {

// What the Network settings say about the EEPROM file (and key) chosen.
struct EepromSummary {
    bool        loaded = false;      // a readable 256-byte dump
    std::string error;               // why not, when !loaded
    bool        factory_ok = false;  // factory section checksum
    bool        user_ok = false;     // user settings checksum
    std::string serial;              // 12 digits
    std::string mac;                 // 00:50:F2:..
    // Security section: "no key", "key unreadable", "key does not match",
    // "decrypted".
    std::string security;
    bool        security_ok = false;
};
EepromSummary describe_eeprom(const std::string& path, const std::string& key_path);

// A file dropped on the window that is an EEPROM dump: 256 bytes, with a
// valid factory checksum.  (A 16-byte file with an eeprom name, or any
// 32-byte nboxkrnl key file, is taken as the key: looks_like_eeprom_key.)
bool looks_like_eeprom(const std::string& path);
bool looks_like_eeprom_key(const std::string& path);

// Bridged networking (XERMU_NET=tap:NAME, systems/microsoft/xbox/net_tap.hpp)
// in this build: Linux only so far.
constexpr bool net_tap_supported() {
#ifdef __linux__
    return true;
#else
    return false;
#endif
}

// The guest's network, as the status lines show it.
struct NetStatusView {
    enum class Mode : uint8_t { Off, Nat, Tap };
    Mode        mode = Mode::Off;     // as the machine started: no cable, the NAT, a bridge to tap_name
    std::string tap_name;
    bool        up = false;           // the NAT or the bridge runs
    std::string down_reason;          // why not (the machine's net_error; "" none known)
    bool        link_up = false;      // the NIC's PHY reports a link
    bool        dhcp_leased = false;
    uint32_t    dns_answered = 0, dns_failed = 0;
    uint32_t    udp_in = 0, udp_out = 0, tcp_connects = 0;
    uint32_t    frames_in = 0, frames_out = 0;   // a bridge: Ethernet frames
    std::string last_error;
    std::string mac;                  // the console's MAC address ("" none known)
};
// One line, e.g. "NAT · Link up · DHCP 10.0.2.15 · DNS ok (3) · last error: ...
// · MAC 02:12:34:56:78:9A", "Bridged to tap0 · Link up · 12 frames out, 3 in",
// "Bridged to tap0: down (why)".
std::string format_net_status(const NetStatusView& v);
// The short form for the overlay: "Net: off", "Net: NAT, link up",
// "Net: tap:tap0 up, link down", "Net: tap:tap0 down (Linux only so far)";
// the MAC after " · MAC ".
std::string format_net_brief(const NetStatusView& v);

} // namespace frontend
