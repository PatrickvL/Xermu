#pragma once
// ---------------------------------------------------------------------------
// settings_class.hpp — when each setting takes effect, and which are locked
// during networked play (netplay.hpp).
//
//   Immediate     applies at once, also while a title runs.
//   Restart       read when a title starts: takes effect after the title
//                 restarts (the settings mark it "applies after restart"
//                 and offer "Restart now" while one differs from what the
//                 running title started with).
//   XermuRestart  read when Xermu starts (the renderer's render scale).
//
// fairness_locked: during networked play the setting is held at its fair
// value (fair_settings()) and is read-only.  Online and system-link play
// allow presentation-only enhancements; nothing that changes guest code,
// tick rate or speed (online_session.hpp).  The user's own choice stays in
// the settings file and is back once networked play ends.
//
// SDL-free (test_frontend).
// ---------------------------------------------------------------------------

#include "frontend/settings.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace frontend {

enum class SettingClass : uint8_t { Immediate, Restart, XermuRestart };

struct SettingInfo {
    const char*  id;        // settings file key (its section's)
    const char*  label;     // as the settings window names it
    SettingClass cls;
    bool         fairness_locked;
    bool (*differs)(const Settings& a, const Settings& b);
};

namespace settings_class_detail {
#define XERMU_SETTING_DIFFERS(expr) [](const Settings& a, const Settings& b) { return !(a.expr == b.expr); }
inline bool display_differs(const Settings& a, const Settings& b) {
    return a.display_preset != b.display_preset || !(a.display_custom == b.display_custom);
}
} // namespace settings_class_detail

inline const SettingInfo kSettingInfo[] = {
    // General: library
    {"library_dirs", "Library folders", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(library_dirs)},
    // General: system
    {"ram_mb", "RAM", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(ram_mb)},
    {"render_scale", "Render scale", SettingClass::XermuRestart, false, XERMU_SETTING_DIFFERS(render_scale)},
    {"pusher", "Push buffer parser", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(pusher)},
    {"device_threads", "Device threads", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(device_threads)},
    {"record_input", "Record controller input", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(record_input)},
    // Rolling snapshots: the next one follows the setting at once.
    {"snapshot_every", "Rolling snapshots", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(snapshot_every)},
    {"snapshot_keep", "Snapshots kept", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(snapshot_keep)},
    {"board", "Console board", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(board)},
    {"video_encoder", "Video encoder", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(video_encoder)},
    {"dvd", "DVD drive", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(dvd_path)},
    {"hdd", "Hard disk image", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(hdd_image)},
    {"hdd_format", "Hard disk format", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(hdd_raw)},
    {"hdd_dir", "Hard disk folder", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(hdd_dir)},
    {"use_found_bios_files", "Use found BIOS files without asking", SettingClass::Immediate, false,
     XERMU_SETTING_DIFFERS(use_found_bios_files)},
    // The AV pack: a cable swap at once (the SMC reports it); the title
    // picks its video mode by it when it starts.
    {"av_pack", "AV pack", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(av_pack)},
    {"video_standard", "Video standard", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(video_standard)},
    {"pal60", "PAL 60 Hz", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(pal60)},
    {"video_modes", "Video modes", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(video_modes)},
    {"video_override", "Override EEPROM", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(video_override)},
    // Fast disc loading is a speed-up: never during networked play.
    {"fast_disc", "Fast disc loading", SettingClass::Restart, true, XERMU_SETTING_DIFFERS(fast_disc)},
    {"convert_format", "Disc conversion", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(convert_format)},
    {"convert_cache_gb", "Conversion cache size", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(convert_cache_gb)},
    {"language", "Language", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(language)},
    {"region_follow_title", "Game region follows the title", SettingClass::Restart, false,
     XERMU_SETTING_DIFFERS(region_follow_title)},
    // Display (presentation only: online-safe)
    {"display", "Presentation", SettingClass::Immediate, false, settings_class_detail::display_differs},
    // Audio
    {"audio_device", "Output device", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(audio_device)},
    {"audio_volume", "Volume", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(audio_volume)},
    {"audio_muted", "Mute", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(audio_muted)},
    {"audio_output", "Speakers", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(audio_output_51)},
    {"audio_background", "In the background", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(audio_background)},
    {"audio_mode", "Console audio mode", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(audio_mode)},
    // Interface, logging
    {"ui_scale", "UI scale", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(ui_scale)},
    {"show_overlay", "FPS overlay", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(show_overlay)},
    {"pause_in_background", "Pause in the background", SettingClass::Immediate, false,
     XERMU_SETTING_DIFFERS(pause_in_background)},
    {"show_log", "Log window", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(show_log)},
    {"log_level", "Log level", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(log_level)},
    // Network
    {"network_nat", "Online (NAT)", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(network_nat)},
    {"title_updates", "Title updates", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(title_updates_allow)},
    {"eeprom", "EEPROM", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(eeprom_path)},
    {"eeprom_key", "EEPROM key", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(eeprom_key_path)},
    {"mac", "MAC address", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(mac)},
    {"cert_key_from_bios", "Certificate key from BIOS", SettingClass::Restart, false,
     XERMU_SETTING_DIFFERS(cert_key_from_bios)},
    // Input (the mappers read them every frame)
    {"ports", "Controller ports", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(ports)},
    // The device a port holds is plugged in when the title starts.
    {"port_devices", "Controller port devices", SettingClass::Restart, false, XERMU_SETTING_DIFFERS(port_devices)},
    {"mouse_sensitivity", "Mouse sensitivity", SettingClass::Immediate, false,
     XERMU_SETTING_DIFFERS(tuning.mouse_sensitivity)},
    {"mouse_invert_y", "Invert mouse Y", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(tuning.mouse_invert_y)},
    {"stick_smoothing", "Key smoothing", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(tuning.stick_smoothing)},
    {"pad_deadzone", "Pad deadzone", SettingClass::Immediate, false, XERMU_SETTING_DIFFERS(tuning.pad_deadzone)},
    {"bindings", "Bindings", SettingClass::Immediate, false,
     [](const Settings& a, const Settings& b) { return !(a.bindings.map == b.bindings.map); }},
    {"sbc_keys", "Steel Battalion keys", SettingClass::Immediate, false,
     [](const Settings& a, const Settings& b) { return !(a.sbc_keys == b.sbc_keys); }},
    {"hotkeys", "Hotkeys", SettingClass::Immediate, false,
     [](const Settings& a, const Settings& b) { return !(a.hotkeys == b.hotkeys); }},
};
#undef XERMU_SETTING_DIFFERS
inline constexpr int kSettingInfoCount = int(sizeof kSettingInfo / sizeof kSettingInfo[0]);

inline const SettingInfo* setting_info(std::string_view id) {
    for (const SettingInfo& s : kSettingInfo)
        if (id == s.id) return &s;
    return nullptr;
}

// The settings in effect during networked play: the fairness-locked ones
// at their fair values.
inline void make_fair(Settings& s) {
    s.fast_disc = false;   // the console's disc and hard-disk timing
}
inline Settings fair_settings(Settings s) { make_fair(s); return s; }
// The setting's value differs from its fair one.
inline bool differs_from_fair(const SettingInfo& info, const Settings& s) {
    return info.fairness_locked && info.differs(s, fair_settings(s));
}

// The setting waits for a restart: a Restart one changed from what the
// running title started with, or the AV pack when it differs from the
// machine's (`started` follows each cable swap; a relaunch into a title
// with its own AV pack keeps the console's cable: profiles.hpp).
inline bool setting_pending_restart(const SettingInfo& s, const Settings& started, const Settings& now) {
    if (s.cls == SettingClass::Restart) return s.differs(started, now);
    return std::string_view(s.id) == "av_pack" && s.differs(started, now);
}

// The settings `now` has pending a restart (labels, in table order).
inline std::vector<std::string> pending_restart_settings(const Settings& started, const Settings& now) {
    std::vector<std::string> out;
    for (const SettingInfo& s : kSettingInfo)
        if (setting_pending_restart(s, started, now)) out.push_back(s.label);
    return out;
}

} // namespace frontend
