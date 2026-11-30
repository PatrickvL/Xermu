// host_env.cpp — see host_env.hpp.
#include "frontend/host_env.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace frontend {

HostEnv detect_host_env(const std::function<const char*(const char*)>& getenv) {
    auto is = [&](const char* name, const char* value) {
        const char* v = getenv(name);
        return v && !strcmp(v, value);
    };
    HostEnv e;
    e.steam_deck = is("SteamDeck", "1");
    e.gaming_mode = is("SteamGamepadUI", "1") || is("XDG_CURRENT_DESKTOP", "gamescope");
    return e;
}

float ui_scale_for(int setting_percent, float display_scale, const HostEnv& env) {
    float s;
    if (setting_percent > 0) {
        s = float(setting_percent) / 100.0f;
    } else {
        s = std::isfinite(display_scale) && display_scale > 0 ? display_scale : 1.0f;
        if (env.steam_deck || env.gaming_mode) s = std::max(s, 1.5f);
    }
    s = std::clamp(s, 1.0f, 3.0f);
    return std::round(s * 4.0f) / 4.0f;
}

bool start_fullscreen(int cli, const HostEnv& env) {
    if (cli) return cli > 0;
    return env.steam_deck || env.gaming_mode;
}

} // namespace frontend
