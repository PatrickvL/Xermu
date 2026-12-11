#pragma once
// ---------------------------------------------------------------------------
// host_env.hpp — what the frontend learns from the environment it was
// started in: a Steam Deck, Steam's Gaming Mode (gamescope, Big Picture),
// and the UI scale and window mode that suit it.
// ---------------------------------------------------------------------------

#include <functional>

namespace frontend {

struct HostEnv {
    bool steam_deck = false;    // SteamDeck=1 (Steam sets it on the Deck)
    bool gaming_mode = false;   // Steam's Gaming Mode / Big Picture: SteamGamepadUI=1 or a gamescope session
};

// `getenv` returns nullptr for an unset variable (SDL_getenv or std::getenv).
HostEnv detect_host_env(const std::function<const char*(const char*)>& getenv);

// Text size ([ui] text_size): a factor on the whole UI over the UI scale.
// Small is the old density (ImGui's 13-pixel font at 1280x720); Normal,
// the default, about 18 pixels at 720p, as a TV / handheld UI.
enum TextSize { kTextSmall, kTextNormal, kTextLarge, kTextHuge, kTextSizes };
float       text_size_factor(int text_size);      // 1, 1.4, 1.75, 2.25
const char* text_size_name(int text_size);        // small, normal, large, huge
int         text_size_from_name(const char* name);   // -1 if unknown

// What the UI scale depends on.  Sizes in window units (as the display
// scale's), 0 = unknown.
struct UiScaleInput {
    int   setting_percent = 0;       // [ui] ui_scale, 0 = auto
    int   text_size = kTextNormal;
    float display_scale = 1.0f;      // the display's content scale (DPI)
    int   screen_w = 0, screen_h = 0;   // the window's display
    int   window_w = 0, window_h = 0;
};

// The UI scale (1 = ImGui's 13-pixel font), times the text size.
//  - A set percentage: that, times the text size.
//  - Auto: the UI's 1280x720 layout fitted to the screen (1.5 on 1080p, 3
//    on 4K), at least the display scale, times the text size; at least 1.5
//    on a Deck or in Gaming Mode (a 7" panel, or a TV across the room).
//    The same in a window as in fullscreen, so resizing does not change
//    it, unless the window gets too small for the UI's smallest layout
//    (853x480 at 1, the Deck's at 1.5): then it fits the window, down to
//    the display scale / the Deck's 1.5.
// Clamped to 1..4, rounded down to steps of 1/8.
float ui_scale_for(const UiScaleInput& in, const HostEnv& env);

// The window's size at start: two thirds of a w x h screen, 16:9, at
// least 1280x720 where that fits in 90 % of the screen.  0x0 (unknown):
// 1280x720.
void initial_window_size(int screen_w, int screen_h, int& w, int& h);

// Start in fullscreen: --fullscreen / --windowed (cli: +1 / -1, 0 = not
// given), otherwise on a Deck or in Gaming Mode.
bool start_fullscreen(int cli, const HostEnv& env);

} // namespace frontend
