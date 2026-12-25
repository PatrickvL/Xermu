// input_map.cpp — host input to the Xbox controller (see input_map.hpp).
#include "frontend/input_map.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace frontend {

namespace {

struct TargetInfo { const char* id; const char* label; };
constexpr TargetInfo kTargets[kTargetCount] = {
    {"A", "A"}, {"B", "B"}, {"X", "X"}, {"Y", "Y"},
    {"Black", "Black"}, {"White", "White"},
    {"LeftTrigger", "Left trigger"}, {"RightTrigger", "Right trigger"},
    {"DpadUp", "D-pad up"}, {"DpadDown", "D-pad down"},
    {"DpadLeft", "D-pad left"}, {"DpadRight", "D-pad right"},
    {"Start", "Start"}, {"Back", "Back"},
    {"LeftThumb", "Left stick click"}, {"RightThumb", "Right stick click"},
    {"LeftStickUp", "Left stick up"}, {"LeftStickDown", "Left stick down"},
    {"LeftStickLeft", "Left stick left"}, {"LeftStickRight", "Left stick right"},
    {"RightStickUp", "Right stick up"}, {"RightStickDown", "Right stick down"},
    {"RightStickLeft", "Right stick left"}, {"RightStickRight", "Right stick right"},
};

// SDL_GamepadButton order (SDL3).
constexpr const char* kPadButtonNames[kPadButtons] = {
    "a", "b", "x", "y", "back", "guide", "start", "leftstick", "rightstick",
    "leftshoulder", "rightshoulder", "dpup", "dpdown", "dpleft", "dpright",
};
constexpr const char* kPadButtonLabels[kPadButtons] = {
    "A", "B", "X", "Y", "Back", "Guide", "Start", "LS", "RS",
    "LB", "RB", "D-up", "D-down", "D-left", "D-right",
};
// SDL_GamepadAxis order.
constexpr const char* kPadAxisNames[kPadAxes] = {
    "leftx", "lefty", "rightx", "righty", "lefttrigger", "righttrigger",
};
constexpr const char* kPadAxisLabels[kPadAxes] = {
    "LX", "LY", "RX", "RY", "LT", "RT",
};
// SDL mouse buttons 1-5.
constexpr const char* kMouseButtonNames[5] = {"Left", "Middle", "Right", "X1", "X2"};

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = char(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = char(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

int16_t to_thumb(float v) {
    v = std::clamp(v, -1.0f, 1.0f);
    return int16_t(std::lround(v >= 0.0f ? v * 32767.0f : v * 32768.0f));
}

float deadzone(float v, float dz) {
    if (dz <= 0.0f) return v;
    float a = std::fabs(v);
    if (a <= dz) return 0.0f;
    if (dz >= 1.0f) return 0.0f;
    return std::copysign((a - dz) / (1.0f - dz), v);
}

} // namespace

const char* target_id(PadTarget t) {
    int i = int(t);
    return i >= 0 && i < kTargetCount ? kTargets[i].id : "";
}

const char* target_label(PadTarget t) {
    int i = int(t);
    return i >= 0 && i < kTargetCount ? kTargets[i].label : "";
}

bool target_from_id(std::string_view id, PadTarget& out) {
    for (int i = 0; i < kTargetCount; ++i)
        if (iequals(id, kTargets[i].id)) { out = PadTarget(i); return true; }
    return false;
}

std::string format_source(const InputSource& s) {
    auto sign = [](int dir) { return dir < 0 ? "-" : "+"; };
    switch (s.kind) {
    case SourceKind::None: return {};
    case SourceKind::Key: return "Key:" + s.key;
    case SourceKind::MouseButton:
        return s.index >= 1 && s.index <= 5 ? std::string("Mouse:") + kMouseButtonNames[s.index - 1]
                                            : "Mouse:" + std::to_string(s.index);
    case SourceKind::MouseAxis: return std::string("Mouse:") + (s.index ? "Y" : "X") + sign(s.dir);
    case SourceKind::MouseWheel: return std::string("Mouse:Wheel") + sign(s.dir);
    case SourceKind::PadButton:
        return s.index >= 0 && s.index < kPadButtons ? std::string("Pad:") + kPadButtonNames[s.index] : std::string();
    case SourceKind::PadAxis:
        if (s.index < 0 || s.index >= kPadAxes) return {};
        return std::string("Pad:") + kPadAxisNames[s.index] + (s.dir ? sign(s.dir) : "");
    }
    return {};
}

bool parse_source(std::string_view text, InputSource& out) {
    text = trim(text);
    out = InputSource{};
    if (text.empty()) return true;
    size_t colon = text.find(':');
    if (colon == std::string_view::npos) return false;
    std::string_view kind = trim(text.substr(0, colon)), name = trim(text.substr(colon + 1));
    if (name.empty()) return false;
    if (iequals(kind, "Key")) {
        out = InputSource::make_key(std::string(name));
        return true;
    }
    auto split_dir = [](std::string_view& n) -> int {
        if (!n.empty() && (n.back() == '+' || n.back() == '-')) {
            int d = n.back() == '+' ? 1 : -1;
            n.remove_suffix(1);
            return d;
        }
        return 0;
    };
    if (iequals(kind, "Mouse")) {
        for (int b = 0; b < 5; ++b)
            if (iequals(name, kMouseButtonNames[b])) { out = InputSource::mouse_button(b + 1); return true; }
        int dir = split_dir(name);
        if (dir == 0) return false;
        if (iequals(name, "X")) { out = InputSource::mouse_axis(0, dir); return true; }
        if (iequals(name, "Y")) { out = InputSource::mouse_axis(1, dir); return true; }
        if (iequals(name, "Wheel")) { out = InputSource::mouse_wheel(dir); return true; }
        return false;
    }
    if (iequals(kind, "Pad")) {
        for (int b = 0; b < kPadButtons; ++b)
            if (iequals(name, kPadButtonNames[b])) { out = InputSource::pad_button(b); return true; }
        int dir = split_dir(name);
        for (int a = 0; a < kPadAxes; ++a)
            if (iequals(name, kPadAxisNames[a])) {
                const bool trigger = a == AXIS_LTRIGGER || a == AXIS_RTRIGGER;
                if (!trigger && dir == 0) return false;
                out = InputSource::pad_axis(a, trigger ? 0 : dir);
                return true;
            }
        return false;
    }
    return false;
}

std::string source_label(const InputSource& s) {
    auto sign = [](int dir) { return dir < 0 ? "-" : "+"; };
    switch (s.kind) {
    case SourceKind::None: return {};
    case SourceKind::Key: return s.key;
    case SourceKind::MouseButton:
        return s.index >= 1 && s.index <= 5 ? std::string("Mouse ") + kMouseButtonNames[s.index - 1]
                                            : "Mouse " + std::to_string(s.index);
    case SourceKind::MouseAxis: return std::string("Mouse ") + (s.index ? "Y" : "X") + sign(s.dir);
    case SourceKind::MouseWheel: return s.dir > 0 ? "Wheel up" : "Wheel down";
    case SourceKind::PadButton:
        return s.index >= 0 && s.index < kPadButtons ? std::string("Pad ") + kPadButtonLabels[s.index] : std::string();
    case SourceKind::PadAxis:
        if (s.index < 0 || s.index >= kPadAxes) return {};
        return std::string("Pad ") + kPadAxisLabels[s.index] + (s.dir ? sign(s.dir) : "");
    }
    return {};
}

Bindings Bindings::defaults() {
    using S = InputSource;
    using T = PadTarget;
    Bindings b;
    auto set = [&](T t, S primary, S alt, S pad) { b[t] = {std::move(primary), std::move(alt), std::move(pad)}; };
    const S none;
    set(T::A,            S::make_key("Space"),      none,                      S::pad_button(0));
    set(T::B,            S::make_key("C"),          S::make_key("Left Ctrl"),  S::pad_button(1));
    set(T::X,            S::make_key("R"),          none,                      S::pad_button(2));
    set(T::Y,            S::make_key("E"),          none,                      S::pad_button(3));
    set(T::Black,        S::make_key("Q"),          none,                      S::pad_button(10));  // RB
    set(T::White,        S::make_key("Z"),          none,                      S::pad_button(9));   // LB
    set(T::LeftTrigger,  S::mouse_button(3),        S::make_key("F"),          S::pad_axis(AXIS_LTRIGGER, 0));
    set(T::RightTrigger, S::mouse_button(1),        S::make_key("G"),          S::pad_axis(AXIS_RTRIGGER, 0));
    set(T::DpadUp,       S::make_key("1"),          S::mouse_wheel(+1),        S::pad_button(11));
    set(T::DpadDown,     S::make_key("2"),          S::mouse_wheel(-1),        S::pad_button(12));
    set(T::DpadLeft,     S::make_key("3"),          none,                      S::pad_button(13));
    set(T::DpadRight,    S::make_key("4"),          none,                      S::pad_button(14));
    set(T::Start,        S::make_key("Return"),     none,                      S::pad_button(6));
    set(T::Back,         S::make_key("Tab"),        S::make_key("Backspace"),  S::pad_button(4));
    set(T::LeftThumb,    S::make_key("Left Shift"), none,                      S::pad_button(7));
    set(T::RightThumb,   S::mouse_button(2),        S::make_key("V"),          S::pad_button(8));
    set(T::LeftStickUp,     S::make_key("W"), S::make_key("Up"),    S::pad_axis(AXIS_LEFTY, -1));
    set(T::LeftStickDown,   S::make_key("S"), S::make_key("Down"),  S::pad_axis(AXIS_LEFTY, +1));
    set(T::LeftStickLeft,   S::make_key("A"), S::make_key("Left"),  S::pad_axis(AXIS_LEFTX, -1));
    set(T::LeftStickRight,  S::make_key("D"), S::make_key("Right"), S::pad_axis(AXIS_LEFTX, +1));
    set(T::RightStickUp,    S::mouse_axis(1, -1), S::make_key("I"), S::pad_axis(AXIS_RIGHTY, -1));
    set(T::RightStickDown,  S::mouse_axis(1, +1), S::make_key("K"), S::pad_axis(AXIS_RIGHTY, +1));
    set(T::RightStickLeft,  S::mouse_axis(0, -1), S::make_key("J"), S::pad_axis(AXIS_RIGHTX, -1));
    set(T::RightStickRight, S::mouse_axis(0, +1), S::make_key("L"), S::pad_axis(AXIS_RIGHTX, +1));
    return b;
}

float source_value(const InputSource& s, const InputTuning& tune, const HostKbm* kbm,
                   const HostPad* pad, float dt) {
    switch (s.kind) {
    case SourceKind::None: return 0.0f;
    case SourceKind::Key:
        return kbm && kbm->keys.count(s.key) ? 1.0f : 0.0f;
    case SourceKind::MouseButton:
        return kbm && s.index >= 1 && s.index <= 32 && (kbm->mouse_buttons >> (s.index - 1) & 1) ? 1.0f : 0.0f;
    case SourceKind::MouseWheel:
        return kbm && kbm->wheel * float(s.dir) > 0.0f ? 1.0f : 0.0f;
    case SourceKind::MouseAxis: {
        if (!kbm) return 0.0f;
        float d = s.index ? kbm->mouse_dy : kbm->mouse_dx;
        if (s.index && tune.mouse_invert_y) d = -d;
        const float speed = d / std::max(dt, 1e-3f);   // px/s
        return clamp01(speed * float(s.dir) * tune.mouse_sensitivity / kMouseFullSpeed);
    }
    case SourceKind::PadButton:
        return pad && pad->present && s.index >= 0 && s.index < kPadButtons && (pad->buttons >> s.index & 1) ? 1.0f : 0.0f;
    case SourceKind::PadAxis: {
        if (!pad || !pad->present || s.index < 0 || s.index >= kPadAxes) return 0.0f;
        float v = pad->axes[s.index];
        if (s.dir == 0) return clamp01(v);   // trigger
        return clamp01(deadzone(v, tune.pad_deadzone) * float(s.dir));
    }
    }
    return 0.0f;
}

void PadMapper::update(const Bindings& b, const InputTuning& tune, const HostKbm* kbm, const HostPad* pad,
                       float dt, device::usb::XboxPadInput& out) {
    // Per target: strongest keyboard/mouse source and strongest pad source.
    float kv[kTargetCount], pv[kTargetCount];
    for (int t = 0; t < kTargetCount; ++t) {
        kv[t] = pv[t] = 0.0f;
        for (const InputSource& s : b.map[size_t(t)]) {
            const float v = source_value(s, tune, kbm, pad, dt);
            float& slot = s.is_pad() ? pv[t] : kv[t];
            slot = std::max(slot, v);
        }
    }
    auto value = [&](PadTarget t) { return std::max(kv[int(t)], pv[int(t)]); };

    // Digital buttons.
    struct Digital { PadTarget t; uint16_t bit; };
    static constexpr Digital kDigital[] = {
        {PadTarget::DpadUp, device::usb::XPAD_DPAD_UP}, {PadTarget::DpadDown, device::usb::XPAD_DPAD_DOWN},
        {PadTarget::DpadLeft, device::usb::XPAD_DPAD_LEFT}, {PadTarget::DpadRight, device::usb::XPAD_DPAD_RIGHT},
        {PadTarget::Start, device::usb::XPAD_START}, {PadTarget::Back, device::usb::XPAD_BACK},
        {PadTarget::LeftThumb, device::usb::XPAD_LEFT_THUMB}, {PadTarget::RightThumb, device::usb::XPAD_RIGHT_THUMB},
    };
    uint16_t buttons = 0;
    for (const Digital& d : kDigital)
        if (value(d.t) >= 0.5f) buttons = uint16_t(buttons | d.bit);
    out.buttons = buttons;

    // Analog buttons: A, B, X, Y, Black, White, left trigger, right trigger.
    for (int i = 0; i < 8; ++i)
        out.analog[i] = uint8_t(std::lround(clamp01(value(PadTarget(int(PadTarget::A) + i))) * 255.0f));

    // Sticks (Xbox: +Y up).  Keyboard/mouse part smoothed, pad part direct.
    static constexpr PadTarget kAxes[4][2] = {   // {negative, positive}
        {PadTarget::LeftStickLeft, PadTarget::LeftStickRight},
        {PadTarget::LeftStickDown, PadTarget::LeftStickUp},
        {PadTarget::RightStickLeft, PadTarget::RightStickRight},
        {PadTarget::RightStickDown, PadTarget::RightStickUp},
    };
    for (int a = 0; a < 4; ++a) {
        const int neg = int(kAxes[a][0]), pos = int(kAxes[a][1]);
        const float k = kv[pos] - kv[neg];
        const float p = pv[pos] - pv[neg];
        float& sm = smoothed_[size_t(a)];
        if (tune.stick_smoothing > 0.0f) {
            // Linear ramp: full scale in stick_smoothing seconds.
            const float step = dt / tune.stick_smoothing;
            sm = k > sm ? std::min(k, sm + step) : std::max(k, sm - step);
        } else
            sm = k;
        out.thumb[a] = to_thumb(sm + p);
    }
}

PortRoute route_port(std::string_view setting, int port, int pads_present) {
    PortRoute r;
    if (port < 0 || port >= device::usb::XBOX_PAD_PORTS) return r;
    if (iequals(setting, "none")) return r;
    if (iequals(setting, "keyboard")) {
        r.connected = r.kbm = true;
        return r;
    }
    if (setting.size() == 8 && iequals(setting.substr(0, 7), "gamepad") &&
        setting[7] >= '1' && setting[7] <= '4') {
        const int idx = setting[7] - '1';
        if (idx < pads_present) { r.connected = true; r.pad = idx; }
        return r;
    }
    // "auto" (and anything unknown).
    if (port == 0) r.connected = r.kbm = true;
    if (port < pads_present) { r.connected = true; r.pad = port; }
    return r;
}

std::string fallback_pad_mapping(std::string_view guid, std::string_view name, int axes, int buttons, int hats) {
    if (buttons < 4 || (axes < 2 && hats < 1)) return {};
    std::string m(guid);
    m += ',';
    for (char c : name) m += c == ',' ? ' ' : c;   // (a comma ends the field)
    if (name.empty()) m += "Gamepad";
    static constexpr const char* kButtons[] = {"x", "a", "b", "y", "leftshoulder", "rightshoulder", "lefttrigger",
                                               "righttrigger", "back", "start", "leftstick", "rightstick", "guide"};
    for (int b = 0; b < buttons && b < int(std::size(kButtons)); ++b)
        m += std::string(",") + kButtons[b] + ":b" + std::to_string(b);
    const bool sticks = hats > 0 || axes >= 4;
    if (hats > 0) m += ",dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8";
    else if (!sticks) m += ",dpup:-a1,dpdown:+a1,dpleft:-a0,dpright:+a0";
    if (sticks && axes >= 2) m += ",leftx:a0,lefty:a1";
    if (sticks && axes >= 4) m += ",rightx:a2,righty:a3";
    return m + ',';
}

} // namespace frontend
