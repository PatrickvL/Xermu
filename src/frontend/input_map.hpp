#pragma once
// ---------------------------------------------------------------------------
// input_map.hpp — host input (keyboard, mouse, gamepads) to the emulated
// Xbox controller (device::usb::XboxPadInput).
//
// No SDL here: the frontend fills HostKbm / HostPad from its events (keys
// by SDL scancode name, mouse buttons by SDL button number, gamepad buttons
// and axes in SDL_GamepadButton / SDL_GamepadAxis order), and PadMapper
// turns them into the pad state through a binding table.  Each Xbox control
// has kSlots host sources (primary, alternate, gamepad by convention, but
// any slot takes any source); the strongest one wins.
//
// The Xbox controller is analog: keys and buttons give full deflection
// (255 on the analog buttons, ±32767 on the sticks), optionally smoothed;
// gamepad axes pass through; mouse motion deflects by its speed.
// ---------------------------------------------------------------------------

#include "devices/usb/xid_gamepad.hpp"

#include <array>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>

namespace frontend {

// Controls of the Xbox controller that can be bound.
enum class PadTarget : int {
    A, B, X, Y, Black, White, LeftTrigger, RightTrigger,
    DpadUp, DpadDown, DpadLeft, DpadRight, Start, Back, LeftThumb, RightThumb,
    LeftStickUp, LeftStickDown, LeftStickLeft, LeftStickRight,
    RightStickUp, RightStickDown, RightStickLeft, RightStickRight,
    Count
};
inline constexpr int kTargetCount = int(PadTarget::Count);

const char* target_id(PadTarget t);      // settings key, e.g. "LeftStickUp"
const char* target_label(PadTarget t);   // UI text, e.g. "Left stick up"
bool target_from_id(std::string_view id, PadTarget& out);

// Gamepad buttons and axes, in SDL3's SDL_GamepadButton / SDL_GamepadAxis
// order (the frontend copies SDL's values by index).
inline constexpr int kPadButtons = 15;
inline constexpr int kPadAxes = 6;
enum PadAxis { AXIS_LEFTX, AXIS_LEFTY, AXIS_RIGHTX, AXIS_RIGHTY, AXIS_LTRIGGER, AXIS_RTRIGGER };

enum class SourceKind : uint8_t { None, Key, MouseButton, MouseAxis, MouseWheel, PadButton, PadAxis };

// One host input.  Text form (settings file): "Key:<scancode name>",
// "Mouse:Left|Middle|Right|X1|X2", "Mouse:X+|X-|Y+|Y-", "Mouse:Wheel+|Wheel-",
// "Pad:<button>", "Pad:<stick axis>+|-", "Pad:lefttrigger|righttrigger".
struct InputSource {
    SourceKind  kind = SourceKind::None;
    std::string key;     // Key: SDL scancode name ("W", "Space", "Left Shift")
    int         index = 0;   // mouse button 1-5, mouse axis 0/1, pad button / axis
    int         dir = 0;     // +1 / -1 for axes and the wheel, 0 for triggers

    bool empty() const { return kind == SourceKind::None; }
    bool is_pad() const { return kind == SourceKind::PadButton || kind == SourceKind::PadAxis; }
    bool operator==(const InputSource& o) const {
        return kind == o.kind && key == o.key && index == o.index && dir == o.dir;
    }
    static InputSource make_key(std::string name) { InputSource s; s.kind = SourceKind::Key; s.key = std::move(name); return s; }
    static InputSource mouse_button(int b) { InputSource s; s.kind = SourceKind::MouseButton; s.index = b; return s; }
    static InputSource mouse_axis(int axis, int dir) { InputSource s; s.kind = SourceKind::MouseAxis; s.index = axis; s.dir = dir; return s; }
    static InputSource mouse_wheel(int dir) { InputSource s; s.kind = SourceKind::MouseWheel; s.dir = dir; return s; }
    static InputSource pad_button(int b) { InputSource s; s.kind = SourceKind::PadButton; s.index = b; return s; }
    static InputSource pad_axis(int a, int dir) { InputSource s; s.kind = SourceKind::PadAxis; s.index = a; s.dir = dir; return s; }
};

std::string format_source(const InputSource& s);           // "" for none
bool parse_source(std::string_view text, InputSource& out); // "" parses as none
std::string source_label(const InputSource& s);             // short UI text

inline constexpr int kSlots = 3;   // primary, alternate, gamepad

struct Bindings {
    std::array<std::array<InputSource, kSlots>, kTargetCount> map;

    std::array<InputSource, kSlots>& operator[](PadTarget t) { return map[size_t(t)]; }
    const std::array<InputSource, kSlots>& operator[](PadTarget t) const { return map[size_t(t)]; }
    static Bindings defaults();
};

// Keyboard and mouse state for one frame.
struct HostKbm {
    std::set<std::string> keys;      // scancode names held down
    uint32_t mouse_buttons = 0;      // bit (b - 1) for SDL button b
    float    mouse_dx = 0, mouse_dy = 0;   // relative motion since the last update
    float    wheel = 0;                    // wheel since the last update (+ = up)

    void key(const std::string& name, bool down) { if (down) keys.insert(name); else keys.erase(name); }
    void button(int b, bool down) {
        if (b < 1 || b > 32) return;
        if (down) mouse_buttons |= 1u << (b - 1); else mouse_buttons &= ~(1u << (b - 1));
    }
    void clear() { keys.clear(); mouse_buttons = 0; mouse_dx = mouse_dy = wheel = 0; }
    void end_frame() { mouse_dx = mouse_dy = wheel = 0; }   // motion is per update
};

// One host gamepad: sticks -1..1 (SDL convention, +Y down), triggers 0..1.
struct HostPad {
    bool     present = false;
    uint32_t buttons = 0;            // bit i = button i
    float    axes[kPadAxes] = {};
};

struct InputTuning {
    float mouse_sensitivity = 1.0f;  // 1: kMouseFullSpeed px/s = full deflection
    bool  mouse_invert_y = false;
    float stick_smoothing = 0.0f;    // seconds for keys/mouse to sweep full scale (0: off)
    float pad_deadzone = 0.0f;       // gamepad sticks (titles have their own)
};
inline constexpr float kMouseFullSpeed = 1000.0f;   // px/s at sensitivity 1

// Value of one source, 0..1.  kbm / pad may be null (not routed here).
float source_value(const InputSource& s, const InputTuning& tune, const HostKbm* kbm,
                   const HostPad* pad, float dt);

// Host input → XboxPadInput for one controller port; keeps the smoothing
// state.  Writes buttons, analog and thumb only.
class PadMapper {
public:
    void reset() { smoothed_ = {}; }
    void update(const Bindings& b, const InputTuning& tune, const HostKbm* kbm, const HostPad* pad,
                float dt, device::usb::XboxPadInput& out);
private:
    std::array<float, 4> smoothed_ = {};   // keyboard/mouse part of LX, LY, RX, RY
};

// Which host devices drive controller port `port` (0-3), from its setting:
//   "auto"      port 1: keyboard/mouse and gamepad 1; port N: gamepad N
//   "keyboard"  keyboard and mouse
//   "gamepadN"  gamepad N (1-4)
//   "none"      unplugged
// `pads_present` is the number of host gamepads (in connection order).
struct PortRoute {
    bool connected = false;
    bool kbm = false;
    int  pad = -1;          // host gamepad index, or -1
};
PortRoute route_port(std::string_view setting, int port, int pads_present);
inline constexpr const char* kPortSettings[] = {"auto", "keyboard", "gamepad1", "gamepad2", "gamepad3", "gamepad4", "none"};

// The controller menu's button combination: Back + Start held together on
// one gamepad for kMenuHoldMs.  While the hold builds up the buttons still
// reach the guest (a title's own Back + Start combinations keep working);
// releasing early does nothing.
inline constexpr int kPadButtonBack = 4, kPadButtonStart = 6;   // SDL_GAMEPAD_BUTTON_BACK / _START
inline constexpr uint64_t kMenuHoldMs = 1000;
inline constexpr bool menu_combo_held(uint32_t buttons) {
    constexpr uint32_t both = (1u << kPadButtonBack) | (1u << kPadButtonStart);
    return (buttons & both) == both;
}

// A gamepad mapping (SDL's gamecontrollerdb line) guessed for a joystick no
// database knows, from what it has: the common HID pad order (X A B Y, the
// shoulders, the triggers, Back, Start, the stick clicks), sticks on axes 0-3,
// the d-pad on the hat, or on axes 0/1 of a pad too small for sticks. Empty
// when it has too little to be a pad.
std::string fallback_pad_mapping(std::string_view guid, std::string_view name, int axes, int buttons, int hats);

// A hold that fires once after `hold_ms`, then not again until released.
struct HoldTrigger {
    uint64_t hold_ms = kMenuHoldMs;
    uint64_t since_ms = 0;
    bool     holding = false;
    bool     fired = false;
    // Call every frame with whether the combination is held now; true on
    // the frame the hold completes.
    bool update(bool held, uint64_t now_ms) {
        if (!held) { holding = fired = false; return false; }
        if (!holding) { holding = true; since_ms = now_ms; }
        if (fired || now_ms - since_ms < hold_ms) return false;
        fired = true;
        return true;
    }
};

} // namespace frontend
