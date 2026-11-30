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

// The UI scale (1 = ImGui's 13-pixel font) for `setting_percent` (the
// [ui] ui_scale setting, 0 = auto): auto follows the display's content
// scale, at least 1.5 on a Deck or in Gaming Mode (a 7" 1280x800 panel, or
// a TV across the room).  Clamped to 1..3, in steps of 0.25.
float ui_scale_for(int setting_percent, float display_scale, const HostEnv& env);

// Start in fullscreen: --fullscreen / --windowed (cli: +1 / -1, 0 = not
// given), otherwise on a Deck or in Gaming Mode.
bool start_fullscreen(int cli, const HostEnv& env);

} // namespace frontend
