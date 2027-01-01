// app.cpp — App (app.hpp): settings, library, recording, BIOS files; host audio.
#include "frontend/app.hpp"

// Host audio (the AudioSink): apply Settings::audio_device / audio_volume /
// audio_muted / audio_output_51.  Called at startup, whenever they change
// and when the platform's devices change (`devices_changed`).  The sink is
// an SDL audio stream on the chosen device (reopened when it or the layout
// changes); volume and mute are host gain only.  The speaker layout is only
// what the device can service: 5.1 needs a device reporting six channels
// (probe) and opening with them, else stereo, and a missing device is the
// system default.  Returns a notice for the user when the settings could not
// be followed ("" otherwise, and for the same notice again).
// XERMU_AUDIO_WAV=<path> writes a file instead, XERMU_AUDIO=0 turns host
// audio off.
static std::unique_ptr<SdlAudioSink> g_audio_sink;
static std::vector<std::unique_ptr<SdlAudioSink>> g_audio_retired;   // freed once emulation stops
static std::string g_audio_device;
static bool g_audio_51 = false;
static SdlAudioSink::Probe g_audio_probe;
static std::string g_audio_notice;                                   // the last notice given
static bool g_audio_in_background = false;                           // the window has no focus / is minimised
std::string audio_settings_changed(const frontend::Settings& settings, frontend::UiState& ui,
                                   bool devices_changed) {
    const char* off = std::getenv("XERMU_AUDIO");
    if (std::getenv("XERMU_AUDIO_WAV") || (off && !strcmp(off, "0"))) {
        systems::xbox::audio_set_surround(settings.audio_output_51);          // a file can take either layout
        ui.audio_device_channels = settings.audio_output_51 ? 6 : 2;
        return "";
    }
    const bool was_found = g_audio_probe.found;
    if (!g_audio_sink || settings.audio_device != g_audio_device || devices_changed)
        g_audio_probe = SdlAudioSink::probe(settings.audio_device);
    const bool want51 = settings.audio_output_51 && g_audio_probe.channels >= 6;
    if (!g_audio_sink || settings.audio_device != g_audio_device || want51 != g_audio_51 ||
        (devices_changed && (!g_audio_sink->ok() || g_audio_probe.found != was_found))) {
        // The emulator may be pushing to the old sink right now: it is
        // retired (muted), not freed, until audio_shutdown.
        g_audio_device = settings.audio_device;
        g_audio_51 = want51;
        auto sink = std::make_unique<SdlAudioSink>(SdlAudioSink::find_device(g_audio_device), 120, g_audio_51);
        systems::xbox::audio_sink_set_default(sink->ok() ? sink.get() : nullptr);
        if (g_audio_sink) {
            g_audio_sink->set_gain(0.0f);
            g_audio_retired.push_back(std::move(g_audio_sink));
        }
        g_audio_sink = std::move(sink);
    }
    g_audio_sink->set_gain(settings.audio_muted ? 0.0f
                                                : settings.audio_volume / 100.0f *
                                                      frontend::background_gain(settings.audio_background, g_audio_in_background));
    const bool is51 = g_audio_sink->ok() && g_audio_sink->host_channels() == 6;
    systems::xbox::audio_set_surround(is51);
    int channels = g_audio_sink->ok() ? int(std::max<uint32_t>(g_audio_probe.channels, 2)) : 0;
    if (want51 && !is51) channels = std::min(channels, 2);           // reported six, would not open with them
    ui.audio_device_channels = channels;
    std::string notice;
    if (!g_audio_sink->ok()) notice = "No audio output: the audio device cannot be opened";
    else if (!g_audio_probe.found)
        notice = "Audio output device \"" + settings.audio_device + "\" not found: playing on the system default";
    if (settings.audio_output_51 && !is51 && g_audio_sink->ok())
        notice += std::string(notice.empty() ? "" : ". ") +
                  "Speakers: this output device has no 5.1 (" + std::to_string(g_audio_probe.channels) +
                  " channels): playing stereo";
    if (notice == g_audio_notice) return "";
    g_audio_notice = notice;
    return notice;
}
// The machine's audio notices (surround_tap.hpp): what Xermu does when the
// title's own output cannot be heard.  Polled by the frontend's loop.
void audio_machine_notices(frontend::UiState& ui) {
    const uint32_t bits = systems::xbox::audio_notice::take();
    if (!bits) return;
    const bool six = g_audio_sink ? g_audio_sink->ok() && g_audio_sink->host_channels() == 6
                                  : systems::xbox::audio_surround_wanted();
    const char* how = six ? "playing the title's 5.1 mix instead" : "playing the title's 5.1 mix, downmixed to stereo";
    using namespace systems::xbox::audio_notice;
    if (bits & (kTapSurround | kTapDolby))
        ui.notify(std::string("Console audio mode ") + ((bits & kTapDolby) ? "Dolby Digital" : "Surround") +
                  ": the title's encoder needs console data Xermu doesn't have; " + how);
    if (bits & kTapSilent) ui.notify(std::string("The title's audio output stays silent; ") + how);
    if (bits & kSpdifAc3)
        ui.notify("The title sends Dolby Digital over S/PDIF, which Xermu doesn't decode; "
                  "its mix plays instead when available");
}
void audio_reset_sink() {
    if (g_audio_sink) g_audio_sink->reset();
}
void audio_shutdown() {   // after emulation has stopped
    systems::xbox::audio_sink_set_default(nullptr);
    g_audio_sink.reset();
    g_audio_retired.clear();
}

void App::update_netplay() {
    bool connected = false;
    uint64_t frames = 0;
    if (state != AppState::Menu && sys.hw && sys.hw->nvnet.backend) {
        // The emulation thread counts them: relaxed reads, a frame late at worst.
        connected = true;
        frames = std::atomic_ref<uint64_t>(sys.hw->nvnet.stat_tx_frames).load(std::memory_order_relaxed) +
                 std::atomic_ref<uint64_t>(sys.hw->nvnet.stat_rx_frames).load(std::memory_order_relaxed);
    }
    const bool was = networked_play();
    netplay.update(connected, frames, SDL_GetTicks());
    const bool now = networked_play();
    if (now != was) log(now ? "[ui] Networked play: the title keeps running behind the menus, Pause is off"
                            : "[ui] Networked play ended");
    // The menus do not hold the title during networked play.
    if (now && (menu_paused || background_paused || pad_paused)) {
        menu_paused = background_paused = pad_paused = false;
        set_paused(false);
    }
}

void App::window_state_changed() {
    const bool bg = !window_focused || window_minimized;
    if (bg == g_audio_in_background) return;
    g_audio_in_background = bg;
    if (std::string m = audio_settings_changed(settings, ui); !m.empty()) ui.notify(m);
    if (bg) {
        if (settings.pause_in_background && !networked_play() && state == AppState::Running && !paused) {
            set_paused(true);
            background_paused = true;
            log("[ui] Paused: the window is in the background");
        }
    } else if (background_paused) {
        background_paused = false;
        if (paused && !menu_paused) set_paused(false);
    }
}

void App::toggle_pause() {
    if (!paused && networked_play()) {
        ui.notify("Pause is off during network play: the other players' games keep running");
        return;
    }
    if (paused) background_paused = pad_paused = false;   // the user goes on
    set_paused(!paused);
}

void App::ask_restart() {
    if (state == AppState::Menu || last.kind == Launch::Kind::None) return;
    capture_mouse(false);
    ui.confirm_restart = true;
}

void App::show_library() {
    if (state == AppState::Menu) return;
    library_over_title = true;
    capture_mouse(false);
    ui.focus_search = true;
    log("[ui] The library, over the title");
}

void App::back_to_title() {
    if (ui.convert.active || ui.unpack.active) return;   // the title stays paused under their window
    library_over_title = false;
    ui.focus_library = false;
}

void App::log(const char* msg) {
    log_lines.emplace_back(msg);
    if (log_lines.size() > 500) log_lines.erase(log_lines.begin());
    status = msg;
}

void App::mark_settings() {
    settings_dirty = true;
    settings_dirty_ms = SDL_GetTicks();
}

void App::save_settings() {
    if (settings_path.empty()) return;
    // The global settings to xermu.ini, this game's to its profile file.
    sync_profile();
    profile_save();
    if (!frontend::settings_save(settings_path, settings_view))
        log(("[ui] cannot write " + settings_path).c_str());
    settings_dirty = false;
}

void App::resolve_recent() {
    ui.recent.clear();
    for (const std::string& p : settings.recent) {
        auto it = std::find_if(library.begin(), library.end(),
                               [&](const frontend::TitleEntry& e) { return e.path == p; });
        if (it != library.end()) { ui.recent.push_back(*it); continue; }
        // Not in the library: a file on disk is read (its header); one in
        // an archive on disk is named from its path (opening the archive
        // here could decode for long); one that is gone is listed dimmed.
        if (!frontend::path_available(p)) { ui.recent.push_back(frontend::missing_entry(p)); continue; }
        if (!vfs::is_archive_path(p)) {
            ui.recent.push_back(frontend::make_entry(p));
            frontend::titles::name_title(titles, ui.recent.back());
            continue;
        }
        frontend::TitleEntry e = frontend::missing_entry(p);
        e.available = true;
        ui.recent.push_back(std::move(e));
    }
}

void App::find_stale() {
    ui.stale = {};
    for (const std::string& d : settings.library_dirs)
        if (!frontend::dir_available(d)) ui.stale.dirs.push_back(d);
    for (const frontend::TitleEntry& e : ui.recent)
        if (!e.available) ui.stale.recent.push_back(e.path);
}

void App::remove_stale() {
    auto gone = [](const std::vector<std::string>& list) {
        return [&list](const std::string& x) { return std::find(list.begin(), list.end(), x) != list.end(); };
    };
    auto& dirs = settings.library_dirs;
    dirs.erase(std::remove_if(dirs.begin(), dirs.end(), gone(ui.stale.dirs)), dirs.end());
    auto& recent = settings.recent;
    recent.erase(std::remove_if(recent.begin(), recent.end(), gone(ui.stale.recent)), recent.end());
    mark_settings();
    resolve_recent();
    ui.stale = {};
}

void App::library_scanned(const char* how) {
    frontend::titles::name_titles(titles, library);
    resolve_recent();
    find_stale();
    char msg[128];
    snprintf(msg, sizeof msg, "[ui] %zu titles in %zu library folders%s", library.size(),
             settings.library_dirs.size(), how);
    log(msg);
}

void App::rescan_library(bool wait) {
    library_stale = false;
    if (wait) {   // the scripted UI test: the library as the script starts
        library_scan.cancel();
        library = frontend::scan_library(settings.library_dirs);
        library_scanned("");
        return;
    }
    library_partial_version = 0;
    library_scan.start(settings.library_dirs);
}

void App::cancel_library_scan() {
    if (!library_scan.running()) return;
    library_scan.cancel();
    library_stale = true;
}

void App::poll_library_scan() {
    // The first scan shows the titles outside archives while it opens
    // the archives; a rescan keeps the old list until it is done.
    std::vector<frontend::TitleEntry> got;
    if (library.empty() && library_scan.take_partial(got, library_partial_version) && !got.empty()) {
        library = std::move(got);
        frontend::titles::name_titles(titles, library);
        resolve_recent();
    }
    bool cancelled = false;
    if (library_scan.take_result(got, cancelled)) {
        if (!cancelled || got.size() >= library.size()) library = std::move(got);
        library_scanned(cancelled ? " (scan stopped for a title)" : "");
    }
    frontend::ScanProgress* p = library_scan.running() ? library_scan.progress() : nullptr;
    ui.scan.active = p != nullptr;
    if (p) {
        ui.scan.done  = p->done;
        ui.scan.total = p->total;
        ui.scan.found = p->found;
        std::lock_guard<std::mutex> lock(p->m);
        ui.scan.current = p->current;
    }
    if (library_stale && state == AppState::Menu && !library_scan.running()) rescan_library();
}

void App::capture_mouse(bool on) {
    if (on == mouse_captured) return;
    mouse_captured = on;
    SDL_SetWindowRelativeMouseMode(window, on);
    kbm.mouse_buttons = 0;
    kbm.end_frame();
}

void App::stop_rumble() {
    for (SDL_Gamepad* g : gamepads) SDL_RumbleGamepad(g, 0, 0, 0);
    memset(rumble_sent, 0, sizeof rumble_sent);
}

void App::learn_title(const std::string& path, const std::string& image) {
    auto it = std::find_if(library.begin(), library.end(), [&](const frontend::TitleEntry& e) { return e.path == path; });
    if (it == library.end() || (it->title_id && it->region) ||
        !(vfs::is_archive_path(path) || vfs::is_archive_extension(vfs::extension(path))))
        return;
    frontend::TitleEntry fresh = frontend::learn_entry(path, image);
    if (!fresh.valid || !fresh.title_id) return;
    fresh.folder = it->folder;
    frontend::titles::name_title(titles, fresh);
    title_icons.forget(path);
    *it = std::move(fresh);
}

void App::log_run_time() {
    if (!sys.hw || run_started == std::chrono::steady_clock::time_point{}) return;
    const uint64_t dev = std::atomic_ref<uint64_t>(sys.hw->device_time).load(std::memory_order_relaxed);
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - run_started).count();
    if (!play_path.empty()) {   // the library's Play time
        frontend::settings_add_play_time(settings, play_path, uint64_t(wall));
        mark_settings();
    }
    char msg[160];
    snprintf(msg, sizeof msg, "[ui] The title ran %.1f s of emulated time in %.1f s", double(dev) / double(systems::xbox::DEVICE_TICKS_PER_SECOND), wall);
    log(msg);
    xlog::print(xlog::Level::info, "%s\n", msg);
    run_started = {};
}

uint64_t App::rec_us() const {
    if (!sys.hw) return 0;
    const uint64_t dev = std::atomic_ref<uint64_t>(sys.hw->device_time).load(std::memory_order_relaxed);
    return (rec_base_ticks + dev) * 1'000'000 / systems::xbox::DEVICE_TICKS_PER_SECOND;
}

void App::end_recording(uint64_t us, const std::string& what) {
    recorder.comment("end: " + frontend::script_format_ms(us) + " " + what);
    recorder.close();
}

std::string App::bios_dir() const {
    return pref_dir.empty() ? std::string() : frontend::path_to_utf8(frontend::path_from_utf8(pref_dir) / "bios");
}

std::string& App::bios_cfg_path(systems::xbox::BootConfig& c, int role) {
    return role == frontend::kBootBios ? c.bios_path : role == frontend::kBootMcpxRom ? c.mcpx_path : c.rc4_key_path;
}

std::string& App::bios_found_setting(int role) {
    return role == frontend::kBootBios ? settings.found_bios : role == frontend::kBootMcpxRom ? settings.found_mcpx
                                                              : settings.found_key;
}

frontend::BootNeeds App::bios_needs(const systems::xbox::BootConfig& c) const {
    using systems::xbox::KNOWN_IMAGES;
    return frontend::boot_needs(c.bios_path, c.mcpx_path, c.rc4_key_path, KNOWN_IMAGES, std::size(KNOWN_IMAGES));
}

void App::cert_key_files(systems::xbox::BootConfig& c, bool bios_boot) {
    systems::xbox::BootConfig found;
    if (c.cert_key_from_bios && !bios_boot) bios_fill(found);   // the files a BIOS boot would use
    const frontend::BiosFiles f = frontend::cert_key_bios_files(c.cert_key_from_bios, bios_boot,
                                                                {found.bios_path, found.mcpx_path, found.rc4_key_path});
    c.cert_bios_path = f.bios;
    c.cert_mcpx_path = f.mcpx;
    c.cert_rc4_key_path = f.rc4_key;
}

void App::bios_fill(systems::xbox::BootConfig& c) {
    std::error_code ec;
    for (int r = 0; r < frontend::kBootRoles; ++r) {
        std::string& p = bios_cfg_path(c, r);
        if (!p.empty()) continue;
        const std::string own = bios_dir().empty() ? "" : bios_dir() + "/" + frontend::boot_role_file(r);
        if (!own.empty() && std::filesystem::is_regular_file(frontend::path_from_utf8(own), ec)) p = own;
        else if (std::filesystem::is_regular_file(frontend::path_from_utf8(bios_found_setting(r)), ec)) p = bios_found_setting(r);
    }
}

bool App::bios_files_ready(const Launch& l) {
    Launch w = l;
    bios_fill(w.cfg);
    const frontend::BootNeeds need = bios_needs(w.cfg);
    if (!need.any()) {
        if (w.cfg.bios_path == l.cfg.bios_path && w.cfg.mcpx_path == l.cfg.mcpx_path &&
            w.cfg.rc4_key_path == l.cfg.rc4_key_path)
            return true;
        bios_waiting = false;
        boot(w);              // with the files filled in
        return false;
    }
    bios_launch = w;
    bios_waiting = true;
    if (!bios_searched && !need.unsupported) {
        bios_start_search(need.bios, need.rom_or_key);
        return false;
    }
    bios_show_dialog();
    return false;
}

void App::bios_setup() {
    bios_launch = Launch{};
    bios_launch.cfg = detected;
    bios_fill(bios_launch.cfg);
    bios_waiting = false;
    bios_setup_mode = true;
    const bool no_bios = bios_launch.cfg.bios_path.empty();
    const bool no_rom_key = bios_launch.cfg.mcpx_path.empty() && bios_launch.cfg.rc4_key_path.empty();
    if (no_bios || no_rom_key) bios_start_search(no_bios, no_rom_key);
    else bios_show_dialog();
}

void App::bios_start_search(bool want_bios, bool want_rom_key) {
        bios_searched = true;
        frontend::SearchPlan plan = frontend::search_plan(
            bios_dir(), frontend::host_folders([](const char* n) { return SDL_getenv(n); }),
#ifdef _WIN32
            frontend::kOsWindows
#elif defined(__APPLE__)
            frontend::kOsMac
#else
            frontend::kOsLinux
#endif
        );
        bios_search_stop = false;
        ui.boot_files.searching = true;
        bios_search = std::async(std::launch::async, [this, plan, want_bios, want_rom_key] {
            const bool wants[frontend::kBootRoles] = { want_bios, want_rom_key, want_rom_key };
            using systems::xbox::KNOWN_IMAGES;
            return frontend::search_boot_files(plan, wants, frontend::SearchLimits{}, KNOWN_IMAGES,
                                               std::size(KNOWN_IMAGES), [this] { return bios_search_stop.load(); });
        });
}

void App::bios_poll() {
    if (ui.boot_files.searching && bios_search.valid() &&
        bios_search.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        ui.boot_files.searching = false;
        const frontend::SearchResult r = bios_search.get();
        const std::string line = "[boot] BIOS file search: " + std::to_string(r.files_seen) + " entries looked at" +
                                 (r.cut_short ? " (cut short)" : "");
        log(line.c_str());
        xlog::print(xlog::Level::info, "%s\n", line.c_str());
        for (int role = 0; role < frontend::kBootRoles; ++role)
            if (!r.found[role].path.empty()) bios_found.push_back({ role, r.found[role] });
        // An MCPX ROM or a key will do: one is enough.
        if (!r.found[frontend::kBootMcpxRom].path.empty() && !r.found[frontend::kBootKey].path.empty())
            bios_found.erase(std::remove_if(bios_found.begin(), bios_found.end(),
                                            [](const auto& f) { return f.first == frontend::kBootMcpxRom; }),
                             bios_found.end());
        bios_next_found();
    }
    if (ui.act.boot_found_yes || ui.act.boot_found_no) {
        if (ui.act.boot_found_yes && !bios_found.empty()) bios_use_found(bios_found.front().first, bios_found.front().second.path);
        if (!bios_found.empty()) bios_found.erase(bios_found.begin());
        ui.boot_files.ask.clear();
        bios_next_found();
    }
    if (ui.act.boot_files_pick >= 0) request_pick(DIALOG_BOOT_FILE + ui.act.boot_files_pick);
    if (ui.act.boot_files_start && bios_waiting) { bios_waiting = false; bios_searched = false; boot(bios_launch); }
    if (ui.act.boot_files_cancel) { bios_waiting = false; bios_searched = false; bios_setup_mode = false; }
}

void App::bios_next_found() {
    while (!bios_found.empty()) {
        const auto& [role, f] = bios_found.front();
        if (settings.use_found_bios_files) {
            log((std::string("[boot] Using the ") + frontend::boot_role_name(role) + " found at " + f.path).c_str());
            bios_use_found(role, f.path);
            bios_found.erase(bios_found.begin());
            continue;
        }
        ui.boot_files.ask = std::string(f.name ? f.name : frontend::boot_role_name(role)) + " at " + f.path;
        return;
    }
    if (bios_setup_mode) { bios_show_dialog(); return; }
    if (!bios_waiting) return;
    // Every hit answered: start, or ask for the rest.
    if (bios_needs(bios_launch.cfg).any()) bios_show_dialog();
    else { bios_waiting = false; bios_searched = false; boot(bios_launch); }
}

void App::bios_use_found(int role, const std::string& path) {
    bios_cfg_path(bios_launch.cfg, role) = path;
    bios_found_setting(role) = path;   // cached: no search while it exists
    save_settings();
}

void App::bios_show_dialog() {
    using systems::xbox::KNOWN_IMAGES;
    const frontend::BootNeeds need = bios_needs(bios_launch.cfg);
    frontend::UiState::BootFilesView& v = ui.boot_files;
    for (int r = 0; r < frontend::kBootRoles; ++r) {
        const std::string& p = bios_cfg_path(bios_launch.cfg, r);
        const systems::xbox::KnownImage* k =
            p.empty() ? nullptr : frontend::identify_boot_file(p, KNOWN_IMAGES, std::size(KNOWN_IMAGES));
        v.role_name[r] = frontend::boot_role_name(r);
        const bool lacking = bios_setup_mode ? p.empty() : r == frontend::kBootBios ? need.bios : need.rom_or_key;
        v.missing[r] = lacking;
        v.status[r] = !p.empty() ? (k ? k->name : "a file Xermu does not know")
                    : bios_setup_mode ? "not set"
                    : lacking ? (r == frontend::kBootBios ? "missing" : "missing (this or the other)")
                              : "not needed";
    }
    v.unsupported = need.unsupported ? need.unsupported : "";
    v.can_start = !need.any();
    v.setup = bios_setup_mode;
    v.open = true;
    xlog::print(xlog::Level::info, "[boot] Asking for the BIOS start's files\n");
}

void App::bios_file_chosen(int role, const std::string& path) {
    using systems::xbox::KNOWN_IMAGES;
    const systems::xbox::KnownImage* k = frontend::identify_boot_file(path, KNOWN_IMAGES, std::size(KNOWN_IMAGES));
    bool supported = true;
    const int kind_role = k ? frontend::boot_kind_role(k->kind, &supported) : -1;
    if (k && kind_role >= 0 && !supported) {
        ui.notify(std::string(k->name) + " is not supported yet");
    } else if (role != frontend::kBootBios && kind_role != role) {
        ui.notify(std::string("That file is not the ") + frontend::boot_role_name(role));
    } else {
        std::string err;
        const std::string dst = bios_dir().empty() ? path : bios_dir() + "/" + frontend::boot_role_file(role);
        if (bios_dir().empty() || frontend::adopt_boot_file(path, bios_dir(), role, err))
            bios_cfg_path(bios_launch.cfg, role) = dst;
        else
            ui.notify(err);
    }
    if (bios_waiting || bios_setup_mode) bios_show_dialog();
}

// Settings' Convert to qcow2: its progress for the UI; when it ends, the
// result as a notice and, if it worked, the qcow2 image in use.
void poll_hdd_convert(App& app) {
    app.ui.hdd_convert_progress = app.hdd_convert.running() ? app.hdd_convert.progress() : -1.0f;
    frontend::HddConvert::Result r;
    if (!app.hdd_convert.take(r)) return;
    app.ui.notify(r.ok ? r.message : "Convert to qcow2 failed: " + r.message);
    if (!r.ok || app.settings.hdd_image != r.src) return;
    app.settings.hdd_image = r.dst;
    app.mark_settings();
}
