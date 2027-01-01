// app_boot.cpp — App (app.hpp): starting and stopping titles, unpacking, extra boots.
#include "frontend/app.hpp"

#include <cstring>

void App::stop_title(bool relaunch) {
    if (!relaunch) {
        end_recording(rec_us(), "no picture");   // ended without its last picture
        vfs::cci_cache_keep(std::string());   // its converted image (boot keeps the next one)
    }
    log_run_time();
    ui.alerts.clear();
    alert_parked_seen = alert_misses_seen = 0;
    library_over_title = false;
    netplay.reset();   // the next machine's frame count starts over
    background_paused = pad_paused = false;
    capture_mouse(false);
    menu_paused = false;
    pads_wait_release = true;   // the press that got here stays out of the next title
    set_frame_advance(false);   // (a pause ends: the thread stops)
    state_shot_slot = 0;        // a save on its way is dropped with its machine
    state_saving = false;
    state_key.clear();
    state_dir.clear();
    snap_dir.clear();           // (rolling snapshots: mark_state starts them again)
    snap_list_stale = true;
    if (!relaunch) {            // a relaunch goes on replaying (boot: start_replay)
        replaying = false;
        replay_path.clear();
    }
    emu_thread.stop();
    pusher_sync.lag_stop();   // (the render thread, before the RAM goes)
    if (sys.hw || sys.exec->ram) {
        vkDeviceWaitIdle(device);
        nv2a_renderer.attach_guest_ram(nullptr, 0);   // detach before the RAM goes
    }
    gpu_attached = false;
    sys.shutdown();
    // Nothing of this machine outlives it (doc/design/cpu-jit.md, "Machine
    // lifetime"): the renderer was reset above; the pusher hook pointed
    // into the machine; the audio sink drops what the machine queued.
    pusher_sync = systems::xbox::PusherSync();
    audio_reset_sink();
    sys = systems::xbox::XboxSystem();
    title_disk.disk.reset();   // after the machine that read it
    title_disk.file.close();
    title_disk.generated = systems::xbox::XkernelDisk();
    nbox = std::make_unique<systems::xbox::NboxkrnlState>();
    boot_mode = systems::xbox::BootMode::None;
    state = AppState::Menu;
    stop_rumble();
    for (auto& m : mappers) m.reset();
    for (bool& c : port_connected) c = false;
    paused = false;
    media.reset();
    power.reset();
    discs = frontend::DiscSet{};
    ui.power_no_answer = false;
    ui.focus_search = true;
    SDL_SetWindowTitle(window, "Xermu " XERMU_VERSION);
    // The title's own settings go with it, once its machine is gone (no
    // AV pack swap or notice for a machine that is stopping).
    if (!relaunch) {
        session_stashed = false;
        profile_end();
    }
}

void App::apply_system_settings(systems::xbox::BootConfig& cfg) const {
    // During networked play the fairness-locked settings are at their
    // fair values (settings_class.hpp).
    const frontend::Settings settings = networked_play() ? frontend::fair_settings(this->settings) : this->settings;
    if (!device_threads_env) cfg.options.device_threads = settings.device_threads;
    // Deterministic: a replay reaches the same point.
    if (record_wanted() || !replay_armed.empty()) cfg.options.device_threads = false;
    if (!port_devices_env) cfg.options.port_devices = frontend::port_devices_spec(settings.port_devices);
    if (!network_env)
        cfg.options.network = settings.network_nat ? systems::xbox::NetworkMode::Nat : systems::xbox::NetworkMode::Off;
    if (!title_updates_env)
        cfg.title_updates = settings.title_updates_allow ? xbe::TitleUpdatePolicy::Allow
                                                         : xbe::TitleUpdatePolicy::Block;
    cfg.eeprom_path = settings.eeprom_path;
    if (cfg.hdd_path.empty()) cfg.hdd_path = settings.hdd_image;   // --hdd wins
    cfg.hdd_raw = hdd_format_cli.empty() ? settings.hdd_raw : hdd_format_cli == "raw";
    cfg.hdd_dir = hdd_dir_cli.empty() ? settings.hdd_dir : hdd_dir_cli;
    if (cfg.dashboards.empty()) {   // --dashboard wins
        cfg.dashboards = settings.dashboards;
        cfg.dashboard_choice = settings.dashboard;
    }
    cfg.eeprom_key_path = settings.eeprom_key_path;
    cfg.cert_key_from_bios = settings.cert_key_from_bios;   // opt-in (bios_cert_key.hpp)
    cfg.mac = settings.mac;   // the built-in EEPROM's (an imported one keeps its own)
    cfg.audio_mode = settings.audio_mode;
    cfg.region_follow_title = settings.region_follow_title;
    cfg.language = frontend::kLanguages[std::max(frontend::language_index(settings.language), 0)].value;
    // Video modes (EEPROM VideoFlags): a dashboard's saved choice wins
    // unless the override is on (load_eeprom; guest kernels read the
    // same EEPROM).
    cfg.video_flags = frontend::video_flags_to_apply(settings.video_modes, settings.video_override);
    cfg.video_flags_override = settings.video_override;
    // The video standard (Auto: the imported EEPROM's, else NTSC-M).
    if (!systems::xbox::video_standard_from_name(settings.video_standard.c_str(), cfg.options.video_standard))
        cfg.options.video_standard = systems::xbox::VideoStandard::Auto;
    cfg.options.pal60 = settings.pal60;
    // Fast disc loading: instant IDE timing, never with the network on
    // (online fairness; xbox_setup forces accurate then as well).
    if (cfg.options.network != systems::xbox::NetworkMode::Off) cfg.options.ide_timing = systems::xbox::IdeTiming::Accurate;
    else if (settings.fast_disc) cfg.options.ide_timing = systems::xbox::IdeTiming::Instant;
    if (cfg.dvd_path.empty()) cfg.dvd_path = settings.dvd_path;   // --dvd wins
    if (frontend::ram_size_supported(settings.ram_mb))
        cfg.options.ram_size = uint32_t(settings.ram_mb) << 20;
    {   // the AV pack in the port (the kernel reads it when it starts)
        const int pack = frontend::av_pack_index(settings.av_pack);
        cfg.options.av_pack = frontend::kAvPacks[pack < 0 ? 0 : pack].smc;
    }
    if (!systems::xbox::parse_board(settings.board.c_str(), cfg.board)) cfg.board = systems::xbox::Board::Auto;
    cfg.options.video_encoder_custom = settings.video_encoder != "board";
    cfg.options.video_encoder = settings.video_encoder == "focus"      ? systems::xbox::VideoEncoder::Focus
                                : settings.video_encoder == "xcalibur" ? systems::xbox::VideoEncoder::Xcalibur
                                                                       : systems::xbox::VideoEncoder::Conexant;
}

void App::start_emu() {
    if (state != AppState::Starting) gpu_attached = false;
    if (nv2a_renderer.device && sys.hw) {
        // The RAM first: a mirror needs the GLSL parser, whose pipeline
        // build then starts (and is waited for with the others).
#ifdef _WIN32
        const int ram_fd = -1;
        void* const ram_section = sys.exec->fastmem_window.section;   // zero-copy import
#else
        const int ram_fd = sys.exec->fastmem_window.memfd;   // zero-copy import
        void* const ram_section = nullptr;
#endif
        if (state != AppState::Starting) {
            // The push buffer parser setting applies per machine: the one it
            // was built with (a relaunch's title has its own at its start).
            if (!nv2a_renderer.pusher_mode_env)
                systems::xbox::Nv2aVkRenderer::pusher_mode_from_name(started_with.pusher.c_str(), nv2a_renderer.pusher_mode);
            gpu_attached = nv2a_renderer.attach_guest_ram(sys.exec->phys, sys.hw->ram_size, ram_fd, ram_section);
            if (gpu_attached) nv2a_renderer.set_ram_watch(systems::xbox::Nv2aTexCache::ram_watch_of(*sys.exec));
            if (gpu_attached && !nv2a_renderer.pipelines_ready()) {
                log("[ui] Waiting for the GPU shaders to compile");
                state = AppState::Starting;
                return;
            }
        }
        if (gpu_attached && !nv2a_renderer.wait_pipelines()) {
            ui.error("The title could not be started",
                     "The graphics driver failed to compile the GPU shaders (see the log).");
            stop_title();
            return;
        }
    }
    state = AppState::Running;
    run_started = std::chrono::steady_clock::now();
    // Controller ports as routed now (before the guest enumerates USB).
    const int npads = int(gamepads.size());
    for (int p = 0; p < device::usb::XBOX_PAD_PORTS; ++p) {
        const frontend::PortRoute r = frontend::route_port(settings.ports[size_t(p)], p, npads);
        systems::xbox::xbox_pad_set_connected(sys.hw, p, r.connected);
        port_connected[p] = r.connected;
    }
    // The GPU renderer's pusher becomes the push buffer's only consumer.
    if (gpu_attached) {
        sys.hw->nv2a.gpu_pusher = true;
        pusher_sync.install(nv2a_renderer, sys.hw->nv2a, &gpu_lock);
        pusher_sync.end_slice_user = sys.exec.get();
        pusher_sync.end_slice = [](void* u) { static_cast<Executor*>(u)->request_exit(); };
        pusher_sync.install_write_flush(*sys.exec);
        pusher_sync.install_lag(sys.hw->events, &sys.hw->device_time);   // (XERMU_GPU_MODEL=sync: off)
        sys.hw->nv2a_save = pusher_sync.save_link();   // (save states: the PGRS section)
    }
    // A read waiting for an archive member's decoding ends at a stop.
    vfs::set_wait_abort([this] { return emu_thread.stopping(); });
    emu_thread.frame_hook = &App::latch_display;   // (the window's frame: EmuThread::request_frame_hook)
    emu_thread.frame_hook_user = this;
    mark_state();   // save states: the boot as it is now, and a load asked for
    emu_thread.start(&sys, nbox.get(), boot_mode);
}

// The display latch (Nv2aVkRenderer::latch_display): the display state
// under the renderer lock, then the framebuffer and overlay out of guest
// RAM without it (a page the GPU will write waits for the render thread's
// jobs there, and they take the lock).  On the emulation thread, asked for
// once a window frame (request_frame_hook), or on the window thread with
// the emulation thread not running.  One at a time: a latch asked for
// while another runs is left out.
void App::latch_display(void* user) {
    App& a = *static_cast<App*>(user);
    static std::mutex one;
    std::unique_lock<std::mutex> only(one, std::try_to_lock);
    if (!only.owns_lock() || !a.sys.hw || !a.nv2a_renderer.guest_ram) return;
    {
        systems::xbox::RendererLock g(&a.gpu_lock);
        systems::xbox::update_display(a.nv2a_renderer, a.sys.hw->nv2a, /*copy_ram=*/false);
        a.nv2a_renderer.sync_ram_to_gpu();
    }
    a.nv2a_renderer.copy_latched_ram();
}

void App::post(std::function<void(systems::xbox::XboxSystem&)> fn) {
    emu_thread.post(std::move(fn));
    end_guest_slice();
}

void App::end_guest_slice() {
    if (boot_mode != systems::xbox::BootMode::Hle && boot_mode != systems::xbox::BootMode::None && sys.exec) sys.exec->request_exit();
}

void App::apply_display() {
    const bool pal = sys.hw && sys.hw->video_standard == systems::xbox::VideoStandard::PalI;
    nv2a_renderer.set_present_params(systems::xbox::present_params_for(settings.display_preset, settings.display_custom, pal),
                                     console_widescreen);
}

void App::set_paused(bool on) {
    if (state != AppState::Running || on == paused) return;
    paused = on;
    if (on) { emu_thread.pause(); capture_mouse(false); stop_rumble(); }
    else emu_thread.resume();
    log(on ? "[ui] Paused" : "[ui] Resumed");
}

bool App::boot(const Launch& l, bool relaunch) {
    if (l.kind == Launch::Kind::Lle && !relaunch && !bios_files_ready(l)) return false;   // asks first
    cancel_library_scan();   // the title's disc reads come first
    // A relaunch goes on recording: its guest time counts on from the
    // machine before (as xermu_capture counts it).
    const uint64_t rec_ticks = relaunch && sys.hw ? rec_base_ticks + sys.hw->device_time : 0;
    stop_title(relaunch);
    rec_base_ticks = rec_ticks;
    rec_posted = device::usb::XboxPadInput{};
    {
        std::lock_guard<std::mutex> lock(rec_mtx);
        rec_dirty = false;
    }
    if (!relaunch) {
        // A recording's boot time is fixed (XERMU_BOOT_TIME) and in its
        // header; a replay starts with the recording's.
        const bool replay = !replay_armed.empty() && load_replay();
        const bool fixed = replay ? !replay_script.boot_time.empty() : record_wanted();
        if (rec_set_boot_time || (fixed && !getenv("XERMU_BOOT_TIME"))) {
            rec_set_boot_time = fixed;
            const std::string t = replay ? replay_script.boot_time : std::to_string(time(nullptr));
            set_env("XERMU_BOOT_TIME", fixed ? t.c_str() : nullptr);
        }
        // A save state's load (load_state): the state's boot time, unless
        // the environment sets one of its own.
        if (!state_pending.empty() && !state_pending_boot.empty() && (rec_set_boot_time || !getenv("XERMU_BOOT_TIME"))) {
            rec_set_boot_time = true;
            set_env("XERMU_BOOT_TIME", state_pending_boot.c_str());
        }
    }
    const size_t first_line = log_lines.size();
    // A restart starts from the launch's own configuration, so settings
    // changed since (DVD drive, fast disc loading, ...) take effect.
    const systems::xbox::BootConfig base = l.has_base ? l.base : l.cfg;
    systems::xbox::BootConfig cfg = relaunch ? l.cfg : base;   // a relaunch: the running machine's
    // A start by the user: the per-game settings of the XBE it runs
    // (profiles.hpp), read from its certificate before the machine is
    // built from the settings.  A relaunch (XLaunchNewImage, a dashboard
    // starting a game, a quick reboot) is the same console: its hardware
    // stays as built, and the title it starts is known once it is loaded.
    bool title_known = relaunch;
    if (!relaunch) {
        uint32_t tid = 0;
        std::string name;
        title_known = launch_title_id(cfg, tid, name);
        if (!title_known && l.title_id) {   // a restart: the ID its XBE had when it loaded
            tid = l.title_id;
            name = l.title;
            title_known = true;
        }
        if (title_known) profile_begin(tid, name);
        apply_system_settings(cfg);
        cert_key_files(cfg, l.kind == Launch::Kind::Lle);
        blocked_relaunches = 0;
    }
    title_update_blocks_seen = 0;
    state_opts = cfg.options;   // (the save-state key's)
    // Boot messages also go to the log file / console, when on.
    auto log_fn = [&](const char* msg) { log(msg); xlog::print(xlog::Level::info, "%s\n", msg); };
    bool ok = false;
    switch (l.kind) {
    case Launch::Kind::None: break;
    case Launch::Kind::Hle:
        ok = systems::xbox::boot_hle(sys, cfg, log_fn);
        boot_mode = systems::xbox::BootMode::Hle;
        break;
    case Launch::Kind::Auto:
        boot_mode = systems::xbox::auto_boot(sys, cfg, *nbox, log_fn);
        ok = boot_mode != systems::xbox::BootMode::None;
        break;
    case Launch::Kind::Lle:
        ok = systems::xbox::boot_lle(sys, cfg, log_fn) && attach_hdd(cfg, true, log_fn);
        boot_mode = systems::xbox::BootMode::Lle;
        break;
    case Launch::Kind::LleKernel:
        ok = systems::xbox::boot_xkernel(sys, cfg, log_fn);
        boot_mode = systems::xbox::BootMode::LleKernel;
        // The user's disk image, else a formatted hard disk for the
        // title's drives (E:, the caches), as xermu_capture gives it.
        ok = ok && attach_hdd(cfg, false, log_fn);
        break;
    case Launch::Kind::Nboxkrnl:
        cfg.kernel_path = cfg.nboxkrnl_path;   // boot_nboxkrnl_system loads kernel_path
        ok = systems::xbox::boot_nboxkrnl_system(sys, cfg, *nbox, log_fn);
        boot_mode = systems::xbox::BootMode::Nboxkrnl;
        break;
    }
    if (!ok) {
        // What the boot path logged says why: show its last lines.
        std::string why;
        const size_t from = std::max(std::min(first_line, log_lines.size()),
                                     log_lines.size() > 8 ? log_lines.size() - 8 : size_t(0));
        for (size_t i = from; i < log_lines.size(); ++i) why += log_lines[i] + "\n";
        if (why.empty()) why = "No details were logged.\n";
        const std::string& file = !cfg.xbe_path.empty()  ? cfg.xbe_path
                                  : !cfg.xiso_path.empty() ? cfg.xiso_path
                                  : !cfg.bios_path.empty() ? cfg.bios_path : cfg.kernel_path;
        if (!file.empty()) why = "File: " + file + "\n\n" + why;
        log("[ui] Boot failed (see the log)");
        ui.error("The title could not be started", why);
        stop_title();
        return false;
    }
    if (!relaunch) {
        last = l;
        last.cfg = cfg;   // with the settings it started with (relaunches keep them)
        last.base = base;
        last.has_base = true;
        started_with = settings;   // Restart settings changed from these are pending
    }
    // A relaunch into another title (or a start whose XBE could not be read
    // before, as an archive not yet decoded): the loaded XBE's settings
    // take over for what applies at once (presentation, volume, bindings);
    // the machine keeps its hardware, and its other values show as
    // pending a restart.  An XBE without a title ID has none.
    // Restart then starts the session's title, as a power cycle does: a
    // relaunched title's own console values wait for a start of it (the
    // session's layers are kept for what Restart builds), while a start's
    // wait for Restart, which reuses the ID loaded here.
    if ((relaunch || !title_known) && sys.xbe_info.valid &&
        (relaunch || sys.xbe_info.title_id) && sys.xbe_info.title_id != profiles.title_id) {
        if (relaunch && !session_stashed) {
            session_profile = profiles;
            session_stashed = true;
        }
        profile_begin(sys.xbe_info.title_id, sys.xbe_info.title);
        if (session_stashed && profiles.title_id == session_profile.title_id) session_stashed = false;   // back
    }
    if (!relaunch && sys.xbe_info.valid) {
        last.title_id = sys.xbe_info.title_id;
        last.title = sys.xbe_info.title;
    }
    // A modified XBE (patched code) goes online only with a warning:
    // other players run the original (online_session.hpp).
    ui.modified_xbe = false;
    ui.modified_xbe_detail.clear();
    if (l.kind != Launch::Kind::Lle && !cfg.xbe_path.empty() && cfg.xiso_path.empty()) {
        const xbe::XbeIntegrity integrity = xbe::check_xbe_integrity(cfg.xbe_path);
        ui.modified_xbe = integrity.modified;
        ui.modified_xbe_detail = integrity.detail;
        if (integrity.modified && cfg.options.network != systems::xbox::NetworkMode::Off) {
            log(("[ui] Going online with a modified XBE (" + integrity.detail +
                 "): other players run the original game").c_str());
            ui.notify("Modified XBE online: other players may see it misbehave");
        }
    }
    // A converted image the title reads stays in the conversion cache.
    vfs::cci_cache_keep(l.chosen().empty() ? std::string() : l.converted);
    // The disc in the drive and its set (Next disc): under HLE the XISO
    // or the title's folder (D:), else the drive's image.  None when the
    // HLE boot left the drive empty (a dashboard given a disc it cannot
    // read, or with no disc).
    const bool hle_empty_drive = boot_mode == systems::xbox::BootMode::Hle && !sys.hle_heap.fs.dvd_medium();
    disc_path = hle_empty_drive ? std::string()
                : boot_mode != systems::xbox::BootMode::Hle ? cfg.dvd_path
                : !l.chosen().empty()        ? l.chosen()   // (not its converted image)
                : !cfg.xiso_path.empty()     ? cfg.xiso_path
                : !cfg.media_dir.empty()     ? cfg.media_dir
                : cfg.xbe_path.empty()       ? std::string()
                : frontend::path_to_utf8(frontend::path_from_utf8(cfg.xbe_path).parent_path());
    discs.reset(disc_path);
    if (!discs.empty()) log(("[ui] Disc set: " + discs.label() + ", " + std::to_string(discs.discs.size()) + " discs").c_str());
    // The console's widescreen setting as the title starts with it (the
    // EEPROM's VideoFlags, after the Video modes setting): the Auto
    // display aspect of SD modes.
    {
        uint32_t vf = 0;
        if (boot_mode == systems::xbox::BootMode::Hle && !sys.eeprom.imported) vf = sys.hle_heap.video_flags;
        else if (boot_mode == systems::xbox::BootMode::Hle) memcpy(&vf, sys.eeprom.raw + systems::xbox::XboxEeprom::USER + 0x34, 4);
        else if (sys.hw) memcpy(&vf, sys.hw->smbus.eeprom.data + systems::xbox::XboxEeprom::USER + 0x34, 4);
        console_widescreen = ((vf >> 16) & uint32_t(frontend::kVideoFlagWidescreen)) != 0;
    }
    start_replay(relaunch);   // (before the machine runs: its first change may be due at once)
    start_emu();
    apply_display();   // Authentic's NTSC / PAL look follows the standard in effect
    title.clear();
    if (!sys.xbe_info.title.empty()) title = sys.xbe_info.title;
    else if (!cfg.xbe_path.empty()) title = frontend::make_entry(cfg.xbe_path).title;
    else if (!cfg.xiso_path.empty()) title = frontend::make_entry(l.chosen().empty() ? cfg.xiso_path : l.chosen()).title;
    else title = l.kind == Launch::Kind::Lle ? "BIOS" : "Xbox";
    // Recent: an XBE, or an XISO booted directly (the disc chosen, not the
    // image converted from it).
    const std::string recent_path = l.cfg.xiso_path.empty() ? l.cfg.xbe_path
                                    : !l.cfg.xbe_path.empty() ? std::string()
                                    : !l.chosen().empty()     ? l.chosen() : l.cfg.xiso_path;
    if (!relaunch && !recent_path.empty()) {
        frontend::settings_add_recent(settings, recent_path);
        frontend::settings_played(settings, recent_path, int64_t(std::time(nullptr)));
        play_path = recent_path;
        // (Started from its converted image: read there, not from the
        // archive, which this thread would decode whole for the header.)
        learn_title(recent_path, !l.chosen().empty() && recent_path == l.chosen() ? l.converted : std::string());
        resolve_recent();
        save_settings();
    }
    if (!relaunch && record_wanted()) start_recording(cfg);
    std::string caption = "Xermu \xe2\x80\x94 " + title;
    if (recorder.on()) caption += " \xe2\x80\x94 recording input (deterministic)";
    SDL_SetWindowTitle(window, caption.c_str());
    log(("[ui] Started " + title).c_str());
    ui.show_settings = false;
    // Fullscreen: the title starts as after a click into it (mouse
    // captured, so the menu bar is hidden).
    if (!relaunch && (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN)) capture_mouse(true);
    // Under HLE the XBE's folder (or media_dir) is D: unless an XISO is.
    {
        const bool folder_is_d = boot_mode == systems::xbox::BootMode::Hle && cfg.xiso_path.empty() && !cfg.xbe_path.empty();
        const std::filesystem::path d = !cfg.media_dir.empty() ? frontend::path_from_utf8(cfg.media_dir)
                                                               : frontend::path_from_utf8(cfg.xbe_path).parent_path();
        title_watch.reset(folder_is_d, folder_is_d && frontend::folder_has_only_xbes(d));
        watch_dev_based = false;
    }
    return true;
}

void App::set_env(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

std::string App::video_modes_args(const frontend::Settings& s) {
    std::string a = s.video_modes ? " --video-modes '" + frontend::video_modes_list(s.video_modes) + "'" : std::string();
    return s.video_override ? a + " --video-override" : a;
}

bool App::load_replay() {
    replay_script = frontend::InputScript{};
    std::string err;
    if (replay_script.load(replay_armed.c_str(), err)) return true;
    ui.notify("Not replayed: " + err);
    log(("[ui] Not replayed: " + err).c_str());
    replay_armed.clear();
    return false;
}

void App::start_replay(bool relaunch) {
    if (!relaunch) {
        if (replay_armed.empty()) return;
        replay_path = replay_armed;
        replay_armed.clear();   // once: Replay input... again for another start
        replaying = true;
        ui.notify("Replaying " + frontend::input_tools_file_name(replay_path) + " into controller 1 (device threads off)");
        log(("[ui] Replaying " + replay_path + " into controller 1 (device threads off, deterministic)").c_str());
    }
    if (!replaying || !sys.hw) return;
    replay_posted = false;   // work queued on the machine before is gone
    // The script's sets at their device ticks (device events), on this
    // machine from its time 0 on: after a relaunch, the time of the machines
    // before counts on (as xermu_capture replays).
    replay.start(replay_script, sys.hw->events, sys.hw->pads[0], systems::xbox::DEVICE_TICKS_PER_SECOND, rec_base_ticks);
}

void App::start_recording(const systems::xbox::BootConfig& cfg) {
    const std::string launched = !cfg.xiso_path.empty() ? cfg.xiso_path : cfg.xbe_path;
    std::string stem;
    if (!record_armed.empty()) {   // Record input to...: this start's file
        stem = record_armed;
        record_armed.clear();
        if (stem.size() > 4 && stem.compare(stem.size() - 4, 4, ".txt") == 0) stem.resize(stem.size() - 4);
    } else if (record_env && record_env_value != "1") {
        stem = record_env_value;
        if (stem.size() > 4 && stem.compare(stem.size() - 4, 4, ".txt") == 0) stem.resize(stem.size() - 4);
    } else {
        std::error_code ec;
        std::filesystem::create_directories(frontend::path_from_utf8(frontend::input_record_dir()), ec);
        stem = frontend::input_record_dir() + "/" + frontend::input_record_name(launched);
    }
    const std::string path = frontend::input_record_unused_path(stem);
    char date[32];
    const time_t now = time(nullptr);
    strftime(date, sizeof date, "%Y-%m-%d %H:%M:%S", localtime(&now));
    const char* boot_time = getenv("XERMU_BOOT_TIME");
    const char* gpu_model = getenv("XERMU_GPU_MODEL");
    const char* ide = sys.hw && sys.hw->ide_timing == systems::xbox::IdeTiming::Instant ? "instant" : "accurate";
    const std::string pusher = systems::xbox::Nv2aVkRenderer::pusher_mode_name(nv2a_renderer.pusher_mode);
    std::string h = "# Xermu input recording: controller 1, T:B=V from guest ms T on (frontend/input_script.hpp)\n";
    h += "# title: " + title + " (" + launched + ")\n";
    h += std::string("# xermu: ") + XERMU_VERSION + ", recorded " + date + "\n";
    const std::string ram = std::to_string(sys.hw ? sys.hw->ram_size >> 20 : 64);
    const std::string av = started_with.av_pack == "rf" ? "rfu" : started_with.av_pack;
    const std::string& board = started_with.board;   // (auto resolves the same again)
    h += std::string("# settings: device threads off, GPU model ") + (gpu_model ? gpu_model : "sync") +
         ", pusher " + pusher + ", IDE timing " + ide + ", RAM " + ram + " MB, AV pack " + av +
         ", video standard " + started_with.video_standard + ", boot time " + (boot_time ? boot_time : "host") + "\n";
    // The console's MAC and certificate key, as this title started with them
    // (xermu_capture keeps the fixed MAC and the zero key otherwise).
    const char* mac_env = getenv("XERMU_MAC");
    const char* cert_env = getenv("XERMU_CERT_KEY_BIOS");
    const char* bios_env = getenv("XERMU_KEY_BIOS");
    const bool cert_bios = started_with.cert_key_from_bios || (cert_env && !strcmp(cert_env, "1"));
    const std::string key_bios = !cfg.key_bios_path.empty() ? cfg.key_bios_path
                                 : bios_env && *bios_env    ? std::string(bios_env)
                                                            : cfg.bios_path;
    const frontend::ReplayConsole rc =
        frontend::replay_console(cfg.eeprom_path.empty() ? frontend::effective_console_mac(started_with.mac, mac_env) : "",
                                 cert_bios, key_bios, cfg.mcpx_path, cfg.rc4_key_path);
    h += std::string("# replay: XERMU_DEVICE_THREADS=0 XERMU_BOOT_TIME=") + (boot_time ? boot_time : "") +
         (gpu_model ? std::string(" XERMU_GPU_MODEL=") + gpu_model : std::string()) + " XERMU_PUSHER=" + pusher + rc.env +
         " xermu_capture --step-size 4000000 --ide-timing " + ide + " --ram " + ram + " --board " + board + " --av-pack " + av +
         " --video-standard " + started_with.video_standard + video_modes_args(started_with) + rc.args +
         " --input-script <this file> '" + launched + "'\n";
    if (!recorder.open(path, h)) {
        ui.notify("Cannot record input to " + path);
        log(("[ui] Cannot record input to " + path).c_str());
        return;
    }
    ui.notify("Recording controller 1 to " + path + " (device threads off)");
    log(("[ui] Recording controller 1 to " + path + " (device threads off, deterministic)").c_str());
}

void App::watch_title() {
    if (!sys.hw || paused) return;
    systems::xbox::XboxHardware& hw = *sys.hw;
    const uint64_t dev = std::atomic_ref<uint64_t>(hw.device_time).load(std::memory_order_relaxed);
    if (!watch_dev_based || dev < watch_dev_base) { watch_dev_base = dev; watch_dev_based = true; }
    const double secs = double(dev - watch_dev_base) / double(systems::xbox::DEVICE_TICKS_PER_SECOND);
    const uint32_t frames = std::atomic_ref<uint32_t>(hw.nv2a.diag_scanouts).load(std::memory_order_relaxed) +
                            std::atomic_ref<uint32_t>(hw.nv2a.diag_overlay_frames).load(std::memory_order_relaxed);
    const uint32_t misses = boot_mode == systems::xbox::BootMode::Hle ? sys.hle_heap.fs.dvd_misses() : 0;
    alert_title(secs, misses);
    switch (title_watch.check(secs, frames, misses)) {
    case frontend::TitleWatch::Notice::None: break;
    case frontend::TitleWatch::Notice::MissingData: {
        const std::string first = sys.hle_heap.fs.first_dvd_miss();
        xlog::print(xlog::Level::warning, "[ui] %s can't find its data: %s and %u other file(s) missing on D:%s\n",
                    title.empty() ? "The title" : title.c_str(), first.c_str(), misses - 1,
                    title_watch.lone_xbe ? " (its folder holds only .xbe files)" : "");
        log(("[ui] Missing on D: " + first).c_str());
        ui.notify("The title can't find " + first + ": load its complete folder or its XISO");
        break;
    }
    case frontend::TitleWatch::Notice::NoPicture: {
        char msg[160];
        snprintf(msg, sizeof msg, "No picture after %.0f s of emulated time: the log may say why",
                 frontend::TitleWatch::kNoPictureSeconds);
        xlog::print(xlog::Level::warning, "[ui] %s: %s (%u scanout/overlay frames)\n",
                    title.empty() ? "The title" : title.c_str(), msg, frames);
        log((std::string("[ui] ") + msg).c_str());
        ui.notify(msg);
        break;
    }
    }
}

frontend::StopFacts App::stop_facts() {
    frontend::StopFacts f;
    f.title = title;
    f.eip = emu_thread.halt_eip();
    f.eax = emu_thread.halt_eax();
    f.modified_xbe = ui.modified_xbe;
    f.modified_detail = ui.modified_xbe_detail;
    f.log_path = ui.log_file_path;
    if (boot_mode == systems::xbox::BootMode::Hle) {
        f.firmware_return = sys.hle_heap.relaunch.firmware_return;
        f.failed_opens = sys.hle_heap.fs.recent_failed_opens();
        if (!sys.hle_heap.xbe_digest_failure.empty()) {   // also an XBE in an image or archive
            f.modified_xbe = true;
            f.modified_detail = sys.hle_heap.xbe_digest_failure;
        }
        if ((f.unhandled = sys.hle_heap.seh_parked.fatal.load(std::memory_order_acquire))) {
            const xbe::SehParked::Stop st = sys.hle_heap.seh_parked.first();
            f.exception_code = st.code;
            f.exception_address = st.address;
        }
        if (title_watch.folder_is_d && (f.missing_files = sys.hle_heap.fs.dvd_misses()))
            f.first_missing = sys.hle_heap.fs.first_dvd_miss();
    }
    return f;
}

void App::show_stop(const frontend::StopFacts& f) {
    if (f.missing_files) {
        xlog::print(xlog::Level::warning, "[ui] stopped after %u missing file(s) on D:, first %s\n",
                    f.missing_files, f.first_missing.c_str());
        title_watch.told_missing = title_watch.told_no_picture = true;
    }
    const frontend::StopMessage m = frontend::explain_stop(f);
    std::string flat = m.text;
    for (size_t i; (i = flat.find("\n\n")) != std::string::npos;) flat.replace(i, 2, " | ");
    log(("[ui] " + m.title + ": " + flat).c_str());
    xlog::print(xlog::Level::warning, "[ui] %s: %s\n", m.title.c_str(), flat.c_str());
    ui.error(m.title, m.text);
}

void App::alert_title(double secs, uint32_t misses) {
    if (boot_mode != systems::xbox::BootMode::Hle) return;
    const uint32_t parked = sys.hle_heap.seh_parked.count.load(std::memory_order_acquire);
    if (parked > alert_parked_seen) {
        const xbe::SehParked::Stop st = sys.hle_heap.seh_parked.first();
        const std::string line = frontend::parked_thread_line(st.what, st.code, st.address, parked - 1);
        if (alert_parked_seen == 0) {
            log(("[ui] " + line).c_str());
            xlog::print(xlog::Level::warning, "[ui] %s\n", line.c_str());
        }
        ui.alert("thread", line);
        alert_parked_seen = parked;
    }
    if (misses > alert_misses_seen && secs >= kMissAlertSeconds) {
        const std::string line = frontend::missing_files_line(sys.hle_heap.fs.first_dvd_miss(), misses);
        if (alert_misses_seen == 0) {
            log(("[ui] " + line).c_str());
            xlog::print(xlog::Level::warning, "[ui] %s\n", line.c_str());
        }
        ui.alert("missing", line);
        alert_misses_seen = misses;
    }
}

void App::relaunch() {
    if (last.kind != Launch::Kind::Hle && last.kind != Launch::Kind::Auto) return;
    // A quick reboot keeps the pages the title persisted and its saved
    // frame buffer (the next title's loading screen), and any reboot the
    // EEPROM's user settings; nothing else.
    systems::xbox::RelaunchPlan plan = systems::xbox::plan_relaunch_carrying(sys.hle_heap, *sys.exec, last.cfg, sys.hw->board);
    sys.hle_heap.relaunch.pending = false;
    log(plan.message.c_str());
    if (!plan.ok) {
        state = AppState::Halted;
        capture_mouse(false);
        frontend::StopFacts f = stop_facts();
        f.kind = frontend::StopFacts::Kind::LaunchMissing;
        f.launch_target = xbe::launch_path_to_nt(sys.hle_heap.relaunch.raw_launch_path());
        show_stop(f);
        return;
    }
    if (plan.blocked) {
        // The disc image may ask again: stop going round.
        if (++blocked_relaunches > 3) {
            log("[ui] The title keeps relaunching into its update: stopped");
            state = AppState::Halted;
            capture_mouse(false);
            ui.error("The title could not restart",
                     "It keeps relaunching into a title update, which is blocked "
                     "(Settings > Patches > Title updates).");
            return;
        }
        ui.notify("Title update blocked: started the disc version");
    } else {
        blocked_relaunches = 0;
    }
    Launch l = last;
    l.kind = Launch::Kind::Hle;
    l.cfg = plan.cfg;
    boot(l, true);
}

void App::set_eeprom(const std::string& path, bool key) {
    (key ? settings.eeprom_key_path : settings.eeprom_path) = path;
    save_settings();
    const frontend::EepromSummary e = frontend::describe_eeprom(settings.eeprom_path, settings.eeprom_key_path);
    std::string msg;
    if (key) msg = "EEPROM key set: security section " + e.security;
    else if (!e.loaded) msg = "EEPROM not usable: " + e.error;
    else msg = "EEPROM set: serial " + e.serial + ", MAC " + e.mac +
               (e.factory_ok && e.user_ok ? ", checksums ok" : ", checksum BAD");
    ui.notify(msg);
    log(("[ui] " + msg).c_str());
}

bool App::launch_xbe(const std::string& path) {
    if (converting_on() && systems::xbox::media::converts_to_cci(path)) {
        Launch l;
        l.kind = Launch::Kind::Hle;
        start_convert(path, l);
        return true;
    }
    if (vfs::needs_unpack(path)) { start_unpack(path); return true; }
    Launch l;
    l.kind = Launch::Kind::Hle;
    if (vfs::is_disc_path(path)) l.cfg.xiso_path = path;
    else l.cfg.xbe_path = path;
    return boot(l);
}

void App::start_unpack(const std::string& path) {
    cancel_library_scan();
    cancel_unpack();
    if (unpack_thread.joinable()) unpack_thread.detach();   // a cancelled one ends at its next file
    unpack_keep.reset();
    unpack_path = path;
    unpack_job = std::make_shared<UnpackJob>();
    ui.unpack = {};
    ui.unpack.active = true;
    ui.unpack.title = path;
    for (const frontend::TitleEntry& e : library)
        if (e.path == path) { ui.unpack.title = e.title; break; }
    if (state != AppState::Menu) show_library();   // over a title: paused under the window
    log(("[ui] Unpacking " + path + " into the disc cache").c_str());
    unpack_thread = std::thread([job = unpack_job, path] {
        std::string err;
        // A game folder that cannot be a disc: said before anything decodes
        // (on the listing unpack holds).
        job->status.check = [](const std::string& folder, std::string& e) {
            return systems::xbox::media::check_disc_folder(folder, e, vfs::Access::Random);
        };
        const bool ok = vfs::unpack(path, job->status, err);
        job->err = err;
        job->state.store(ok ? 1 : 2, std::memory_order_release);
    });
}

void App::cancel_unpack() {
    if (unpack_job) unpack_job->status.cancel = true;
}

void App::poll_unpack() {
    if (!unpack_job) { ui.unpack.active = false; return; }
    const int st = unpack_job->state.load(std::memory_order_acquire);
    if (st == 0) {
        std::string ident;
        {
            std::lock_guard<std::mutex> lock(unpack_job->status.m);
            ident = unpack_job->status.ident;
        }
        uint64_t done = 0, total = 0;
        if (!ident.empty() && vfs::decode_progress(ident, done, total)) {
            ui.unpack.done = done;
            ui.unpack.total = total;
        }
        ui.unpack.active = !unpack_job->status.cancel.load();
        return;
    }
    if (unpack_thread.joinable()) unpack_thread.join();
    const bool cancelled = unpack_job->status.cancel.load();
    const std::string err = unpack_job->err;
    std::shared_ptr<UnpackJob> job = std::move(unpack_job);
    ui.unpack.active = false;
    if (cancelled) { log("[ui] Unpacking cancelled"); return; }
    if (st == 2) {
        ui.error("The title could not be unpacked", err);
        return;
    }
    Launch l;
    l.kind = Launch::Kind::Hle;
    if (vfs::is_disc_path(unpack_path)) l.cfg.xiso_path = unpack_path;
    else l.cfg.xbe_path = unpack_path;
    boot(l);
    unpack_keep = std::move(job);   // the rest decodes on while the title runs
}

void App::start_convert(const std::string& path, const Launch& l) {
    cancel_library_scan();
    cancel_convert();
    vfs::CacheFormat fmt = vfs::CacheFormat::Cci;
    vfs::cache_format_from_name(settings.convert_format, fmt);
    convert_launch = l;
    convert_launch.source = path;
    convert_job = std::make_shared<ConvertJob>();
    convert_started = {};
    ui.convert = {};
    ui.convert.active = true;
    ui.convert.title = path;
    for (const frontend::TitleEntry& e : library)
        if (e.path == path) { ui.convert.title = e.title; break; }
    ui.convert.format = fmt == vfs::CacheFormat::Cso ? "CSO" : fmt == vfs::CacheFormat::Xiso ? "XISO" : "CCI";
    // Opened during play (a dropped file, Open XISO): the library comes up
    // over the title (pausing it) under the Converting window.
    ui.convert.replaces = state != AppState::Menu;
    if (ui.convert.replaces) show_library();
    convert_thread = std::thread([job = convert_job, path, fmt] {
        vfs::ReadCancel cancel(&job->progress.cancel);   // Cancel ends the archive's reading too
        std::string err;
        bool ok = systems::xbox::media::cci_target(path, fmt, job->target, err);
        if (ok && !job->target.cached && job->target.as_is.empty()) {
            job->converting = true;
            ok = systems::xbox::media::convert_to_cci(job->target, job->progress, err);
        }
        job->err = err;
        job->state.store(ok ? 1 : 2, std::memory_order_release);
    });
}

void App::cancel_convert() {
    if (convert_job) convert_job->progress.cancel = true;
    // The writer stops at its next block, the archive's reading (finding the
    // disc, decoding it, skipping other members) at its next read: soon.
    if (convert_thread.joinable()) convert_thread.join();
    convert_job.reset();
    ui.convert.active = false;
}

void App::poll_convert() {
    if (!convert_job) { ui.convert.active = false; return; }
    ConvertJob& job = *convert_job;
    const int st = job.state.load(std::memory_order_acquire);
    if (st == 0) {
        ui.convert.writing = job.converting.load();
        if (ui.convert.writing) {
            const auto now = std::chrono::steady_clock::now();
            if (convert_started == std::chrono::steady_clock::time_point{}) {
                convert_started = now;
                log(("[ui] Converting " + job.target.disc + " to " + job.target.cci).c_str());
            }
            ui.convert.done = job.progress.done.load();
            ui.convert.total = job.progress.total.load();
            const double secs = std::chrono::duration<double>(now - convert_started).count();
            ui.convert.mb_per_s = secs > 0.5 ? double(ui.convert.done) / 1e6 / secs : 0;
        }
        return;
    }
    if (convert_thread.joinable()) convert_thread.join();
    std::shared_ptr<ConvertJob> done = std::move(convert_job);
    ui.convert.active = false;
    ui.convert_cache_used = vfs::cci_cache_usage();
    if (done->progress.cancel.load()) { log("[ui] Conversion cancelled"); return; }
    if (st == 2) {
        log(("[ui] Conversion failed: " + done->err).c_str());
        xlog::print(xlog::Level::warning, "[ui] Conversion of %s failed: %s\n", done->target.disc.c_str(), done->err.c_str());
        ui.error("The title could not be converted", done->err);
        return;
    }
    if (!done->target.as_is.empty()) {   // not convertible: as with conversion Off
        log(("[ui] Not converted (" + done->target.as_is + "): starting " + convert_launch.source + " as it is").c_str());
        Launch l = convert_launch;
        if (l.cfg.xbe_path.empty() && vfs::needs_unpack(l.source)) { start_unpack(l.source); return; }
        l.cfg.xiso_path = l.source;
        l.source.clear();
        boot(l);
        return;
    }
    if (done->converting) {
        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - convert_started).count();
        char line[96];
        std::snprintf(line, sizeof line, " (%.0f MB in %.1f s, %.0f MB/s)", double(done->progress.total) / 1e6, secs,
                      secs > 0 ? double(done->progress.total) / 1e6 / secs : 0.0);
        log(("[ui] Converted to " + done->target.cci + line).c_str());
        xlog::print(xlog::Level::info, "[ui] Converted %s to %s%s\n", done->target.disc.c_str(), done->target.cci.c_str(), line);
    }
    Launch l = convert_launch;
    l.cfg.xiso_path = l.converted = done->target.cci;
    boot(l);
}

void App::apply_convert_settings() {
    if (!getenv("XERMU_CCI_CACHE_LIMIT_GB")) vfs::set_cci_cache_limit(uint64_t(std::max(settings.convert_cache_gb, 1)) << 30);
    std::string err;
    vfs::cci_cache_make_room(0, err);   // a lowered limit applies at once
    ui.convert_cache_used = vfs::cci_cache_usage();
    ui.convert_cache_dir = vfs::cci_cache_dir();
}

void App::clear_convert_cache() {
    if (convert_job) { ui.notify("A conversion is running: cancel it first"); return; }
    uint64_t kept = 0;
    const uint64_t freed = vfs::cci_cache_clear(&kept);
    ui.convert_cache_used = vfs::cci_cache_usage();
    ui.notify("Conversion cache cleared: " + std::to_string(freed >> 20) + " MiB freed" +
              (kept ? " (the running title's image stays)" : ""));
}

void App::build_extra_boots() {
    ui.extra_boots.clear();
    extra_boot_ids.clear();
    auto add = [&](const char* label, int id) { ui.extra_boots.push_back(label); extra_boot_ids.push_back(id); };
    if (!detected.xbe_path.empty()) { add("Dashboard (HLE)", EXTRA_DASH); add("Open XISO...", EXTRA_XISO); }
    if (!detected.bios_path.empty()) add("BIOS (LLE)", EXTRA_BIOS);
    if (!detected.kernel_path.empty() && !detected.xbe_path.empty()) add("Dashboard (LLE kernel)", EXTRA_DASH_LLE);
}

void App::extra_boot(int index) {
    if (index < 0 || index >= int(extra_boot_ids.size())) return;
    Launch l;
    switch (extra_boot_ids[size_t(index)]) {
    case EXTRA_DASH:
        l.kind = Launch::Kind::Hle;
        l.cfg.xbe_path = detected.xbe_path;
        boot(l);
        break;
    case EXTRA_XISO:
        request_pick(DIALOG_XISO);
        break;
    case EXTRA_BIOS:
        l.kind = Launch::Kind::Lle;
        l.cfg.bios_path = detected.bios_path;
        l.cfg.mcpx_path = detected.mcpx_path;
        l.cfg.rc4_key_path = detected.rc4_key_path;
        boot(l);
        break;
    case EXTRA_DASH_LLE:
        l.kind = Launch::Kind::LleKernel;
        l.cfg.xbe_path = detected.xbe_path;
        l.cfg.kernel_path = detected.kernel_path;
        boot(l);
        break;
    }
}

std::string App::kernel_label() const {
    switch (boot_mode) {
    case systems::xbox::BootMode::Hle: return "HLE";
    case systems::xbox::BootMode::Nboxkrnl: {
        const std::string name = frontend::path_to_utf8(frontend::path_from_utf8(last.cfg.nboxkrnl_path).stem());
        return name.empty() ? "guest kernel" : "guest kernel (" + name + ")";
    }
    case systems::xbox::BootMode::LleKernel: return "LLE kernel image";
    case systems::xbox::BootMode::Lle: return "BIOS";
    case systems::xbox::BootMode::None: break;
    }
    return {};
}
