#pragma once
// ---------------------------------------------------------------------------
// settings.hpp — the frontend's persistent settings (library folders, recent
// titles, system options, audio, input bindings, hotkeys) and their text
// file: an INI-style "key = value" file with [sections], kept in the
// platform's config directory (the frontend passes SDL_GetPrefPath()).
//
// Unknown keys are ignored and missing keys keep their defaults, so the
// file survives versions in both directions.
// ---------------------------------------------------------------------------

#include "frontend/hotkeys.hpp"
#include "frontend/input_map.hpp"
#include "frontend/sbc_map.hpp"
#include "gpu/present_params.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace frontend {


// AV packs (the cable in the console's AV port) by their settings names, in
// the order the settings offer them; the SMC's AV_PACK values (smbus.hpp's
// chip::pic16lc_smc::AVPACK_*).
struct AvPackChoice { const char* id; const char* label; uint8_t smc; };
inline constexpr AvPackChoice kAvPacks[] = {
    {"hdtv", "HDTV (component)", 0x01},
    {"composite", "Composite (standard AV)", 0x06},
    {"svideo", "S-Video", 0x04},
    {"rf", "RF", 0x03},
    {"scart", "SCART (RGB)", 0x00},
    {"vga", "VGA", 0x02},
    {"none", "None", 0x07},
};
// Video standards by their settings names (xbox_system.hpp's video_standard_name()).
struct VideoStandardChoice { const char* id; const char* label; };
inline constexpr VideoStandardChoice kVideoStandards[] = {
    {"auto", "Auto"}, {"ntsc-m", "NTSC-M"}, {"ntsc-j", "NTSC-J"}, {"pal-i", "PAL-I"}, {"pal-m", "PAL-M"},
};
inline constexpr int kVideoStandardCount = int(sizeof kVideoStandards / sizeof kVideoStandards[0]);
inline int video_standard_index(std::string_view id) {
    for (int i = 0; i < kVideoStandardCount; ++i)
        if (id == kVideoStandards[i].id) return i;
    return -1;
}

// The console language (the EEPROM user section's Language, XDK
// XC_LANGUAGE_* values): "auto" keeps the EEPROM's (English without one).
struct LanguageChoice { const char* id; const char* label; int value; };
inline constexpr LanguageChoice kLanguages[] = {
    {"auto", "Auto", 0},       {"english", "English", 1}, {"japanese", "Japanese", 2},
    {"german", "German", 3},   {"french", "French", 4},   {"spanish", "Spanish", 5},
    {"italian", "Italian", 6}, {"korean", "Korean", 7},   {"chinese", "Chinese", 8},
    {"portuguese", "Portuguese", 9},
};
inline constexpr int kLanguageCount = int(sizeof kLanguages / sizeof kLanguages[0]);
inline int language_index(std::string_view id) {
    for (int i = 0; i < kLanguageCount; ++i)
        if (id == kLanguages[i].id) return i;
    return -1;
}

// The video modes the settings set (XDK XC_VIDEO_FLAGS_*; the EEPROM keeps
// them in VideoFlags bits 16-19: BootConfig::video_flags, load_eeprom).
inline constexpr int kVideoFlagWidescreen = 0x01;
inline constexpr int kVideoFlag720p       = 0x02;
inline constexpr int kVideoFlag1080i      = 0x04;
inline constexpr int kVideoFlag480p       = 0x08;
struct VideoModeChoice { const char* id; const char* label; int flag; };
inline constexpr VideoModeChoice kVideoModes[] = {
    {"480p", "480p", kVideoFlag480p},
    {"720p", "720p", kVideoFlag720p},
    {"1080i", "1080i", kVideoFlag1080i},
    {"widescreen", "Widescreen", kVideoFlagWidescreen},
};
// A comma-separated list of kVideoModes ids ("480p, 720p", spaces ignored)
// as kVideoFlag* bits; false on an unknown id (the known ones still count).
inline bool video_modes_from_list(std::string_view list, int& modes) {
    modes = 0;
    bool good = true;
    while (!list.empty()) {
        const size_t comma = list.find(',');
        std::string_view part = list.substr(0, comma);
        list = comma == std::string_view::npos ? std::string_view() : list.substr(comma + 1);
        while (!part.empty() && part.front() == ' ') part.remove_prefix(1);
        while (!part.empty() && part.back() == ' ') part.remove_suffix(1);
        if (part.empty()) continue;
        bool known = false;
        for (const VideoModeChoice& m : kVideoModes)
            if (part == m.id) { modes |= m.flag; known = true; }
        good &= known;
    }
    return good;
}
// kVideoFlag* bits as a list video_modes_from_list reads ("480p, 720p").
inline std::string video_modes_list(int modes) {
    std::string out;
    for (const VideoModeChoice& m : kVideoModes)
        if (modes & m.flag) out += (out.empty() ? "" : ", ") + std::string(m.id);
    return out;
}
// BootConfig::video_flags for a title start: -1 nothing (no
// modes chosen, no override).
inline int video_flags_to_apply(int modes, bool override_eeprom) {
    return modes || override_eeprom ? (modes & 0x0F) : -1;
}

inline constexpr int kAvPackCount = int(sizeof kAvPacks / sizeof kAvPacks[0]);
// The entry for a settings name (-1 unknown).
inline int av_pack_index(std::string_view id) {
    for (int i = 0; i < kAvPackCount; ++i)
        if (id == kAvPacks[i].id) return i;
    return -1;
}

// A title's play history (the library's Last played and Play time).
struct PlayRecord {
    std::string path;          // as in the recent list
    int64_t     last = 0;      // when it last started (Unix time)
    uint64_t    seconds = 0;   // how long it ran, in all
};

struct Settings {
    // Library
    std::vector<std::string> library_dirs;
    std::vector<std::string> recent;        // XBE paths, most recent first
    static constexpr size_t kMaxRecent = 10;
    std::vector<PlayRecord> played;         // [history]: every title started
    std::string library_columns = "title,region,patches,last";   // library_columns.hpp, in order

    // System (applied when a title starts, render_scale when Xermu starts)
    int  ram_mb = 128;
    int  render_scale = 1;                  // 1 = native
    std::string pusher = "auto";            // push buffer parser: auto (measured), cpu or gpu
    bool device_threads = true;
    // Record controller 1 to a script xermu_capture replays (input_script.hpp),
    // with device threads off; XERMU_INPUT_RECORD overrides.
    bool record_input = false;
    // Rolling snapshots (snapshots.hpp): a save state every snapshot_every
    // guest seconds (0: off), the newest snapshot_keep kept, in the title's
    // states folder (auto/).  For debugging; --snapshot-every / --snapshot-keep
    // override them.
    int snapshot_every = 0;
    int snapshot_keep = 8;
    std::string board = "auto";            // the console board: auto, 1.0 ... 1.6b (board_profiles.hpp)
    std::string video_encoder = "board";    // the board's, or a custom one: conexant, focus or xcalibur
    // The AV pack (kAvPacks id): the kernel offers video modes by it (HD
    // modes only on HDTV / VGA).  Applies when a title starts; changed
    // while one runs it is a cable swap: the title keeps its mode until it
    // restarts.
    std::string av_pack = "hdtv";
    // The console's video standard (kVideoStandards id): "auto" is the
    // imported EEPROM's, else NTSC-M.  pal60: PAL 60 Hz, with PAL-I only.
    // Applied when a title starts (XboxOptions::video_standard / pal60).
    std::string video_standard = "auto";
    bool pal60 = false;
    // HDTV modes and widescreen (kVideoFlag*, the EEPROM's VideoFlags >> 16),
    // written into the EEPROM when a title starts: only when it holds no
    // saved choice (a dashboard's wins), or always with video_override.
    // None and no override: the EEPROM's own setting.
    int  video_modes = 0;
    bool video_override = false;
    // Fast disc loading (inaccurate): disc and hard-disk transfers take no
    // time (XboxOptions::ide_timing).  Never with the network connected
    // (online fairness): the frontend then keeps the accurate timing.
    bool fast_disc = false;
    // Discs slow to read (a title in an archive, a CHD) are converted before
    // their first start into the conversion cache (vfs/cci_cache.hpp,
    // media/cci_convert.hpp): "cci" (LZ4, compact and fast), "cso" (the same
    // LZ4 blocks as CSO), "xiso" (uncompressed: the fastest to read, the
    // most disk) or "off" (they start from their source).  The cache keeps
    // at most convert_cache_gb GB, least recently used images going first.
    std::string convert_format = "cci";
    int convert_cache_gb = 64;
    // Game region follows the title (HLE; BootConfig::region_follow_title):
    // off, as a console, which never switches.
    bool region_follow_title = false;
    // The console language (kLanguages id), written into the EEPROM when a
    // title starts; "auto": the EEPROM's own.
    std::string language = "auto";

    // Network (applied when a title starts).  The EEPROM is the user's own
    // console's dump (Insignia signs a console in by its serial, MAC and
    // online key); the key is their own BIOS's EEPROM key, which decrypts the
    // HDD key.  Empty: none.
    bool network_nat = false;               // false: no cable
    // Title updates a title downloads from an online service: false blocks
    // them (neither installed nor run; doc/design/xbox-machine.md), true lets the
    // title install and run them as a console does.
    bool title_updates_allow = false;
    std::string eeprom_path;
    std::string eeprom_key_path;
    // The console's MAC address ("02:12:34:56:78:9A") while no EEPROM is
    // imported (BootConfig::mac): each install's own, made at its first start
    // (ensure_console_mac) so that two Xermus on one network differ.  A
    // console setting: applies when a title starts.
    std::string mac;
    // Take the console's certificate key from the user's own BIOS (when one
    // is found and no key file gives one; BootConfig::cert_key_from_bios).
    // Off: the zero key.  Title keys change with it: saves signed under one
    // key do not load under the other.  Applies when a title starts.
    bool cert_key_from_bios = false;
    // Disc image in the DVD drive for BIOS / guest-kernel boots ("" = no
    // disc); --dvd overrides it.  HLE boots keep their folder D:.
    std::string dvd_path;
    // Hard-disk image, raw or qcow2, for BIOS / guest-kernel boots ("" =
    // the boot mode's default disk, ":memory:" a disk in RAM); --hdd
    // overrides it.  hdd_raw: a BIOS boot's persistent disk is
    // retail_disk.img (raw) instead of retail_disk.qcow2 (--hdd-format).
    // hdd_dir: the hard disk folder, the HLE's C:, E: ... folders and the
    // persistent disks ("" = the per-user default; --hdd-dir).
    std::string hdd_image;
    bool hdd_raw = false;
    std::string hdd_dir;
    // Dashboards (media/dashboard.hpp): the folders and archives that hold
    // them, in order, and the xboxdash.xbe chosen among those found ("" =
    // the highest version).  A hard disk without a dashboard gets it.
    std::vector<std::string> dashboards;
    std::string dashboard;
    // BIOS starts: the files the launch-time search found (boot_files.hpp;
    // a cache: searched again only when one is gone), and whether a found
    // file is used without asking.
    std::string found_bios, found_mcpx, found_key;
    bool use_found_bios_files = false;

    // Audio: read by the host audio sink (not implemented here).
    std::string audio_device;               // "" = system default
    int  audio_volume = 100;                // percent
    bool audio_muted = false;
    // The window in the background (no focus, or minimised): "keep" the
    // volume, "lower" it to a quarter, or "mute" (presentation only: also
    // in network play).
    std::string audio_background = "mute";
    // Host output: 5.1 from the GP's six channels when the title's audio
    // has them (else stereo as always); presentation only.
    bool audio_output_51 = false;
    // The emulated console's audio setting (EEPROM AudioFlags), applied when
    // a title starts: 0 stereo (the EEPROM's own setting, unchanged), 1
    // surround, 2 Dolby Digital (surround + AC-3).
    int  audio_mode = 0;

    // Input
    std::array<std::string, device::usb::XBOX_PAD_PORTS> ports = {"auto", "auto", "auto", "auto"};
    // The device in each controller port (applies when a title starts):
    // "controller" (the Xbox controller the routing above feeds), "sbc" (the
    // Steel Battalion controller, fed from that port's bindings and
    // sbc_keys) or "usb:VID:PID" (a host USB device passed through; only in
    // the file).  XERMU_PORT_DEVICES overrides (port_devices_spec).
    std::array<std::string, device::usb::XBOX_PAD_PORTS> port_devices = {"controller", "controller", "controller", "controller"};
    // The Steel Battalion controller's buttons from host keys (sbc_map.hpp;
    // the panel's, on top of what the port's bindings give).
    SbcKeys     sbc_keys = SbcKeys::defaults();
    Bindings    bindings = Bindings::defaults();
    InputTuning tuning;
    Hotkeys     hotkeys;

    // Display (host-side presentation, gpu/present_params.hpp): the preset,
    // and the knobs Custom uses.  Presentation only (online-safe).
    systems::xbox::PresentPreset display_preset = systems::xbox::PresentPreset::Faithful;
    systems::xbox::PresentParams display_custom = systems::xbox::present_params_for(systems::xbox::PresentPreset::Faithful);

    // UI
    bool show_log = false;
    bool show_overlay = false;   // FPS / emulation speed in a corner
    // Pause the title while the window has no focus or is minimised, and go
    // on when it is back (offline only: never during networked play).
    bool pause_in_background = true;
    int  ui_scale = 0;           // percent, 0 = auto (frontend/host_env.hpp); applies at once
    int  text_size = 1;          // frontend::TextSize (host_env.hpp): small, normal, large, huge

    // Logging (frontend/log_config.hpp): default, off, error, warning, info
    // or debug; the file "" is xermu.log next to this settings file.
    std::string log_level = "default";
    std::string log_file;

    // Compatibility reports (compat_report.hpp): the EmuReady sign-in token
    // (a Clerk JWT, sent as Authorization: Bearer) and an issued API key
    // (x-api-key).  Never logged, never in a URL.
    std::string emuready_token, emuready_api_key;
};

// The volume factor for Settings::audio_background while the window is in
// the background (1 in front).
inline float background_gain(const std::string& mode, bool in_background) {
    if (!in_background) return 1.0f;
    return mode == "mute" ? 0.0f : mode == "lower" ? 0.25f : 1.0f;
}

// A controller port's device setting: "controller", "sbc" or "usb:VID:PID"
// (four hex digits each).
bool port_device_valid(std::string_view v);
// XboxOptions::port_devices ("PORT:KIND[,...]") for the ports' devices:
// "" when every port has the controller.
std::string port_devices_spec(const std::array<std::string, device::usb::XBOX_PAD_PORTS>& devices);
// The ports' devices of such a spec (XERMU_PORT_DEVICES, shown in the
// settings window): "controller" for a port it leaves out or names wrongly.
std::array<std::string, device::usb::XBOX_PAD_PORTS> port_devices_from_spec(std::string_view spec);

// RAM sizes offered: 64 MB (retail), 128 MB (development kit), 256 MB
// (upgraded units).
inline constexpr int kRamSizesMb[] = {64, 128, 256};
inline constexpr bool ram_size_supported(int mb) { return mb == 64 || mb == 128 || mb == 256; }
inline constexpr int kMaxRenderScale = 4;

std::string settings_to_text(const Settings& s);
// Applies what `text` sets on top of `s`.  Returns false on a malformed
// file (what parsed is still applied).
bool settings_from_text(std::string_view text, Settings& s);

// File I/O (UTF-8 paths).  load: false if the file is missing / unreadable
// (s unchanged).  save: writes a temporary file and renames it over.
bool settings_load(const std::string& path, Settings& s);
bool settings_save(const std::string& path, const Settings& s);

// The console MAC address in its settings form ("02:12:34:56:78:9A"), from
// "xx:xx:xx:xx:xx:xx" or with '-': "" when it is not a unicast address.
std::string normalize_mac(std::string_view text);
// Settings::mac when it has none yet: a new random one (locally
// administered, unicast; XboxEeprom::random_mac).  True when it made one:
// the settings are saved then, and the address stays from then on.
bool ensure_console_mac(Settings& s);
// The MAC a title starts with: XERMU_MAC (`env`, when a unicast address)
// wins over the settings' (as the boot does: apply_console_mac).
std::string effective_console_mac(const std::string& settings_mac, const char* env);
// What a recording's "# replay:" line needs for the console's MAC and the
// certificate key, which xermu_capture does not take from settings: the
// environment (" XERMU_MAC=..", " XERMU_KEY_BIOS='..'") and the options
// (" --cert-key-from-bios", " --mcpx '..'", " --rc4-key '..'").  `mac`:
// the MAC the title started with ("" none); the rest only with
// `cert_key_from_bios`.
struct ReplayConsole { std::string env, args; };
// The BIOS files the certificate key is read from for a boot: with the
// switch on (Settings::cert_key_from_bios) and a title's boot (HLE, a guest
// kernel: not a BIOS boot, which runs its own 2BL), the ones Xermu found
// for BIOS boots (`found`: App::bios_fill's); else none.
struct BiosFiles { std::string bios, mcpx, rc4_key; };
BiosFiles cert_key_bios_files(bool on, bool bios_boot, const BiosFiles& found);
ReplayConsole replay_console(const std::string& mac, bool cert_key_from_bios, const std::string& key_bios,
                             const std::string& mcpx, const std::string& rc4_key);

// Put `path` first in the recent list (deduplicated, capped).
void settings_add_recent(Settings& s, const std::string& path);

// The play history: a start at `now`, `seconds` more of play; a title's
// record (nullptr: never played).
void settings_played(Settings& s, const std::string& path, int64_t now);
void settings_add_play_time(Settings& s, const std::string& path, uint64_t seconds);
const PlayRecord* play_record(const Settings& s, const std::string& path);

// First run: library folders worth suggesting under `home`, those that
// exist (e.g. ~/Xbox/Games).
std::vector<std::string> suggested_library_dirs(const std::string& home);

} // namespace frontend
