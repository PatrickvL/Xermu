#pragma once
// ---------------------------------------------------------------------------
// sbc_map.hpp — host input to the Steel Battalion controller
// (device::usb::SbcInput, steel_battalion.hpp).
//
// The controls by name (xermu_capture --sbc, and the key bindings), and
// the mapping: what the port's Xbox controller bindings produce
// (input_map.hpp) drives the sticks, pedals and the main buttons
// (sbc_from_pad), and host keys drive the panel's other buttons
// (SbcKeys, default keys below; the strongest source wins).
// ---------------------------------------------------------------------------

#include "devices/usb/steel_battalion.hpp"
#include "frontend/input_map.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>
#include <cstdint>
#include <string_view>

namespace frontend {

// A control: a button bit (SBC_*) or an axis.
enum class SbcAxis : int8_t { Button, AimX, AimY, Rotation, SightX, SightY, PedalL, PedalM, PedalR, Tuner, Gear };
struct SbcControl {
    const char* name;
    int8_t      button;   // SBC_* bit, or -1
    SbcAxis     axis;
};
inline constexpr SbcControl kSbcControls[] = {
    {"mainweapon", device::usb::SBC_MAIN_WEAPON, SbcAxis::Button}, {"fire", device::usb::SBC_FIRE, SbcAxis::Button},
    {"lockon", device::usb::SBC_LOCK_ON, SbcAxis::Button}, {"eject", device::usb::SBC_EJECT, SbcAxis::Button},
    {"hatch", device::usb::SBC_COCKPIT_HATCH, SbcAxis::Button}, {"ignition", device::usb::SBC_IGNITION, SbcAxis::Button},
    {"start", device::usb::SBC_START, SbcAxis::Button}, {"openclose", device::usb::SBC_MULTIMON_OPEN_CLOSE, SbcAxis::Button},
    {"mapzoom", device::usb::SBC_MULTIMON_MAP_ZOOM, SbcAxis::Button}, {"modeselect", device::usb::SBC_MULTIMON_MODE_SELECT, SbcAxis::Button},
    {"submonitor", device::usb::SBC_MULTIMON_SUB_MONITOR, SbcAxis::Button}, {"zoomin", device::usb::SBC_MAIN_ZOOM_IN, SbcAxis::Button},
    {"zoomout", device::usb::SBC_MAIN_ZOOM_OUT, SbcAxis::Button}, {"fss", device::usb::SBC_FSS, SbcAxis::Button},
    {"manipulator", device::usb::SBC_MANIPULATOR, SbcAxis::Button}, {"linecolor", device::usb::SBC_LINE_COLOR, SbcAxis::Button},
    {"washing", device::usb::SBC_WASHING, SbcAxis::Button}, {"extinguisher", device::usb::SBC_EXTINGUISHER, SbcAxis::Button},
    {"chaff", device::usb::SBC_CHAFF, SbcAxis::Button}, {"tankdetach", device::usb::SBC_TANK_DETACH, SbcAxis::Button},
    {"override", device::usb::SBC_OVERRIDE, SbcAxis::Button}, {"nightscope", device::usb::SBC_NIGHT_SCOPE, SbcAxis::Button},
    {"f1", device::usb::SBC_F1, SbcAxis::Button}, {"f2", device::usb::SBC_F2, SbcAxis::Button},
    {"f3", device::usb::SBC_F3, SbcAxis::Button}, {"weaponmain", device::usb::SBC_WEAPON_MAIN, SbcAxis::Button},
    {"weaponsub", device::usb::SBC_WEAPON_SUB, SbcAxis::Button}, {"magazine", device::usb::SBC_WEAPON_MAGAZINE, SbcAxis::Button},
    {"comm1", device::usb::SBC_COMM1, SbcAxis::Button}, {"comm2", device::usb::SBC_COMM2, SbcAxis::Button},
    {"comm3", device::usb::SBC_COMM3, SbcAxis::Button}, {"comm4", device::usb::SBC_COMM4, SbcAxis::Button},
    {"comm5", device::usb::SBC_COMM5, SbcAxis::Button}, {"sightchange", device::usb::SBC_SIGHT_CHANGE, SbcAxis::Button},
    {"filter", device::usb::SBC_TOGGLE_FILTER, SbcAxis::Button}, {"oxygen", device::usb::SBC_TOGGLE_OXYGEN, SbcAxis::Button},
    {"fuelflow", device::usb::SBC_TOGGLE_FUEL_FLOW, SbcAxis::Button},
    {"buffermaterial", device::usb::SBC_TOGGLE_BUFFER_MATERIAL, SbcAxis::Button},
    {"vtlocation", device::usb::SBC_TOGGLE_VT_LOCATION, SbcAxis::Button},
    {"aimx", -1, SbcAxis::AimX}, {"aimy", -1, SbcAxis::AimY}, {"rotation", -1, SbcAxis::Rotation},
    {"sightx", -1, SbcAxis::SightX}, {"sighty", -1, SbcAxis::SightY}, {"pedall", -1, SbcAxis::PedalL},
    {"pedalm", -1, SbcAxis::PedalM}, {"pedalr", -1, SbcAxis::PedalR}, {"tuner", -1, SbcAxis::Tuner},
    {"gear", -1, SbcAxis::Gear},
};
inline constexpr int kSbcControlCount = int(sizeof kSbcControls / sizeof kSbcControls[0]);

inline int sbc_control_index(std::string_view name) {
    for (int i = 0; i < kSbcControlCount; ++i)
        if (name == kSbcControls[i].name) return i;
    return -1;
}

// Control `c` reads `v` (buttons: 0 / 1; axes: their own range, clamped).
inline void sbc_control_set(const SbcControl& c, int32_t v, device::usb::SbcInput& s) {
    const auto s16 = [v] { return int16_t(std::clamp(v, -32767, 32767)); };
    const auto u16 = [v] { return uint16_t(std::clamp(v, 0, 65535)); };
    if (c.button >= 0) {
        const uint64_t bit = uint64_t(1) << c.button;
        s.buttons = v ? s.buttons | bit : s.buttons & ~bit;
        return;
    }
    switch (c.axis) {
    case SbcAxis::AimX: s.aim_x = u16(); break;
    case SbcAxis::AimY: s.aim_y = u16(); break;
    case SbcAxis::Rotation: s.rotation = s16(); break;
    case SbcAxis::SightX: s.sight_x = s16(); break;
    case SbcAxis::SightY: s.sight_y = s16(); break;
    case SbcAxis::PedalL: s.pedal[0] = u16(); break;
    case SbcAxis::PedalM: s.pedal[1] = u16(); break;
    case SbcAxis::PedalR: s.pedal[2] = u16(); break;
    case SbcAxis::Tuner: s.tuner = uint8_t(std::clamp(v, 0, 15)); break;
    case SbcAxis::Gear: s.gear = int8_t(std::clamp(v, -2, 5)); break;
    case SbcAxis::Button: break;
    }
}

// Timed control values (xermu_capture --sbc): "T:C=V", from guest
// millisecond T on, control C reads V.
struct SbcScript {
    struct Set { uint64_t at_us; int8_t control; int32_t value; };
    std::vector<Set> sets;   // in time order
    size_t next = 0;

    bool add(const std::string& v) {
        const size_t c = v.find(':'), eq = v.find('=');
        if (c == std::string::npos || eq == std::string::npos || eq < c) return false;
        const int control = sbc_control_index(std::string_view(v).substr(c + 1, eq - c - 1));
        char* end = nullptr;
        const uint64_t ms = strtoull(v.c_str(), &end, 10);
        if (control < 0 || end != v.c_str() + c) return false;
        const Set s{ms * 1000, int8_t(control), int32_t(strtol(v.c_str() + eq + 1, nullptr, 0))};
        sets.insert(std::upper_bound(sets.begin(), sets.end(), s,
                                     [](const Set& a, const Set& b) { return a.at_us < b.at_us; }), s);
        return true;
    }
    void apply(uint64_t now_us, device::usb::SbcInput& out) {
        for (; next < sets.size() && sets[next].at_us <= now_us; ++next)
            sbc_control_set(kSbcControls[sets[next].control], sets[next].value, out);
    }
};

// The sticks, pedals and main buttons from the port's Xbox controller
// state: left stick aims, right stick changes the sight, the d-pad turns
// the rotation lever (left / right) and shifts gears (up / down, once per
// press), left and right triggers are the left and right pedals, A main
// weapon, B fire, X lock-on, Y sight change, Black weapon sub, White
// magazine change, Start start, Back ignition.  `prev` is the last call's
// pad (for the gear shifts).
inline void sbc_from_pad(const device::usb::XboxPadInput& p, const device::usb::XboxPadInput& prev,
                         device::usb::SbcInput& s) {
    using namespace device::usb;
    s.aim_x = uint16_t(p.thumb[0] + 32768);
    s.aim_y = uint16_t(32767 - p.thumb[1]);                 // stick up (+) = aim top (0)
    s.sight_x = int16_t(std::max<int>(p.thumb[2], -32767));
    s.sight_y = int16_t(std::max<int>(-p.thumb[3], -32767)); // stick up = top (-)
    const bool left = p.buttons & XPAD_DPAD_LEFT, right = p.buttons & XPAD_DPAD_RIGHT;
    s.rotation = int16_t(left == right ? 0 : left ? -32767 : 32767);
    const auto pressed = [&](uint16_t b) { return (p.buttons & b) && !(prev.buttons & b); };
    if (pressed(XPAD_DPAD_UP)) s.gear = int8_t(s.gear == -2 ? -1 : s.gear == -1 ? 1 : std::min(s.gear + 1, 5));
    if (pressed(XPAD_DPAD_DOWN)) s.gear = int8_t(s.gear == 1 ? -1 : s.gear == -1 ? -2 : std::max(s.gear - 1, -2));
    s.pedal[0] = uint16_t(p.analog[6] * 257);
    s.pedal[2] = uint16_t(p.analog[7] * 257);
    const auto set = [&s](int bit, bool on) {
        const uint64_t m = uint64_t(1) << bit;
        s.buttons = on ? s.buttons | m : s.buttons & ~m;
    };
    set(SBC_MAIN_WEAPON, p.analog[0] > 0x40);   // A
    set(SBC_FIRE, p.analog[1] > 0x40);          // B
    set(SBC_LOCK_ON, p.analog[2] > 0x40);       // X
    set(SBC_SIGHT_CHANGE, p.analog[3] > 0x40);  // Y
    set(SBC_WEAPON_SUB, p.analog[4] > 0x40);    // Black
    set(SBC_WEAPON_MAGAZINE, p.analog[5] > 0x40);   // White
    set(SBC_START, p.buttons & XPAD_START);
    set(SBC_IGNITION, p.buttons & XPAD_BACK);
}

// Host keys for the panel's buttons (pressed while held, on top of
// sbc_from_pad).  The defaults avoid the Xbox controller's default keys
// and the frontend's shortcuts: F1-F3 on keypad 7-9, comm 1-5 on 5-9,
// End eject, H hatch, O open/close, M map zoom, N mode select, U sub
// monitor, Page Up / Page Down main zoom, keypad 1-6 chaff, extinguisher,
// washing, tank detach, override, night scope, T FSS, Y manipulator,
// P line colour, keypad 0 . / * - the five toggles.
struct SbcKeys {
    InputSource key[device::usb::SBC_BUTTON_COUNT];
    bool operator==(const SbcKeys&) const = default;
    static SbcKeys defaults() {
        using namespace device::usb;
        SbcKeys k;
        const struct { int bit; const char* name; } d[] = {
            {SBC_F1, "Keypad 7"}, {SBC_F2, "Keypad 8"}, {SBC_F3, "Keypad 9"}, {SBC_COMM1, "5"}, {SBC_COMM2, "6"},
            {SBC_COMM3, "7"}, {SBC_COMM4, "8"}, {SBC_COMM5, "9"}, {SBC_EJECT, "End"}, {SBC_COCKPIT_HATCH, "H"},
            {SBC_MULTIMON_OPEN_CLOSE, "O"}, {SBC_MULTIMON_MAP_ZOOM, "M"}, {SBC_MULTIMON_MODE_SELECT, "N"},
            {SBC_MULTIMON_SUB_MONITOR, "U"}, {SBC_MAIN_ZOOM_IN, "PageUp"}, {SBC_MAIN_ZOOM_OUT, "PageDown"},
            {SBC_CHAFF, "Keypad 1"}, {SBC_EXTINGUISHER, "Keypad 2"}, {SBC_WASHING, "Keypad 3"},
            {SBC_TANK_DETACH, "Keypad 4"}, {SBC_OVERRIDE, "Keypad 5"}, {SBC_NIGHT_SCOPE, "Keypad 6"},
            {SBC_FSS, "T"}, {SBC_MANIPULATOR, "Y"}, {SBC_LINE_COLOR, "P"}, {SBC_TOGGLE_FILTER, "Keypad 0"},
            {SBC_TOGGLE_OXYGEN, "Keypad ."}, {SBC_TOGGLE_FUEL_FLOW, "Keypad /"},
            {SBC_TOGGLE_BUFFER_MATERIAL, "Keypad *"}, {SBC_TOGGLE_VT_LOCATION, "Keypad -"},
        };
        for (const auto& e : d) k.key[e.bit] = InputSource::make_key(e.name);
        return k;
    }
};

// A button's name in the settings (its kSbcControls entry's), nullptr if none.
inline const char* sbc_button_id(int bit) {
    for (const SbcControl& c : kSbcControls)
        if (c.button == bit) return c.name;
    return nullptr;
}
// The button of a settings name, -1 if it names none (an axis, a typo).
inline int sbc_button_of(std::string_view id) {
    const int i = sbc_control_index(id);
    return i < 0 ? -1 : kSbcControls[i].button;
}
// A button's name in the settings window, as the controller's panel says it.
inline const char* sbc_button_label(int bit) {
    using namespace device::usb;
    switch (bit) {
    case SBC_MAIN_WEAPON: return "Main weapon (stick; A)";
    case SBC_FIRE: return "Fire (stick; B)";
    case SBC_LOCK_ON: return "Lock-on (stick; X)";
    case SBC_EJECT: return "Eject";
    case SBC_COCKPIT_HATCH: return "Cockpit hatch";
    case SBC_IGNITION: return "Ignition (Back)";
    case SBC_START: return "Start (Start)";
    case SBC_MULTIMON_OPEN_CLOSE: return "Multi-monitor: open / close";
    case SBC_MULTIMON_MAP_ZOOM: return "Multi-monitor: map zoom in / out";
    case SBC_MULTIMON_MODE_SELECT: return "Multi-monitor: mode select";
    case SBC_MULTIMON_SUB_MONITOR: return "Multi-monitor: sub monitor";
    case SBC_MAIN_ZOOM_IN: return "Main monitor: zoom in";
    case SBC_MAIN_ZOOM_OUT: return "Main monitor: zoom out";
    case SBC_FSS: return "FSS";
    case SBC_MANIPULATOR: return "Manipulator";
    case SBC_LINE_COLOR: return "Line colour change";
    case SBC_WASHING: return "Washing";
    case SBC_EXTINGUISHER: return "Extinguisher";
    case SBC_CHAFF: return "Chaff";
    case SBC_TANK_DETACH: return "Tank detach";
    case SBC_OVERRIDE: return "Override";
    case SBC_NIGHT_SCOPE: return "Night scope";
    case SBC_F1: return "F1";
    case SBC_F2: return "F2";
    case SBC_F3: return "F3";
    case SBC_WEAPON_MAIN: return "Weapon control: main";
    case SBC_WEAPON_SUB: return "Weapon control: sub (Black)";
    case SBC_WEAPON_MAGAZINE: return "Weapon control: magazine change (White)";
    case SBC_COMM1: return "Comm 1";
    case SBC_COMM2: return "Comm 2";
    case SBC_COMM3: return "Comm 3";
    case SBC_COMM4: return "Comm 4";
    case SBC_COMM5: return "Comm 5";
    case SBC_SIGHT_CHANGE: return "Sight change (stick; Y)";
    case SBC_TOGGLE_FILTER: return "Toggle: filter control";
    case SBC_TOGGLE_OXYGEN: return "Toggle: oxygen supply";
    case SBC_TOGGLE_FUEL_FLOW: return "Toggle: fuel flow rate";
    case SBC_TOGGLE_BUFFER_MATERIAL: return "Toggle: buffer material";
    case SBC_TOGGLE_VT_LOCATION: return "Toggle: VT location measurement";
    default: return "?";
    }
}

// One update of the controller from the port's pad state and the keys.
class SbcMapper {
public:
    void update(const device::usb::XboxPadInput& pad, const SbcKeys& keys, const InputTuning& tune,
                const HostKbm* kbm, device::usb::SbcInput& out) {
        sbc_from_pad(pad, prev_, out);
        prev_ = pad;
        for (int b = 0; b < device::usb::SBC_BUTTON_COUNT; ++b)
            if (!keys.key[b].empty() && source_value(keys.key[b], tune, kbm, nullptr, 0) > 0.5f)
                out.buttons |= uint64_t(1) << b;
    }
private:
    device::usb::XboxPadInput prev_;
};

} // namespace frontend
