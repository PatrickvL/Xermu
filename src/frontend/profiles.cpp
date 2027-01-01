// profiles.cpp — per-game settings (see profiles.hpp).
#include "frontend/profiles.hpp"
#include "frontend/paths.hpp"
#include "frontend/settings_class.hpp"
#include "systems/microsoft/xbox/online_session.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace frontend {

namespace {

// What a profile may hold, and why the rest may not.
//
// Per game: what a title's own console and its play would differ in, read
// when the title starts or applied at once:
//  * the console it runs on (RAM, board, video encoder, AV pack, video
//    standard and modes, language, region, the console's audio mode) and
//    fast disc loading (fairness-locked: held off during networked play);
//  * where the push buffer is parsed (a speed choice; guest results never
//    depend on it);
//  * presentation (Display) and the host's volume, mute and speakers;
//  * the controls: the binding table and the mouse and stick tuning.
//
// Not per game:
//  * paths and files (DVD drive, hard disk image, format and folder,
//    dashboards, EEPROM and its key, BIOS files): one console's, machine
//    wide; a title's own disc is its launch, not a setting;
//  * the network and title updates: whether networked play is on is one
//    visible choice, never a game's (online fairness), and blocking updates
//    is a safety choice;
//  * render scale: read when Xermu starts (the renderer's targets), so a
//    per-game value could not take effect;
//  * device threads and input recording: emulator internals and a
//    debugging tool; a title's behaviour must not depend on a profile
//    there;
//  * which host device is in which controller port, and which device a
//    port holds (a controller or a Steel Battalion controller): it follows
//    the devices plugged in, not the game (and a port switched when
//    networked play starts would unplug a player);
//  * the host audio device, background volume, the interface, hotkeys,
//    logging, the library and history, compatibility report sign-ins:
//    Xermu's, not the game's.
constexpr ProfileField kFields[] = {
    {"system", "ram_mb", "ram_mb", false},
    {"system", "pusher", "pusher", false},
    {"system", "board", "board", false},
    {"system", "video_encoder_custom", "video_encoder", false},
    {"system", "av_pack", "av_pack", false},
    {"system", "video_standard", "video_standard", false},
    {"system", "pal60", "pal60", false},
    {"system", "video_modes", "video_modes", false},
    {"system", "video_override", "video_override", false},
    {"system", "fast_disc", "fast_disc", false},
    {"system", "region_follow_title", "region_follow_title", false},
    {"system", "language", "language", false},
    {"audio", "volume", "audio_volume", true},
    {"audio", "muted", "audio_muted", true},
    {"audio", "output", "audio_output", true},
    {"audio", "mode", "audio_mode", false},
    {"input", "mouse_sensitivity", "mouse_sensitivity", false},
    {"input", "mouse_invert_y", "mouse_invert_y", false},
    {"input", "stick_smoothing", "stick_smoothing", false},
    {"input", "pad_deadzone", "pad_deadzone", false},
    {"bindings", "", "bindings", false},
    {"steel_battalion", "", "sbc_keys", false},
    {"display", "", "display", true},
};

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
    return s;
}

// Calls fn(section, key, value) for each "key = value" line of a settings text.
template <typename Fn>
void each_line(std::string_view text, Fn&& fn) {
    std::string section;
    size_t p = 0;
    while (p < text.size()) {
        const size_t q = text.find('\n', p);
        const std::string_view line = trim(text.substr(p, q == std::string_view::npos ? std::string_view::npos : q - p));
        p = q == std::string_view::npos ? text.size() : q + 1;
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[') {
            if (line.back() == ']') section = std::string(trim(line.substr(1, line.size() - 2)));
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        fn(std::string_view(section), trim(line.substr(0, eq)), trim(line.substr(eq + 1)), line);
    }
}

// The settings text of some keys ([section] headers as they change).
std::string keys_to_text(const SettingKeys& k) {
    std::string out, section;
    for (const auto& [sk, v] : k) {
        const size_t slash = sk.find('/');
        const std::string sec = sk.substr(0, slash), key = sk.substr(slash + 1);
        if (sec != section || out.empty()) { out += "[" + sec + "]\n"; section = sec; }
        size_t a = 0;   // a repeated key: one line per value
        while (true) {
            const size_t b = v.find('\n', a);
            out += key + " = " + v.substr(a, b == std::string::npos ? std::string::npos : b - a) + "\n";
            if (b == std::string::npos) break;
            a = b + 1;
        }
    }
    return out;
}

const std::string* find(const SettingKeys& k, const std::string& key) {
    auto it = k.find(key);
    return it == k.end() ? nullptr : &it->second;
}

} // namespace

SettingKeys setting_keys(const Settings& s) {
    SettingKeys k;
    each_line(settings_to_text(s), [&](std::string_view sec, std::string_view key, std::string_view v, std::string_view) {
        std::string sk = std::string(sec) + "/" + std::string(key);
        auto [it, fresh] = k.emplace(std::move(sk), std::string(v));
        if (!fresh) it->second += "\n" + std::string(v);
    });
    return k;
}

Settings settings_from_keys(const SettingKeys& k) {
    Settings s;
    settings_from_text(keys_to_text(k), s);
    return s;
}

const ProfileField* profile_field(std::string_view section, std::string_view key) {
    for (const ProfileField& f : kFields) {
        if (section != f.section) continue;
        if (!*f.key) {
            if (section == "bindings") {   // a control of the binding table
                PadTarget t;
                return target_from_id(key, t) ? &f : nullptr;
            }
            if (section == "steel_battalion")   // a panel button's key
                return sbc_button_of(key) >= 0 ? &f : nullptr;
            return &f;
        }
        if (key == f.key) return &f;
    }
    return nullptr;
}

const ProfileField* profile_field(std::string_view section_key) {
    const size_t slash = section_key.find('/');
    if (slash == std::string_view::npos) return nullptr;
    return profile_field(section_key.substr(0, slash), section_key.substr(slash + 1));
}

bool setting_profilable(std::string_view setting_id) {
    for (const ProfileField& f : kFields)
        if (setting_id == f.setting) return true;
    return false;
}

bool setting_presentation(std::string_view setting_id) {
    for (const ProfileField& f : kFields)
        if (setting_id == f.setting) return f.presentation;
    return false;
}

bool ProfileLayer::has_setting(std::string_view setting_id) const {
    for (const auto& [sk, v] : keys)
        if (const ProfileField* f = profile_field(sk); f && setting_id == f->setting) return true;
    return false;
}

bool ProfileLayer::remove_setting(std::string_view setting_id) {
    bool any = false;
    for (auto it = keys.begin(); it != keys.end();) {
        const ProfileField* f = profile_field(it->first);
        if (f && setting_id == f->setting) { it = keys.erase(it); any = true; }
        else ++it;
    }
    return any;
}

ProfileLayer profile_from_text(std::string_view text, int* ignored) {
    ProfileLayer p;
    int bad = 0;
    each_line(text, [&](std::string_view sec, std::string_view key, std::string_view v, std::string_view raw) {
        // A line this build does not apply is kept as it is (written back).
        auto keep = [&] {
            ++bad;
            p.kept.push_back({std::string(sec), std::string(key), std::string(raw)});
        };
        if (!profile_field(sec, key)) return keep();
        // The value as the settings file reads it (a rejected one is left
        // out; a clamped one is kept clamped).
        Settings t;
        const std::string line = "[" + std::string(sec) + "]\n" + std::string(key) + " = " + std::string(v) + "\n";
        if (!settings_from_text(line, t)) return keep();
        const std::string sk = std::string(sec) + "/" + std::string(key);
        const SettingKeys tk = setting_keys(t);
        if (const std::string* val = find(tk, sk)) p.keys[sk] = *val;
        else keep();
    });
    if (ignored) *ignored = bad;
    return p;
}

std::string profile_to_text(const ProfileLayer& p, uint32_t title_id, const std::string& title) {
    char id[16];
    snprintf(id, sizeof id, "%08x", unsigned(title_id));
    std::string out = "# Xermu settings for one game: " + (title.empty() ? std::string("title") : title) + " (title ID " + id +
                      ")\n# Only what differs from xermu.ini (written by Xermu; edit while it is not running)\n";
    // The lines kept from the file (not applied by this build), unchanged,
    // unless a key of the layer now sets the same key: those from before any
    // [section] first (where they were), then the layer's keys, then the
    // rest under their sections.
    auto superseded = [&](const ProfileLayer::Kept& k) { return p.keys.count(k.section + "/" + k.key) != 0; };
    for (const ProfileLayer::Kept& k : p.kept)
        if (k.section.empty() && !superseded(k)) out += k.line + "\n";
    out += keys_to_text(p.keys);
    std::string section;
    for (const ProfileLayer::Kept& k : p.kept) {
        if (k.section.empty() || superseded(k)) continue;
        if (k.section != section) { out += "[" + k.section + "]\n"; section = k.section; }
        out += k.line + "\n";
    }
    return out;
}

bool profile_load(const std::string& path, ProfileLayer& p) {
    p = {};
    std::ifstream f(path_from_utf8(path), std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    p = profile_from_text(ss.str());
    return true;
}

bool profile_save(const std::string& path, const ProfileLayer& p, uint32_t title_id, const std::string& title) {
    namespace fs = std::filesystem;
    const fs::path target = path_from_utf8(path);
    std::error_code ec;
    if (p.empty() && p.kept.empty()) {   // nothing of its own: no file
        fs::remove(target, ec);
        return !ec;
    }
    if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);
    fs::path tmp = target;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << profile_to_text(p, title_id, title);
        if (!f.flush()) return false;
    }
    fs::rename(tmp, target, ec);
    if (ec) {
        fs::remove(target, ec);
        fs::rename(tmp, target, ec);
    }
    return !ec;
}

std::string profile_path(const std::string& dir, uint32_t title_id) {
    char name[24];
    snprintf(name, sizeof name, "%08x.ini", unsigned(title_id));
    return path_to_utf8(path_from_utf8(dir) / "profiles" / name);
}

bool profile_online(bool networked_play, bool network_configured) {
    return networked_play || network_configured || !systems::xbox::online_safe_allows("Per-game settings");
}

ProfileLayer profile_diff(const Settings& base, const Settings& want) {
    const SettingKeys b = setting_keys(base), w = setting_keys(want);
    ProfileLayer p;
    for (const auto& [sk, v] : w) {
        if (!profile_field(sk)) continue;
        const std::string* bv = find(b, sk);
        if (!bv || *bv != v) p.keys[sk] = v;
    }
    return p;
}

SettingKeys ProfileStack::compose(bool online) const {
    SettingKeys k = global;
    if (!title_id) return k;
    for (const ProfileLayer* layer : {&shipped, &user})
        for (const auto& [sk, v] : layer->keys) {
            const ProfileField* f = profile_field(sk);
            if (f && (!online || f->presentation)) k[sk] = v;
        }
    return k;
}

SettingKeys ProfileStack::base() const {
    SettingKeys k = global;
    if (!title_id) return k;
    for (const auto& [sk, v] : shipped.keys)
        if (profile_field(sk)) k[sk] = v;
    return k;
}

int ProfileStack::layer_of(std::string_view setting_id) const {
    if (!title_id) return 0;
    if (user.has_setting(setting_id)) return 2;
    return shipped.has_setting(setting_id) ? 1 : 0;
}

bool ProfileStack::reset(std::string_view setting_ids) {
    bool any = false;
    while (!setting_ids.empty()) {
        const size_t comma = setting_ids.find(',');
        any |= user.remove_setting(setting_ids.substr(0, comma));
        setting_ids = comma == std::string_view::npos ? std::string_view() : setting_ids.substr(comma + 1);
    }
    return any;
}

bool ProfileStack::route(const SettingKeys& before, const SettingKeys& now, bool this_game) {
    bool user_changed = false;
    SettingKeys b;   // (this title's base, only when needed)
    bool have_base = false;
    auto changed = [&](const std::string& sk, const std::string* v) {
        if (this_game && title_id && profile_field(sk)) {
            if (!have_base) { b = base(); have_base = true; }
            const std::string* bv = find(b, sk);
            if (v && (!bv || *bv != *v)) user.keys[sk] = *v;
            else user.keys.erase(sk);   // the same as for all games: not stored
            user_changed = true;
            return;
        }
        if (v) global[sk] = *v;
        else global.erase(sk);
    };
    for (const auto& [sk, v] : now) {
        const std::string* old = find(before, sk);
        if (!old || *old != v) changed(sk, &v);
    }
    for (const auto& [sk, v] : before)
        if (!find(now, sk)) changed(sk, nullptr);
    return user_changed;
}

} // namespace frontend
