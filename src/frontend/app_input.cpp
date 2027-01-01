// app_input.cpp — App (app.hpp): input, the front panel, file pickers, dashboards,
// the controller menu.
#include "frontend/app.hpp"

static_assert(SDL_GAMEPAD_BUTTON_BACK == frontend::kPadButtonBack &&
              SDL_GAMEPAD_BUTTON_START == frontend::kPadButtonStart, "frontend/input_map.hpp's button indices");

DialogResult g_dialog;

static void SDLCALL dialog_callback(void* userdata, const char* const* filelist, int /*filter*/) {
    if (filelist && filelist[0]) {
        std::lock_guard<std::mutex> lock(g_dialog.m);
        g_dialog.kind = int(reinterpret_cast<intptr_t>(userdata));
        g_dialog.path = filelist[0];
    }
}

void App::joystick_added(SDL_JoystickID id) {
    if (SDL_IsGamepad(id)) return;
    SDL_Joystick* j = SDL_OpenJoystick(id);
    if (!j) return;
    char guid[33];
    SDL_GUIDToString(SDL_GetJoystickGUID(j), guid, sizeof guid);
    const char* name = SDL_GetJoystickName(j);
    const std::string m = frontend::fallback_pad_mapping(guid, name ? name : "", SDL_GetNumJoystickAxes(j),
                                                         SDL_GetNumJoystickButtons(j), SDL_GetNumJoystickHats(j));
    SDL_CloseJoystick(j);
    // (SDL then reports it as an added gamepad.)
    if (!m.empty() && SDL_AddGamepadMapping(m.c_str()) >= 0)
        log((std::string("[input] no mapping for ") + (name ? name : guid) + ": layout guessed").c_str());
}

void App::gamepad_added(SDL_JoystickID id) {
    for (SDL_Gamepad* g : gamepads)
        if (SDL_GetGamepadID(g) == id) return;
    if (SDL_Gamepad* g = SDL_OpenGamepad(id)) {
        gamepads.push_back(g);
        const char* name = SDL_GetGamepadName(g);
        log((std::string("[input] gamepad connected: ") + (name ? name : "?")).c_str());
        // The controller a disconnect paused for is back (as many as before).
        if (pad_paused && gamepads.size() >= pad_wait_count) {
            pad_paused = false;
            if (paused && !menu_paused && !background_paused) set_paused(false);
            ui.notify(std::string("Controller connected: ") + (name ? name : "gamepad") + "; going on");
        } else {
            ui.notify(std::string("Controller connected: ") + (name ? name : "gamepad"));
        }
    }
}

void App::gamepad_removed(SDL_JoystickID id) {
    for (size_t i = 0; i < gamepads.size(); ++i)
        if (SDL_GetGamepadID(gamepads[i]) == id) {
            const char* name = SDL_GetGamepadName(gamepads[i]);
            std::string what = std::string("Controller disconnected: ") + (name ? name : "gamepad");
            bool in_use = false;
            for (int p = 0; p < device::usb::XBOX_PAD_PORTS; ++p) in_use = in_use || port_pad[p] == int(i);
            if (in_use && state == AppState::Running && !emu_thread.halted()) {
                if (networked_play()) {
                    what += " (network play: the title keeps running)";
                } else {
                    if (!paused) { set_paused(true); pad_paused = true; }
                    if (pad_paused) {
                        pad_wait_count = gamepads.size();
                        what += "; paused until it is back";
                    }
                }
            }
            ui.notify(what);
            SDL_CloseGamepad(gamepads[i]);
            gamepads.erase(gamepads.begin() + std::ptrdiff_t(i));
            log("[input] gamepad disconnected");
            return;
        }
}

void App::copy_pad(const device::usb::XboxPadInput& in, device::usb::XboxPadInput& d) {
    d.buttons = in.buttons;
    memcpy(d.analog, in.analog, sizeof d.analog);
    memcpy(d.thumb, in.thumb, sizeof d.thumb);
}

void App::set_guest_pad(int p, const device::usb::XboxPadInput& in) {
    if (p != 0 || !recorder.on()) { copy_pad(in, sys.hw->pads[p]); return; }
    if (in.buttons == rec_posted.buttons && !memcmp(in.analog, rec_posted.analog, sizeof in.analog) &&
        !memcmp(in.thumb, rec_posted.thumb, sizeof in.thumb))
        return;
    copy_pad(in, rec_posted);
    {
        std::lock_guard<std::mutex> lock(rec_mtx);
        copy_pad(in, rec_pad);
        rec_dirty = true;
    }
    // Between slices; a frame advance pause takes it at once (frame_paused).
    post([this](systems::xbox::XboxSystem& s) { rec_commit(s); });
}

void App::rec_commit(systems::xbox::XboxSystem& s) {
    if (!s.hw) return;
    device::usb::XboxPadInput in;
    {
        std::lock_guard<std::mutex> lock(rec_mtx);
        if (!rec_dirty) return;
        copy_pad(rec_pad, in);
        rec_dirty = false;
    }
    copy_pad(in, s.hw->pads[0]);
    recorder.record((rec_base_ticks + s.hw->device_time) * 1'000'000 / systems::xbox::DEVICE_TICKS_PER_SECOND, in);
}

// ----- Input recording, replay and frame advance -----

void App::arm_replay(const std::string& path) {
    frontend::InputScript check;
    std::string err;
    if (!check.load(path.c_str(), err)) { ui.notify(err); return; }
    if (check.empty()) { ui.notify("No controller input in " + frontend::input_tools_file_name(path)); return; }
    replay_armed = path;
    if (!record_armed.empty()) record_armed.clear();   // one or the other
    log(("[ui] Replay armed: " + path).c_str());
    if (state == AppState::Menu) {
        ui.notify("Replays " + frontend::input_tools_file_name(path) + " when a title starts");
    } else {
        ui.notify("Replays " + frontend::input_tools_file_name(path) + " from the next start: restart the title to replay it now");
        ask_restart();
    }
}

void App::arm_record(const std::string& path) {
    record_armed = path;
    if (!replay_armed.empty()) replay_armed.clear();   // one or the other
    log(("[ui] Recording armed: " + path).c_str());
    if (state == AppState::Menu) {
        ui.notify("Records controller 1 to " + frontend::input_tools_file_name(path) + " when a title starts");
    } else {
        ui.notify("Records controller 1 to " + frontend::input_tools_file_name(path) +
                  " from the next start: restart the title to record it now");
        ask_restart();
    }
}

void App::update_replay() {
    if (!replaying) return;
    if (!sys.hw) return;
    const size_t done = std::atomic_ref<size_t>(replay_script.next).load(std::memory_order_relaxed);
    if (done < replay_script.sets.size() || rec_us() < replay_script.end_us()) return;
    replaying = false;
    log(("[ui] Replay of " + replay_path + " done").c_str());
    ui.notify("Replay of " + frontend::input_tools_file_name(replay_path) + " done: controller 1 is yours again");
    replay_path.clear();
}

void App::frame_paused(void* user, uint64_t /*vblank*/) {
    App& a = *static_cast<App*>(user);
    {
        std::lock_guard<std::mutex> lock(a.fa_mtx);
        if (!a.fa_want) return;   // turned off before it got here
    }
    a.fa_frames.fetch_add(1, std::memory_order_relaxed);
    a.fa_waiting.store(true, std::memory_order_release);
    // Input set meanwhile goes in now, at this tick (seen from the next
    // one on), also while recording (rec_commit: the posted work waits
    // for the next slice).
    for (bool go = false; !go;) {
        a.rec_commit(a.sys);
        std::unique_lock<std::mutex> lock(a.fa_mtx);
        if (!a.fa_go && !a.emu_thread.stopping()) a.fa_cv.wait_for(lock, std::chrono::milliseconds(10));
        go = a.fa_go || a.emu_thread.stopping();
        if (go) a.fa_go = false;
    }
    a.rec_commit(a.sys);
    a.fa_waiting.store(false, std::memory_order_release);
}

void App::set_frame_advance(bool on) {
    if (on == frame_advance_on) return;
    if (on) {
        if (state != AppState::Running || !sys.hw || emu_thread.halted()) return;
        if (networked_play()) {
            ui.notify("Frame advance is off during network play: the other players' games keep running");
            return;
        }
        frame_advance_on = true;
        fa_frames.store(0, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(fa_mtx);
            fa_want = true;
        }
        // Between slices (the CPU thread out of the guest): pause at the
        // end of the next frame.
        post([this](systems::xbox::XboxSystem& s) {
            std::lock_guard<std::mutex> lock(fa_mtx);
            if (!fa_want || !s.hw) return;   // off again already
            fa_go = false;
            frame_adv.watch(s.hw->nv2a.vblank_count, frame_paused, this);
            frame_adv.step(1);
            s.hw->frame_advance = &frame_adv;
        });
        log("[ui] Frame advance on");
        return;
    }
    frame_advance_on = false;
    {
        std::lock_guard<std::mutex> lock(fa_mtx);
        fa_want = false;
        frame_adv.off();
        fa_go = true;   // a pause now ends
    }
    fa_cv.notify_all();
    if (sys.hw) post([](systems::xbox::XboxSystem& s) { if (s.hw) s.hw->frame_advance = nullptr; });
    log("[ui] Frame advance off");
}

void App::next_frame() {
    {
        std::lock_guard<std::mutex> lock(fa_mtx);
        if (!fa_want || !fa_waiting.load(std::memory_order_acquire)) return;
        frame_adv.step(1);   // the next pause: the end of the next frame
        fa_go = true;
    }
    fa_cv.notify_all();
}

void App::input_tools_to_ui() {
    frontend::InputToolsView& v = ui.input_tools;
    v = {};
    v.recording = recorder.on() ? recorder.path() : std::string();
    v.record_armed = record_armed;
    v.replay_armed = replay_armed;
    if (replaying) {
        v.replay = replay_path;
        v.replaying = true;
        v.replay_done = std::atomic_ref<size_t>(replay_script.next).load(std::memory_order_relaxed);
        v.replay_total = replay_script.sets.size();
        v.replay_us = sys.hw ? rec_us() : 0;
        v.replay_end_us = replay_script.end_us();
    }
    v.frame_advance = frame_advance_on;
    v.frame_waiting = fa_waiting.load(std::memory_order_acquire);
    v.frames = fa_frames.load(std::memory_order_relaxed);
}

void App::update_input(float dt, bool focused) {
    if (!held_keys.empty() && state == AppState::Running) {
        kbm_allowed = true;
        for (const std::string& k : held_keys) kbm.key(k, true);
    }
    if (!kbm_allowed) kbm.clear();
    if (!mouse_captured) { kbm.mouse_buttons = 0; kbm.mouse_dx = kbm.mouse_dy = kbm.wheel = 0; }

    const int npads = int(std::min<size_t>(gamepads.size(), 8));
    frontend::HostPad hp[8];
    for (int i = 0; i < npads; ++i) {
        SDL_Gamepad* g = gamepads[size_t(i)];
        hp[i].present = true;
        for (int b = 0; b < frontend::kPadButtons; ++b)
            if (SDL_GetGamepadButton(g, SDL_GamepadButton(b))) hp[i].buttons |= 1u << b;
        for (int a = 0; a < frontend::kPadAxes; ++a)
            hp[i].axes[a] = std::max(-1.0f, float(SDL_GetGamepadAxis(g, SDL_GamepadAxis(a))) / 32767.0f);
        // A pad without a left stick: its d-pad drives that stick too.
        if (!SDL_GamepadHasAxis(g, SDL_GAMEPAD_AXIS_LEFTX) && !SDL_GamepadHasAxis(g, SDL_GAMEPAD_AXIS_LEFTY)) {
            const auto held = [&](SDL_GamepadButton b) { return float((hp[i].buttons >> b) & 1u); };
            hp[i].axes[SDL_GAMEPAD_AXIS_LEFTX] = held(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) - held(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
            hp[i].axes[SDL_GAMEPAD_AXIS_LEFTY] = held(SDL_GAMEPAD_BUTTON_DPAD_DOWN) - held(SDL_GAMEPAD_BUTTON_DPAD_UP);
        }
    }
    bool any_down = false;
    for (int i = 0; i < npads; ++i) {
        if (hp[i].buttons) any_down = true;
        for (int a : {frontend::AXIS_LTRIGGER, frontend::AXIS_RTRIGGER})
            if (hp[i].axes[a] > 0.3f) any_down = true;
    }
    if (!any_down) pads_wait_release = false;
    // Back + Start held on one gamepad: the controller menu.  Until the
    // hold completes the buttons go to the guest as usual.
    bool combo = false;
    for (int i = 0; i < npads; ++i)
        if (frontend::menu_combo_held(hp[i].buttons)) combo = true;
    if (menu_hold.update(focused && !ui.rebind.active && combo, SDL_GetTicks())) toggle_quick_menu();
    const bool pads_allowed = focused && !ui.rebind.active && !ui.show_quick_menu && !pads_wait_release;
    // The UI has the pad while the menu, the settings or the browser
    // are over the title (which is paused then): the mappers still run
    // for the Input tab's preview, the guest gets nothing.
    const bool ui_has_pad = ui.show_quick_menu || ui.show_settings || ui.browser.open || ui.confirm_restart ||
                            ui.show_shortcuts || library_over_title;
    const bool live = state == AppState::Running && sys.hw;
    const uint64_t now = SDL_GetTicks();
    for (int p = 0; p < device::usb::XBOX_PAD_PORTS; ++p) {
        const frontend::PortRoute r = frontend::route_port(settings.ports[size_t(p)], p, npads);
        port_pad[p] = r.pad;
        const frontend::HostKbm* k = r.kbm && kbm_allowed ? &kbm : nullptr;
        const frontend::HostPad* g = r.pad >= 0 && pads_allowed ? &hp[r.pad] : nullptr;
        mappers[p].update(settings.bindings, settings.tuning, k, g, dt, pad_out[p]);
        ui.pad_preview[p] = pad_out[p];
        if (!live) continue;
        // A replay drives controller 1 (frontend/input_replay.hpp) until its
        // last change: the host's stays out.
        const bool replayed = p == 0 && replaying;
        if (ui_has_pad) {
            // The title runs on behind the UI during networked play: its
            // pads rest (nothing held down from before the UI came up).
            if (!paused && !replayed) set_guest_pad(p, device::usb::XboxPadInput{});
            continue;
        }
        if (r.connected != port_connected[p]) {
            port_connected[p] = r.connected;
            const bool c = r.connected;
            post([p, c](systems::xbox::XboxSystem& s) { systems::xbox::xbox_pad_set_connected(s.hw, p, c); });
        }
        if (!replayed) set_guest_pad(p, pad_out[p]);
        else if (!replay_script.presses.empty() && !replay_posted.exchange(true))
            // Its timed presses, between slices (its sets: device events);
            // one queued at a time (none pile up while frame advance waits).
            post([this](systems::xbox::XboxSystem& s) {
                replay_posted = false;
                if (s.hw && replaying)
                    replay.presses(frontend::script_us_of_tick(rec_base_ticks + s.hw->device_time,
                                                               systems::xbox::DEVICE_TICKS_PER_SECOND), 0);
            });
        if (dynamic_cast<device::usb::SteelBattalion*>(sys.hw->port_devices[p].get()))
            sbc_mapper.update(pad_out[p], settings.sbc_keys, settings.tuning, k, sys.hw->sbc);
        const device::usb::XboxPadInput& dst = sys.hw->pads[p];
        // Rumble back to the host gamepad (re-sent while on: SDL's is timed).
        if (r.pad >= 0) {
            const uint16_t l = dst.rumble_left, rr = dst.rumble_right;
            const bool on = l || rr;
            if (l != rumble_sent[p][0] || rr != rumble_sent[p][1] || (on && now - rumble_ms[p] > 1000)) {
                SDL_RumbleGamepad(gamepads[size_t(r.pad)], l, rr, on ? 2000 : 0);
                rumble_sent[p][0] = l;
                rumble_sent[p][1] = rr;
                rumble_ms[p] = now;
            }
        }
    }
    for (int p = 0; p < device::usb::XBOX_PAD_PORTS; ++p) ui.port_connected[p] = port_connected[p];
    kbm.end_frame();
}

bool App::bind(const frontend::InputSource& src) {
    frontend::RebindRequest& rb = ui.rebind;
    if (rb.hotkey) return false;   // keys with their modifiers: rebind_event
    if (rb.sbc) {
        // A panel button: keys, mouse buttons and the wheel (its sticks and
        // pedals are the port's controller bindings); others: keep waiting.
        if (src.is_pad() || src.kind == frontend::SourceKind::MouseAxis) return true;
        if (rb.target >= 0 && rb.target < device::usb::SBC_BUTTON_COUNT)
            ui.settings->sbc_keys.key[size_t(rb.target)] = src;
    } else {
        // The window's settings: this game's, or all games' (per-game settings).
        ui.settings->bindings.map[size_t(rb.target)][size_t(rb.slot)] = src;
    }
    rb.active = false;
    mark_settings();
    return true;
}

bool App::rebind_event(const SDL_Event& e) {
    using S = frontend::InputSource;
    switch (e.type) {
    case SDL_EVENT_KEY_DOWN: {
        if (e.key.repeat) return true;
        if (e.key.scancode == SDL_SCANCODE_ESCAPE) { ui.rebind.active = false; return true; }
        const std::string name = SDL_GetScancodeName(e.key.scancode);
        if (ui.rebind.hotkey) {
            // A hotkey: the chord, once its key (not a modifier) is down;
            // modifiers alone are kept for their release (KEY_UP).
            if (frontend::is_modifier_key(name)) { ui.rebind.mods_peak |= key_mods(e.key.mod); return true; }
            const int a = ui.rebind.target;
            if (a >= 0 && a < frontend::kHotkeyCount)
                ui.settings->hotkeys.bindings[size_t(a)].slot(ui.rebind.slot) = frontend::KeyChord{key_mods(e.key.mod), name};
            ui.rebind.active = false;
            mark_settings();
            return true;
        }
        bind(S::make_key(name));
        return true;
    }
    case SDL_EVENT_KEY_UP: {
        // Modifiers only (Ctrl+Alt): recorded when the last of them is
        // released with no other key pressed; a lone one is not a chord.
        const std::string name = SDL_GetScancodeName(e.key.scancode);
        if (!ui.rebind.hotkey || !frontend::is_modifier_key(name) || key_mods(e.key.mod) != 0) return true;
        const uint8_t peak = ui.rebind.mods_peak;
        ui.rebind.mods_peak = 0;
        if ((peak & (peak - 1)) == 0) return true;   // none or one modifier: keep waiting
        const int a = ui.rebind.target;
        if (a >= 0 && a < frontend::kHotkeyCount)
            ui.settings->hotkeys.bindings[size_t(a)].slot(ui.rebind.slot) = frontend::KeyChord{peak, ""};
        ui.rebind.active = false;
        mark_settings();
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        return bind(S::mouse_button(e.button.button));
    case SDL_EVENT_MOUSE_WHEEL:
        if (e.wheel.y != 0) return bind(S::mouse_wheel(e.wheel.y > 0 ? +1 : -1));
        return false;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        if (e.gbutton.button < frontend::kPadButtons) bind(S::pad_button(e.gbutton.button));
        return true;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        const float v = float(e.gaxis.value) / 32767.0f;
        const int a = e.gaxis.axis;
        if (a >= frontend::kPadAxes) return true;
        const bool trigger = a == frontend::AXIS_LTRIGGER || a == frontend::AXIS_RTRIGGER;
        if (trigger && v > 0.6f) bind(S::pad_axis(a, 0));
        else if (!trigger && std::abs(v) > 0.6f) bind(S::pad_axis(a, v > 0 ? +1 : -1));
        return true;
    }
    default:
        return false;
    }
}

bool App::hotkey(const std::string& key, uint8_t mods, bool& fullscreen) {
    using A = frontend::HotkeyAction;
    const frontend::Hotkeys& h = settings.hotkeys;
    if (h.is(A::ReleaseMouse, key, mods) && mouse_captured) { capture_mouse(false); return true; }
    switch (h.match(key, mods)) {
    case A::Library:   // over a title: the library and back; in the library alone: open a title
        if (ui.convert.active || ui.unpack.active) return true;   // their window stays, the title paused under it
        if (state != AppState::Menu) { if (library_over_title) back_to_title(); else show_library(); }
        else if (!ui.show_settings && !ui.browser.open) request_pick(DIALOG_XBE);
        return true;
    case A::Settings:
        ui.show_settings = !ui.show_settings;
        if (ui.show_settings) capture_mouse(false);
        return true;
    case A::Restart: ask_restart(); return true;   // nothing in the library alone
    case A::Fullscreen: fullscreen = true; return true;
    case A::Pause: toggle_pause(); return true;
    case A::Screenshot: screenshot_requested = true; return true;
    case A::Overlay:
        settings.show_overlay = !settings.show_overlay;
        mark_settings();
        return true;
    case A::Eject: eject(); return true;
    case A::NextDisc: next_disc(); return true;
    case A::Power: press_power(); return true;
    case A::Quit: quit_requested = true; return true;
    case A::Shortcuts:
        ui.show_shortcuts = !ui.show_shortcuts;
        if (ui.show_shortcuts) capture_mouse(false);
        return true;
    case A::FrameAdvance: set_frame_advance(!frame_advance_on); return true;
    case A::NextFrame: next_frame(); return true;
    case A::SaveState: save_state(state_slot); return true;
    case A::LoadState: load_state(state_slot); return true;
    case A::ReleaseMouse:
    case A::Count: break;
    }
    return false;
}

uint64_t App::guest_ms() const {
    if (!sys.hw) return 0;
    const uint64_t dev = std::atomic_ref<uint64_t>(sys.hw->device_time).load(std::memory_order_relaxed);
    return dev * 1000 / systems::xbox::DEVICE_TICKS_PER_SECOND;
}

void App::eject() {
    if (!panel_live()) return;
    if (auto ev = media.eject(panel, guest_ms(), SDL_GetTicks()); !ev.notice.empty()) ui.notify(ev.notice);
    log("[ui] Eject button");
}

void App::insert_disc(const std::string& path) {
    if (!panel_live()) { ui.notify("Start a title first: the disc goes into its console's drive"); return; }
    log(("[ui] Inserting " + path).c_str());
    media_event(media.swap(panel, path, guest_ms(), SDL_GetTicks()));
}

void App::next_disc() {
    if (discs.empty()) { if (panel_live()) ui.notify("No other disc: this disc is not one of a set"); return; }
    insert_disc(discs.next());
}

void App::press_power() {
    if (!panel_live() || power.pending()) return;
    post([](systems::xbox::XboxSystem& s) { if (s.hw) s.hw->smbus.smc.press_power(); });
    power.press(SDL_GetTicks());
    log("[ui] Power button");
}

void App::media_event(const frontend::MediaControl::Event& ev) {
    if (!ev.notice.empty()) { ui.notify(ev.notice); log(("[ui] " + ev.notice).c_str()); }
    if (ev.inserted.empty()) return;
    disc_path = ev.inserted;
    discs.inserted(ev.inserted);
    // Restart boots the disc in the drive, as the console would.
    if (boot_mode == systems::xbox::BootMode::Hle) {
        std::error_code ec;
        const std::filesystem::path in = frontend::path_from_utf8(ev.inserted);
        if (std::filesystem::is_directory(in, ec)) {          // an extracted disc: its default.xbe
            if (last.cfg.xiso_path.empty() && last.cfg.media_dir.empty())
                last.cfg.xbe_path = last.base.xbe_path = frontend::path_to_utf8(in / "default.xbe");
        } else if (!last.cfg.xiso_path.empty()) {
            last.cfg.xiso_path = last.base.xiso_path = ev.inserted;
        }
    } else {
        // The drive's disc: the setting's (and what the title started
        // with: not a pending change), or the command line's.
        if (last.cfg.dvd_path == settings.dvd_path) {
            settings.dvd_path = started_with.dvd_path = ev.inserted;
            mark_settings();
        }
        if (!last.base.dvd_path.empty()) last.base.dvd_path = ev.inserted;
        last.cfg.dvd_path = ev.inserted;
    }
    last.title_id = 0;   // another disc: its title is read when it starts
    last.title.clear();
    const std::string name = frontend::path_to_utf8(frontend::path_from_utf8(ev.inserted).filename());
    ui.notify(discs.empty() ? "Disc: " + name : discs.label() + ": " + name);
}

void App::tick_front_panel() {
    const uint64_t now = SDL_GetTicks();
    if (state != AppState::Running || !sys.hw) return;
    media_event(media.tick(panel, guest_ms(), paused, now));
    // The kernel's SMC POWER write (any kernel; HLE's shutdown also sets
    // powered_off): shut down -> the library; reset or power cycle (a
    // guest kernel's reboot) -> the title starts again, as the console
    // boots again.
    const uint8_t request = sys.hw->smbus.smc.power_request.load(std::memory_order_acquire);
    if (!(request & chip::pic16lc_smc::POWER_SHUTDOWN) &&
        (request & (chip::pic16lc_smc::POWER_RESET | chip::pic16lc_smc::POWER_CYCLE)) && last.kind != Launch::Kind::None) {
        log("[ui] The console reset (SMC)");
        boot(last);
        return;
    }
    const bool off = (request & chip::pic16lc_smc::POWER_SHUTDOWN) || emu_thread.halted() ||
                     (boot_mode == systems::xbox::BootMode::Hle &&
                      std::atomic_ref<bool>(sys.hle_heap.powered_off).load(std::memory_order_relaxed));
    if ((request & chip::pic16lc_smc::POWER_SHUTDOWN) && !power.pending()) {
        // The guest shut down by itself (a dashboard's power off).
        stop_title();
        log("[ui] Powered off");
        ui.notify("Powered off");
        return;
    }
    switch (power.tick(now, off, paused)) {
    case frontend::PowerWatch::Result::None: break;
    case frontend::PowerWatch::Result::PoweredOff:
        stop_title();
        log("[ui] Powered off");
        ui.notify("Powered off");
        break;
    case frontend::PowerWatch::Result::NoAnswer:
        log("[ui] The kernel did not answer the power button");
        ui.power_no_answer = true;
        capture_mouse(false);
        break;
    }
}

void App::dropped(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p = frontend::path_from_utf8(path);
    std::string ext = p.extension().string();
    for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (fs::is_directory(p, ec)) {
        const fs::path xbe = p / "default.xbe";
        if (fs::is_regular_file(xbe, ec)) { launch_xbe(frontend::path_to_utf8(xbe)); return; }
        auto& dirs = settings.library_dirs;
        if (std::find(dirs.begin(), dirs.end(), path) == dirs.end()) dirs.push_back(path);
        save_settings();
        rescan_library();
        ui.notify("Added to the library: " + path);
    } else if (ext == ".xbe") {
        launch_xbe(path);
    } else if (frontend::looks_like_eeprom(path)) {
        set_eeprom(path, false);
    } else if (!settings.eeprom_path.empty() && frontend::looks_like_eeprom_key(path)) {
        set_eeprom(path, true);
    } else if (vfs::is_disc_path(path)) {   // a disc image, an archive, a path inside one
        launch_xbe(path);
    } else {
        ui.notify("Not an Xbox title: " + frontend::path_to_utf8(p.filename()));
    }
}

void App::request_pick(int kind) {
    struct Spec { const char* title; const char* filter_name; const char* pattern; std::vector<std::string> exts; };
    Spec sp;
    // Discs: images, archives holding one (or a game folder).
    static const std::vector<std::string> disc_exts = vfs::dialog_extensions({vfs::FORMAT_CAP_VOLUME, vfs::FORMAT_CAP_CONTAINER}),
        title_exts = vfs::dialog_extensions({vfs::FORMAT_CAP_LOADABLE, vfs::FORMAT_CAP_VOLUME, vfs::FORMAT_CAP_CONTAINER});
    static const std::string disc_pat = vfs::dialog_pattern(disc_exts), title_pat = vfs::dialog_pattern(title_exts);
    switch (kind) {
    case DIALOG_XBE:    sp = {"Open a title (.xbe), disc image (.iso) or archive", "Xbox titles", title_pat.c_str(), title_exts}; break;
    case DIALOG_XISO:   sp = {"Open a disc image or archive", "Disc images and archives", disc_pat.c_str(), disc_exts}; break;
    case DIALOG_DVD:    sp = {"Disc for the DVD drive", "Disc images and archives", disc_pat.c_str(), disc_exts}; break;
    case DIALOG_INSERT: sp = {"Insert a disc", "Disc images and archives", disc_pat.c_str(), disc_exts}; break;
    case DIALOG_EEPROM: sp = {"EEPROM image", "Binary files", "bin", {"bin"}}; break;
    case DIALOG_EEPROM_KEY: sp = {"EEPROM key", "Binary files", "bin", {"bin"}}; break;
    case DIALOG_FOLDER: sp = {"Add a library folder", nullptr, nullptr, {}}; break;
    case DIALOG_PATCH_ARCHIVE:
    case DIALOG_DASHBOARD_ARCHIVE: {
        static std::string pat;
        static std::vector<std::string> exts;
        if (exts.empty())
            for (const std::string& e : vfs::archive_extensions()) {
                const std::string x = e.substr(e.find_first_not_of('.'));
                pat += (pat.empty() ? "" : ";") + x;
                exts.push_back(x);
            }
        sp = {kind == DIALOG_PATCH_ARCHIVE ? "Import game patches from an archive" : "Add an archive with dashboards",
              "Archives", pat.c_str(), exts};
        break;
    }
    case DIALOG_PATCH_FOLDER: sp = {"Import game patches from a folder", nullptr, nullptr, {}}; break;
    case DIALOG_DASHBOARD_FOLDER: sp = {"Add a folder with dashboards", nullptr, nullptr, {}}; break;
    case DIALOG_HDD: sp = {"Hard disk image", "Disk images", "qcow2;img;bin", {"qcow2", "img", "bin"}}; break;
    case DIALOG_HDD_DIR: sp = {"Hard disk folder", nullptr, nullptr, {}}; break;
    case int(DIALOG_BOOT_FILE) + frontend::kBootBios:
    case int(DIALOG_BOOT_FILE) + frontend::kBootMcpxRom:
    case int(DIALOG_BOOT_FILE) + frontend::kBootKey:
        sp = {frontend::boot_role_name(kind - DIALOG_BOOT_FILE), "Binary files", "bin;rom", {"bin", "rom"}};
        break;
    case DIALOG_REPLAY: sp = {"Replay input from a recording", "Input recordings", "txt", {"txt"}}; break;
    case DIALOG_RECORD: sp = {"Record controller input to", "Input recordings", "txt", {"txt"}}; break;
    default: return;
    }
    if (!script_picks.empty()) {   // the scripted test answers the dialog
        const std::string path = script_picks.front();
        script_picks.erase(script_picks.begin());
        picked(kind, path);
        return;
    }
    void* tag = reinterpret_cast<void*>(intptr_t(kind));
    // Recordings: where Xermu writes them (perf/input in its data folder).
    std::string rec_dir;
    if (kind == DIALOG_REPLAY || kind == DIALOG_RECORD) {
        std::error_code ec;
        std::filesystem::create_directories(frontend::path_from_utf8(frontend::input_record_dir()), ec);
        rec_dir = frontend::input_record_dir() + (frontend::host_os() == frontend::HostOs::Windows ? "\\" : "/");
    }
    if (!ui.gamepad_mode && !ui.gaming_mode) {
        SDL_DialogFileFilter filters[] = {{sp.filter_name, sp.pattern}, {"All files", "*"}};
        if (folder_dialog(kind))
            SDL_ShowOpenFolderDialog(dialog_callback, tag, window, nullptr, false);
        else if (kind == DIALOG_RECORD)
            SDL_ShowSaveFileDialog(dialog_callback, tag, window, filters, 2, rec_dir.c_str());
        else
            SDL_ShowOpenFileDialog(dialog_callback, tag, window, filters, 2, rec_dir.empty() ? nullptr : rec_dir.c_str(), false);
        return;
    }
    // Xermu's own browser picks existing files only: a new file's name needs
    // the desktop's dialog.
    if (kind == DIALOG_RECORD) {
        ui.notify("Record input to... needs the desktop's file dialog; Settings > Emulation > Record controller "
                  "input records into Xermu's data folder");
        return;
    }
    // Start next to the last title, else in the first library folder
    // (recordings: in their folder).
    std::string start = rec_dir;
    if (start.empty() && !settings.recent.empty()) start = frontend::path_to_utf8(frontend::path_from_utf8(settings.recent[0]).parent_path().parent_path());
    else if (start.empty() && !settings.library_dirs.empty()) start = settings.library_dirs[0];
    ui.open_browser(kind, sp.title, sp.exts, folder_dialog(kind), start, home);
}

bool App::folder_dialog(int kind) {
    return kind == DIALOG_FOLDER || kind == DIALOG_PATCH_FOLDER || kind == DIALOG_DASHBOARD_FOLDER ||
           kind == DIALOG_HDD_DIR;
}

void App::scan_dashboards() {
    if (dashboard_scan.valid()) { dashboard_rescan = true; return; }
    ui.dashboards.scanning = true;
    dashboard_scan = std::async(std::launch::async, [sources = settings.dashboards] {
        return systems::xbox::media::find_dashboards(sources);
    });
}

void App::poll_dashboards() {
    if (!dashboard_scan.valid() || dashboard_scan.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    ui.dashboards.found = dashboard_scan.get();
    ui.dashboards.scanning = false;
    if (dashboard_rescan) { dashboard_rescan = false; scan_dashboards(); }
}

void App::picked(int kind, const std::string& path) {
    switch (kind) {
    case DIALOG_XBE:
        dropped(path);   // an XBE starts, a disc image boots directly
        break;
    case DIALOG_XISO: {
        Launch l;
        l.kind = Launch::Kind::Hle;
        l.cfg.xbe_path = detected.xbe_path;   // the dashboard hosts the disc
        if (converting_on() && systems::xbox::media::converts_to_cci(path)) { start_convert(path, l); break; }
        l.cfg.xiso_path = path;
        boot(l);
        break;
    }
    case DIALOG_EEPROM:
    case DIALOG_EEPROM_KEY:
        set_eeprom(path, kind == DIALOG_EEPROM_KEY);
        break;
    case int(DIALOG_BOOT_FILE) + frontend::kBootBios:
    case int(DIALOG_BOOT_FILE) + frontend::kBootMcpxRom:
    case int(DIALOG_BOOT_FILE) + frontend::kBootKey:
        bios_file_chosen(kind - DIALOG_BOOT_FILE, path);
        break;
    case DIALOG_DVD:
        settings.dvd_path = path;
        save_settings();
        break;
    case DIALOG_HDD:
        settings.hdd_image = path;
        save_settings();
        break;
    case DIALOG_HDD_DIR:
        settings.hdd_dir = path;
        save_settings();
        break;
    case DIALOG_INSERT:
        insert_disc(path);
        break;
    case DIALOG_REPLAY:
        arm_replay(path);
        break;
    case DIALOG_RECORD:
        arm_record(path);
        break;
    case DIALOG_PATCH_ARCHIVE:
    case DIALOG_PATCH_FOLDER: {
        std::string err;
        const int n = frontend::patches::import_path(xbe::patches::default_patch_dir(), path, err);
        ui.notify(n >= 0 ? "Imported " + std::to_string(n) + " patches from " + frontend::path_to_utf8(frontend::path_from_utf8(path).filename())
                         : "Patch import failed: " + err);
        ui.patches_db_dirty = true;
        break;
    }
    case DIALOG_DASHBOARD_FOLDER:
    case DIALOG_DASHBOARD_ARCHIVE:
        if (std::find(settings.dashboards.begin(), settings.dashboards.end(), path) == settings.dashboards.end())
            settings.dashboards.push_back(path);
        save_settings();
        scan_dashboards();
        break;
    case DIALOG_FOLDER:
        if (std::find(settings.library_dirs.begin(), settings.library_dirs.end(), path) == settings.library_dirs.end())
            settings.library_dirs.push_back(path);
        save_settings();
        rescan_library();
        break;
    default:
        break;
    }
}

void App::toggle_quick_menu() {
    if (ui.rebind.active || !ui.error_title.empty()) return;
    ui.show_quick_menu = !ui.show_quick_menu;
    if (ui.show_quick_menu) {
        ui.browser.open = false;
        capture_mouse(false);
        pause_for_ui();
    }
    pads_wait_release = true;   // the combination's release stays out of the guest
}

void App::pause_for_ui() {
    if (networked_play()) return;
    if (state == AppState::Running && !paused) { set_paused(true); menu_paused = true; }
}

// The front panel over the running machine.  The SMC's tray is read as the
// emulation thread leaves it; button presses and the disc swap run there
// between time slices (EmuThread::post).
bool App::FrontPanel::tray_open() const {
    if (!app->sys.hw) return false;
    return std::atomic_ref<bool>(app->sys.hw->smbus.smc.tray_open).load(std::memory_order_relaxed);
}
void App::FrontPanel::press_eject() {
    taken_ms.store(0, std::memory_order_release);
    app->post([this](systems::xbox::XboxSystem& s) {
        if (!s.hw) return;
        s.hw->smbus.smc.press_eject();
        taken_ms.store(s.hw->device_time * 1000 / systems::xbox::DEVICE_TICKS_PER_SECOND + 1, std::memory_order_release);
    });
}
bool App::FrontPanel::insert(const std::string& path, std::string& err) {
    if (!app->sys.hw) { err = "no title is running"; return false; }
    std::error_code ec;
    const bool folder = !vfs::is_archive_path(path) && std::filesystem::is_directory(frontend::path_from_utf8(path), ec);
    if (app->boot_mode == systems::xbox::BootMode::Hle) {
        // The HLE kernel's title media (HleFs; the SMC's disc detection
        // reads it too): an XISO, or an extracted disc's folder (a disc or
        // game folder in an archive is read as an image).
        if (folder) {
            app->post([path](systems::xbox::XboxSystem& s) { s.hle_heap.fs.set_dvd_dir(path); });
            return true;
        }
        auto image = std::make_shared<xbe::XisoImage>();
        if (!image->open(path, err)) return false;
        app->post([image](systems::xbox::XboxSystem& s) { s.hle_heap.fs.set_dvd_image(image); });
        return true;
    }
    // A guest kernel reads the drive (ATAPI): the next command after the
    // tray closes reports the new medium.  A folder (on the host or in an
    // archive) goes in as an XDVDFS image built from it.
    systems::xbox::media::Disc disc;
    if (!systems::xbox::media::open_disc(path, disc, err)) return false;
    // Enabled game patches go in through the drive: it serves the patched
    // XBE bytes from an overlay (the files on disk stay untouched).
    vfs::FilePtr image = systems::xbox::patch_disc_image(disc.image, [](const char* m) {
        xlog::print(xlog::Level::info, "%s\n", m);
    });
    app->post([image](systems::xbox::XboxSystem& s) { if (s.hw) s.hw->ide.dvd.insert_disc(image); });
    return true;
}
