#pragma once
// ---------------------------------------------------------------------------
// hotkeys.hpp — the frontend's shortcuts: one action, a primary and an
// alternative binding, each a key chord (modifiers + an SDL scancode name).
//
// Stored in the settings file's [hotkeys] section as
//     library = F1
//     library_alt = Ctrl+L
// "action = key" is the old single-key form (it stays the primary), and an
// older Xermu ignores the _alt keys, so the file survives versions in both
// directions.  The defaults are per OS (kHotkeyInfo); a file that kept an
// old single-key default (library = F1, no library_alt) gets the new
// defaults, a binding the user changed stays.  A chord is written "Ctrl+Alt+Shift+Super+<key>" (OS-neutral);
// parsing also takes Cmd / Command / Win / Meta (Super), Option / Opt (Alt),
// Control (Ctrl), any case.  Shown per OS: Cmd and Option on macOS, Win on
// Windows, Super elsewhere.
//
// SDL-free (test_frontend): app.hpp's key_mods turns SDL_Keymod into KeyMod bits.
// ---------------------------------------------------------------------------

#include <array>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

namespace frontend {

// Modifier bits of a chord (left and right alike).
enum KeyMod : uint8_t {
    kModCtrl  = 1,
    kModAlt   = 2,
    kModShift = 4,
    kModSuper = 8,   // Cmd on macOS, the Windows key, Super / Meta on Linux
};

enum class HostOs : uint8_t { Linux, Windows, MacOS };
constexpr HostOs host_os() {
#if defined(__APPLE__)
    return HostOs::MacOS;
#elif defined(_WIN32)
    return HostOs::Windows;
#else
    return HostOs::Linux;
#endif
}

struct KeyChord {
    uint8_t mods = 0;      // KeyMod bits
    std::string key;       // SDL scancode name ("F5", "R", "Escape"); "" with mods: modifiers only (Ctrl+Alt)
    bool empty() const { return key.empty() && !mods; }
    bool operator==(const KeyChord&) const = default;
};

namespace hotkey_detail {
inline bool iequal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    return true;
}
inline std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}
// A modifier's name: its bit, else 0.
inline uint8_t modifier_bit(std::string_view name) {
    struct N { const char* n; uint8_t bit; };
    static constexpr N kNames[] = {
        {"ctrl", kModCtrl},   {"control", kModCtrl}, {"alt", kModAlt},     {"option", kModAlt},
        {"opt", kModAlt},     {"shift", kModShift},  {"super", kModSuper}, {"cmd", kModSuper},
        {"command", kModSuper}, {"win", kModSuper},  {"windows", kModSuper}, {"meta", kModSuper},
        {"gui", kModSuper},
    };
    for (const N& n : kNames)
        if (iequal(name, n.n)) return n.bit;
    return 0;
}
} // namespace hotkey_detail

// "Ctrl+Shift+R", "F5", "Cmd+Keypad +", "Ctrl+Alt" (modifiers only), ""
// (unbound).  Modifiers come first, each followed by '+'; the rest is the
// key's SDL scancode name (which may itself hold a '+'; "Comma", "Enter"
// and "Esc" are taken for ",", "Return" and "Escape").  False on a lone
// modifier or a dangling '+'.
inline bool parse_chord(std::string_view text, KeyChord& out) {
    using namespace hotkey_detail;
    text = trim(text);
    KeyChord c;
    while (true) {
        const size_t plus = text.find('+');
        if (plus == std::string_view::npos || plus == 0) break;
        const uint8_t bit = modifier_bit(trim(text.substr(0, plus)));
        if (!bit) break;
        c.mods |= bit;
        text = trim(text.substr(plus + 1));
        if (text.empty()) return false;        // "Ctrl+"
    }
    if (const uint8_t bit = modifier_bit(text)) {
        if (!c.mods) return false;              // "Ctrl" alone
        c.mods |= bit;                          // "Ctrl+Alt": modifiers only
        text = {};
    }
    if (iequal(text, "comma")) text = ",";
    else if (iequal(text, "enter")) text = "Return";
    else if (iequal(text, "esc")) text = "Escape";
    c.key = std::string(text);
    out = c;
    return true;
}

namespace hotkey_detail {
// Ctrl, Alt, Shift, Super, then the key (also macOS's order: Ctrl Option Shift Cmd).
inline std::string with_mods(const KeyChord& c, const char* ctrl, const char* alt, const char* shift, const char* super) {
    std::string s;
    auto add = [&](uint8_t bit, const char* name) {
        if (c.mods & bit) s += (s.empty() ? "" : "+") + std::string(name);
    };
    add(kModCtrl, ctrl);
    add(kModAlt, alt);
    add(kModShift, shift);
    add(kModSuper, super);
    if (!c.key.empty()) s += (s.empty() ? "" : "+") + c.key;
    return s;
}
} // namespace hotkey_detail

// The stored form: "Ctrl+Alt+Shift+Super+<key>".
inline std::string chord_to_text(const KeyChord& c) {
    return hotkey_detail::with_mods(c, "Ctrl", "Alt", "Shift", "Super");
}

// As the host's menus write it: macOS "Ctrl+Option+Shift+Cmd+R" (its
// order), Windows "Ctrl+Alt+Shift+Win+R", Linux "Ctrl+Alt+Shift+Super+R".
inline std::string chord_display(const KeyChord& c, HostOs os = host_os()) {
    if (c.mods == kModShift && c.key == "/") return "?";
    return hotkey_detail::with_mods(c, "Ctrl", os == HostOs::MacOS ? "Option" : "Alt", "Shift",
                                    os == HostOs::MacOS ? "Cmd" : os == HostOs::Windows ? "Win" : "Super");
}

// A modifier key itself (the rebind waits for the key after it; a
// modifiers-only chord acts on one).
inline bool is_modifier_key(std::string_view key) {
    for (const char* n : {"Left Ctrl", "Right Ctrl", "Left Shift", "Right Shift", "Left Alt", "Right Alt",
                          "Left GUI", "Right GUI", "Left Command", "Right Command", "Left Windows", "Right Windows",
                          "Left Option", "Right Option"})
        if (hotkey_detail::iequal(key, n)) return true;
    return false;
}

// The key pressed with these modifiers (the state as it goes down, the key
// itself included when it is a modifier) is the chord: the key's name in
// any case, the modifiers exactly (F5 is not Ctrl+F5).  A modifiers-only
// chord matches the press of its last modifier.
inline bool chord_matches(const KeyChord& c, std::string_view key, uint8_t mods) {
    if (c.empty() || c.mods != mods) return false;
    if (c.key.empty()) return is_modifier_key(key);
    return hotkey_detail::iequal(c.key, key);
}

// A key that types no text (F1-F24, Escape, ...): its bare chord may act
// while a text field has the keyboard.  Chords with Ctrl, Alt or Super may
// too.
inline bool chord_works_while_typing(const KeyChord& c) {
    if (c.mods & (kModCtrl | kModAlt | kModSuper)) return true;
    const std::string_view k = c.key;
    if (k.size() >= 2 && (k[0] == 'F' || k[0] == 'f') && std::isdigit(static_cast<unsigned char>(k[1]))) return true;
    for (const char* n : {"Escape", "Pause", "PrintScreen", "ScrollLock", "Help"})
        if (hotkey_detail::iequal(k, n)) return true;
    return false;
}

// ---- The actions ----
enum class HotkeyAction : uint8_t {
    ReleaseMouse, Library, Settings, Restart, Fullscreen, Pause, Screenshot, Overlay, Eject, NextDisc, Power, Quit,
    Shortcuts, FrameAdvance, NextFrame, SaveState, LoadState, Count
};
inline constexpr int kHotkeyCount = int(HotkeyAction::Count);

struct HotkeyDefault { const char* primary; const char* alternative; };
struct HotkeyInfo {
    const char*   id;        // the settings file's key (its alternative: id + "_alt")
    const char*   label;
    HotkeyDefault linux_, windows, macos;   // the defaults per OS (user-approved table, 2026-12-05)
    const char*   legacy;    // the single-key default before (settings files that kept it get the new defaults)
    const HotkeyDefault& defaults(HostOs os) const {
        return os == HostOs::MacOS ? macos : os == HostOs::Windows ? windows : linux_;
    }
};
inline constexpr HotkeyInfo kHotkeyInfo[kHotkeyCount] = {
    {"release_mouse", "Release the mouse", {"Escape", "Ctrl+Alt"}, {"Escape", "Ctrl+Alt"}, {"Escape", "Ctrl+Super"}, "Escape"},
    {"library", "The library / open a title", {"Ctrl+O", "F1"}, {"Ctrl+O", "F1"}, {"Super+O", "F1"}, "F1"},
    {"settings", "Settings panel", {"Ctrl+,", "F2"}, {"Ctrl+,", "F2"}, {"Super+,", "F2"}, "F2"},
    {"restart", "Restart the title (asks first)", {"Ctrl+R", "F5"}, {"Ctrl+R", "F5"}, {"Super+R", "F5"}, "F5"},
    {"fullscreen", "Fullscreen", {"F11", "Alt+Return"}, {"F11", "Alt+Return"}, {"Ctrl+Super+F", "F11"}, "F11"},
    {"pause", "Pause / resume", {"F6", "Pause"}, {"F6", "Pause"}, {"F6", "Shift+Super+P"}, "F6"},
    {"screenshot", "Screenshot", {"F12", ""}, {"F12", ""}, {"F12", "Shift+Super+S"}, "F12"},
    {"overlay", "FPS overlay", {"F3", ""}, {"F3", ""}, {"F3", ""}, "F3"},
    {"eject", "Eject / close the tray", {"F7", ""}, {"F7", ""}, {"F7", ""}, "F7"},
    {"next_disc", "Next disc", {"F8", ""}, {"F8", ""}, {"F8", ""}, "F8"},
    {"power", "Power button", {"F9", ""}, {"F9", ""}, {"F9", ""}, "F9"},
    {"quit", "Quit Xermu", {"Ctrl+Q", ""}, {"Alt+F4", ""}, {"Super+Q", ""}, nullptr},
    // "?" (Shift+/ on most layouts) and the Help key.
    {"shortcuts", "Shortcuts (this list)", {"Shift+/", "Help"}, {"Shift+/", "Help"}, {"Shift+/", "Help"}, nullptr},
    // Frame advance (frame_advance.hpp): on / off beside Pause, and the next frame.
    {"frame_advance", "Frame advance on / off", {"Shift+F6", ""}, {"Shift+F6", ""}, {"Shift+F6", ""}, nullptr},
    {"next_frame", "Next frame (frame advance)", {"F10", ""}, {"F10", ""}, {"F10", ""}, nullptr},
    // Save states (state_slots.hpp): the State menu's slot.  F5 and F7, the
    // usual pair, are Restart and Eject here; F4 is free on every host.
    {"save_state", "Save state (the State menu's slot)", {"Shift+F4", ""}, {"Shift+F4", ""}, {"Shift+F4", ""}, nullptr},
    {"load_state", "Load state (the State menu's slot)", {"F4", ""}, {"F4", ""}, {"F4", ""}, nullptr},
};

struct HotkeyBinding {
    KeyChord primary, alternative;
    KeyChord& slot(int i) { return i ? alternative : primary; }
    const KeyChord& slot(int i) const { return i ? alternative : primary; }
    bool operator==(const HotkeyBinding&) const = default;
};
inline HotkeyBinding default_binding(int action, HostOs os = host_os()) {
    HotkeyBinding b;
    const HotkeyDefault& d = kHotkeyInfo[action].defaults(os);
    parse_chord(d.primary, b.primary);
    parse_chord(d.alternative, b.alternative);
    return b;
}

// Frontend shortcuts; never forwarded to the guest.
struct Hotkeys {
    std::array<HotkeyBinding, kHotkeyCount> bindings;
    Hotkeys() : Hotkeys(host_os()) {}
    explicit Hotkeys(HostOs os) {
        for (int i = 0; i < kHotkeyCount; ++i) bindings[size_t(i)] = default_binding(i, os);
    }
    bool operator==(const Hotkeys&) const = default;
    HotkeyBinding& operator[](HotkeyAction a) { return bindings[size_t(a)]; }
    const HotkeyBinding& operator[](HotkeyAction a) const { return bindings[size_t(a)]; }
    // The primary as the host writes it (menus, hints): "Ctrl+O"; the
    // alternative when there is no primary; "" unbound.
    std::string shown(HotkeyAction a, HostOs os = host_os()) const {
        const HotkeyBinding& b = (*this)[a];
        return chord_display(b.primary.empty() ? b.alternative : b.primary, os);
    }
    // Both, for hints: "Ctrl+O / F1".
    std::string shown_both(HotkeyAction a, HostOs os = host_os()) const {
        const HotkeyBinding& b = (*this)[a];
        const std::string p = chord_display(b.primary, os), q = chord_display(b.alternative, os);
        return p.empty() ? q : q.empty() ? p : p + " / " + q;
    }
    // The action this key press is bound to, else Count.
    HotkeyAction match(std::string_view key, uint8_t mods) const {
        for (int i = 0; i < kHotkeyCount; ++i)
            if (chord_matches(bindings[size_t(i)].primary, key, mods) ||
                chord_matches(bindings[size_t(i)].alternative, key, mods))
                return HotkeyAction(i);
        return HotkeyAction::Count;
    }
    bool is(HotkeyAction a, std::string_view key, uint8_t mods) const {
        const HotkeyBinding& b = (*this)[a];
        return chord_matches(b.primary, key, mods) || chord_matches(b.alternative, key, mods);
    }
};

} // namespace frontend
