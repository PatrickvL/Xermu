// script_host.cpp — the scripted UI test's actions and checks over the app
// (ScriptHost, app.hpp; frontend/ui_script.hpp).
#include "frontend/app.hpp"

#include "imgui.h"

bool ScriptHost::run(const frontend::UiScriptLine& l, bool first, std::string& detail) {
    if (l.verb == "key") {   // a key or a chord: F5, Ctrl+R
        frontend::KeyChord chord;
        if (!frontend::parse_chord(l.arg, chord)) { detail = "bad chord"; return false; }
        const SDL_Scancode sc = SDL_GetScancodeFromName(chord.key.c_str());
        if (sc == SDL_SCANCODE_UNKNOWN) { detail = "unknown key"; return false; }
        SDL_Keymod mod = SDL_KMOD_NONE;
        if (chord.mods & frontend::kModCtrl) mod |= SDL_KMOD_LCTRL;
        if (chord.mods & frontend::kModAlt) mod |= SDL_KMOD_LALT;
        if (chord.mods & frontend::kModShift) mod |= SDL_KMOD_LSHIFT;
        if (chord.mods & frontend::kModSuper) mod |= SDL_KMOD_LGUI;
        for (bool down : {true, false}) {
            SDL_Event e{};
            e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            e.key.windowID = SDL_GetWindowID(app.window);
            e.key.scancode = sc;
            e.key.mod = mod;
            e.key.key = SDL_GetKeyFromScancode(sc, mod, false);
            e.key.down = down;
            SDL_PushEvent(&e);
        }
        return true;
    }
    if (l.verb == "click") {
        frontend::ScriptClick& c = frontend::script_click();
        if (first) { c.id = l.arg; c.done = false; }
        if (c.done) { c.done = false; return true; }
        detail = "no enabled widget " + l.arg + " drawn";
        return false;
    }
    if (l.verb == "menu") { app.toggle_quick_menu(); return true; }
    if (l.verb == "settings") { app.ui.show_settings = !app.ui.show_settings; return true; }
    if (l.verb == "pick") { app.script_picks.push_back(l.arg); return true; }
    if (l.verb == "keys") {      // +Name,-Name,...: keys down (+) and up (-) in order, with the modifier state they make
        SDL_Keymod mod = SDL_KMOD_NONE;
        size_t pos = 0;
        while (pos < l.arg.size()) {
            size_t comma = l.arg.find(',', pos);
            if (comma == std::string::npos) comma = l.arg.size();
            const std::string item = l.arg.substr(pos, comma - pos);
            pos = comma + 1;
            if (item.size() < 2 || (item[0] != '+' && item[0] != '-')) { detail = "bad item " + item; return false; }
            const bool down = item[0] == '+';
            const SDL_Scancode sc = SDL_GetScancodeFromName(item.c_str() + 1);
            if (sc == SDL_SCANCODE_UNKNOWN) { detail = "unknown key " + item; return false; }
            SDL_Keymod bit = SDL_KMOD_NONE;
            switch (sc) {
            case SDL_SCANCODE_LCTRL: bit = SDL_KMOD_LCTRL; break;
            case SDL_SCANCODE_RCTRL: bit = SDL_KMOD_RCTRL; break;
            case SDL_SCANCODE_LSHIFT: bit = SDL_KMOD_LSHIFT; break;
            case SDL_SCANCODE_RSHIFT: bit = SDL_KMOD_RSHIFT; break;
            case SDL_SCANCODE_LALT: bit = SDL_KMOD_LALT; break;
            case SDL_SCANCODE_RALT: bit = SDL_KMOD_RALT; break;
            case SDL_SCANCODE_LGUI: bit = SDL_KMOD_LGUI; break;
            case SDL_SCANCODE_RGUI: bit = SDL_KMOD_RGUI; break;
            default: break;
            }
            mod = down ? SDL_Keymod(mod | bit) : SDL_Keymod(mod & ~bit);   // SDL's state includes the key going down
            SDL_Event e{};
            e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            e.key.windowID = SDL_GetWindowID(app.window);
            e.key.scancode = sc;
            e.key.mod = mod;
            e.key.key = SDL_GetKeyFromScancode(sc, mod, false);
            e.key.down = down;
            SDL_PushEvent(&e);
        }
        return true;
    }
    if (l.verb == "pad") {       // attach | detach: a virtual gamepad (SDL's), as if plugged in / pulled
        if (l.arg == "attach") {
            SDL_VirtualJoystickDesc desc;
            SDL_INIT_INTERFACE(&desc);
            desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
            desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
            desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
            desc.name = "Xermu test pad";
            const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
            if (!id) { detail = std::string("no virtual gamepad: ") + SDL_GetError(); return false; }
            app.script_pads.push_back(id);
            return true;
        }
        if (app.script_pads.empty()) { detail = "no virtual gamepad attached"; return false; }
        std::istringstream in(l.arg);
        std::string kind, name, value;
        in >> kind >> name >> value;
        if (kind == "button" || kind == "axis") {   // NAME down|up, NAME VALUE: the last pad's
            SDL_Joystick* j = SDL_GetJoystickFromID(app.script_pads.back());
            const bool ok = kind == "button"
                ? SDL_SetJoystickVirtualButton(j, SDL_GetGamepadButtonFromString(name.c_str()), value == "down")
                : SDL_SetJoystickVirtualAxis(j, SDL_GetGamepadAxisFromString(name.c_str()), Sint16(atoi(value.c_str())));
            if (!ok) detail = std::string("virtual gamepad: ") + SDL_GetError();
            return ok;
        }
        SDL_DetachVirtualJoystick(app.script_pads.back());
        app.script_pads.pop_back();
        return true;
    }
    if (l.verb == "focus") {     // lost | gained | minimized | restored: the window's state, as SDL reports it
        SDL_Event e{};
        e.type = l.arg == "lost" ? SDL_EVENT_WINDOW_FOCUS_LOST : l.arg == "gained" ? SDL_EVENT_WINDOW_FOCUS_GAINED
               : l.arg == "minimized" ? SDL_EVENT_WINDOW_MINIMIZED : SDL_EVENT_WINDOW_RESTORED;
        e.window.windowID = SDL_GetWindowID(app.window);
        SDL_PushEvent(&e);
        return true;
    }
    if (l.verb == "netplay") {   // on | off: force networked play; auto: the NIC decides
        app.netplay_forced = l.arg == "on" ? 1 : l.arg == "off" ? 0 : -1;
        return true;
    }
    if (l.verb == "shot") {      // PATH: the window with the UI, as PNG
        if (first) { app.script_shot_path = l.arg; app.script_shot_done = false; }
        if (app.script_shot_done) return true;
        detail = "screenshot not written yet";
        return false;
    }
    if (l.verb == "launch") { app.ui.act.launch = l.arg; return true; }   // as the library does
    // expect WHAT ARGS
    const size_t sp = l.arg.find(' ');
    const std::string what = l.arg.substr(0, sp), arg = sp == std::string::npos ? "" : l.arg.substr(sp + 1);
    if (what == "library") {   // the library over the running title: over | closed
        detail = std::string("library ") + (app.library_over_title ? "over" : "closed");
        return arg == (app.library_over_title ? "over" : "closed");
    }
    if (what == "paused") {   // yes | no: the emulation thread is paused
        detail = std::string("paused ") + (app.paused ? "yes" : "no");
        return arg == (app.paused ? "yes" : "no");
    }
    if (what == "shortcuts") {  // open | closed: the shortcut list
        detail = std::string("shortcuts ") + (app.ui.show_shortcuts ? "open" : "closed");
        return arg == (app.ui.show_shortcuts ? "open" : "closed");
    }
    if (what == "confirm") {  // open | closed: the restart confirmation
        detail = std::string("confirm ") + (app.ui.confirm_restart ? "open" : "closed");
        return arg == (app.ui.confirm_restart ? "open" : "closed");
    }
    if (what == "settings") { // closed | full | side: the settings window, and where
        const float* r = app.ui.settings_rect;
        int ww = 0, wh = 0;
        SDL_GetWindowSize(app.window, &ww, &wh);
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        const char* now = !app.ui.show_settings ? "closed"
                        : r[0] <= vp->WorkPos.x + 1 && r[2] >= vp->WorkSize.x - 1 && app.ui.settings_alpha >= 1.0f ? "full"
                        : std::abs(r[0] + r[2] - (vp->WorkPos.x + vp->WorkSize.x)) <= 1 &&
                                  std::abs(r[2] - vp->WorkSize.x * frontend::kSettingsSideShare) <= 1 && std::abs(r[3] - vp->WorkSize.y) <= 1 &&
                                  std::abs(app.ui.settings_alpha - frontend::kSettingsSideAlpha) < 0.01f ? "side" : "other";
        char d[128];
        snprintf(d, sizeof d, "settings %s (%.0f,%.0f %.0fx%.0f alpha %.2f in %dx%d)", now, r[0], r[1], r[2], r[3],
                 app.ui.settings_alpha, ww, wh);
        detail = d;
        return arg == now;
    }
    if (what == "section") {  // NAME: the settings section shown
        detail = std::string("section ") + frontend::kSettingsSections[app.ui.settings_section].name;
        return app.ui.settings_section == frontend::settings_section_from_name(arg);
    }
    if (what == "page") {   // NAME: the settings page (tab in a section) shown last
        detail = "page " + frontend::settings_page_shown();
        return frontend::settings_page_shown() == arg;
    }
    if (what == "netplay") {  // yes | no (and its badge drawn as well)
        const bool on = app.networked_play() && app.ui.netplay_badge_shown;
        detail = std::string("netplay ") + (app.networked_play() ? "yes" : "no") +
                 (app.ui.netplay_badge_shown ? ", badge shown" : ", no badge");
        return arg == (on ? "yes" : "no") && (on || !app.ui.netplay_badge_shown);
    }
    if (what == "state") {
        const char* now = app.state == AppState::Menu ? "menu" : app.state == AppState::Running ? "running"
                        : app.state == AppState::Starting ? "starting" : "halted";
        detail = std::string("state ") + now;
        return arg == now;
    }
    if (what == "tray") {
        const bool open = app.state == AppState::Running && app.panel.tray_open();
        detail = std::string("tray ") + (open ? "open" : "closed") + (app.media.busy() ? ", moving" : "");
        return !app.media.busy() && arg == (open ? "open" : "closed");
    }
    if (what == "disc") { detail = "disc " + app.disc_path; return app.disc_path.find(arg) != std::string::npos; }
    if (what == "next") {
        detail = "next \"" + app.ui.next_disc + "\"";
        return arg == (app.ui.next_disc.empty() ? std::string("none") : app.ui.next_disc);
    }
    if (what == "error") {   // TEXT: the error dialog shows TEXT (in its title or text); none: no dialog
        const std::string all = app.ui.error_title + "\n" + app.ui.error_text;
        detail = app.ui.error_title.empty() ? "no error dialog" : "error \"" + app.ui.error_title + "\"";
        if (arg == "none") return app.ui.error_title.empty();
        return !app.ui.error_title.empty() && all.find(arg) != std::string::npos;
    }
    if (what == "alert") {   // TEXT: an alert shown (not dismissed) has TEXT; none: no alert shown
        detail = "no alert";
        bool any = false;
        for (const frontend::UiState::Alert& a : app.ui.alerts) {
            if (a.dismissed) continue;
            any = true;
            detail = "alert \"" + a.text + "\"";
            if (arg != "none" && a.text.find(arg) != std::string::npos) return true;
        }
        return arg == "none" && !any;
    }
    if (what == "notice") {
        for (const std::string& n : app.ui.notice_history)
            if (n.find(arg) != std::string::npos) return true;
        detail = app.ui.notice_history.empty() ? "no notices" : "last notice: " + app.ui.notice_history.back();
        return false;
    }
    if (what == "setting") {   // KEY VALUE in the settings file, as saved
        app.save_settings();
        std::ifstream f(frontend::path_from_utf8(app.settings_path));
        std::string line, want = arg;
        const size_t k = want.find(' ');
        if (k != std::string::npos) want = want.substr(0, k) + " = " + want.substr(k + 1);
        while (std::getline(f, line))
            if (line == want) return true;
        detail = "no line \"" + want + "\" in " + app.settings_path;
        return false;
    }
    if (what == "patches") {   // TEXT: the Game patches window's summary has TEXT; closed: no window
        const std::string sum = frontend::patches_window_summary();
        detail = sum.empty() ? "no Game patches window" : "summary \"" + sum + "\"";
        return arg == "closed" ? sum.empty() : !sum.empty() && sum.find(arg) != std::string::npos;
    }
    if (what == "libfirst") {   // TEXT: the Library section's first title (as sorted) has TEXT in its path
        detail = "first \"" + app.ui.lib_first + "\"";
        return !app.ui.lib_first.empty() && app.ui.lib_first.find(arg) != std::string::npos;
    }
    if (what == "libpatches") {   // TEXT: the Library section's first title's Patches cell is TEXT
        detail = "cell \"" + app.ui.lib_first_patches + "\"";
        return app.ui.lib_first_patches == arg;
    }
    if (what == "patchini") {   // LINE in patches.ini (the patch choices), as saved
        std::string text;
        xbe::patches::read_text(xbe::patches::choices_path(xbe::patches::default_patch_dir()), text);
        detail = "no line \"" + arg + "\" in patches.ini";
        return ("\n" + text).find("\n" + arg + "\n") != std::string::npos;
    }
    if (what == "avpack") {
        const unsigned want = unsigned(strtoul(arg.c_str(), nullptr, 16));
        const unsigned now = app.sys.hw ? app.sys.hw->smbus.smc.av_pack : 0xFFu;
        detail = "AV pack " + std::to_string(now);
        return app.sys.hw && now == want;
    }
    if (what == "ide") {   // the running machine's IDE timing (fast disc loading)
        const char* now = !app.sys.hw ? "none" : app.sys.hw->ide_timing == systems::xbox::IdeTiming::Instant ? "instant" : "accurate";
        detail = std::string("IDE timing ") + now;
        return arg == now;
    }
    if (what == "standard") {   // the running machine's video standard (resolved), e.g. "ntsc-m"
        const char* now = app.sys.hw ? systems::xbox::video_standard_name(app.sys.hw->video_standard) : "none";
        detail = std::string("video standard ") + now + (app.sys.hw && app.sys.hw->pal60 ? " pal60" : "");
        return arg == now || arg == std::string(now) + (app.sys.hw && app.sys.hw->pal60 ? " pal60" : "");
    }
    if (what == "present") {   // the renderer's presentation preset / monitor
        const systems::xbox::PresentParams& p = app.nv2a_renderer.present_params();
        const std::string now = std::string(systems::xbox::present_preset_name(p.preset)) + " " + systems::xbox::monitor_preset_name(p.monitor);
        detail = "presentation " + now;
        return now == arg || systems::xbox::present_preset_name(p.preset) == arg;
    }
    if (what == "picture") {   // the title has shown frames (scanouts or overlay)
        uint32_t frames = 0;
        if (app.sys.hw)
            frames = std::atomic_ref<uint32_t>(app.sys.hw->nv2a.diag_scanouts).load(std::memory_order_relaxed) +
                     std::atomic_ref<uint32_t>(app.sys.hw->nv2a.diag_overlay_frames).load(std::memory_order_relaxed);
        detail = std::to_string(frames) + " frames";
        return frames > 0;
    }
    if (what == "uiscale") {   // PERCENT: the UI scale in effect and the font built at it
        const float want = float(atoi(arg.c_str())) / 100.0f;
        const ImFontAtlas* fonts = ImGui::GetIO().Fonts;
        const float font = fonts->Fonts.empty() ? 0.0f : fonts->Fonts[0]->FontSize;
        char d[96];
        snprintf(d, sizeof d, "UI scale %.0f%%, font %.0f px", app.ui.ui_scale * 100.0f, font);
        detail = d;
        return app.ui.ui_scale == want && font == std::floor(13.0f * want) && fonts->IsBuilt();
    }
    if (what == "picture-rect") {   // W H: the picture's size in the window (present_rect)
        int ww = 0, wh = 0;
        SDL_GetWindowSizeInPixels(app.window, &ww, &wh);
        if (!app.nv2a_renderer.state_ptr) { detail = "no renderer"; return false; }
        const systems::xbox::PfifoControlBlock* c = app.nv2a_renderer.ctl();
        const systems::xbox::PresentRect r = systems::xbox::present_rect(app.nv2a_renderer.present_params(), c->display_width,
                                                       c->display_height, uint32_t(ww), uint32_t(wh),
                                                       app.console_widescreen);
        detail = "picture " + std::to_string(r.w) + " " + std::to_string(r.h) + " at " + std::to_string(r.x) +
                 "," + std::to_string(r.y) + " in " + std::to_string(ww) + "x" + std::to_string(wh) + ", frame " +
                 std::to_string(c->display_width) + "x" + std::to_string(c->display_height);
        return arg == std::to_string(r.w) + " " + std::to_string(r.h);
    }
    if (what == "input") {   // TEXT: the input tools' badge (recording, replay, frame advance) has TEXT; none: no badge
        const std::string st = frontend::input_tools_status(app.ui.input_tools);
        detail = st.empty() ? "no input badge" : "input \"" + st + "\"";
        return arg == "none" ? st.empty() : st.find(arg) != std::string::npos;
    }
    if (what == "net") {   // TEXT: the overlay's network line (the overlay on: F3) has TEXT
        const std::string line = frontend::format_net_brief(app.ui.net_status);
        detail = "net \"" + line + "\"";
        return app.settings.show_overlay && line.find(arg) != std::string::npos;
    }
    if (what == "frameadv") {   // off | running | paused: frame advance, and whether it waits at a frame's end
        const char* now = !app.frame_advance_on ? "off" : app.fa_waiting.load() ? "paused" : "running";
        detail = std::string("frame advance ") + now + ", " + std::to_string(app.fa_frames.load()) + " frames";
        return arg == now;
    }
    if (what == "noav") { detail = app.ui.no_av_pack ? "no AV pack" : "an AV pack"; return app.ui.no_av_pack == (arg == "yes"); }
    detail = "unknown check " + what;
    return false;
}
