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

namespace {
const float kTextFactors[kTextSizes] = {1.0f, 1.4f, 1.75f, 2.25f};
const char* const kTextNames[kTextSizes] = {"small", "normal", "large", "huge"};
// The scale at which a w x h layout fills a W x H window, 0 if unknown.
float fit(int W, int H, float w, float h) {
    return W > 0 && H > 0 ? std::min(float(W) / w, float(H) / h) : 0.0f;
}
} // namespace

float text_size_factor(int text_size) {
    return text_size >= 0 && text_size < kTextSizes ? kTextFactors[text_size] : 1.0f;
}

const char* text_size_name(int text_size) {
    return text_size >= 0 && text_size < kTextSizes ? kTextNames[text_size] : "normal";
}

int text_size_from_name(const char* name) {
    for (int i = 0; i < kTextSizes; ++i)
        if (!strcmp(name, kTextNames[i])) return i;
    return -1;
}

float ui_scale_for(const UiScaleInput& in, const HostEnv& env) {
    const float text = text_size_factor(in.text_size);
    const float dpi = std::isfinite(in.display_scale) && in.display_scale > 0 ? in.display_scale : 1.0f;
    float s;
    if (in.setting_percent > 0) {
        s = float(in.setting_percent) / 100.0f * text;
    } else {
        // The UI's 1280x720 layout fitted to the window (the screen when
        // the window's size is not known), so it grows and shrinks with it.
        const float handheld = env.steam_deck || env.gaming_mode ? 1.5f : 1.0f;
        float area = fit(in.window_w, in.window_h, 1280.0f, 720.0f);
        if (area <= 0) area = fit(in.screen_w, in.screen_h, 1280.0f, 720.0f);
        s = std::max({(area > 0 ? area : dpi) * text, dpi, handheld});
    }
    s = std::clamp(s, 1.0f, 4.0f);
    return std::floor(s * 8.0f + 1e-4f) / 8.0f;
}

void initial_window_size(int screen_w, int screen_h, int& w, int& h) {
    w = 1280, h = 720;
    if (screen_w <= 0 || screen_h <= 0) return;
    // Two thirds of the screen, 16:9, within 90 % of it.
    float fw = std::min(screen_w * 2.0f / 3.0f, screen_h * 2.0f / 3.0f * 16.0f / 9.0f);
    const float cap = std::min(screen_w * 0.9f, screen_h * 0.9f * 16.0f / 9.0f);
    fw = std::min(std::max(fw, 1280.0f), cap);
    w = int(fw);
    h = w * 9 / 16;
}

bool start_fullscreen(int cli, const HostEnv& env) {
    if (cli) return cli > 0;
    return env.steam_deck || env.gaming_mode;
}

} // namespace frontend
