// settings.cpp — settings file (see settings.hpp).
#include "frontend/settings.hpp"
#include "systems/microsoft/xbox/board_profiles.hpp"
#include "frontend/log_config.hpp"
#include "frontend/display_options.hpp"
#include "frontend/host_env.hpp"
#include "frontend/paths.hpp"
#include "vfs/cci_cache.hpp"
#include "systems/microsoft/xbox/eeprom.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace frontend {

namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

bool parse_bool(std::string_view v, bool& out) {
    if (v == "true" || v == "1" || v == "yes" || v == "on") { out = true; return true; }
    if (v == "false" || v == "0" || v == "no" || v == "off") { out = false; return true; }
    return false;
}

bool parse_int(std::string_view v, int& out) {
    std::string s(v);
    char* end = nullptr;
    long x = std::strtol(s.c_str(), &end, 10);
    if (s.empty() || *end) return false;
    out = int(x);
    return true;
}

bool parse_float(std::string_view v, float& out) {
    std::string s(v);
    char* end = nullptr;
    float x = std::strtof(s.c_str(), &end);
    if (s.empty() || *end) return false;
    out = x;
    return true;
}

std::string fmt_float(float v) {
    char buf[32];
    snprintf(buf, sizeof buf, "%g", double(v));
    return buf;
}

const char* fmt_bool(bool b) { return b ? "true" : "false"; }

// Split "a, b, c" (three binding slots; empty slots kept).
std::vector<std::string_view> split_commas(std::string_view v) {
    std::vector<std::string_view> out;
    size_t p = 0;
    while (true) {
        size_t q = v.find(',', p);
        out.push_back(trim(v.substr(p, q == std::string_view::npos ? std::string_view::npos : q - p)));
        if (q == std::string_view::npos) break;
        p = q + 1;
    }
    return out;
}

} // namespace

std::string settings_to_text(const Settings& s) {
    std::ostringstream o;
    o << "# Xermu settings (written by Xermu; edit while it is not running)\n";
    o << "\n[library]\n";
    for (const auto& d : s.library_dirs) o << "dir = " << d << "\n";
    for (const auto& r : s.recent) o << "recent = " << r << "\n";
    o << "columns = " << s.library_columns << "\n";
    o << "\n[history]\n";   // played = <last start, Unix time> <seconds played> <path>
    for (const PlayRecord& r : s.played) o << "played = " << r.last << " " << r.seconds << " " << r.path << "\n";
    o << "\n[system]\n";
    o << "ram_mb = " << s.ram_mb << "\n";
    o << "render_scale = " << s.render_scale << "\n";
    o << "pusher = " << s.pusher << "\n";
    o << "device_threads = " << fmt_bool(s.device_threads) << "\n";
    o << "record_input = " << fmt_bool(s.record_input) << "\n";
    o << "# snapshot_every: a rolling save state every N guest seconds (0 off); snapshot_keep: the newest kept (1-64)\n";
    o << "snapshot_every = " << s.snapshot_every << "\n";
    o << "snapshot_keep = " << s.snapshot_keep << "\n";
    o << "# board: auto (from the BIOS kernel or the title's XDK) or 1.0, 1.1, 1.2, 1.3, 1.4, 1.5, 1.6, 1.6b\n";
    o << "board = " << s.board << "\n";
    o << "# video_encoder_custom: board (the board's), conexant, focus or xcalibur\n";
    o << "video_encoder_custom = " << s.video_encoder << "\n";
    o << "# av_pack: hdtv, composite, svideo, rf, scart, vga or none\n";
    o << "av_pack = " << s.av_pack << "\n";
    o << "# video_standard: auto (the imported EEPROM's, else NTSC-M), ntsc-m, ntsc-j, pal-i, pal-m; pal60 with pal-i\n";
    o << "video_standard = " << s.video_standard << "\n";
    o << "pal60 = " << fmt_bool(s.pal60) << "\n";
    o << "# video_modes: 480p, 720p, 1080i, widescreen (comma separated); video_override: also over a saved choice\n";
    o << "video_modes = " << video_modes_list(s.video_modes) << "\n";
    o << "video_override = " << fmt_bool(s.video_override) << "\n";
    o << "fast_disc = " << fmt_bool(s.fast_disc) << "\n";
    o << "# convert_format: cci, cso, xiso or off (discs in archives and CHDs, converted before their first start)\n";
    o << "convert_format = " << s.convert_format << "\n";
    o << "convert_cache_gb = " << s.convert_cache_gb << "\n";
    o << "region_follow_title = " << fmt_bool(s.region_follow_title) << "\n";
    o << "language = " << s.language << "\n";
    o << "dvd = " << s.dvd_path << "\n";
    o << "hdd = " << s.hdd_image << "\n";
    o << "hdd_format = " << (s.hdd_raw ? "raw" : "qcow2") << "\n";
    o << "hdd_dir = " << s.hdd_dir << "\n";
    o << "# dashboard_source: a folder or archive with dashboards (repeated, in order); dashboard: the chosen xboxdash.xbe\n";
    for (const auto& d : s.dashboards) o << "dashboard_source = " << d << "\n";
    o << "dashboard = " << s.dashboard << "\n";
    o << "use_found_bios_files = " << fmt_bool(s.use_found_bios_files) << "\n";
    o << "found_bios = " << s.found_bios << "\n";
    o << "found_mcpx = " << s.found_mcpx << "\n";
    o << "found_key = " << s.found_key << "\n";
    o << "\n[network]\n";
    o << "mode = " << (s.network_nat ? "nat" : "off") << "\n";
    o << "title_updates = " << (s.title_updates_allow ? "allow" : "block") << "\n";
    o << "eeprom = " << s.eeprom_path << "\n";
    o << "eeprom_key = " << s.eeprom_key_path << "\n";
    o << "# mac: the console's MAC address without an EEPROM file (made at the first start; unicast)\n";
    o << "mac = " << s.mac << "\n";
    o << "# cert_key_from_bios: take the certificate key from your BIOS (saves signed under the zero key may not load)\n";
    o << "cert_key_from_bios = " << fmt_bool(s.cert_key_from_bios) << "\n";
    o << "\n[audio]\n";
    o << "device = " << s.audio_device << "\n";
    o << "volume = " << s.audio_volume << "\n";
    o << "muted = " << fmt_bool(s.audio_muted) << "\n";
    o << "# background: the window in the background (no focus, minimised): keep, lower (a quarter) or mute\n";
    o << "background = " << s.audio_background << "\n";
    o << "output = " << (s.audio_output_51 ? "5.1" : "stereo") << "\n";
    o << "mode = " << (s.audio_mode == 2 ? "dolby_digital" : s.audio_mode == 1 ? "surround" : "stereo") << "\n";
    o << "\n[input]\n";
    for (size_t p = 0; p < s.ports.size(); ++p) o << "port" << (p + 1) << " = " << s.ports[p] << "\n";
    o << "# portN_device: controller, sbc (the Steel Battalion controller) or usb:VID:PID (a host USB device)\n";
    for (size_t p = 0; p < s.port_devices.size(); ++p) o << "port" << (p + 1) << "_device = " << s.port_devices[p] << "\n";
    o << "mouse_sensitivity = " << fmt_float(s.tuning.mouse_sensitivity) << "\n";
    o << "mouse_invert_y = " << fmt_bool(s.tuning.mouse_invert_y) << "\n";
    o << "stick_smoothing = " << fmt_float(s.tuning.stick_smoothing) << "\n";
    o << "pad_deadzone = " << fmt_float(s.tuning.pad_deadzone) << "\n";
    o << "\n[bindings]\n";
    o << "# <control> = <primary>, <alternate>, <gamepad>; sources: Key:<name>, Mouse:Left|Right|Middle|X1|X2,\n"
         "# Mouse:X+|X-|Y+|Y-|Wheel+|Wheel-, Pad:<button>, Pad:<leftx|lefty|rightx|righty>+|-, Pad:lefttrigger\n";
    for (int t = 0; t < kTargetCount; ++t) {
        o << target_id(PadTarget(t)) << " =";
        const auto& slots = s.bindings.map[size_t(t)];
        for (int i = 0; i < kSlots; ++i) {
            std::string src = format_source(slots[size_t(i)]);
            o << (i ? "," : "") << (src.empty() ? "" : " ") << src;
        }
        o << "\n";
    }
    o << "\n[steel_battalion]\n";
    o << "# <button> = <key>: the Steel Battalion controller's buttons from keys (Key:<name>, Mouse:<button>; empty: none)\n";
    for (int b = 0; b < device::usb::SBC_BUTTON_COUNT; ++b) {
        if (!sbc_button_id(b)) continue;
        const std::string src = format_source(s.sbc_keys.key[b]);
        o << sbc_button_id(b) << " =" << (src.empty() ? "" : " ") << src << "\n";
    }
    o << "\n[hotkeys]\n";
    o << "# <action> = <chord>, <action>_alt = <chord>: [Ctrl+][Alt+][Shift+][Super+]<key> (Super: Cmd on macOS)\n";
    for (int i = 0; i < kHotkeyCount; ++i) {
        const HotkeyBinding& b = s.hotkeys.bindings[size_t(i)];
        o << kHotkeyInfo[i].id << " = " << chord_to_text(b.primary) << "\n";
        o << kHotkeyInfo[i].id << "_alt = " << chord_to_text(b.alternative) << "\n";
    }
    o << "\n[display]\n";
    o << "# preset: faithful, authentic, custom (or raw); the rest is what custom uses\n";
    o << "preset = " << display_choice(kPresentPresets, s.display_preset)->id << "\n";
    {
        const systems::xbox::PresentParams& c = s.display_custom;
        o << "monitor = " << display_choice(kMonitorPresets, c.monitor)->id << "\n";
        o << "aspect = " << display_choice(kAspectModes, c.aspect)->id << "\n";
        o << "par_correct = " << fmt_bool(c.par_correct) << "\n";
        o << "overscan = " << fmt_float(c.overscan) << "\n";
        o << "scaling = " << display_choice(kScaleFilters, c.scaling)->id << "\n";
        o << "cable = " << display_choice(kCableLooks, c.cable)->id << "\n";
        o << "cable_effects = " << fmt_bool(c.cable_effects) << "\n";
        o << "luma_bandwidth = " << fmt_float(c.luma_bandwidth) << "\n";
        o << "chroma_bleed = " << fmt_float(c.chroma_bleed) << "\n";
        o << "flicker = " << display_choice(kFlickerModes, c.flicker)->id << "\n";
        o << "flicker_level = " << int(c.flicker_level) << "\n";
        o << "interlace = " << display_choice(kInterlaceModes, c.interlace)->id << "\n";
        o << "color_space = " << display_choice(kColorSpaces, c.color_space)->id << "\n";
        o << "gamma = " << fmt_float(c.gamma) << "\n";
        o << "video_levels = " << fmt_bool(c.video_levels) << "\n";
        o << "scanline_strength = " << fmt_float(c.scanline_strength) << "\n";
        o << "scanline_gap = " << fmt_float(c.scanline_gap) << "\n";
        o << "mask = " << display_choice(kMaskTypes, c.mask)->id << "\n";
        o << "mask_strength = " << fmt_float(c.mask_strength) << "\n";
        o << "bloom = " << fmt_float(c.bloom) << "\n";
        o << "curvature = " << fmt_float(c.curvature) << "\n";
        o << "vignette = " << fmt_float(c.vignette) << "\n";
    }
    o << "\n[ui]\n";
    o << "show_log = " << fmt_bool(s.show_log) << "\n";
    o << "show_overlay = " << fmt_bool(s.show_overlay) << "\n";
    o << "# pause_in_background: pause the title while the window has no focus or is minimised (never in network play)\n";
    o << "pause_in_background = " << fmt_bool(s.pause_in_background) << "\n";
    o << "# ui_scale: percent (100-300), 0 = auto\n";
    o << "ui_scale = " << s.ui_scale << "\n";
    o << "# text_size: small (the old density), normal, large, huge; over ui_scale\n";
    o << "text_size = " << frontend::text_size_name(s.text_size) << "\n";
    o << "\n[log]\n";
    o << "# level: default, off, error, warning, info, debug; file: empty for xermu.log next to this file\n";
    o << "level = " << s.log_level << "\n";
    o << "file = " << s.log_file << "\n";
    o << "\n[report]\n";
    o << "# compatibility reports (doc/design/compat-reports.md): the EmuReady sign-in token and issued API key\n";
    o << "emuready_token = " << s.emuready_token << "\n";
    o << "emuready_api_key = " << s.emuready_api_key << "\n";
    return o.str();
}

bool settings_from_text(std::string_view text, Settings& s) {
    bool ok = true;
    std::string section;
    bool library_seen = false, recent_seen = false;
    // [hotkeys] lines seen per action (primary, alternative): a file of the
    // single-key era that kept the old default gets the new defaults.
    std::array<std::array<bool, 2>, kHotkeyCount> hotkey_seen{};
    std::array<KeyChord, kHotkeyCount> hotkey_old{};
    size_t p = 0;
    while (p < text.size()) {
        size_t q = text.find('\n', p);
        std::string_view line = trim(text.substr(p, q == std::string_view::npos ? std::string_view::npos : q - p));
        p = q == std::string_view::npos ? text.size() : q + 1;
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[') {
            if (line.back() != ']') { ok = false; continue; }
            section = std::string(trim(line.substr(1, line.size() - 2)));
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string_view::npos) { ok = false; continue; }
        std::string_view key = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        bool good = true;
        if (section == "library") {
            // The file's lists replace the defaults.
            if (key == "dir") {
                if (!library_seen) { s.library_dirs.clear(); library_seen = true; }
                if (!v.empty()) s.library_dirs.emplace_back(v);
            } else if (key == "recent") {
                if (!recent_seen) { s.recent.clear(); recent_seen = true; }
                if (!v.empty() && s.recent.size() < Settings::kMaxRecent) s.recent.emplace_back(v);
            } else if (key == "columns") {
                s.library_columns = std::string(v);
            }
        } else if (section == "history") {
            if (key == "played") {
                PlayRecord r;
                const std::string line_s(v);
                char* end = nullptr;
                r.last = std::strtoll(line_s.c_str(), &end, 10);
                r.seconds = std::strtoull(end, &end, 10);
                while (*end == ' ') ++end;
                r.path = end;
                if (r.path.empty() || play_record(s, r.path)) good = false;
                else s.played.push_back(std::move(r));
            }
        } else if (section == "system") {
            if (key == "ram_mb") good = parse_int(v, s.ram_mb);
            else if (key == "render_scale") {
                good = parse_int(v, s.render_scale);
                s.render_scale = std::clamp(s.render_scale, 1, kMaxRenderScale);
            }
            else if (key == "pusher") {
                good = v == "auto" || v == "cpu" || v == "gpu";
                if (good) s.pusher = v;
            }
            else if (key == "device_threads") good = parse_bool(v, s.device_threads);
            else if (key == "record_input") good = parse_bool(v, s.record_input);
            else if (key == "snapshot_every" || key == "snapshot_keep") {   // (out of range: the value stays)
                int n = 0;
                const bool every = key == "snapshot_every";
                good = parse_int(v, n) && (every ? n >= 0 : n >= 1 && n <= 64);
                if (good) (every ? s.snapshot_every : s.snapshot_keep) = n;
            }
            else if (key == "board") {
                systems::xbox::Board b;
                good = systems::xbox::parse_board(std::string(v).c_str(), b);
                if (good) s.board = std::string(v);
            }
            else if (key == "video_encoder_custom") {
                good = v == "board" || v == "conexant" || v == "focus" || v == "xcalibur";
                if (good) s.video_encoder = std::string(v);
            }
            else if (key == "video_encoder") {}   // before the board setting: the encoder follows the board now
            else if (key == "dvd") s.dvd_path = std::string(v);
            else if (key == "hdd") s.hdd_image = std::string(v);
            else if (key == "hdd_format") {
                if (v == "qcow2" || v == "raw") s.hdd_raw = v == "raw";
                else good = false;
            }
            else if (key == "hdd_dir") s.hdd_dir = std::string(v);
            else if (key == "dashboard_source") { if (!v.empty()) s.dashboards.emplace_back(v); }
            else if (key == "dashboard") s.dashboard = std::string(v);
            else if (key == "use_found_bios_files") good = parse_bool(v, s.use_found_bios_files);
            else if (key == "found_bios") s.found_bios = std::string(v);
            else if (key == "found_mcpx") s.found_mcpx = std::string(v);
            else if (key == "found_key") s.found_key = std::string(v);
            else if (key == "video_modes") good = video_modes_from_list(v, s.video_modes);
            else if (key == "video_override") good = parse_bool(v, s.video_override);
            else if (key == "fast_disc") good = parse_bool(v, s.fast_disc);
            else if (key == "convert_format") {
                vfs::CacheFormat f;
                good = vfs::cache_format_from_name(std::string(v), f);
                if (good) s.convert_format = vfs::cache_format_name(f);
            }
            else if (key == "convert_cache_gb") good = parse_int(v, s.convert_cache_gb) && s.convert_cache_gb > 0;
            else if (key == "region_follow_title") good = parse_bool(v, s.region_follow_title);
            else if (key == "language") {
                good = language_index(v) >= 0;
                if (good) s.language = std::string(v);
            }
            else if (key == "video_standard") {
                if (video_standard_index(v) >= 0) s.video_standard = std::string(v);
                else good = false;
            }
            else if (key == "pal60") good = parse_bool(v, s.pal60);
            else if (key == "av_pack") {
                if (av_pack_index(v) >= 0) s.av_pack = std::string(v);
                else good = false;
            }
        } else if (section == "network") {
            if (key == "mode") {
                if (v == "nat") s.network_nat = true;
                else if (v == "off") s.network_nat = false;
                else good = false;
            }
            else if (key == "title_updates") {
                if (v == "allow") s.title_updates_allow = true;
                else if (v == "block") s.title_updates_allow = false;
                else good = false;
            }
            else if (key == "eeprom") s.eeprom_path = std::string(v);
            else if (key == "eeprom_key") s.eeprom_key_path = std::string(v);
            else if (key == "cert_key_from_bios") good = parse_bool(v, s.cert_key_from_bios);
            else if (key == "mac") {
                const std::string m = normalize_mac(v);
                if (!m.empty() || v.empty()) s.mac = m;
                else good = false;
            }
        } else if (section == "audio") {
            if (key == "device") s.audio_device = std::string(v);
            else if (key == "volume") { good = parse_int(v, s.audio_volume); s.audio_volume = std::clamp(s.audio_volume, 0, 100); }
            else if (key == "muted") good = parse_bool(v, s.audio_muted);
            else if (key == "background") {
                good = v == "keep" || v == "lower" || v == "mute";
                if (good) s.audio_background = std::string(v);
            }
            else if (key == "output") { good = v == "5.1" || v == "stereo"; s.audio_output_51 = v == "5.1"; }
            else if (key == "mode") {
                good = v == "stereo" || v == "surround" || v == "dolby_digital";
                s.audio_mode = v == "dolby_digital" ? 2 : v == "surround" ? 1 : 0;
            }
        } else if (section == "input") {
            if (key.size() == 5 && key.substr(0, 4) == "port" && key[4] >= '1' && key[4] <= '4')
                s.ports[size_t(key[4] - '1')] = v.empty() ? "auto" : std::string(v);
            else if (key.size() == 12 && key.substr(0, 4) == "port" && key[4] >= '1' && key[4] <= '4' &&
                     key.substr(5) == "_device") {
                good = v.empty() || port_device_valid(v);
                if (good) s.port_devices[size_t(key[4] - '1')] = v.empty() ? "controller" : std::string(v);
            }
            else if (key == "mouse_sensitivity") good = parse_float(v, s.tuning.mouse_sensitivity);
            else if (key == "mouse_invert_y") good = parse_bool(v, s.tuning.mouse_invert_y);
            else if (key == "stick_smoothing") good = parse_float(v, s.tuning.stick_smoothing);
            else if (key == "pad_deadzone") good = parse_float(v, s.tuning.pad_deadzone);
        } else if (section == "bindings") {
            PadTarget t;
            if (target_from_id(key, t)) {
                auto parts = split_commas(v);
                std::array<InputSource, kSlots> slots;
                for (size_t i = 0; i < parts.size() && i < size_t(kSlots); ++i)
                    if (!parse_source(parts[i], slots[i])) good = false;
                s.bindings[t] = slots;
            }
        } else if (section == "steel_battalion") {
            // A button's key: keys and mouse buttons (the panel reads no
            // gamepad: its pad is the port's bindings).
            const int b = sbc_button_of(key);
            InputSource src;
            if (b >= 0) {
                good = parse_source(v, src) && !src.is_pad() && src.kind != SourceKind::MouseAxis;
                if (good) s.sbc_keys.key[b] = src;
            }
        } else if (section == "hotkeys") {
            // "<id> = <chord>" (the primary; the single-key form of old) and "<id>_alt".
            for (int i = 0; i < kHotkeyCount; ++i) {
                const std::string id = kHotkeyInfo[i].id;
                const bool alt = key == id + "_alt";
                if (key != id && !alt) continue;
                KeyChord c;
                if (parse_chord(v, c)) {
                    s.hotkeys.bindings[size_t(i)].slot(alt ? 1 : 0) = c;
                    hotkey_seen[size_t(i)][alt ? 1 : 0] = true;
                    if (!alt) hotkey_old[size_t(i)] = c;
                } else {
                    good = false;
                }
                break;
            }
        } else if (section == "display") {
            systems::xbox::PresentParams& c = s.display_custom;
            auto unit = [&](float& f, float lo, float hi) {
                good = parse_float(v, f);
                f = std::clamp(f, lo, hi);
            };
            if (key == "preset") good = display_choice_from_id(kPresentPresets, v, s.display_preset);
            else if (key == "monitor") good = display_choice_from_id(kMonitorPresets, v, c.monitor);
            else if (key == "aspect") good = display_choice_from_id(kAspectModes, v, c.aspect);
            else if (key == "par_correct") good = parse_bool(v, c.par_correct);
            else if (key == "overscan") unit(c.overscan, 0.0f, 0.15f);
            else if (key == "scaling") good = display_choice_from_id(kScaleFilters, v, c.scaling);
            else if (key == "cable") good = display_choice_from_id(kCableLooks, v, c.cable);
            else if (key == "cable_effects") good = parse_bool(v, c.cable_effects);
            else if (key == "luma_bandwidth") unit(c.luma_bandwidth, 0.25f, 1.0f);
            else if (key == "chroma_bleed") unit(c.chroma_bleed, 0.0f, 1.0f);
            else if (key == "flicker") good = display_choice_from_id(kFlickerModes, v, c.flicker);
            else if (key == "flicker_level") {
                int lv = 0;
                good = parse_int(v, lv);
                c.flicker_level = uint8_t(std::clamp(lv, 0, 5));
            }
            else if (key == "interlace") good = display_choice_from_id(kInterlaceModes, v, c.interlace);
            else if (key == "color_space") good = display_choice_from_id(kColorSpaces, v, c.color_space);
            else if (key == "gamma") unit(c.gamma, 2.2f, 2.5f);
            else if (key == "video_levels") good = parse_bool(v, c.video_levels);
            else if (key == "scanline_strength") unit(c.scanline_strength, 0.0f, 1.0f);
            else if (key == "scanline_gap") unit(c.scanline_gap, 0.0f, 1.0f);
            else if (key == "mask") good = display_choice_from_id(kMaskTypes, v, c.mask);
            else if (key == "mask_strength") unit(c.mask_strength, 0.0f, 1.0f);
            else if (key == "bloom") unit(c.bloom, 0.0f, 1.0f);
            else if (key == "curvature") unit(c.curvature, 0.0f, 1.0f);
            else if (key == "vignette") unit(c.vignette, 0.0f, 1.0f);
        } else if (section == "ui") {
            if (key == "show_log") good = parse_bool(v, s.show_log);
            else if (key == "show_overlay") good = parse_bool(v, s.show_overlay);
            else if (key == "pause_in_background") good = parse_bool(v, s.pause_in_background);
            else if (key == "ui_scale") {
                good = parse_int(v, s.ui_scale);
                if (s.ui_scale != 0) s.ui_scale = std::clamp(s.ui_scale, 100, 300);
            } else if (key == "text_size") {
                const int t = frontend::text_size_from_name(std::string(v).c_str());
                good = t >= 0;
                if (good) s.text_size = t;
            }
        } else if (section == "log") {
            if (key == "level") {
                good = false;
                for (const char* name : kLogLevelNames)
                    if (v == name) { s.log_level = name; good = true; }
            } else if (key == "file") {
                s.log_file = std::string(v);
            }
        } else if (section == "report") {
            if (key == "emuready_token") s.emuready_token = std::string(v);
            else if (key == "emuready_api_key") s.emuready_api_key = std::string(v);
        }
        if (!good) ok = false;
    }
    for (int i = 0; i < kHotkeyCount; ++i) {
        if (!hotkey_seen[size_t(i)][0] || hotkey_seen[size_t(i)][1]) continue;   // not a single-key-era line
        KeyChord legacy;
        if (kHotkeyInfo[i].legacy && parse_chord(kHotkeyInfo[i].legacy, legacy) && hotkey_old[size_t(i)] == legacy) {
            s.hotkeys.bindings[size_t(i)] = default_binding(i);   // untouched default: the new table
        } else {
            // The user's own key stays the primary; the new alternative
            // joins it unless it is that same key.
            HotkeyBinding& b = s.hotkeys.bindings[size_t(i)];
            const HotkeyBinding d = default_binding(i);
            if (b.primary.empty()) { b.alternative = KeyChord{}; continue; }   // unbound by the user: stays so
            b.alternative = d.alternative == b.primary ? (d.primary == b.primary ? KeyChord{} : d.primary) : d.alternative;
        }
    }
    return ok;
}

bool port_device_valid(std::string_view v) {
    if (v == "controller" || v == "sbc") return true;
    if (v.size() != 13 || v.substr(0, 4) != "usb:" || v[8] != ':') return false;
    for (size_t i : {4, 5, 6, 7, 9, 10, 11, 12})
        if (!std::isxdigit(static_cast<unsigned char>(v[i]))) return false;
    return true;
}

std::string port_devices_spec(const std::array<std::string, device::usb::XBOX_PAD_PORTS>& devices) {
    std::string spec;
    for (size_t p = 0; p < devices.size(); ++p)
        if (devices[p] != "controller" && port_device_valid(devices[p]))
            spec += (spec.empty() ? "" : ",") + std::to_string(p + 1) + ":" + devices[p];
    return spec;
}

std::array<std::string, device::usb::XBOX_PAD_PORTS> port_devices_from_spec(std::string_view spec) {
    std::array<std::string, device::usb::XBOX_PAD_PORTS> out;
    out.fill("controller");
    while (!spec.empty()) {
        const size_t comma = spec.find(',');
        const std::string_view item = spec.substr(0, comma);
        spec = comma == std::string_view::npos ? std::string_view() : spec.substr(comma + 1);
        if (item.size() > 2 && item[0] >= '1' && item[0] <= '4' && item[1] == ':' && port_device_valid(item.substr(2)))
            out[size_t(item[0] - '1')] = std::string(item.substr(2));
    }
    return out;
}

std::string normalize_mac(std::string_view text) {
    uint8_t m[6];
    return systems::xbox::XboxEeprom::parse_mac(text, m) ? systems::xbox::XboxEeprom::format_mac(m) : std::string();
}

bool ensure_console_mac(Settings& s) {
    if (!s.mac.empty()) return false;
    s.mac = systems::xbox::XboxEeprom::random_mac();
    return true;
}

std::string effective_console_mac(const std::string& settings_mac, const char* env) {
    const std::string e = env ? normalize_mac(env) : std::string();
    return !e.empty() ? e : settings_mac;
}

ReplayConsole replay_console(const std::string& mac, bool cert_key_from_bios, const std::string& key_bios,
                             const std::string& mcpx, const std::string& rc4_key) {
    ReplayConsole r;
    if (!mac.empty()) r.env += " XERMU_MAC=" + mac;
    if (cert_key_from_bios) {
        if (!key_bios.empty()) r.env += " XERMU_KEY_BIOS='" + key_bios + "'";
        r.args += " --cert-key-from-bios";
        if (!mcpx.empty()) r.args += " --mcpx '" + mcpx + "'";
        if (!rc4_key.empty()) r.args += " --rc4-key '" + rc4_key + "'";
    }
    return r;
}

BiosFiles cert_key_bios_files(bool on, bool bios_boot, const BiosFiles& found) {
    return on && !bios_boot ? found : BiosFiles{};
}

bool settings_load(const std::string& path, Settings& s) {
    std::ifstream f(path_from_utf8(path), std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    settings_from_text(ss.str(), s);
    return true;
}

bool settings_save(const std::string& path, const Settings& s) {
    namespace fs = std::filesystem;
    const fs::path target = path_from_utf8(path);
    std::error_code ec;
    if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);
    fs::path tmp = target;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << settings_to_text(s);
        if (!f.flush()) return false;
    }
    // A sign-in token in it: the owner only (POSIX; the user's folder on Windows).
    if (!s.emuready_token.empty() || !s.emuready_api_key.empty())
        fs::permissions(tmp, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
    fs::rename(tmp, target, ec);
    if (ec) {   // e.g. rename over an open file on Windows
        fs::remove(target, ec);
        fs::rename(tmp, target, ec);
    }
    return !ec;
}

void settings_add_recent(Settings& s, const std::string& path) {
    if (path.empty()) return;
    s.recent.erase(std::remove(s.recent.begin(), s.recent.end(), path), s.recent.end());
    s.recent.insert(s.recent.begin(), path);
    if (s.recent.size() > Settings::kMaxRecent) s.recent.resize(Settings::kMaxRecent);
}

void settings_played(Settings& s, const std::string& path, int64_t now) {
    if (path.empty()) return;
    for (PlayRecord& r : s.played)
        if (r.path == path) { r.last = now; return; }
    s.played.push_back({path, now, 0});
}

void settings_add_play_time(Settings& s, const std::string& path, uint64_t seconds) {
    for (PlayRecord& r : s.played)
        if (r.path == path) r.seconds += seconds;
}

const PlayRecord* play_record(const Settings& s, const std::string& path) {
    for (const PlayRecord& r : s.played)
        if (r.path == path) return &r;
    return nullptr;
}

std::vector<std::string> suggested_library_dirs(const std::string& home) {
    namespace fs = std::filesystem;
    static const char* const kCandidates[] = {
        "Xbox/Games",
        "Games/Xbox",
    };
    std::vector<std::string> out;
    if (home.empty()) return out;
    for (const char* c : kCandidates) {
        std::error_code ec;
        fs::path p = path_from_utf8(home) / c;
        if (fs::is_directory(p, ec)) out.push_back(path_to_utf8(p.lexically_normal()));
    }
    return out;
}

} // namespace frontend
