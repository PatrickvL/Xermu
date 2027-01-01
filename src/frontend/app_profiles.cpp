// app_profiles.cpp — App (app.hpp): per-game settings (frontend/profiles.hpp).
#include "frontend/app.hpp"

void App::profile_init() {
    profiles = frontend::ProfileStack{};
    profiles.global = frontend::setting_keys(settings);
    sync_profile(true);   // (nothing to apply yet: the renderer and the audio come after)
    profile_ready = true;
}

bool App::profile_network_on() const {
    return network_env ? systems::xbox::network_mode_from_env() != systems::xbox::NetworkMode::Off : settings.network_nat;
}

bool App::launch_title_id(const systems::xbox::BootConfig& cfg, uint32_t& title_id, std::string& name) const {
    // The XBE the boot runs: cfg.xbe_path (a file of the disc when it names
    // one in the image), else the disc's default.xbe.  None (a BIOS start):
    // known, 0.  False: not known before it loads (unreadable here).
    title_id = 0;
    std::string path, member;
    if (!cfg.xbe_path.empty() && xbe::HleFs::in_image(cfg.xbe_path)) {
        path = cfg.xiso_path;
        member = cfg.xbe_path.size() > 7 ? cfg.xbe_path.substr(7) : std::string();
        if (member.empty()) return false;
    } else {
        path = !cfg.xbe_path.empty() ? cfg.xbe_path : cfg.xiso_path;
    }
    if (path.empty()) return true;
    if (member.empty())   // the library's entry names it as the user knows it
        for (const frontend::TitleEntry& e : library)
            if (e.path == path && e.title_id) { name = e.title; title_id = e.title_id; return true; }
    return frontend::peek_title_id(path, member, title_id, name);   // its certificate (an archive's XBE: decoded)
}

void App::profile_save() {
    if (!profile_dirty || !profiles.title_id || settings_path.empty()) return;
    const std::string dir = frontend::path_to_utf8(frontend::path_from_utf8(settings_path).parent_path());
    const std::string path = frontend::profile_path(dir, profiles.title_id);
    if (!frontend::profile_save(path, profiles.user, profiles.title_id, profiles.title))
        log(("[ui] cannot write " + path).c_str());
    profile_dirty = false;
}

void App::profile_begin(uint32_t title_id, const std::string& name) {
    if (title_id == profiles.title_id) return;
    profile_end();
    if (!title_id) return;
    profiles.title_id = title_id;
    profiles.title = name;
    if (!profile_shipped_dir.empty())
        frontend::profile_load(frontend::profile_path(profile_shipped_dir, title_id), profiles.shipped);
    if (!settings_path.empty()) {
        const std::string dir = frontend::path_to_utf8(frontend::path_from_utf8(settings_path).parent_path());
        frontend::profile_load(frontend::profile_path(dir, title_id), profiles.user);
    }
    if (!profiles.user.empty() || !profiles.shipped.empty())
        log(("[ui] Settings for this game: " + std::to_string(profiles.user.keys.size() + profiles.shipped.keys.size()) +
             " per-game value(s)").c_str());
    sync_profile(true);
}

void App::profile_end() {
    if (!profiles.title_id) return;
    sync_profile();
    profile_save();
    profiles.title_id = 0;
    profiles.title.clear();
    profiles.user = {};
    profiles.shipped = {};
    profile_this_game = false;
    profile_from_library = false;
    sync_profile(true);
}

void App::sync_profile(bool force) {
    const bool separate = ui.settings == &settings_view;
    bool changed = force;
    bool av_user = profile_av_reset;   // the user changed the AV pack (a cable swap may follow)
    profile_av_reset = false;
    if (separate && frontend::settings_to_text(settings_view) != profile_text_view) {
        if (settings_view.av_pack != frontend::settings_from_keys(profile_keys_view).av_pack) av_user = true;
        profiles.route(profile_keys_view, frontend::setting_keys(settings_view), false);
        changed = true;
    }
    if (const std::string eff = frontend::settings_to_text(settings); eff != profile_text_eff) {
        if (settings.av_pack != frontend::settings_from_keys(profile_keys_eff).av_pack) av_user = true;
        if (profiles.route(profile_keys_eff, frontend::setting_keys(settings), profile_this_game && profiles.title_id))
            profile_dirty = true;
        changed = true;
    }
    // Networked play or the network on: a profile's presentation keys only
    // (online fairness; also when it starts while the profile is active).
    const bool online = frontend::profile_online(networked_play(), profile_network_on());
    if (online != profile_online) changed = true;
    if (!changed) return;
    profile_online = online;
    // As last composed (an edit in the window has already changed `settings`).
    const frontend::Settings before = frontend::settings_from_keys(profile_keys_eff);
    profile_keys_eff = profiles.compose(online);
    profile_keys_view = profiles.global;
    settings = frontend::settings_from_keys(profile_keys_eff);
    settings_view = frontend::settings_from_keys(profile_keys_view);
    const std::string restart_av_before = restart_settings.av_pack;
    if (session_stashed) {   // Restart: the session's title's layers over the global settings of now
        frontend::ProfileStack s = session_profile;
        s.global = profiles.global;
        restart_settings = frontend::settings_from_keys(s.compose(online));
    }
    profile_text_eff = frontend::settings_to_text(settings);
    profile_text_view = frontend::settings_to_text(settings_view);
    // The window edits the global settings for "All games" while a title
    // has per-game settings; else what is in effect.
    ui.settings = profiles.title_id && !profile_this_game ? &settings_view : &settings;
    ui.effective = &settings;
    profile_to_ui();
    // What applies at once follows a layer that came or went.
    if (!profile_ready) return;
    if (frontend::setting_info("display")->differs(before, settings)) apply_display();
    // The user changed the console's AV pack: a cable swap for the running
    // machine (the title keeps its mode), and what the machine has now
    // (frontend::av_pack_swap: never for a recomposition).  The console's
    // is the one Restart builds: while a relaunched title runs, the
    // session's (its own waits for its start, as its other console values).
    const std::string& av_before = session_stashed ? restart_av_before : before.av_pack;
    const std::string& av_now = session_stashed ? restart_settings.av_pack : settings.av_pack;
    if (frontend::av_pack_swap(av_user, av_before, av_now, started_with.av_pack) &&
        state == AppState::Running && sys.hw) {
        const int pack = std::max(frontend::av_pack_index(av_now), 0);
        const uint8_t smc = frontend::kAvPacks[pack].smc;
        started_with.av_pack = av_now;
        post([smc](systems::xbox::XboxSystem& s) { if (s.hw) s.hw->smbus.smc.set_av_pack(smc); });
        ui.notify(std::string("AV pack: ") + frontend::kAvPacks[pack].label +
                  " (the title keeps its video mode until it restarts)");
    }
    if (before.audio_volume != settings.audio_volume || before.audio_muted != settings.audio_muted ||
        before.audio_output_51 != settings.audio_output_51)
        if (std::string m = audio_settings_changed(settings, ui); !m.empty()) ui.notify(m);
}

void App::profile_to_ui() {
    frontend::UiState::ProfileView& v = ui.profile;
    v.title_id = profiles.title_id;
    v.title = profiles.title;
    v.this_game = profile_this_game;
    v.online = profile_online;
    v.own.clear();
    v.shipped.clear();
    for (const frontend::SettingInfo& i : frontend::kSettingInfo) {
        const int layer = profiles.layer_of(i.id);
        if (layer == 2) v.own.emplace_back(i.id);
        else if (layer == 1) v.shipped.emplace_back(i.id);
    }
}

void App::profile_actions() {
    const frontend::UiState::Actions& act = ui.act;
    if (act.game_settings) {
        if (state != AppState::Menu && act.game_settings != profiles.title_id) {
            ui.notify("Another title is running: its own settings are the ones shown");
        } else {
            if (state == AppState::Menu) {
                profile_begin(act.game_settings, act.game_settings_title);
                profile_from_library = true;
            }
            profile_this_game = true;
            sync_profile(true);
            ui.show_settings = true;
        }
    }
    if (act.profile_mode && (act.profile_mode == 2) != profile_this_game) {
        profile_this_game = act.profile_mode == 2;
        sync_profile(true);
    }
    if (!act.profile_reset.empty() && profiles.reset(act.profile_reset)) {   // a row's ids ("audio_volume,audio_muted")
        profile_dirty = true;
        profile_av_reset = act.profile_reset.find("av_pack") != std::string::npos;
        sync_profile(true);
        mark_settings();
    }
    // Chosen from the library: the layers go once the window closes.
    if (profile_from_library && !ui.show_settings && state == AppState::Menu) profile_end();
}
