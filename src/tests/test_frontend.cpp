// test_frontend.cpp — the frontend's SDL-free parts: input bindings and the
// pad mapper, port routing, the settings file, the title library and the
// Network section's helpers, the log configuration, the black-screen notices
// (title_watch.hpp) with the HLE file system's misses on D:, the
// lost-device latch (gpu/gpu_fault.hpp), the picture's place in the window
// (gpu/present_params.hpp present_rect()), compatibility reports
// (compat_report.hpp; --report-mock <url>: one sent to a local mock server,
// tools/compat_report_mock_test.py).
#include "frontend/input_map.hpp"
#include "frontend/log_config.hpp"
#include "frontend/settings.hpp"
#include "frontend/settings_class.hpp"
#include "frontend/profiles.hpp"
#include "vfs/vfs.hpp"
#include "systems/microsoft/xbox/online_session.hpp"
#include "frontend/hotkeys.hpp"
#include "frontend/netplay.hpp"
#include "frontend/ui.hpp"
#include "frontend/paths.hpp"
#include "frontend/library.hpp"
#include "frontend/library_columns.hpp"
#include "frontend/network.hpp"
#include "frontend/host_env.hpp"
#include "frontend/file_browser.hpp"
#include "frontend/title_watch.hpp"
#include "frontend/stop_reason.hpp"
#include "frontend/disc_set.hpp"
#include "frontend/patch_db.hpp"
#include "frontend/title_db.hpp"
#include "frontend/title_icons.hpp"
#include "frontend/boot_files.hpp"
#include "frontend/compat_report.hpp"
#include "frontend/fetch.hpp"
#include "frontend/media.hpp"
#include "frontend/ui_script.hpp"
#include "frontend/input_script.hpp"
#include "frontend/input_tools.hpp"
#include "frontend/state_slots.hpp"
#include "frontend/snapshots.hpp"
#include "frontend/control_pipe.hpp"
#include "systems/microsoft/xbox/hle/hle_fs.hpp"
#include "gpu/gpu_fault.hpp"
#include "gpu/present_params.hpp"
#include "systems/microsoft/xbox/eeprom.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace frontend;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static void test_sources() {
    const char* texts[] = {"Key:W", "Key:Left Shift", "Mouse:Left", "Mouse:X2", "Mouse:X+", "Mouse:Y-",
                           "Mouse:Wheel+", "Pad:a", "Pad:dpright", "Pad:leftx-", "Pad:righty+", "Pad:lefttrigger"};
    for (const char* t : texts) {
        InputSource s;
        CHECK(parse_source(t, s));
        CHECK(!s.empty());
        CHECK(format_source(s) == t);
        CHECK(!source_label(s).empty());
    }
    InputSource s;
    CHECK(parse_source("", s) && s.empty());
    CHECK(parse_source("  mouse:right ", s) && s.kind == SourceKind::MouseButton && s.index == 3);
    CHECK(!parse_source("Pad:leftx", s));      // stick axes need a direction
    CHECK(!parse_source("Mouse:Sideways", s));
    CHECK(!parse_source("W", s));

    for (int t = 0; t < report::kTargetCount; ++t) {
        PadTarget back;
        CHECK(target_from_id(target_id(PadTarget(t)), back) && back == PadTarget(t));
    }
}

static void test_mapper() {
    const Bindings b = Bindings::defaults();
    InputTuning tune;
    HostKbm kbm;
    PadMapper m;
    device::usb::XboxPadInput out;
    const float dt = 1.0f / 60;

    m.update(b, tune, &kbm, nullptr, dt, out);
    CHECK(out.buttons == 0 && out.analog[0] == 0 && out.thumb[0] == 0 && out.thumb[1] == 0);

    // Keys: full deflection, 255 on the analog buttons.
    kbm.key("W", true);
    kbm.key("Space", true);
    kbm.key("Return", true);
    m.update(b, tune, &kbm, nullptr, dt, out);
    CHECK(out.thumb[1] == 32767);
    CHECK(out.analog[0] == 255);
    CHECK(out.buttons == device::usb::XPAD_START);
    // Opposite directions cancel.
    kbm.key("A", true);
    kbm.key("D", true);
    m.update(b, tune, &kbm, nullptr, dt, out);
    CHECK(out.thumb[0] == 0);
    kbm.key("D", false);
    kbm.key("S", true);
    m.update(b, tune, &kbm, nullptr, dt, out);
    CHECK(out.thumb[0] == -32768 && out.thumb[1] == 0);
    kbm.clear();

    // Mouse buttons: triggers; motion: right stick by speed.
    kbm.button(1, true);
    kbm.mouse_dx = kMouseFullSpeed * dt * 0.5f;    // half speed to the right
    kbm.mouse_dy = -kMouseFullSpeed * dt * 2.0f;   // fast upwards: clamps
    m.update(b, tune, &kbm, nullptr, dt, out);
    CHECK(out.analog[7] == 255 && out.analog[6] == 0);
    CHECK(out.thumb[2] > 16000 && out.thumb[2] < 16800);
    CHECK(out.thumb[3] == 32767);
    kbm.end_frame();
    m.update(b, tune, &kbm, nullptr, dt, out);
    CHECK(out.thumb[2] == 0 && out.thumb[3] == 0);
    tune.mouse_invert_y = true;
    kbm.mouse_dy = -kMouseFullSpeed * dt;
    m.update(b, tune, &kbm, nullptr, dt, out);
    CHECK(out.thumb[3] == -32768);
    tune.mouse_invert_y = false;
    kbm.clear();

    // Wheel: a pulse on the d-pad.
    kbm.wheel = 1;
    m.update(b, tune, &kbm, nullptr, dt, out);
    CHECK(out.buttons == device::usb::XPAD_DPAD_UP);
    kbm.end_frame();
    m.update(b, tune, &kbm, nullptr, dt, out);
    CHECK(out.buttons == 0);

    // No keyboard routed: keys do nothing.
    kbm.key("W", true);
    m.update(b, tune, nullptr, nullptr, dt, out);
    CHECK(out.thumb[1] == 0);

    // Smoothing: ramps towards full deflection.
    tune.stick_smoothing = 0.1f;
    m.reset();
    m.update(b, tune, &kbm, nullptr, dt, out);
    CHECK(out.thumb[1] > 0 && out.thumb[1] < 32767);
    int16_t prev = out.thumb[1];
    m.update(b, tune, &kbm, nullptr, dt, out);
    CHECK(out.thumb[1] > prev);
    for (int i = 0; i < 20; ++i) m.update(b, tune, &kbm, nullptr, dt, out);
    CHECK(out.thumb[1] == 32767);
    tune.stick_smoothing = 0;
    kbm.clear();

    // Gamepad: buttons, triggers and sticks pass through (SDL +Y down → Xbox +Y up).
    HostPad pad;
    pad.present = true;
    pad.buttons = (1u << 0) | (1u << 11) | (1u << 10);   // a, dpup, rightshoulder (Black)
    pad.axes[AXIS_LEFTX] = 0.5f;
    pad.axes[AXIS_LEFTY] = -1.0f;
    pad.axes[AXIS_RTRIGGER] = 1.0f;
    pad.axes[AXIS_LTRIGGER] = 0.25f;
    m.update(b, tune, nullptr, &pad, dt, out);
    CHECK(out.analog[0] == 255 && out.analog[4] == 255);
    CHECK(out.buttons == device::usb::XPAD_DPAD_UP);
    CHECK(out.analog[7] == 255 && out.analog[6] == 64);
    CHECK(out.thumb[0] == 16384 && out.thumb[1] == 32767);
    tune.pad_deadzone = 0.6f;
    m.update(b, tune, nullptr, &pad, dt, out);
    CHECK(out.thumb[0] == 0 && out.thumb[1] == 32767);
    pad.present = false;
    m.update(b, tune, nullptr, &pad, dt, out);
    CHECK(out.analog[0] == 0 && out.thumb[1] == 0);

    // Rebinding: a custom table.
    Bindings c = b;
    c[PadTarget::A] = {InputSource::make_key("J"), InputSource{}, InputSource{}};
    kbm.key("Space", true);
    m.update(c, tune, &kbm, nullptr, dt, out);
    CHECK(out.analog[0] == 0);
    kbm.key("J", true);
    m.update(c, tune, &kbm, nullptr, dt, out);
    CHECK(out.analog[0] == 255);
}

static void test_fallback_mapping() {
    // A two-axis, ten-button pad without a hat: the axes are its d-pad.
    CHECK(fallback_pad_mapping("0300", "Pad, small", 2, 10, 0) ==
          "0300,Pad  small,x:b0,a:b1,b:b2,y:b3,leftshoulder:b4,rightshoulder:b5,lefttrigger:b6,righttrigger:b7,"
          "back:b8,start:b9,dpup:-a1,dpdown:+a1,dpleft:-a0,dpright:+a0,");
    // Sticks and a hat; buttons past the known thirteen stay unbound.
    const std::string full = fallback_pad_mapping("0300", "", 4, 16, 1);
    CHECK(full.rfind("0300,Gamepad,x:b0,", 0) == 0);
    CHECK(full.find("guide:b12,dpup:h0.1") != std::string::npos && full.find("b13") == std::string::npos);
    CHECK(full.find(",leftx:a0,lefty:a1,rightx:a2,righty:a3,") != std::string::npos);
    // Too little to be a pad.
    CHECK(fallback_pad_mapping("0300", "x", 2, 3, 0).empty());
    CHECK(fallback_pad_mapping("0300", "x", 1, 8, 0).empty());
}

static void test_routes() {
    PortRoute r = route_port("auto", 0, 0);
    CHECK(r.connected && r.kbm && r.pad == -1);
    r = route_port("auto", 0, 2);
    CHECK(r.connected && r.kbm && r.pad == 0);
    r = route_port("auto", 1, 1);
    CHECK(!r.connected);
    r = route_port("auto", 1, 2);
    CHECK(r.connected && !r.kbm && r.pad == 1);
    r = route_port("none", 0, 4);
    CHECK(!r.connected);
    r = route_port("keyboard", 2, 0);
    CHECK(r.connected && r.kbm && r.pad == -1);
    r = route_port("gamepad2", 0, 1);
    CHECK(!r.connected);
    r = route_port("gamepad2", 0, 2);
    CHECK(r.connected && !r.kbm && r.pad == 1);
}

static void test_settings(const std::filesystem::path& dir) {
    Settings s;
    s.library_dirs = {"/games/a", "/games/b c"};
    settings_add_recent(s, "/games/a/x/default.xbe");
    settings_add_recent(s, "/games/a/y/default.xbe");
    settings_add_recent(s, "/games/a/x/default.xbe");
    CHECK(s.recent.size() == 2 && s.recent[0] == "/games/a/x/default.xbe");
    for (int i = 0; i < 20; ++i) settings_add_recent(s, "/r" + std::to_string(i));
    CHECK(s.recent.size() == Settings::kMaxRecent && s.recent[0] == "/r19");
    s.render_scale = 2;
    s.device_threads = false;
    s.audio_device = "Speakers";
    s.audio_volume = 40;
    s.ports[1] = "gamepad2";
    s.tuning.mouse_sensitivity = 1.5f;
    s.tuning.stick_smoothing = 0.05f;
    s.bindings[PadTarget::A] = {InputSource::make_key("Left Alt"), InputSource{}, InputSource::pad_button(1)};
    s.bindings[PadTarget::B] = {};
    parse_chord("F3", s.hotkeys[HotkeyAction::Library].primary);
    parse_chord("P", s.hotkeys[HotkeyAction::Screenshot].primary);
    s.show_overlay = true;
    s.network_nat = true;
    s.eeprom_path = "/xbox/my eeprom.bin";
    s.eeprom_key_path = "/xbox/eeprom_key.bin";
    s.dvd_path = "/xbox/My Game.iso";

    Settings t;
    CHECK(settings_from_text(settings_to_text(s), t));
    CHECK(t.library_dirs == s.library_dirs);
    CHECK(t.recent == s.recent);
    CHECK(t.render_scale == 2 && !t.device_threads && t.ram_mb == 128);
    CHECK(t.audio_device == "Speakers" && t.audio_volume == 40 && !t.audio_muted);
    CHECK(t.ports[0] == "auto" && t.ports[1] == "gamepad2");
    CHECK(t.tuning.mouse_sensitivity == 1.5f && t.tuning.stick_smoothing == 0.05f);
    for (int i = 0; i < kTargetCount; ++i) CHECK(t.bindings.map[size_t(i)] == s.bindings.map[size_t(i)]);
    CHECK(t.hotkeys.shown(HotkeyAction::Library) == "F3" && t.hotkeys.shown(HotkeyAction::ReleaseMouse) == "Escape");
    CHECK(t.hotkeys.shown(HotkeyAction::Screenshot) == "P" && t.hotkeys.shown(HotkeyAction::Pause) == "F6" && t.show_overlay);
    CHECK(t.network_nat && t.eeprom_path == "/xbox/my eeprom.bin" && t.eeprom_key_path == "/xbox/eeprom_key.bin");
    CHECK(t.dvd_path == "/xbox/My Game.iso" && Settings{}.dvd_path.empty());
    // Controller port devices and the Steel Battalion keys: controllers
    // and the built-in keys by default (no devices spec: nothing plugged).
    CHECK(Settings{}.port_devices[0] == "controller" && Settings{}.port_devices[3] == "controller");
    CHECK(Settings{}.sbc_keys == SbcKeys::defaults() && port_devices_spec(Settings{}.port_devices).empty());
    CHECK(Settings{}.sbc_keys.key[device::usb::SBC_F1] == InputSource::make_key("Keypad 7"));
    CHECK(port_device_valid("controller") && port_device_valid("sbc") && port_device_valid("usb:045e:0202"));
    CHECK(!port_device_valid("usb:45e:202") && !port_device_valid("usb:045e-0202") && !port_device_valid("usb:045g:0202") &&
          !port_device_valid("SBC") && !port_device_valid(""));
    Settings pd;
    pd.port_devices[0] = "sbc";
    pd.port_devices[2] = "usb:045e:0202";
    CHECK(port_devices_spec(pd.port_devices) == "1:sbc,3:usb:045e:0202");
    CHECK(port_devices_from_spec("1:sbc,3:usb:045e:0202") == pd.port_devices);
    CHECK(port_devices_from_spec("") == Settings{}.port_devices);
    const auto odd = port_devices_from_spec("2:wheel,5:sbc,4:sbc,x");
    CHECK(odd[1] == "controller" && odd[3] == "sbc" && odd[0] == "controller");
    pd.sbc_keys.key[device::usb::SBC_F1] = InputSource::make_key("F");
    pd.sbc_keys.key[device::usb::SBC_EJECT] = InputSource{};
    pd.sbc_keys.key[device::usb::SBC_IGNITION] = InputSource::mouse_button(2);
    Settings pd2;
    CHECK(settings_from_text(settings_to_text(pd), pd2) && pd2.port_devices == pd.port_devices && pd2.sbc_keys == pd.sbc_keys);
    CHECK(settings_to_text(pd).find("port1_device = sbc") != std::string::npos);
    CHECK(settings_to_text(pd).find("\n[steel_battalion]\n") != std::string::npos);
    CHECK(settings_to_text(pd).find("\nf1 = Key:F\n") != std::string::npos);
    CHECK(settings_to_text(pd).find("\neject =\n") != std::string::npos);
    Settings pd3;
    CHECK(!settings_from_text("[input]\nport2_device = wheel\n", pd3) && pd3.port_devices[1] == "controller");
    CHECK(!settings_from_text("[steel_battalion]\nf2 = Pad:A\n", pd3) && pd3.sbc_keys == SbcKeys::defaults());
    CHECK(!settings_from_text("[steel_battalion]\nf2 = Mouse:X+\n", pd3) && pd3.sbc_keys == SbcKeys::defaults());
    CHECK(settings_from_text("[steel_battalion]\naimx = Key:A\nnosuch = Key:B\n", pd3) && pd3.sbc_keys == SbcKeys::defaults());
    CHECK(settings_from_text("[steel_battalion]\nf2 = Mouse:Wheel+\n", pd3) &&
          pd3.sbc_keys.key[device::usb::SBC_F2] == InputSource::mouse_wheel(+1));
    for (int b = 0; b < device::usb::SBC_BUTTON_COUNT; ++b)
        CHECK(sbc_button_id(b) && sbc_button_of(sbc_button_id(b)) == b && std::string(sbc_button_label(b)) != "?");
    CHECK(sbc_button_of("aimx") == -1 && sbc_button_of("nosuch") == -1);
    Settings off;
    CHECK(settings_from_text("[network]\nmode = off\n", off) && !off.network_nat && off.eeprom_path.empty());
    CHECK(!settings_from_text("[network]\nmode = bridge\n", off));
    // Title updates: blocked unless the file allows them.
    CHECK(!Settings{}.title_updates_allow);
    Settings tu;
    tu.title_updates_allow = true;
    Settings tu2;
    CHECK(settings_from_text(settings_to_text(tu), tu2) && tu2.title_updates_allow);
    CHECK(settings_from_text("[network]\ntitle_updates = block\n", tu2) && !tu2.title_updates_allow);
    CHECK(!settings_from_text("[network]\ntitle_updates = ask\n", tu2) && !tu2.title_updates_allow);
    // AV pack (HDTV by default, as the console's SMC reports) and the front panel's hotkeys.
    CHECK(Settings{}.av_pack == "hdtv" && av_pack_index("hdtv") == 0 && kAvPacks[0].smc == 0x01);
    CHECK(kAvPacks[av_pack_index("none")].smc == 0x07 && kAvPacks[av_pack_index("scart")].smc == 0x00);
    CHECK(av_pack_index("component") < 0);
    Settings av;
    av.av_pack = "svideo";
    parse_chord("F10", av.hotkeys[HotkeyAction::Power].primary);
    Settings av2;
    CHECK(settings_from_text(settings_to_text(av), av2) && av2.av_pack == "svideo" && kAvPacks[av_pack_index(av2.av_pack)].smc == 0x04);
    CHECK(av2.hotkeys.shown(HotkeyAction::Power) == "F10" && av2.hotkeys.shown(HotkeyAction::Eject) == "F7" &&
          av2.hotkeys.shown(HotkeyAction::NextDisc) == "F8");
    CHECK(!settings_from_text("[system]\nav_pack = hdmi\n", av2) && av2.av_pack == "svideo");
    // Video modes (EEPROM VideoFlags): nothing by default, written only when chosen or overriding.
    CHECK(Settings{}.video_modes == 0 && !Settings{}.video_override);
    CHECK(video_flags_to_apply(0, false) == -1 && video_flags_to_apply(0, true) == 0);
    CHECK(video_flags_to_apply(kVideoFlag480p | kVideoFlag720p, false) == 0x0A);
    Settings vm;
    vm.video_modes = kVideoFlag480p | kVideoFlag1080i | kVideoFlagWidescreen;
    vm.video_override = true;
    Settings vm2;
    CHECK(settings_from_text(settings_to_text(vm), vm2) && vm2.video_modes == 0x0D && vm2.video_override);
    CHECK(settings_to_text(vm).find("video_modes = 480p, 1080i, widescreen") != std::string::npos);
    CHECK(settings_from_text("[system]\nvideo_modes =\n", vm2) && vm2.video_modes == 0);
    CHECK(!settings_from_text("[system]\nvideo_modes = 720p, 4k\n", vm2) && vm2.video_modes == kVideoFlag720p);
    // Display: Faithful by default; preset and Custom knobs saved.
    CHECK(Settings{}.display_preset == systems::xbox::PresentPreset::Faithful);
    Settings dp;
    dp.display_preset = systems::xbox::PresentPreset::Custom;
    dp.display_custom = systems::xbox::apply_monitor(dp.display_custom, systems::xbox::MonitorPreset::ApertureGrilleTv);
    dp.display_custom.aspect = systems::xbox::AspectMode::Force16x9;
    dp.display_custom.overscan = 0.05f;
    dp.display_custom.flicker = systems::xbox::FlickerMode::Forced;
    dp.display_custom.flicker_level = 3;
    Settings dp2;
    CHECK(settings_from_text(settings_to_text(dp), dp2) && dp2.display_preset == systems::xbox::PresentPreset::Custom);
    CHECK(dp2.display_custom == dp.display_custom);
    CHECK(!settings_from_text("[display]\npreset = crt\noverscan = 0.9\n", dp2) && dp2.display_custom.overscan == 0.15f);
    // Video standard: Auto by default; saved; unknown names refused.
    CHECK(Settings{}.video_standard == "auto" && !Settings{}.pal60);
    Settings vs;
    vs.video_standard = "pal-i";
    vs.pal60 = true;
    Settings vs2;
    CHECK(settings_from_text(settings_to_text(vs), vs2) && vs2.video_standard == "pal-i" && vs2.pal60);
    CHECK(!settings_from_text("[system]\nvideo_standard = secam\n", vs2) && vs2.video_standard == "pal-i");
    CHECK(video_standard_index("ntsc-j") == 2 && video_standard_index("x") < 0);
    // Fast disc loading: off by default, saved.
    CHECK(!Settings{}.fast_disc);
    Settings fd;
    fd.fast_disc = true;
    Settings fd2;
    CHECK(settings_from_text(settings_to_text(fd), fd2) && fd2.fast_disc);
    // The game region following the title: off by default (a console never switches), saved.
    CHECK(!Settings{}.region_follow_title);
    Settings rg;
    rg.region_follow_title = true;
    Settings rg2;
    CHECK(settings_from_text(settings_to_text(rg), rg2) && rg2.region_follow_title);
    // The console language: the EEPROM's by default, saved, unknown names refused.
    CHECK(Settings{}.language == "auto" && kLanguages[language_index("auto")].value == 0);
    Settings lg;
    lg.language = "german";
    Settings lg2;
    CHECK(settings_from_text(settings_to_text(lg), lg2) && lg2.language == "german" &&
          kLanguages[language_index(lg2.language)].value == 3);
    CHECK(!settings_from_text("[system]\nlanguage = klingon\n", lg2) && lg2.language == "german");

    // The console MAC address: none until made; made once (locally
    // administered unicast), then kept; saved in the canonical form; a bad
    // value in the file is rejected (the setting keeps what it had).
    Settings mc;
    CHECK(mc.mac.empty() && ensure_console_mac(mc) && !mc.mac.empty());
    const std::string made = mc.mac;
    CHECK(!ensure_console_mac(mc) && mc.mac == made);
    CHECK(normalize_mac(made) == made && (std::stoi(made.substr(0, 2), nullptr, 16) & 3) == 2);
    Settings mc2;
    CHECK(settings_from_text(settings_to_text(mc), mc2) && mc2.mac == made);
    CHECK(settings_from_text("[network]\nmac = 00-50-f2-12-34-56\n", mc2) && mc2.mac == "00:50:F2:12:34:56");
    CHECK(!settings_from_text("[network]\nmac = 01:00:5E:00:00:01\n", mc2) && mc2.mac == "00:50:F2:12:34:56");
    CHECK(!settings_from_text("[network]\nmac = junk\n", mc2) && mc2.mac == "00:50:F2:12:34:56");
    CHECK(normalize_mac("00:00:00:00:00:00").empty() && normalize_mac("02:12:34:56:78").empty());
    // The certificate key from the BIOS: opt-in, off by default; saved.
    CHECK(!Settings{}.cert_key_from_bios);
    mc.cert_key_from_bios = true;
    Settings mc4;
    CHECK(settings_from_text(settings_to_text(mc), mc4) && mc4.cert_key_from_bios);
    // XERMU_MAC over the settings' MAC (a bad one: the settings'); the
    // replay line carries the MAC and the certificate-key switch.
    CHECK(effective_console_mac("02:12:34:56:78:9A", nullptr) == "02:12:34:56:78:9A");
    CHECK(effective_console_mac("02:12:34:56:78:9A", "06-aa-bb-cc-dd-ee") == "06:AA:BB:CC:DD:EE");
    CHECK(effective_console_mac("02:12:34:56:78:9A", "junk") == "02:12:34:56:78:9A");
    ReplayConsole rc = replay_console("06:AA:BB:CC:DD:EE", false, "/b/bios.bin", "/b/mcpx.bin", "");
    CHECK(rc.env == " XERMU_MAC=06:AA:BB:CC:DD:EE" && rc.args.empty());
    rc = replay_console("", true, "/b/bios.bin", "/b/mcpx.bin", "");
    CHECK(rc.env == " XERMU_KEY_BIOS='/b/bios.bin'" && rc.args == " --cert-key-from-bios --mcpx '/b/mcpx.bin'");
    // The certificate key's BIOS files for a title's boot: the found ones
    // only with the switch on and not for a BIOS boot.
    const BiosFiles found{"/b/bios.bin", "/b/mcpx.bin", ""};
    CHECK(cert_key_bios_files(true, false, found).bios == "/b/bios.bin" &&
          cert_key_bios_files(true, false, found).mcpx == "/b/mcpx.bin");
    CHECK(cert_key_bios_files(false, false, found).bios.empty() && cert_key_bios_files(true, true, found).bios.empty());
    Settings mc3;
    CHECK(ensure_console_mac(mc3) && mc3.mac != made);   // each install its own

    // Partial and malformed files: the rest keeps its defaults.
    Settings u;
    CHECK(!settings_from_text("[system]\nrender_scale = 9\nram_mb = x\n[bindings]\nY = Key:U\njunk\n", u));
    CHECK(u.render_scale == kMaxRenderScale && u.ram_mb == 128);
    CHECK(u.bindings[PadTarget::Y][0] == InputSource::make_key("U") && u.bindings[PadTarget::Y][2].empty());
    CHECK(u.bindings[PadTarget::X] == Bindings::defaults()[PadTarget::X]);

    // File round trip (UTF-8 path).
    const std::string file = path_to_utf8(dir / "cfg \xc3\xa9" / "xermu.ini");
    Settings missing;
    CHECK(!settings_load(file, missing));
    CHECK(settings_save(file, s));
    CHECK(settings_save(file, s));   // over an existing file
    Settings v;
    CHECK(settings_load(file, v));
    CHECK(v.library_dirs == s.library_dirs && v.recent == s.recent && v.hotkeys.shown(HotkeyAction::Library) == "F3");

    // First-run suggestions: only folders that exist.
    std::filesystem::create_directories(dir / "home" / "Xbox" / "Games");
    auto sug = suggested_library_dirs(path_to_utf8(dir / "home"));
    CHECK(sug.size() == 1 && sug[0].find("Games") != std::string::npos);
    CHECK(suggested_library_dirs("").empty());

    // UI scale: 0 = auto, otherwise percent clamped to 100..300.
    Settings w;
    CHECK(w.ui_scale == 0);
    CHECK(settings_from_text("[ui]\nui_scale = 150\n", w) && w.ui_scale == 150);
    CHECK(settings_from_text("[ui]\nui_scale = 900\n", w) && w.ui_scale == 300);
    Settings w2;
    CHECK(settings_from_text(settings_to_text(w), w2) && w2.ui_scale == 300);
    CHECK(w2.text_size == kTextNormal);
    CHECK(settings_from_text("[ui]\ntext_size = huge\n", w) && w.text_size == kTextHuge);
    CHECK(settings_from_text(settings_to_text(w), w2) && w2.text_size == kTextHuge);
}

// Steam Deck / Gaming Mode detection, UI scale, start in fullscreen.
static void test_host_env() {
    auto env_of = [](std::vector<std::pair<const char*, const char*>> vars) {
        return detect_host_env([vars](const char* name) -> const char* {
            for (auto& [k, v] : vars)
                if (!strcmp(k, name)) return v;
            return nullptr;
        });
    };
    const HostEnv desk = env_of({{"XDG_CURRENT_DESKTOP", "KDE"}});
    CHECK(!desk.steam_deck && !desk.gaming_mode);
    const HostEnv deck_desktop = env_of({{"SteamDeck", "1"}, {"XDG_CURRENT_DESKTOP", "KDE"}});
    CHECK(deck_desktop.steam_deck && !deck_desktop.gaming_mode);
    CHECK(env_of({{"SteamGamepadUI", "1"}}).gaming_mode);
    CHECK(env_of({{"XDG_CURRENT_DESKTOP", "gamescope"}}).gaming_mode);
    CHECK(!env_of({{"SteamDeck", "0"}, {"SteamGamepadUI", "0"}}).gaming_mode);

    // in: percent, text size, display scale, screen, window.
    auto scale = [](int pct, int text, float dpi, int sw, int sh, int ww, int wh, const HostEnv& env) {
        UiScaleInput in;
        in.setting_percent = pct, in.text_size = text, in.display_scale = dpi;
        in.screen_w = sw, in.screen_h = sh, in.window_w = ww, in.window_h = wh;
        return ui_scale_for(in, env);
    };
    // Small, no screen known: the display scale (the old behaviour).
    CHECK(scale(0, kTextSmall, 1.0f, 0, 0, 0, 0, desk) == 1.0f);
    CHECK(scale(0, kTextSmall, 2.0f, 0, 0, 0, 0, desk) == 2.0f);
    CHECK(scale(0, kTextSmall, 1.1f, 0, 0, 0, 0, desk) == 1.0f);              // steps of 1/8
    CHECK(scale(0, kTextSmall, 0.0f, 0, 0, 0, 0, desk) == 1.0f);              // unknown display scale
    CHECK(scale(0, kTextSmall, 1.0f, 0, 0, 0, 0, deck_desktop) == 1.5f);
    CHECK(scale(0, kTextSmall, 2.0f, 0, 0, 0, 0, deck_desktop) == 2.0f);
    CHECK(scale(125, kTextSmall, 1.0f, 0, 0, 0, 0, deck_desktop) == 1.25f);   // the setting wins
    CHECK(scale(500, kTextSmall, 1.0f, 0, 0, 0, 0, desk) == 4.0f);
    // Auto, Normal: the window's size (fullscreen: the screen's) ...
    CHECK(scale(0, kTextNormal, 1.0f, 1920, 1080, 1920, 1080, desk) == 2.0f);   // 1.5 x 1.4 = 2.1
    CHECK(scale(0, kTextNormal, 1.0f, 1920, 1080, 1920, 1017, desk) == 1.875f); // maximised: 1.41 x 1.4
    CHECK(scale(0, kTextNormal, 1.0f, 1280, 720, 1280, 720, desk) == 1.375f);   // 1.4
    CHECK(scale(0, kTextNormal, 1.0f, 3840, 2160, 3840, 2160, desk) == 4.0f);
    CHECK(scale(0, kTextSmall, 1.0f, 1920, 1080, 1920, 1080, desk) == 1.5f);
    CHECK(scale(0, kTextNormal, 1.0f, 0, 0, 0, 0, desk) == 1.375f);            // nothing known
    CHECK(scale(0, kTextNormal, 1.0f, 3840, 2160, 0, 0, desk) == 4.0f);        // window unknown: the screen
    // ... so a window grows and shrinks the UI (F11 included) ...
    CHECK(scale(0, kTextNormal, 1.0f, 1920, 1080, 1280, 720, desk) == 1.375f);
    CHECK(scale(0, kTextNormal, 1.0f, 3840, 2160, 2560, 1440, desk) == 2.75f);  // 2 x 1.4
    CHECK(scale(0, kTextNormal, 1.0f, 1920, 1080, 640, 360, desk) == 1.0f);
    CHECK(scale(0, kTextNormal, 2.0f, 1920, 1080, 640, 360, desk) == 2.0f);    // not below the display's
    // ... the Deck's 1.5 on its panel; a set percentage is not fitted.
    CHECK(scale(0, kTextNormal, 1.0f, 1280, 800, 1280, 800, deck_desktop) == 1.5f);
    CHECK(scale(0, kTextNormal, 1.0f, 1920, 1080, 1920, 1080, deck_desktop) == 2.0f);   // docked to a TV
    CHECK(scale(100, kTextHuge, 1.0f, 1920, 1080, 640, 360, desk) == 2.25f);
    CHECK(scale(200, kTextLarge, 1.0f, 0, 0, 0, 0, desk) == 3.5f);
    // Text size names.
    for (int i = 0; i < kTextSizes; ++i) CHECK(text_size_from_name(text_size_name(i)) == i);
    CHECK(text_size_from_name("tiny") == -1);
    CHECK(text_size_factor(kTextSmall) == 1.0f && text_size_factor(99) == 1.0f);
    // The window at start: two thirds of the screen, at least 1280x720 within 90 %.
    int ww = 0, wh = 0;
    initial_window_size(1920, 1080, ww, wh);
    CHECK(ww == 1280 && wh == 720);
    initial_window_size(3840, 2160, ww, wh);
    CHECK(ww == 2560 && wh == 1440);
    initial_window_size(2560, 1600, ww, wh);
    CHECK(ww == 1706 && wh == 959);
    initial_window_size(1366, 768, ww, wh);
    CHECK(ww == 1228 && wh == 690);
    initial_window_size(0, 0, ww, wh);
    CHECK(ww == 1280 && wh == 720);

    CHECK(!start_fullscreen(0, desk));
    CHECK(start_fullscreen(0, deck_desktop));
    CHECK(start_fullscreen(1, desk));
    CHECK(!start_fullscreen(-1, deck_desktop));
}

// The controller menu's Back + Start hold.
static void test_menu_hold() {
    const uint32_t back = 1u << kPadButtonBack, start = 1u << kPadButtonStart;
    CHECK(menu_combo_held(back | start) && menu_combo_held(back | start | 1u));
    CHECK(!menu_combo_held(back) && !menu_combo_held(start) && !menu_combo_held(0));

    HoldTrigger h;
    CHECK(h.hold_ms == kMenuHoldMs && kMenuHoldMs == 1000);
    CHECK(!h.update(true, 5000));                // the hold starts
    CHECK(!h.update(true, 5999));                // not yet
    CHECK(h.update(true, 6000));                 // a second: fires
    CHECK(!h.update(true, 6016) && !h.update(true, 9000));   // once per hold
    CHECK(!h.update(false, 9016));               // released
    CHECK(!h.update(true, 10000));               // a new hold starts over
    CHECK(!h.update(true, 10500));
    CHECK(!h.update(false, 10600));              // released early: nothing
    CHECK(!h.update(true, 10700));
    CHECK(!h.update(true, 11600));               // timed from 10700, not 10000
    CHECK(h.update(true, 11700));
}

// The controller file browser's listing.
static void test_file_browser(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    const fs::path root = dir / "browse";
    fs::create_directories(root / "b games");
    fs::create_directories(root / "A folder");
    fs::create_directories(root / ".hidden");
    for (const char* f : {"default.XBE", "disc.iso", "notes.txt", "Zeta.xiso", ".dot.xbe"})
        std::ofstream(root / f) << "x";
    const std::string r = path_to_utf8(root);
    auto names = [](const std::vector<BrowserEntry>& v) {
        std::string s;
        for (const auto& e : v) s += (e.dir ? "[" + e.name + "]" : e.name) + ";";
        return s;
    };
    CHECK(names(list_dir(r, {"xbe", "iso", "xiso"}, false)) == "[A folder];[b games];default.XBE;disc.iso;Zeta.xiso;");
    CHECK(names(list_dir(r, {}, false)) == "[A folder];[b games];default.XBE;disc.iso;notes.txt;Zeta.xiso;");
    CHECK(names(list_dir(r, {"xbe"}, true)) == "[A folder];[b games];");
    CHECK(list_dir(path_to_utf8(root / "missing"), {}, false).empty());
    const auto v = list_dir(r, {"xbe"}, false);
    CHECK(v.size() == 3 && path_from_utf8(v[2].path) == root / "default.XBE");

    CHECK(path_from_utf8(parent_dir(path_to_utf8(root / "b games"))) == root);
    CHECK(path_from_utf8(parent_dir(path_to_utf8(root / "b games") + "/")) == root);
#ifndef _WIN32
    CHECK(parent_dir("/") == "");
    CHECK(parent_dir("/run") == "/");
#endif
    const auto places = browser_places(path_to_utf8(root));
    CHECK(!places.empty() && places[0].first == "Home");
    CHECK(browser_places(path_to_utf8(root / "missing")).empty() || browser_places(path_to_utf8(root / "missing"))[0].first != "Home");
}

// A minimal XBE: image header + certificate with a title and title ID.
// A zip with its members stored (no compression), for the archive reads.
static void write_stored_zip(const std::filesystem::path& p,
                             const std::vector<std::pair<std::string, std::vector<uint8_t>>>& members) {
    auto crc32 = [](const std::vector<uint8_t>& d) {
        uint32_t c = 0xFFFFFFFFu;
        for (uint8_t b : d) {
            c ^= b;
            for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
        return ~c;
    };
    std::vector<uint8_t> out, central;
    auto put = [](std::vector<uint8_t>& v, uint32_t x, int n) { for (int i = 0; i < n; ++i) v.push_back(uint8_t(x >> (8 * i))); };
    for (const auto& [name, data] : members) {
        const uint32_t crc = crc32(data), size = uint32_t(data.size()), at = uint32_t(out.size());
        put(out, 0x04034B50, 4); put(out, 20, 2); put(out, 0, 2); put(out, 0, 2); put(out, 0, 4);
        put(out, crc, 4); put(out, size, 4); put(out, size, 4); put(out, uint32_t(name.size()), 2); put(out, 0, 2);
        out.insert(out.end(), name.begin(), name.end());
        out.insert(out.end(), data.begin(), data.end());
        put(central, 0x02014B50, 4); put(central, 20, 2); put(central, 20, 2); put(central, 0, 2); put(central, 0, 2);
        put(central, 0, 4); put(central, crc, 4); put(central, size, 4); put(central, size, 4);
        put(central, uint32_t(name.size()), 2); put(central, 0, 2); put(central, 0, 2); put(central, 0, 2);
        put(central, 0, 2); put(central, 0, 4); put(central, at, 4);
        central.insert(central.end(), name.begin(), name.end());
    }
    const uint32_t cd_at = uint32_t(out.size()), cd_size = uint32_t(central.size()), n = uint32_t(members.size());
    out.insert(out.end(), central.begin(), central.end());
    put(out, 0x06054B50, 4); put(out, 0, 2); put(out, 0, 2); put(out, n, 2); put(out, n, 2);
    put(out, cd_size, 4); put(out, cd_at, 4); put(out, 0, 2);
    std::ofstream o(p, std::ios::binary);
    o.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
}

static void write_xbe(const std::filesystem::path& p, const char* title, uint32_t title_id) {
    std::filesystem::create_directories(p.parent_path());
    std::vector<uint8_t> f(0x1000, 0);
    auto put32 = [&](size_t off, uint32_t v) { memcpy(&f[off], &v, 4); };
    put32(0, 0x48454258);           // "XBEH"
    put32(0x104, 0x10000);          // base address
    put32(0x118, 0x10000 + 0x400);  // certificate VA
    put32(0x400, 0x1D0);            // certificate size
    put32(0x408, title_id);
    for (size_t i = 0; title[i] && i < 40; ++i) f[0x40C + 2 * i] = uint8_t(title[i]);
    std::ofstream o(p, std::ios::binary);
    o.write(reinterpret_cast<const char*>(f.data()), std::streamsize(f.size()));
}

static void test_library(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    const fs::path games = dir / "lib" / "Games", samples = dir / "lib" / "Samples";
    write_xbe(games / "Halo" / "default.xbe", "Halo", 0x4D530004);
    write_xbe(games / "Halo" / "maps" / "other.xbe", "Not listed", 1);   // under a default.xbe: skipped
    write_xbe(games / "Namco" / "Default.XBE", "Namco Museum", 0x4E4D0001);
    write_xbe(games / "Namco" / "Namco50.xbe", "Namco 50 (inner)", 2);    // beside default.xbe: skipped
    write_xbe(samples / "Gamepad" / "Gamepad.xbe", "Gamepad", 0xFFFF0001);
    write_xbe(samples / "Two" / "One.xbe", "", 0);                        // no title: folder name
    write_xbe(samples / "Two" / "Two.xbe", "Second", 3);
    write_xbe(samples / "a" / "b" / "c" / "d" / "e" / "Deep.xbe", "Deep", 4);   // sub-folders at any depth
    {   // a link back up: walked once (where links can be made)
        std::error_code ec;
        fs::create_directory_symlink(samples, samples / "a" / "loop", ec);
    }
    { std::ofstream o(samples / "Gamepad" / "notes.txt"); o << "x"; }
    { std::ofstream o(samples / "Broken.xbe"); o << "not an xbe"; }

    auto all = scan_library({path_to_utf8(games), path_to_utf8(samples), path_to_utf8(games),
                             path_to_utf8(dir / "missing")});
    CHECK(all.size() == 7);
    // Sorted by title, case-insensitive.
    bool has_broken = false;
    for (auto& e : all) if (e.title == "Broken") has_broken = true;
    CHECK(has_broken);   // unreadable XBE: listed under its file name, invalid
    for (auto& e : all) {
        if (e.title == "Halo") CHECK(e.title_id == 0x4D530004 && e.valid && e.folder == "Halo");
        if (e.title == "Two") CHECK(e.title_id == 0 && e.path.find("One.xbe") != std::string::npos);
        if (e.title == "Broken") CHECK(!e.valid);
        CHECK(e.available);
    }
    bool has_deep = false;
    for (auto& e : all) if (e.title == "Deep") has_deep = true;
    CHECK(has_deep);
    for (size_t i = 1; i < all.size(); ++i) CHECK(title_less(all[i - 1], all[i]));

    // What is gone: folders, titles, titles in archives (by their archive).
    CHECK(dir_available(path_to_utf8(games)) && !dir_available(path_to_utf8(dir / "missing")));
    CHECK(path_available(path_to_utf8(games / "Halo" / "default.xbe")));
    CHECK(!path_available(path_to_utf8(games / "Gone" / "default.xbe")));
    CHECK(!path_available(path_to_utf8(dir / "gone.7z") + "!/Gone/default.xbe"));
    CHECK(path_available(path_to_utf8(samples / "Broken.xbe") + "!/x/default.xbe"));   // the outer file decides
    {
        TitleEntry m = missing_entry(path_to_utf8(games / "Gone" / "default.xbe"));
        CHECK(!m.available && m.title == "Gone" && m.folder == "Gone");
        m = missing_entry(path_to_utf8(dir / "Gone Game.7z") + "!/");
        CHECK(!m.available && m.title == "Gone Game.7z");
        m = missing_entry(path_to_utf8(samples / "Pad" / "Pad.xbe"));
        CHECK(m.title == "Pad.xbe" && m.folder == "Pad");
    }

    auto f = filter_titles(all, "");
    CHECK(f.size() == all.size());
    f = filter_titles(all, "HALO");
    CHECK(f.size() == 1 && all[size_t(f[0])].title == "Halo");
    f = filter_titles(all, "nam mus");
    CHECK(f.size() == 1 && all[size_t(f[0])].title == "Namco Museum");
    f = filter_titles(all, "samples");   // matches the library folder in the path
    CHECK(f.size() == 5);
    f = filter_titles(all, "4d530004");  // title ID
    CHECK(f.size() == 1);
    f = filter_titles(all, "zzz");
    CHECK(f.empty());

    TitleEntry e = make_entry(path_to_utf8(games / "Halo" / "default.xbe"));
    CHECK(e.valid && e.title == "Halo" && e.title_id == 0x4D530004);

    // An XISO is listed, named from its default.xbe; a .iso without an
    // XDVDFS volume is not.  The image: volume descriptor at sector 32, the
    // root directory (default.xbe alone) at 33, the XBE from 34.
    const fs::path isos = dir / "lib" / "Isos";
    write_xbe(isos / "x.xbe.tmp", "Disc Game", 0x58540002);
    std::vector<uint8_t> xbe(0x1000);
    { std::ifstream in(isos / "x.xbe.tmp", std::ios::binary); in.read(reinterpret_cast<char*>(xbe.data()), 0x1000); }
    fs::remove(isos / "x.xbe.tmp");
    std::vector<uint8_t> img(36 * 2048, 0);
    auto put32 = [&](size_t off, uint32_t v) { memcpy(&img[off], &v, 4); };
    memcpy(&img[32 * 2048], "MICROSOFT*XBOX*MEDIA", 20);
    memcpy(&img[32 * 2048 + 0x7EC], "MICROSOFT*XBOX*MEDIA", 20);
    put32(32 * 2048 + 0x14, 33);
    put32(32 * 2048 + 0x18, 2048);
    memset(&img[33 * 2048], 0xFF, 2048);
    put32(33 * 2048, 0);                       // no subtrees
    put32(33 * 2048 + 4, 34);
    put32(33 * 2048 + 8, uint32_t(xbe.size()));
    img[33 * 2048 + 12] = 0x20;
    img[33 * 2048 + 13] = 11;
    memcpy(&img[33 * 2048 + 14], "default.xbe", 11);
    memcpy(&img[34 * 2048], xbe.data(), xbe.size());
    { std::ofstream o(isos / "Game.iso", std::ios::binary); o.write(reinterpret_cast<const char*>(img.data()), std::streamsize(img.size())); }
    { std::ofstream o(isos / "junk.iso", std::ios::binary); o << std::string(40 * 2048, 'x'); }
    auto discs = scan_library({path_to_utf8(isos)});
    CHECK(discs.size() == 1 && discs[0].title == "Disc Game" && discs[0].title_id == 0x58540002 && discs[0].valid &&
          discs[0].path.find("Game.iso") != std::string::npos);

    // The XBE a boot runs (peek_title_id, per-game settings): on the host,
    // a disc's default.xbe or a named file of it, an XBE in an archive, a
    // disc in an archive.
    uint32_t id = 0;
    std::string name;
    CHECK(peek_title_id(path_to_utf8(games / "Halo" / "default.xbe"), "", id, name) && id == 0x4D530004 && name == "Halo");
    CHECK(peek_title_id(path_to_utf8(isos / "Game.iso"), "", id, name) && id == 0x58540002 && name == "Disc Game");
    CHECK(peek_title_id(path_to_utf8(isos / "Game.iso"), "default.xbe", id, name) && id == 0x58540002);
    CHECK(!peek_title_id(path_to_utf8(isos / "Game.iso"), "other.xbe", id, name) && id == 0);
    CHECK(!peek_title_id(path_to_utf8(isos / "junk.iso"), "", id, name) && id == 0);
    {   // a stored zip: the XBE and the disc image as members
        std::vector<uint8_t> halo(0x1000);
        { std::ifstream in(games / "Halo" / "default.xbe", std::ios::binary); in.read(reinterpret_cast<char*>(halo.data()), 0x1000); }
        const fs::path zip = dir / "lib" / "peek.zip";
        write_stored_zip(zip, {{"Halo/default.xbe", halo}, {"Game.iso", img}});
        CHECK(peek_title_id(path_to_utf8(zip) + "!/Halo/default.xbe", "", id, name) && id == 0x4D530004);
        CHECK(peek_title_id(path_to_utf8(zip) + "!/Game.iso", "", id, name) && id == 0x58540002 && name == "Disc Game");
    }
}

static void test_network(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    // A made-up EEPROM with valid checksums.
    uint8_t raw[systems::xbox::XboxEeprom::SIZE] = {};
    memcpy(raw + systems::xbox::XboxEeprom::SERIAL, "123456789012", 12);
    const uint8_t mac[6] = {0x00, 0x50, 0xF2, 0x12, 0x34, 0x56};
    memcpy(raw + systems::xbox::XboxEeprom::MAC, mac, 6);
    uint32_t sum = systems::xbox::XboxEeprom::checksum(raw + systems::xbox::XboxEeprom::SERIAL, 0x2C);
    memcpy(raw + systems::xbox::XboxEeprom::FACTORY_CHECKSUM, &sum, 4);
    sum = systems::xbox::XboxEeprom::checksum(raw + systems::xbox::XboxEeprom::USER + 4, 0x5C);
    memcpy(raw + systems::xbox::XboxEeprom::USER, &sum, 4);
    const fs::path eeprom = dir / "eeprom.bin", key = dir / "eeprom_key.bin", junk = dir / "notes.txt";
    std::ofstream(eeprom, std::ios::binary).write(reinterpret_cast<const char*>(raw), sizeof raw);
    std::ofstream(key, std::ios::binary) << std::string(16, '\x11');
    std::ofstream(junk, std::ios::binary) << "hello";

    EepromSummary e = describe_eeprom(path_to_utf8(eeprom), "");
    CHECK(e.loaded && e.factory_ok && e.user_ok);
    CHECK(e.serial == "123456789012" && e.mac == "00:50:F2:12:34:56");
    CHECK(e.security == "no key" && !e.security_ok);
    e = describe_eeprom(path_to_utf8(eeprom), path_to_utf8(key));
    CHECK(e.loaded && e.security == "key does not match");   // nothing was encrypted with it
    e = describe_eeprom(path_to_utf8(junk), "");
    CHECK(!e.loaded && e.error.find("256 bytes") != std::string::npos);
    CHECK(!describe_eeprom("", "").loaded);

    CHECK(looks_like_eeprom(path_to_utf8(eeprom)));
    CHECK(!looks_like_eeprom(path_to_utf8(junk)) && !looks_like_eeprom(path_to_utf8(key)));
    raw[systems::xbox::XboxEeprom::SERIAL] ^= 1;   // factory checksum off: not taken for an EEPROM when dropped
    const fs::path bad = dir / "bad.bin";
    std::ofstream(bad, std::ios::binary).write(reinterpret_cast<const char*>(raw), sizeof raw);
    CHECK(!looks_like_eeprom(path_to_utf8(bad)));
    CHECK(looks_like_eeprom_key(path_to_utf8(key)) && !looks_like_eeprom_key(path_to_utf8(junk)));

    const std::string dot = " \xc2\xb7 ";
    NetStatusView v;
    CHECK(format_net_status(v) == "Not connected (no cable)" && format_net_brief(v) == "Net: off");
    v.mode = NetStatusView::Mode::Nat;
    CHECK(format_net_status(v) == "NAT: down" && format_net_brief(v) == "Net: NAT down");
    v.up = true;
    CHECK(format_net_status(v).find("NAT" + dot + "Link down") == 0 && format_net_brief(v) == "Net: NAT, link down");
    v.link_up = true; v.dhcp_leased = true; v.dns_answered = 3; v.last_error = "DNS: x not found";
    v.mac = "02:12:34:56:78:9A";
    const std::string line = format_net_status(v);
    CHECK(line.find("NAT" + dot + "Link up") == 0 && line.find("DHCP 10.0.2.15") != std::string::npos);
    CHECK(line.find("DNS ok (3)") != std::string::npos && line.find("last error: DNS: x not found") != std::string::npos);
    CHECK(line.size() > 21 && line.substr(line.size() - 21) == "MAC 02:12:34:56:78:9A");
    CHECK(format_net_brief(v) == "Net: NAT, link up" + dot + "MAC 02:12:34:56:78:9A");
    // A bridge (XERMU_NET=tap:NAME): up with its frames, or down and why.
    NetStatusView br;
    br.mode = NetStatusView::Mode::Tap;
    br.tap_name = "tap0";
    br.up = true;
    br.link_up = true;
    br.frames_out = 12;
    br.frames_in = 3;
    CHECK(format_net_status(br) == "Bridged to tap0" + dot + "Link up" + dot + "12 frames out, 3 in");
    CHECK(format_net_brief(br) == "Net: tap:tap0 up, link up");
    br.up = false;
    br.down_reason = "bridged networking (XERMU_NET=tap:NAME) is Linux-only so far";
    CHECK(format_net_status(br) == "Bridged to tap0: down (bridged networking (XERMU_NET=tap:NAME) is Linux-only so far)");
    CHECK(format_net_brief(br) == (net_tap_supported() ? "Net: tap:tap0 down" : "Net: tap:tap0 down (Linux only so far)"));
#ifdef __linux__
    CHECK(net_tap_supported());
#else
    CHECK(!net_tap_supported());
#endif
    NetStatusView off;
    off.mac = "02:12:34:56:78:9A";
    CHECK(format_net_status(off) == "Not connected (no cable)" + dot + "MAC 02:12:34:56:78:9A");

    // The network settings round-trip with everything set.
    Settings s;
    s.network_nat = true;
    s.title_updates_allow = true;
    s.eeprom_path = path_to_utf8(eeprom);
    s.eeprom_key_path = path_to_utf8(key);
    Settings t;
    CHECK(settings_from_text(settings_to_text(s), t));
    CHECK(t.network_nat && t.title_updates_allow && t.eeprom_path == s.eeprom_path && t.eeprom_key_path == s.eeprom_key_path);
    CHECK(settings_save(path_to_utf8(dir / "xermu.ini"), s));
    Settings u;
    CHECK(settings_load(path_to_utf8(dir / "xermu.ini"), u));
    CHECK(u.network_nat && u.title_updates_allow && u.eeprom_path == s.eeprom_path);
}

// [log] in the settings file, and where the log goes from it, the command
// line and the build's default.
static void test_log_config() {
    Settings s;
    CHECK(s.log_level == "default" && s.log_file.empty());
    s.log_level = "info";
    s.log_file = "/var/log/my xermu.log";
    Settings t;
    CHECK(settings_from_text(settings_to_text(s), t));
    CHECK(t.log_level == "info" && t.log_file == "/var/log/my xermu.log");
    Settings u;
    CHECK(!settings_from_text("[log]\nlevel = loud\n", u) && u.log_level == "default");
    CHECK(settings_from_text("[log]\nlevel = off\n", u) && u.log_level == "off");

    const std::string pref = "/pref/";
    const LogCli none;
    // The build's default.
    LogConfig c = resolve_log_config("default", "", none, pref);
    if constexpr (kProductionLogging) {
        CHECK(c.sinks == xlog::SINK_NONE);
    } else {
        CHECK(c.sinks == xlog::SINK_CONSOLE && c.level == xlog::Level::debug && c.file.empty());
    }
    // Off, whatever the build.
    c = resolve_log_config("off", "", none, pref);
    CHECK(c.sinks == xlog::SINK_NONE);
    // A level turns logging on: to the file in production; in development
    // to the console and the file in the settings directory.
    c = resolve_log_config("warning", "", none, pref);
    CHECK(c.level == xlog::Level::warning);
    if constexpr (kProductionLogging) {
        CHECK(c.sinks == xlog::SINK_FILE && c.file == "/pref/xermu.log");
    } else {
        CHECK(c.sinks == (xlog::SINK_CONSOLE | xlog::SINK_FILE) && c.file == "/pref/xermu.log");
    }
    // The same for --log-level, and for debug (the development default's level).
    LogCli lvl;
    lvl.level = "debug";
    c = resolve_log_config("default", "", lvl, pref);
    CHECK((c.sinks & xlog::SINK_FILE) && c.file == "/pref/xermu.log" && c.level == xlog::Level::debug);
    c = resolve_log_config("debug", "", none, pref);
    CHECK((c.sinks & xlog::SINK_FILE) && c.file == "/pref/xermu.log");
    // An unknown level is the build's default.
    c = resolve_log_config("loud", "", none, pref);
    if constexpr (!kProductionLogging) CHECK(c.sinks == xlog::SINK_CONSOLE && c.file.empty());
    // A named file is always written; the command line wins over the settings.
    LogCli cli;
    cli.level = "error";
    cli.file = "/tmp/x.log";
    c = resolve_log_config("debug", "/settings.log", cli, pref);
    CHECK(c.level == xlog::Level::error && (c.sinks & xlog::SINK_FILE) && c.file == "/tmp/x.log");
    c = resolve_log_config("info", "/settings.log", none, pref);
    CHECK((c.sinks & xlog::SINK_FILE) && c.file == "/settings.log");
    // --debug: the console, at debug when logging was off.
    LogCli dbg;
    dbg.console = true;
    c = resolve_log_config("off", "", dbg, pref);
    CHECK((c.sinks & xlog::SINK_CONSOLE) && c.level == xlog::Level::debug);
    c = resolve_log_config("info", "", dbg, pref);
    CHECK((c.sinks & xlog::SINK_CONSOLE) && c.level == xlog::Level::info);
    // --log-level beats [log] level.
    LogCli quiet;
    quiet.level = "off";
    CHECK(resolve_log_config("debug", "", quiet, pref).sinks == xlog::SINK_NONE);
    // No settings directory and no file named: no file sink.
    c = resolve_log_config("info", "", none, "");
    CHECK(!(c.sinks & xlog::SINK_FILE) && c.file.empty());
}

// A lone XBE away from its game folder: the HLE file system counts the
// files the title cannot find on D:, and TitleWatch decides what to say.
static void test_title_watch(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    using Notice = TitleWatch::Notice;
    std::error_code ec;

    // folder_has_only_xbes: only .xbe files (any case), not empty, no subfolders.
    const fs::path lone = dir / "lone", full = dir / "full", hdd = dir / "watch_hdd";
    fs::create_directories(lone);
    fs::create_directories(full / "media");
    std::ofstream(lone / "default.xbe") << "x";
    std::ofstream(lone / "Other.XBE") << "x";
    std::ofstream(full / "default.xbe") << "x";
    std::ofstream(full / "media" / "logo.xpr") << "data";
    CHECK(folder_has_only_xbes(lone));
    CHECK(!folder_has_only_xbes(full));
    CHECK(!folder_has_only_xbes(dir / "missing"));
    fs::create_directories(dir / "empty");
    CHECK(!folder_has_only_xbes(dir / "empty"));

    // The file system: a missing file on D: is counted and named; one that
    // is there, a missing file on E: and a create on D: are not.
    xbe::HleFs hfs;
    hfs.configure(full.string(), hdd.string());
    hfs.create_link("\\??\\D:", "\\Device\\CdRom0");
    hfs.create_link("\\??\\E:", "\\Device\\Harddisk0\\Partition1");
    constexpr uint32_t kRead = 0x80000000u, kOpen = 1, kOpenIf = 3;
    uint32_t h = 0;
    CHECK(hfs.create("\\??\\D:\\media\\logo.xpr", 0, kRead, kOpen, 0, h).status == xbe::fs_status::SUCCESS);
    CHECK(hfs.dvd_misses() == 0);
    CHECK(hfs.create("\\??\\E:\\nothing.dat", 0, kRead, kOpen, 0, h).status != xbe::fs_status::SUCCESS);
    CHECK(hfs.create("\\??\\D:\\new.dat", 0, kRead, kOpenIf, 0, h).status != xbe::fs_status::SUCCESS);
    CHECK(hfs.dvd_misses() == 0 && hfs.first_dvd_miss().empty());
    CHECK(hfs.create("\\??\\D:\\media\\x.xpr", 0, kRead, kOpen, 0, h).status != xbe::fs_status::SUCCESS);
    CHECK(hfs.create("\\??\\D:\\Sounds\\a.wav", 0, kRead, kOpen, 0, h).status != xbe::fs_status::SUCCESS);
    CHECK(hfs.dvd_misses() == 2);
    CHECK(hfs.first_dvd_miss() == "D:\\media\\x.xpr");
    hfs.configure(full.string(), hdd.string());   // a new boot starts over
    CHECK(hfs.dvd_misses() == 0 && hfs.first_dvd_miss().empty());
    const std::string hint = missing_data_hint("D:\\media\\x.xpr", 2);
    CHECK(hint.find("D:\\media\\x.xpr") != std::string::npos && hint.find("1 more missing file)") != std::string::npos);
    CHECK(missing_data_hint("", 1).find("a file on D:") != std::string::npos);

    const double later = TitleWatch::kNoPictureSeconds + 1;
    // A lone XBE: told at the first miss, once.
    TitleWatch w;
    w.reset(true, true);
    CHECK(w.check(0.5, 0, 0) == Notice::None);
    CHECK(w.check(1.0, 0, 1) == Notice::MissingData);
    CHECK(w.check(later, 0, 5) == Notice::None);
    // A full folder: a miss alone says nothing (titles probe for optional
    // files), nor does a picture; no picture after a while with misses does.
    w.reset(true, false);
    CHECK(w.check(1.0, 0, 3) == Notice::None);
    CHECK(w.check(later, 5, 3) == Notice::None);
    w.reset(true, false);
    CHECK(w.check(later, 1, 3) == Notice::MissingData);   // one frame: the mode set alone
    CHECK(w.check(later * 2, 1, 3) == Notice::None);
    // No misses, no picture: the plain notice, once.
    w.reset(true, false);
    CHECK(w.check(TitleWatch::kNoPictureSeconds - 1, 0, 0) == Notice::None);
    CHECK(w.check(later, 0, 0) == Notice::NoPicture);
    CHECK(w.check(later * 2, 0, 0) == Notice::None);
    CHECK(w.check(later * 2, 0, 2) == Notice::MissingData);  // the misses still get their notice
    // An XISO (or another boot mode) as D:: never the folder hint.
    w.reset(false, false);
    CHECK(w.check(1.0, 0, 4) == Notice::None);
    CHECK(w.check(later, 0, 4) == Notice::NoPicture);
    CHECK(w.check(later * 2, 0, 4) == Notice::None);
}

// The stop message (frontend/stop_reason.hpp): only causes Xermu saw.
static void test_stop_reason() {
    auto has = [](const std::string& s, const char* t) { return s.find(t) != std::string::npos; };
    StopFacts f;
    f.title = "Sample";
    f.eip = 0x12345678;
    // Nothing detected: a generic message, Xermu says it doesn't know, the log or how to get one.
    StopMessage m = explain_stop(f);
    CHECK(m.title == "The title stopped" && has(m.text, "Sample stopped running (EIP=0x12345678"));
    CHECK(has(m.text, "doesn't know why") && has(m.text, "No log file") && !has(m.text, "D:"));
    f.log_path = "/x/xermu.log";
    m = explain_stop(f);
    CHECK(has(m.text, "The log: /x/xermu.log") && !has(m.text, "No log file"));
    // Missing files on D: name the first one; the generic line goes.
    f.missing_files = 3;
    f.first_missing = "D:\\media\\a.xpr";
    m = explain_stop(f);
    CHECK(has(m.text, "D:\\media\\a.xpr") && has(m.text, "2 more missing files") && !has(m.text, "doesn't know"));
    // The dashboard (a reboot with no launch path), a fatal error, a halt.
    f.missing_files = 0;
    f.firmware_return = 2;
    m = explain_stop(f);
    CHECK(m.title == "The title asked for the dashboard" && has(m.text, "disc or system error") && !has(m.text, "EIP"));
    f.firmware_return = 4;
    CHECK(explain_stop(f).title == "The title reported a fatal error");
    f.firmware_return = 0;
    CHECK(explain_stop(f).title == "The title halted the Xbox");
    // A modified XBE is named with what failed.
    f.firmware_return = -1;
    f.modified_xbe = true;
    f.modified_detail = "section .text does not match its digest";
    m = explain_stop(f);
    CHECK(has(m.text, "XBE is not as mastered (section .text does not match its digest)") && has(m.text, "bad dump") && !has(m.text, "doesn't know"));
    // An exception nothing handled stopped the machine; a bad dump is named.
    StopFacts u;
    u.unhandled = true;
    u.exception_code = 0xC000001D;
    u.exception_address = 0x834E5C27;
    u.modified_xbe = true;
    u.modified_detail = "section .text does not match its digest";
    m = explain_stop(u);
    CHECK(m.title == "The title crashed");
    CHECK(has(m.text, "stopped on an unhandled illegal instruction at 0x834E5C27") && has(m.text, "bad dump"));
    // A launch target that is not there.
    StopFacts l;
    l.kind = StopFacts::Kind::LaunchMissing;
    l.launch_target = "\\Device\\CdRom0\\next.xbe";
    m = explain_stop(l);
    CHECK(m.title == "The title could not go on" && has(m.text, "next.xbe, which is not") && has(m.text, "The title asked"));
}

// The running title's one-line alerts (frontend/stop_reason.hpp): what
// happened, no cause.
static void test_title_alerts() {
    CHECK(parked_thread_line("exception", 0xC0000094, 0x216AFB, 0) ==
          "A title thread stopped on an unhandled divide-by-zero at 0x00216AFB; the title may not continue");
    CHECK(parked_thread_line("exception (unwind)", 0xC0000005, 0x1000, 2) ==
          "A title thread stopped on an unhandled access violation at 0x00001000 (2 more threads stopped); "
          "the title may not continue");
    CHECK(parked_thread_line("exception", 0xE0000001, 0x20, 1) ==
          "A title thread stopped on an unhandled exception 0xE0000001 at 0x00000020 (1 more thread stopped); "
          "the title may not continue");
    CHECK(parked_thread_line("completion routine return", 0x103, 0x30, 0) ==
          "A title thread stopped: unhandled completion routine return (0x00000103) at 0x00000030; "
          "the title may not continue");
    CHECK(missing_files_line("D:\\tracks\\_EATrax1.xwb", 1) == "The title could not open D:\\tracks\\_EATrax1.xwb (missing on D:)");
    CHECK(missing_files_line("D:\\a", 3) == "The title could not open D:\\a (2 more missing on D:)");
    // One alert per kind: a repeat updates it, a dismissed one stays dismissed.
    UiState ui;
    ui.alert("thread", "a");
    ui.alert("thread", "b");
    ui.alert("missing", "m");
    CHECK(ui.alerts.size() == 2 && ui.alerts[0].text == "b");
    ui.alerts[0].dismissed = true;
    ui.alert("thread", "c");
    CHECK(ui.alerts[0].dismissed && ui.alerts[0].text == "b");
}

// A lost Vulkan device (gpu/gpu_fault.hpp): latched once, the first call
// named, one notice; fence overruns logged once.  No GPU needed.
// Disc sets by name (cermu's rules), and the front panel's state machines.
static void test_disc_set(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    std::string base;
    int i = 0;
    CHECK(disc_set_name("Game (Disc 2 of 3).iso", base, i) && i == 2 && base == "game disc");
    std::string b2;
    int i2 = 0;
    CHECK(disc_set_name("game [disk 1].iso", b2, i2) && i2 == 1 && b2 == base);   // disc / disk, case
    CHECK(disc_set_name("Game (Side B) (USA).iso", base, i) && i == 2 && base == "game side (usa)");
    CHECK(disc_set_name("Game (Part 3).xiso", base, i) && i == 3);
    CHECK(disc_set_name("Game_2.iso", base, i) && i == 2 && base == "game");
    CHECK(disc_set_name("Game-b.iso", base, i) && i == 2);
    CHECK(disc_set_name("Game 10.iso", base, i) && i == 10);
    CHECK(!disc_set_name("Halo.iso", base, i));
    CHECK(!disc_set_name("Game (USA).iso", base, i));

    const fs::path d = dir / "discs";
    fs::create_directories(d);
    auto touch = [&](const char* n) { std::ofstream(d / n) << "x"; return path_to_utf8(d / n); };
    const std::string d1 = touch("Myst (Disc 1 of 3).iso");
    const std::string d3 = touch("Myst (Disc 3 of 3).iso");
    const std::string d2 = touch("Myst (Disc 2 of 3).iso");
    touch("Myst (Disc 2 of 3).txt");     // another extension
    touch("Other (Disc 1 of 2).iso");    // another set
    const std::string lone = touch("Alone (Disc 1 of 2).iso");
    touch("Halo.iso");
    const std::vector<std::string> set = detect_disc_set(d2);
    CHECK(set.size() == 3 && set[0] == d1 && set[1] == d2 && set[2] == d3);
    CHECK(detect_disc_set(lone).empty());                 // its other disc is missing
    CHECK(detect_disc_set(path_to_utf8(d / "Halo.iso")).empty());
    CHECK(detect_disc_set(path_to_utf8(d / "missing (Disc 1).iso")).empty());

    // Extracted discs: folders with a default.xbe.
    for (const char* n : {"Riven (Disc 1)", "Riven (Disc 2)", "Riven (Disc 3)", "Riven (Disc 4)"}) {
        fs::create_directories(d / n);
        if (std::string(n) != "Riven (Disc 3)") std::ofstream(d / n / "default.xbe") << "x";   // 3: no XBE
    }
    const std::vector<std::string> fset = detect_disc_set(path_to_utf8(d / "Riven (Disc 2)"));
    CHECK(fset.size() == 3 && fset[0] == path_to_utf8(d / "Riven (Disc 1)") && fset[1] == path_to_utf8(d / "Riven (Disc 2)") &&
          fset[2] == path_to_utf8(d / "Riven (Disc 4)"));

    DiscSet ds;
    ds.reset(d1);
    CHECK(!ds.empty() && ds.current == 0 && ds.label() == "Disc 1 of 3" && ds.next() == d2);
    ds.inserted(d3);
    CHECK(ds.current == 2 && ds.next() == d1);           // wraps
    ds.inserted(path_to_utf8(d / "Halo.iso"));            // another title's disc: no set
    CHECK(ds.empty() && ds.next().empty() && ds.label().empty());
    ds.reset("");
    CHECK(ds.empty());
}

namespace {
// A console whose kernel answers the eject button (or not).
struct FakePanel : MediaPort {
    bool open = false, answers = true, good_image = true;
    int presses = 0;
    uint64_t taken = 0;   // press_taken_ms (0: taken at once)
    std::string disc;
    bool tray_open() const override { return open; }
    uint64_t press_taken_ms() const override { return taken; }
    void press_eject() override { ++presses; if (answers) open = !open; }
    bool insert(const std::string& path, std::string& err) override {
        if (!good_image) { err = "not an XISO"; return false; }
        disc = path;
        return true;
    }
};
}  // namespace

static void test_media_control() {
    // Eject, then close, with a kernel that answers.
    {
        FakePanel p;
        MediaControl m;
        CHECK(m.eject(p, 0).notice.empty() && p.open && m.busy());
        CHECK(m.tick(p, 16, false).notice.empty() && !m.busy());
        m.eject(p, 100);
        m.tick(p, 116, false);
        CHECK(!p.open && !m.busy() && p.presses == 2);
    }
    // Swap from a closed tray: open, insert, close.
    {
        FakePanel p;
        MediaControl m;
        m.swap(p, "disc2.iso", 0);
        CHECK(p.open && p.disc.empty() && m.swapping());
        MediaControl::Event ev = m.tick(p, 16, false);   // opened: the disc goes in, the button again
        CHECK(ev.inserted == "disc2.iso" && p.disc == "disc2.iso" && !p.open && m.busy());
        CHECK(m.tick(p, 32, false).notice.empty() && !m.busy() && p.presses == 2);
        p.answers = false;
        CHECK(m.eject(p, 40).notice.empty());
        CHECK(m.eject(p, 41).notice == "The tray is still moving");   // busy until the kernel answers
    }
    // Swap with the tray already open: insert, close.
    {
        FakePanel p;
        p.open = true;
        MediaControl m;
        CHECK(m.swap(p, "d.iso", 0).inserted == "d.iso" && !p.open && p.presses == 1);
    }
    // A kernel that doesn't answer: nothing is faked, the user is told after the wait.
    {
        FakePanel p;
        p.answers = false;
        MediaControl m;
        m.swap(p, "d.iso", 0);
        CHECK(m.tick(p, MediaControl::kAnswerMs - 1, false).notice.empty() && m.busy());
        // Paused time doesn't count.
        CHECK(m.tick(p, MediaControl::kAnswerMs + 5000, true).notice.empty() && m.busy());
        const MediaControl::Event ev = m.tick(p, 2 * MediaControl::kAnswerMs + 6000, false);
        CHECK(!ev.notice.empty() && ev.inserted.empty() && !m.busy() && !p.open && p.disc.empty());
    }
    // Guest time stands still (a stalled emulation): the wall-clock backstop
    // ends the wait; paused wall time doesn't count towards it.
    {
        FakePanel p;
        p.answers = false;
        MediaControl m;
        m.eject(p, 500, 1000);
        CHECK(m.tick(p, 500, false, 1000 + MediaControl::kWallBackstopMs - 1).notice.empty() && m.busy());
        CHECK(m.tick(p, 500, true, 1000 + 2 * MediaControl::kWallBackstopMs).notice.empty() && m.busy());
        CHECK(!m.tick(p, 500, false, 1000 + 2 * MediaControl::kWallBackstopMs + 1).notice.empty() && !m.busy());
    }
    // A press before any tick has seen the last one answered (the tray state
    // read directly, then the next click in the same frame): taken, not
    // refused as "still moving".
    {
        FakePanel p;
        MediaControl m;
        CHECK(m.eject(p, 0).notice.empty() && p.open);
        CHECK(m.eject(p, 1).notice.empty() && !p.open && p.presses == 2);
        CHECK(m.swap(p, "d.iso", 2).notice.empty() && p.open && m.swapping());
        CHECK(m.eject(p, 3).notice == "The tray is still moving");   // the swap's insert needs its tick
    }
    // The machine takes the press late (the end of a long time slice): the
    // kernel's time to answer counts from then, not from the click.
    {
        FakePanel p;
        p.answers = false;
        MediaControl m;
        m.eject(p, 1000);
        p.taken = 1000 + 5000;   // taken 5 s of guest time after the click
        CHECK(m.tick(p, 1000 + 5000 + MediaControl::kAnswerMs - 1, false).notice.empty() && m.busy());
        CHECK(!m.tick(p, 1000 + 5000 + MediaControl::kAnswerMs, false).notice.empty() && !m.busy());
    }
    // A disc image that can't be used stays out; the tray stays open.
    {
        FakePanel p;
        p.good_image = false;
        MediaControl m;
        m.swap(p, "bad.iso", 0);
        const MediaControl::Event ev = m.tick(p, 16, false);
        CHECK(ev.inserted.empty() && ev.notice.find("not an XISO") != std::string::npos && p.open && !m.busy());
    }
}

static void test_power_watch() {
    PowerWatch w;
    CHECK(w.tick(0, false, false) == PowerWatch::Result::None);
    w.press(0);
    CHECK(w.pending() && w.tick(100, false, false) == PowerWatch::Result::None);
    CHECK(w.tick(200, true, false) == PowerWatch::Result::PoweredOff && !w.pending());
    w.press(1000);
    CHECK(w.tick(1000 + PowerWatch::kAnswerMs - 1, false, false) == PowerWatch::Result::None);
    CHECK(w.tick(1000 + PowerWatch::kAnswerMs, false, false) == PowerWatch::Result::NoAnswer && !w.pending());
    w.keep_waiting(20000);
    CHECK(w.pending() && w.tick(20001, true, false) == PowerWatch::Result::PoweredOff);
}

// The scripted UI test's parser and stepping (the host's side is frontend/script_host.cpp).
static void test_ui_script() {
    struct Host : UiScriptHost {
        std::vector<std::string> ran;
        bool tray_open = false;
        bool run(const UiScriptLine& l, bool first, std::string& detail) override {
            if (first) ran.push_back(l.verb + " " + l.arg);
            if (l.verb == "expect") { detail = tray_open ? "open" : "closed"; return l.arg == (tray_open ? "tray open" : "tray closed"); }
            if (l.verb == "key" && l.arg == "F7") tray_open = !tray_open;
            return true;
        }
    };
    {
        UiScript s;
        std::string err;
        CHECK(s.parse("# test\nkey F7\nexpect tray open within 2\nwait 0.5\nkey F7\nexpect tray closed\nquit\nkey F9\n", err));
        CHECK(s.size() == 7 && s.current()->verb == "key");
        Host h;
        CHECK(s.tick(h, 0) == UiScript::Status::Running);           // key, expect (holds), then the wait
        CHECK(h.ran.size() == 2 && s.current()->verb == "wait");
        CHECK(s.tick(h, 400) == UiScript::Status::Running);
        CHECK(s.tick(h, 1000) == UiScript::Status::Passed && h.ran.size() == 4);   // quit before "key F9"
    }
    {
        UiScript s;
        std::string err;
        CHECK(s.parse("expect tray open within 2\n", err));
        Host h;
        CHECK(s.tick(h, 0) == UiScript::Status::Running);
        CHECK(s.tick(h, 1999) == UiScript::Status::Running);
        CHECK(s.tick(h, 2001) == UiScript::Status::Failed);
        CHECK(s.message().find("line 1") != std::string::npos && s.message().find("closed") != std::string::npos);
    }
    {
        UiScript s;
        std::string err;
        CHECK(!s.parse("key F7\nfly away\n", err) && err.find("line 2") != std::string::npos);
    }
}

static void test_gpu_fault() {
    namespace gf = systems::xbox::gpu_fault;
    gf::reset_for_test();
    CHECK(!gf::device_lost() && !gf::take_notice());
    gf::set_gpu_description("Test GPU, driver test 1.0 (version 0x00000001), Vulkan 1.3.0");
    CHECK(gf::report_fence_timeout("presenter fence", 2.0));
    CHECK(!gf::report_fence_timeout("presenter fence", 4.0));
    CHECK(gf::state().timeouts.load() == 2 && !gf::device_lost());
    CHECK(!gf::fence_wait_gives_up("presenter fence", gf::STUCK_SECONDS - 2.0) && !gf::device_lost());
    CHECK(gf::report_device_lost("the NV2A renderer's vkQueueSubmit"));
    CHECK(gf::device_lost());
    CHECK(!gf::report_device_lost("vkQueuePresentKHR"));      // later reports: no new log, first call kept
    CHECK(gf::lost_where() == "the NV2A renderer's vkQueueSubmit");
    CHECK(gf::take_notice());
    CHECK(!gf::take_notice());                                // the notice once
    const std::string t = gf::notice_text();
    CHECK(t.find("Vulkan device lost in the NV2A renderer's vkQueueSubmit") != std::string::npos);
    CHECK(t.find("Test GPU, driver test 1.0") != std::string::npos);
    gf::reset_for_test();
    CHECK(!gf::device_lost() && gf::lost_where().empty());
    // A wait past STUCK_SECONDS gives up and counts as a lost device.
    CHECK(gf::fence_wait_gives_up("the NV2A renderer's vkWaitForFences", gf::STUCK_SECONDS));
    CHECK(gf::device_lost() && gf::lost_where().find("not finished after 60 s") != std::string::npos);
    CHECK(gf::fence_wait_gives_up("the presenter's vkWaitForFences", gf::STUCK_SECONDS + 2.0));
    CHECK(gf::lost_where().find("NV2A renderer") != std::string::npos);   // the first report kept
    gf::reset_for_test();
}

static void test_present_rect() {
    using namespace systems::xbox;
    const PresentParams faithful = present_params_for(PresentPreset::Faithful);
    auto rect = [](const PresentParams& p, uint32_t sw, uint32_t sh, uint32_t ww, uint32_t wh, bool wide = false) {
        const PresentRect r = present_rect(p, sw, sh, ww, wh, wide);
        return std::to_string(r.x) + "," + std::to_string(r.y) + " " + std::to_string(r.w) + "x" + std::to_string(r.h);
    };
    // Faithful: 4:3 fitted and centred (pillarbox, letterbox), whatever the pixel shape.
    CHECK(rect(faithful, 640, 480, 1280, 720) == "160,0 960x720");
    CHECK(rect(faithful, 720, 480, 1280, 720) == "160,0 960x720");
    CHECK(rect(faithful, 640, 480, 800, 1000) == "0,200 800x600");
    // Auto: 16:9 for HD modes and a widescreen console.
    CHECK(rect(faithful, 1280, 720, 1920, 1080) == "0,0 1920x1080");
    CHECK(rect(faithful, 720, 480, 1280, 720, true) == "0,0 1280x720");
    // Raw (captures): the whole window, as the scanout did before.
    CHECK(rect(present_params_for(PresentPreset::Raw), 720, 480, 1280, 720) == "0,0 1280x720");
    CHECK(rect(present_params_for(PresentPreset::Raw), 640, 480, 640, 480) == "0,0 640x480");
    PresentParams p = faithful;
    p.aspect = AspectMode::Force16x9;
    CHECK(rect(p, 640, 480, 1280, 1024) == "0,152 1280x720");
    p.aspect = AspectMode::Stretch;
    CHECK(rect(p, 640, 480, 1280, 1024) == "0,0 1280x1024");
    // Square pixels without pixel aspect correction.
    p = faithful;
    p.par_correct = false;
    CHECK(rect(p, 720, 480, 1440, 1080) == "0,60 1440x960");
    // Integer: whole multiples of the lines, the fit when the window is smaller.
    p = faithful;
    p.scaling = ScaleFilter::Integer;
    CHECK(rect(p, 640, 480, 1280, 720) == "320,120 640x480");
    CHECK(rect(p, 640, 480, 1920, 1080) == "320,60 1280x960");
    CHECK(rect(p, 640, 480, 400, 300) == "0,0 400x300");
    // Overscan: the crop, and Integer counts the lines left.
    p.overscan = 0.05f;
    CHECK(present_rect(p, 640, 480, 1280, 720).crop == 0.05f);
    CHECK(rect(p, 640, 480, 1280, 720) == "352,144 576x432");
    p.overscan = 0.5f;
    CHECK(present_rect(p, 640, 480, 1280, 720).crop == 0.15f);
    // An unset mode is 640x480; an empty window, no picture.
    CHECK(rect(faithful, 0, 0, 1280, 720) == "160,0 960x720");
    CHECK(present_rect(faithful, 640, 480, 0, 720).w == 0);
}

// Hotkeys: chords parsed, stored and shown per OS; primary + alternative;
// the old single-key [hotkeys] lines still load.
static void test_hotkeys() {
    KeyChord c;
    CHECK(parse_chord("F5", c) && c.mods == 0 && c.key == "F5");
    CHECK(parse_chord("Ctrl+Shift+R", c) && c.mods == (kModCtrl | kModShift) && c.key == "R");
    CHECK(parse_chord(" cmd + , ", c) && c.mods == kModSuper && c.key == ",");
    CHECK(parse_chord("Option+Return", c) && c.mods == kModAlt && c.key == "Return");
    CHECK(parse_chord("Win+Alt+F4", c) && c.mods == (kModSuper | kModAlt) && c.key == "F4");
    CHECK(parse_chord("Ctrl+Keypad +", c) && c.mods == kModCtrl && c.key == "Keypad +");
    CHECK(parse_chord("Keypad +", c) && c.mods == 0 && c.key == "Keypad +");
    CHECK(parse_chord("", c) && c.empty());
    CHECK(parse_chord("Ctrl+Comma", c) && c.mods == kModCtrl && c.key == ",");
    CHECK(parse_chord("Alt+Enter", c) && c.mods == kModAlt && c.key == "Return");
    // Modifiers only (release the mouse: Ctrl+Alt): matches the press of the last one.
    CHECK(parse_chord("Ctrl+Alt", c) && c.mods == (kModCtrl | kModAlt) && c.key.empty() && !c.empty());
    CHECK(chord_to_text(c) == "Ctrl+Alt" && chord_display(c, HostOs::MacOS) == "Ctrl+Option");
    CHECK(chord_matches(c, "Left Alt", kModCtrl | kModAlt) && chord_matches(c, "Right Ctrl", kModCtrl | kModAlt));
    CHECK(!chord_matches(c, "Left Alt", kModAlt) && !chord_matches(c, "X", kModCtrl | kModAlt));
    KeyChord keep;
    parse_chord("F1", keep);
    CHECK(!parse_chord("Ctrl+", keep) && !parse_chord("Shift", keep) && keep.key == "F1");
    parse_chord("ctrl+alt+shift+meta+Q", c);
    CHECK(chord_to_text(c) == "Ctrl+Alt+Shift+Super+Q");
    KeyChord back;
    CHECK(parse_chord(chord_to_text(c), back) && back == c);
    CHECK(chord_display(c, HostOs::MacOS) == "Ctrl+Option+Shift+Cmd+Q");
    CHECK(chord_display(c, HostOs::Windows) == "Ctrl+Alt+Shift+Win+Q");
    CHECK(chord_display(c, HostOs::Linux) == "Ctrl+Alt+Shift+Super+Q");
    // Matching: the key in any case, the modifiers exactly.
    parse_chord("Ctrl+R", c);
    CHECK(chord_matches(c, "R", kModCtrl) && chord_matches(c, "r", kModCtrl));
    CHECK(!chord_matches(c, "R", 0) && !chord_matches(c, "R", kModCtrl | kModShift));
    parse_chord("F5", c);
    CHECK(chord_matches(c, "F5", 0) && !chord_matches(c, "F5", kModCtrl));
    CHECK(!chord_matches(KeyChord{}, "", 0));
    // Typing: F-keys and Ctrl / Alt / Super chords act, letters do not.
    CHECK(chord_works_while_typing(KeyChord{0, "F12"}) && chord_works_while_typing(KeyChord{kModCtrl, "L"}));
    CHECK(!chord_works_while_typing(KeyChord{0, "L"}) && !chord_works_while_typing(KeyChord{kModShift, "L"}));
    CHECK(!chord_works_while_typing(KeyChord{0, "Space"}) && chord_works_while_typing(KeyChord{0, "Escape"}));
    CHECK(is_modifier_key("Left Ctrl") && is_modifier_key("right gui") && !is_modifier_key("A"));
    // The defaults per OS (the approved table) and the lookup.
    Hotkeys lin(HostOs::Linux), win(HostOs::Windows), mac(HostOs::MacOS);
    CHECK(lin.shown_both(HotkeyAction::Library, HostOs::Linux) == "Ctrl+O / F1");
    CHECK(mac.shown_both(HotkeyAction::Library, HostOs::MacOS) == "Cmd+O / F1");
    CHECK(lin.shown_both(HotkeyAction::Settings, HostOs::Linux) == "Ctrl+, / F2");
    CHECK(mac.shown_both(HotkeyAction::Settings, HostOs::MacOS) == "Cmd+, / F2");
    CHECK(win.shown_both(HotkeyAction::Pause, HostOs::Windows) == "F6 / Pause");
    CHECK(mac.shown_both(HotkeyAction::Pause, HostOs::MacOS) == "F6 / Shift+Cmd+P");
    CHECK(win.shown_both(HotkeyAction::Restart, HostOs::Windows) == "Ctrl+R / F5");
    CHECK(mac.shown_both(HotkeyAction::Restart, HostOs::MacOS) == "Cmd+R / F5");
    CHECK(lin.shown_both(HotkeyAction::Fullscreen, HostOs::Linux) == "F11 / Alt+Return");
    CHECK(mac.shown_both(HotkeyAction::Fullscreen, HostOs::MacOS) == "Ctrl+Cmd+F / F11");
    CHECK(win.shown_both(HotkeyAction::Screenshot, HostOs::Windows) == "F12");
    CHECK(mac.shown_both(HotkeyAction::Screenshot, HostOs::MacOS) == "F12 / Shift+Cmd+S");
    CHECK(win.shown_both(HotkeyAction::ReleaseMouse, HostOs::Windows) == "Escape / Ctrl+Alt");
    CHECK(mac.shown_both(HotkeyAction::ReleaseMouse, HostOs::MacOS) == "Escape / Ctrl+Cmd");
    CHECK(win.shown_both(HotkeyAction::Quit, HostOs::Windows) == "Alt+F4");
    CHECK(lin.shown_both(HotkeyAction::Quit, HostOs::Linux) == "Ctrl+Q");
    CHECK(mac.shown_both(HotkeyAction::Quit, HostOs::MacOS) == "Cmd+Q");
    for (Hotkeys* k : {&lin, &win, &mac}) {
        CHECK(k->shown(HotkeyAction::Overlay) == "F3" && k->shown(HotkeyAction::Eject) == "F7");
        CHECK(k->shown(HotkeyAction::NextDisc) == "F8" && k->shown(HotkeyAction::Power) == "F9");
        // No chord is bound to two actions.
        for (int i = 0; i < kHotkeyCount; ++i)
            for (int j = 0; j < kHotkeyCount; ++j)
                for (int si = 0; si < 2; ++si)
                    for (int sj = 0; sj < 2; ++sj) {
                        const KeyChord& a = k->bindings[size_t(i)].slot(si);
                        if ((i != j || si != sj) && !a.empty()) CHECK(!(a == k->bindings[size_t(j)].slot(sj)));
                    }
    }
    CHECK(lin.shown_both(HotkeyAction::Shortcuts, HostOs::Linux) == "? / Help" && mac.shown(HotkeyAction::Shortcuts) == "?");
    // Frame advance: on / off beside Pause, the next frame on F10 (all hosts).
    for (Hotkeys* k : {&lin, &win, &mac}) {
        CHECK(k->shown_both(HotkeyAction::FrameAdvance, HostOs::Linux) == "Shift+F6");
        CHECK(k->shown_both(HotkeyAction::NextFrame, HostOs::Linux) == "F10");
        CHECK(k->match("F6", kModShift) == HotkeyAction::FrameAdvance && k->match("F6", 0) == HotkeyAction::Pause);
        // Save states: F4 loads, Shift+F4 saves (F5 and F7 are Restart and Eject).
        CHECK(k->match("F4", 0) == HotkeyAction::LoadState && k->match("F4", kModShift) == HotkeyAction::SaveState);
        CHECK(k->match("F5", 0) == HotkeyAction::Restart && k->match("F7", 0) == HotkeyAction::Eject);
    }
    CHECK(!chord_works_while_typing(KeyChord{kModShift, "/"}) && chord_works_while_typing(KeyChord{0, "Help"}));
    Hotkeys h(HostOs::Linux);
    CHECK(h.match("F7", 0) == HotkeyAction::Eject && h.match("F7", kModCtrl) == HotkeyAction::Count);
    CHECK(h.match("F1", 0) == HotkeyAction::Library && h.match("O", kModCtrl) == HotkeyAction::Library);
    CHECK(h.match("Left Alt", kModCtrl | kModAlt) == HotkeyAction::ReleaseMouse);
    parse_chord("Ctrl+L", h[HotkeyAction::Library].alternative);
    CHECK(h.match("L", kModCtrl) == HotkeyAction::Library && h.match("F1", 0) == HotkeyAction::Count);
    CHECK(h.is(HotkeyAction::Library, "l", kModCtrl) && !h.is(HotkeyAction::Settings, "L", kModCtrl));
    // The settings file: both slots round-trip, an old single-key file loads.
    Settings s;
    s.hotkeys = h;
    parse_chord("Super+Comma", s.hotkeys[HotkeyAction::Settings].primary);
    s.hotkeys[HotkeyAction::Pause].primary = KeyChord{};   // unbound
    const std::string text = settings_to_text(s);
    CHECK(text.find("library = Ctrl+O\n") != std::string::npos && text.find("library_alt = Ctrl+L\n") != std::string::npos);
    CHECK(text.find("settings = Super+,\n") != std::string::npos && text.find("pause = \n") != std::string::npos);
    Settings t;
    CHECK(settings_from_text(text, t) && t.hotkeys == s.hotkeys);
    // A single-key-era file: untouched defaults move to the new table, the
    // user's own keys stay (with the new alternative), a cleared one stays clear.
    Settings old;
    CHECK(settings_from_text("[hotkeys]\nlibrary = F4\nrestart = \nsettings = F2\npause = F5\nunknown_action = F9\n", old));
    const Hotkeys def;
    CHECK(old.hotkeys.shown(HotkeyAction::Library) == "F4" && old.hotkeys[HotkeyAction::Library].alternative ==
                                                                  def[HotkeyAction::Library].alternative);
    CHECK(old.hotkeys[HotkeyAction::Restart].primary.empty() && old.hotkeys[HotkeyAction::Restart].alternative.empty());
    CHECK(old.hotkeys[HotkeyAction::Settings] == def[HotkeyAction::Settings]);
    CHECK(old.hotkeys.shown(HotkeyAction::Pause) == "F5" &&
          old.hotkeys[HotkeyAction::Pause].alternative == def[HotkeyAction::Pause].alternative);
    CHECK(old.hotkeys[HotkeyAction::Eject] == def[HotkeyAction::Eject]);
    Settings bad;
    CHECK(!settings_from_text("[hotkeys]\nlibrary = Ctrl+\nlibrary_alt = F1\n", bad) && bad.hotkeys[HotkeyAction::Library] == def[HotkeyAction::Library]);
}

// The window in the background: pause (offline) and the volume.
static void test_background() {
    Settings d;
    CHECK(d.pause_in_background && d.audio_background == "mute");
    CHECK(background_gain("mute", true) == 0.0f && background_gain("lower", true) == 0.25f);
    CHECK(background_gain("keep", true) == 1.0f && background_gain("mute", false) == 1.0f);
    Settings s;
    s.pause_in_background = false;
    s.audio_background = "lower";
    Settings t;
    CHECK(settings_from_text(settings_to_text(s), t) && !t.pause_in_background && t.audio_background == "lower");
    CHECK(!settings_from_text("[audio]\nbackground = quiet\n", t) && t.audio_background == "lower");
}

// Networked play: a NIC with a cable that moved frames within 10 s.
static void test_netplay() {
    NetPlayWatch w;
    CHECK(!w.update(false, 0, 1000));                  // no machine / no cable
    CHECK(!w.update(true, 0, 2000));                   // network on, idle: not networked play
    CHECK(!w.update(true, 0, 30000));
    CHECK(w.update(true, 3, 31000));                   // frames moved
    CHECK(w.update(true, 3, 31000 + NetPlayWatch::kWindowMs));
    CHECK(!w.update(true, 3, 31001 + NetPlayWatch::kWindowMs));   // quiet for over 10 s
    CHECK(w.update(true, 4, 50000) && w.active());
    CHECK(!w.update(false, 4, 50001) && !w.active());  // cable out (title stopped)
    // A machine already counting when first seen: that count is the base.
    NetPlayWatch v;
    CHECK(!v.update(true, 1000, 1000) && !v.update(true, 1000, 2000) && v.update(true, 1001, 3000));
    v.reset();
    CHECK(!v.active() && !v.update(true, 0, 4000));    // a new machine's counter from 0: not traffic
}

// Every setting's class: immediate, after a restart, or when Xermu starts;
// the fairness-locked ones and their fair values; what a restart applies.
static void test_setting_classes() {
    std::vector<std::string> ids;
    for (const SettingInfo& i : kSettingInfo) {
        CHECK(std::find(ids.begin(), ids.end(), i.id) == ids.end());   // unique
        ids.push_back(i.id);
        Settings a;
        CHECK(!i.differs(a, a));
    }
    auto cls = [](const char* id) { const SettingInfo* i = setting_info(id); return i ? int(i->cls) : -1; };
    const int imm = int(SettingClass::Immediate), rst = int(SettingClass::Restart), app = int(SettingClass::XermuRestart);
    for (const char* id : {"library_dirs", "av_pack", "display", "audio_device", "audio_volume", "audio_muted", "snapshot_every", "snapshot_keep",
                           "audio_output", "audio_background", "pause_in_background", "ui_scale", "show_overlay", "show_log", "log_level", "ports",
                           "mouse_sensitivity", "mouse_invert_y", "stick_smoothing", "pad_deadzone", "bindings", "hotkeys",
                           "sbc_keys"})
        CHECK(cls(id) == imm);
    for (const char* id : {"ram_mb", "pusher", "device_threads", "video_encoder", "dvd", "video_standard", "pal60",
                           "video_modes", "video_override", "fast_disc", "language", "region_follow_title",
                           "audio_mode", "network_nat", "title_updates", "eeprom", "eeprom_key", "mac", "cert_key_from_bios",
                           "port_devices"})
        CHECK(cls(id) == rst);
    CHECK(cls("render_scale") == app && cls("no_such_setting") == -1);
    // Fairness: only fast disc loading (a speed-up) is locked; its fair value is off.
    for (const SettingInfo& i : kSettingInfo) CHECK(i.fairness_locked == (std::string(i.id) == "fast_disc"));
    Settings fast;
    fast.fast_disc = true;
    fast.render_scale = 3;   // presentation: stays
    const Settings fair = fair_settings(fast);
    CHECK(!fair.fast_disc && fair.render_scale == 3);
    CHECK(differs_from_fair(*setting_info("fast_disc"), fast) && !differs_from_fair(*setting_info("fast_disc"), fair));
    CHECK(!differs_from_fair(*setting_info("ram_mb"), fast));
    // Pending: the Restart settings changed since the title started.
    Settings started, now;
    CHECK(pending_restart_settings(started, now).empty());
    now.ram_mb = 64;
    now.audio_volume = 10;            // immediate: never pending
    now.render_scale = 2;             // Xermu restart: not the title's
    now.dvd_path = "/x/Other.iso";
    const std::vector<std::string> p = pending_restart_settings(started, now);
    CHECK(p.size() == 2 && p[0] == "RAM" && p[1] == "DVD drive");
    now.display_custom.gamma = 2.4f;
    CHECK(setting_info("display")->differs(started, now) && pending_restart_settings(started, now).size() == 2);
    // The AV pack (immediate) differs from the machine's only when a
    // relaunch kept the console's cable: pending then.
    now.av_pack = started.av_pack == "composite" ? "hdtv" : "composite";
    const std::vector<std::string> pa = pending_restart_settings(started, now);
    CHECK(pa.size() == 3 && std::find(pa.begin(), pa.end(), std::string("AV pack")) != pa.end());
}

// Per-game settings (profiles.hpp): which settings a profile may hold, the
// layers (global < shipped < user), the file (only differing keys; keys a
// profile may not hold are ignored), the routing of edits, and online
// fairness winning over a profile.
static void test_profiles(const std::filesystem::path& dir) {
    // What may be per game.
    for (const char* id : {"ram_mb", "pusher", "board", "video_encoder", "av_pack", "video_standard", "pal60", "video_modes",
                           "video_override", "fast_disc", "language", "region_follow_title", "audio_volume", "audio_muted",
                           "audio_output", "audio_mode", "mouse_sensitivity", "mouse_invert_y", "stick_smoothing",
                           "pad_deadzone", "bindings", "sbc_keys", "display"})
        CHECK(setting_profilable(id) && setting_info(id));
    for (const char* id : {"library_dirs", "render_scale", "device_threads", "record_input", "dvd", "hdd", "hdd_format",
                           "hdd_dir", "use_found_bios_files", "audio_device", "audio_background", "ui_scale", "show_overlay",
                           "pause_in_background", "show_log", "log_level", "network_nat", "title_updates", "eeprom",
                           "eeprom_key", "mac", "cert_key_from_bios", "ports", "port_devices", "hotkeys"})
        CHECK(!setting_profilable(id) && setting_info(id));
    for (const char* id : {"display", "audio_volume", "audio_muted", "audio_output"}) CHECK(setting_presentation(id));
    for (const char* id : {"bindings", "fast_disc", "ram_mb", "audio_mode", "mouse_sensitivity"}) CHECK(!setting_presentation(id));
    CHECK(profile_field("bindings", target_id(PadTarget(0))) && !profile_field("bindings", "NoSuchControl"));
    CHECK(profile_field("display/gamma") && !profile_field("system/hdd_dir") && !profile_field("input/port1"));
    CHECK(profile_field("steel_battalion", "f1") && !profile_field("steel_battalion", "aimx") &&
          !profile_field("input/port1_device"));

    // The settings as keys and back: nothing lost.
    Settings g;
    g.library_dirs = {"/games/a", "/games/b"};
    g.recent = {"/games/a/default.xbe"};
    g.ram_mb = 128;
    g.hdd_dir = "/hdd";
    g.audio_volume = 80;
    CHECK(settings_to_text(settings_from_keys(setting_keys(g))) == settings_to_text(g));

    // Layers: global < shipped < user; base() is global < shipped.
    ProfileStack st;
    st.global = setting_keys(g);
    st.title_id = 0x4d530004;
    st.shipped = profile_from_text("[system]\nram_mb = 64\n[display]\npreset = authentic\n");
    st.user = profile_from_text("[system]\nram_mb = 256\n");
    Settings e = settings_from_keys(st.compose(false));
    CHECK(e.ram_mb == 256 && e.display_preset == systems::xbox::PresentPreset::Authentic && e.audio_volume == 80);
    CHECK(e.hdd_dir == "/hdd" && e.library_dirs == g.library_dirs);
    CHECK(settings_from_keys(st.base()).ram_mb == 64);
    CHECK(st.layer_of("ram_mb") == 2 && st.layer_of("display") == 1 && st.layer_of("audio_volume") == 0);
    {   // no title: the global settings alone
        ProfileStack none = st;
        none.title_id = 0;
        CHECK(settings_from_keys(none.compose(false)).ram_mb == 128);
    }

    // Only differing keys: a changed RAM size and one control's binding.
    Settings want = g;
    want.ram_mb = 64;
    InputSource w;
    CHECK(parse_source("Key:W", w));
    want.bindings[PadTarget(0)][1] = w;
    want.hdd_dir = "/other";   // not per game: never in a profile
    ProfileLayer d = profile_diff(g, want);
    CHECK(d.keys.size() == 2 && d.keys.count("system/ram_mb") && d.keys.count(std::string("bindings/") + target_id(PadTarget(0))));
    CHECK(d.has_setting("bindings") && d.has_setting("ram_mb") && !d.has_setting("hdd_dir"));

    // The file: a round trip; only what the layer holds; empty: no file.
    const std::string path = profile_path(path_to_utf8(dir), 0x4d530004);
    CHECK(path.find("4d530004.ini") != std::string::npos);
    CHECK(profile_save(path, d, 0x4d530004, "Test Title"));
    ProfileLayer back;
    CHECK(profile_load(path, back) && back.keys == d.keys);
    {
        std::ifstream f(path_from_utf8(path));
        std::stringstream ss;
        ss << f.rdbuf();
        const std::string text = ss.str();
        CHECK(text.find("[system]") != std::string::npos && text.find("ram_mb = 64") != std::string::npos);
        CHECK(text.find("hdd_dir") == std::string::npos && text.find("[ui]") == std::string::npos);
        CHECK(text.find("4d530004") != std::string::npos);
    }
    CHECK(profile_save(path, ProfileLayer{}, 0x4d530004, "Test Title") && !std::filesystem::exists(path_from_utf8(path)));
    CHECK(!profile_load(path, back) && back.empty());

    // Keys a profile may not hold, and rejected values, are ignored.
    int ignored = 0;
    const ProfileLayer f = profile_from_text("[system]\nhdd_dir = /x\nram_mb = 64\nboard = 9.9\nbogus = 1\n"
                                             "[network]\nmode = nat\n[input]\nport1 = kbm\n[hotkeys]\npause = F5\n"
                                             "[bindings]\nNoSuchControl = Key:W\n[audio]\nvolume = 150\n",
                                             &ignored);
    CHECK(ignored == 7);
    CHECK(f.keys.size() == 2 && f.keys.at("system/ram_mb") == "64" && f.keys.at("audio/volume") == "100");   // clamped

    // Routing: "This game" edits go to the user layer (dropped again when
    // equal to the all-games value); other edits, and settings a profile
    // may not hold, go to the global settings.
    {
        ProfileStack r;
        r.global = setting_keys(g);
        r.title_id = 1;
        Settings before = settings_from_keys(r.compose(false)), now = before;
        now.ram_mb = 64;
        now.hdd_dir = "/new";
        CHECK(r.route(setting_keys(before), setting_keys(now), true));
        CHECK(r.user.keys.size() == 1 && r.user.keys.at("system/ram_mb") == "64");
        CHECK(settings_from_keys(r.global).ram_mb == 128 && settings_from_keys(r.global).hdd_dir == "/new");
        before = settings_from_keys(r.compose(false));
        now = before;
        now.ram_mb = 128;   // back to the all-games value: not stored
        CHECK(r.route(setting_keys(before), setting_keys(now), true) && r.user.empty());
        before = now;
        now.audio_volume = 30;   // "All games"
        CHECK(!r.route(setting_keys(before), setting_keys(now), false) && r.user.empty());
        CHECK(settings_from_keys(r.global).audio_volume == 30);
        r.user = profile_from_text("[audio]\nvolume = 20\n[system]\nram_mb = 64\n");
        CHECK(r.reset("audio_volume") && !r.reset("audio_volume") && r.user.keys.size() == 1);
        // A row's two ids (Volume and Mute): each one goes.
        r.user = profile_from_text("[audio]\nvolume = 20\nmuted = true\n[system]\nram_mb = 64\n");
        CHECK(r.reset("audio_volume,audio_muted") && r.user.keys.size() == 1 && r.user.keys.count("system/ram_mb"));
        CHECK(!r.reset("audio_volume,audio_muted"));
    }

    // A rebind in "All games" mode edits the global settings' view: the
    // game's own bindings stay its own, and only the rebound line reaches
    // the global settings (xermu.ini).
    {
        ProfileStack r;
        r.global = setting_keys(g);
        r.title_id = 3;
        InputSource q;
        CHECK(parse_source("Key:Q", q));
        r.user = profile_from_text(std::string("[bindings]\n") + target_id(PadTarget(0)) + " = Key:W, , \n");
        const SettingKeys global_before = r.global;
        Settings view = settings_from_keys(r.global), view_now = view;
        view_now.bindings[PadTarget(1)][0] = q;   // the window's rebind, in the view
        CHECK(!r.route(setting_keys(view), setting_keys(view_now), false));
        size_t changed = 0;
        for (const auto& [k, v] : r.global) changed += global_before.at(k) != v;
        CHECK(changed == 1 && r.global.at(std::string("bindings/") + target_id(PadTarget(1))).find("Key:Q") == 0);
        CHECK(r.global.at(std::string("bindings/") + target_id(PadTarget(0))) == global_before.at(std::string("bindings/") + target_id(PadTarget(0))));
        const Settings eff = settings_from_keys(r.compose(false));
        CHECK(eff.bindings[PadTarget(0)][0] == w && eff.bindings[PadTarget(1)][0] == q);
    }

    // Lines a build does not apply are kept and written back unchanged.
    {
        const std::string kept_path = profile_path(path_to_utf8(dir), 0x12345678);
        ProfileLayer k = profile_from_text("[system]\nram_mb = 64\nfuture_key  =  some value\nhdd_dir = /x\n"
                                           "[future_section]\nthing = 1\n");
        CHECK(k.keys.size() == 1 && k.kept.size() == 3);
        k.keys["audio/volume"] = "50";   // an edit of the layer
        CHECK(profile_save(kept_path, k, 0x12345678, "Kept"));
        std::string text;
        {   // (closed again: Windows cannot replace an open file)
            std::ifstream in(path_from_utf8(kept_path));
            std::stringstream ss;
            ss << in.rdbuf();
            text = ss.str();
        }
        CHECK(text.find("future_key  =  some value\n") != std::string::npos && text.find("hdd_dir = /x\n") != std::string::npos);
        CHECK(text.find("[future_section]\nthing = 1\n") != std::string::npos && text.find("volume = 50") != std::string::npos);
        ProfileLayer again;
        CHECK(profile_load(kept_path, again) && again.keys == k.keys && again.kept.size() == 3);
        // A kept line for a key the layer now sets is dropped (the new value wins).
        ProfileLayer bad = profile_from_text("[system]\nboard = 9.9\n");
        CHECK(bad.keys.empty() && bad.kept.size() == 1);
        bad.keys["system/board"] = "1.2";
        CHECK(profile_to_text(bad, 1, "x").find("9.9") == std::string::npos);
        // A line before any [section] stays before them (its section is none).
        ProfileLayer top = profile_from_text("loose = 1\n[system]\nram_mb = 64\n[later]\nx = 2\n");
        CHECK(top.keys.size() == 1 && top.kept.size() == 2 && top.kept[0].section.empty());
        const std::string top_text = profile_to_text(top, 1, "x");
        CHECK(top_text.find("loose = 1") < top_text.find("[system]") && top_text.find("[later]\nx = 2") != std::string::npos);
        ProfileLayer top2 = profile_from_text(top_text);
        CHECK(top2.keys == top.keys && top2.kept.size() == 2 && top2.kept[0].section.empty() &&
              top2.kept[1].section == "later" && profile_to_text(top2, 1, "x") == top_text);
        // Only kept lines: the file stays.
        ProfileLayer only;
        only.kept = k.kept;
        CHECK(profile_save(kept_path, only, 0x12345678, "Kept") && std::filesystem::exists(path_from_utf8(kept_path)));
    }

    // Online fairness wins: with the network on or in networked play only a
    // profile's presentation keys apply (also when networked play starts
    // while the profile is active), and the fairness-locked settings stay at
    // their fair values on top.
    {
        ProfileStack o;
        o.global = setting_keys(g);
        o.title_id = 2;
        o.user = profile_from_text(std::string("[system]\nfast_disc = true\nram_mb = 64\n[audio]\nvolume = 40\n"
                                               "[display]\npreset = custom\n[bindings]\n") + target_id(PadTarget(0)) +
                                   " = Key:W, , \n");
        CHECK(o.user.keys.size() == 5);
        const Settings off = settings_from_keys(o.compose(false));
        CHECK(off.fast_disc && off.ram_mb == 64 && off.audio_volume == 40 &&
              off.display_preset == systems::xbox::PresentPreset::Custom && off.bindings[PadTarget(0)][0] == w);
        CHECK(!fair_settings(off).fast_disc);   // networked play: make_fair as for the global settings
        const Settings on = settings_from_keys(o.compose(true));
        CHECK(!on.fast_disc && on.ram_mb == 128 && on.bindings.map == g.bindings.map);
        CHECK(on.audio_volume == 40 && on.display_preset == systems::xbox::PresentPreset::Custom);
        // What decides "online": networked play, the network configured on,
        // or a machine with its network connected (online_safe_allows).
        CHECK(!profile_online(false, false) && profile_online(true, false) && profile_online(false, true));
        systems::xbox::OnlineSession session;
        session.begin();
        CHECK(!systems::xbox::online_safe_allows("test") && profile_online(false, false));
        session.end();
        CHECK(!profile_online(false, false));
    }
    {   // A relaunch into a title with its own AV pack (app_boot.cpp): the
        // console keeps its cable; Restart builds from the session's title.
        Settings g;
        g.av_pack = "hdtv";
        ProfileStack session;   // the title the user started: no values of its own
        session.global = setting_keys(g);
        session.title_id = 1;
        const Settings machine = settings_from_keys(session.compose(false));   // started_with
        ProfileStack b = session;   // relaunched into title 2
        b.title_id = 2;
        b.user = profile_from_text("[system]\nav_pack = composite\nram_mb = 64\n[audio]\nvolume = 40\n");
        Settings eff = settings_from_keys(b.compose(false));
        CHECK(eff.av_pack == "composite" && eff.audio_volume == 40);
        CHECK(!av_pack_swap(false, machine.av_pack, eff.av_pack, machine.av_pack));   // the switch: no swap
        // A recompose (the network on, then off) swaps nothing either.
        const Settings on = settings_from_keys(b.compose(true));
        CHECK(on.av_pack == "hdtv" && !av_pack_swap(false, eff.av_pack, on.av_pack, machine.av_pack));
        CHECK(!av_pack_swap(false, on.av_pack, eff.av_pack, machine.av_pack));
        // The user's edit of the title's AV pack while the machine keeps
        // another: it waits; with the machine's in effect, a swap.
        CHECK(!av_pack_swap(true, eff.av_pack, "svideo", machine.av_pack));
        CHECK(av_pack_swap(true, "hdtv", "svideo", "hdtv") && !av_pack_swap(true, "hdtv", "hdtv", "hdtv"));
        // What Restart builds: the session's layers over the global of now.
        ProfileStack r = session;
        r.global = b.global;
        const Settings next = settings_from_keys(r.compose(false));
        CHECK(pending_restart_settings(machine, next).empty());   // nothing pending a restart
        const SettingInfo& av = *setting_info("av_pack");
        const SettingInfo& ram = *setting_info("ram_mb");
        CHECK(setting_pending_restart(av, next, eff) && setting_pending_restart(ram, next, eff));   // this game's own
        Settings g2 = g;   // the user's change to the session's (global) RAM: pending
        g2.ram_mb = 64;
        r.global = setting_keys(g2);
        CHECK(pending_restart_settings(machine, settings_from_keys(r.compose(false))).size() == 1);
        // A relaunched title without an AV pack of its own: the user sets
        // one for it.  Restart's AV pack (the session's) stays: no swap.
        ProfileStack c = session;
        c.title_id = 3;
        const std::string restart_before = settings_from_keys(r.compose(false)).av_pack;
        c.user = profile_from_text("[system]\nav_pack = composite\n");
        CHECK(settings_from_keys(c.compose(false)).av_pack == "composite");
        ProfileStack r2 = session;
        r2.global = c.global;
        const std::string restart_after = settings_from_keys(r2.compose(false)).av_pack;
        CHECK(restart_before == "hdtv" && restart_after == "hdtv");
        CHECK(!av_pack_swap(true, restart_before, restart_after, machine.av_pack));
        // The user's change of the global AV pack (the session's): a swap.
        Settings g3 = g;
        g3.av_pack = "svideo";
        r2.global = setting_keys(g3);
        CHECK(av_pack_swap(true, restart_before, settings_from_keys(r2.compose(false)).av_pack, machine.av_pack));
    }
}

// The settings window: the right 65 % over a visible title, else the whole window.
static void test_settings_layout() {
    SettingsLayout l = settings_layout(0, 19, 1280, 701, true, 420);
    CHECK(l.x == 1280 - 832 && l.y == 19 && l.w == 832 && l.h == 701 && l.bg_alpha == kSettingsSideAlpha);
    l = settings_layout(0, 0, 1280, 720, false, 420);
    CHECK(l.x == 0 && l.y == 0 && l.w == 1280 && l.h == 720 && l.bg_alpha == 1.0f);
    l = settings_layout(0, 0, 500, 400, true, 420);     // narrow window: not below min_w
    CHECK(l.w == 420 && l.x == 80);
    l = settings_layout(0, 0, 300, 400, true, 420);     // narrower than min_w: all of it
    CHECK(l.w == 300 && l.x == 0);
    // The sections by name (--settings-tab, the scripted test's settings:tab=):
    // the start of a name, any case.
    CHECK(settings_section_from_name("Console") == int(SettingsSection::Console));
    CHECK(settings_section_from_name("dashboard") == int(SettingsSection::DashboardBios));
    CHECK(settings_section_from_name("Dashboard & BIOS") == int(SettingsSection::DashboardBios));
    CHECK(settings_section_from_name("PATCHES") == int(SettingsSection::Patches));
    CHECK(settings_section_from_name("") == -1 && settings_section_from_name("general") == -1);
    CHECK(settings_section_from_name("Libraryx") == -1);
}

// Title names (frontend/title_db.hpp): xdb and GameDB records (made-up
// samples), the .tsv round trip, the merge (xdb's name first), renaming.
static void test_title_db(const std::filesystem::path& base) {
    printf("=== title names ===\n");
    namespace fs = std::filesystem;
    namespace tdb = frontend::titles;
    tdb::Map xdb;
    CHECK(tdb::add_xdb_title(R"({"name": "Sample Racer \u00e9", "title_id": "5a5a0007", "releases": [
        {"title_id": "5a5a0007", "region": "USA", "edition": "Original", "disc_id": 1},
        {"title_id": "5a5a0007", "region": "Europe", "edition": "Original, Classics", "disc_id": 2},
        {"title_id": "5a5a0007", "region": "USA", "edition": "Original, Rerelease", "disc_id": 3},
        {"title_id": "5a5a0100", "region": "Asia", "edition": "Bundled", "disc_id": 4}]})", xdb));
    CHECK(xdb.size() == 2 && xdb[0x5A5A0007].name == "Sample Racer \xc3\xa9");
    CHECK(xdb[0x5A5A0007].editions == "USA: Original, Rerelease; Europe: Original, Classics");
    CHECK(xdb[0x5A5A0100].name == "Sample Racer \xc3\xa9" && xdb[0x5A5A0100].editions == "Asia: Bundled");
    CHECK(!tdb::add_xdb_title(R"({"name": "No ID"})", xdb) && !tdb::add_xdb_title(R"({"name": "x", "title_id": "5a5a)", xdb));
    tdb::Map gdb;
    CHECK(tdb::add_gamedb(R"({"ZZ-007": {"language": ["English", "French"], "region": "NTSC-U", "release_date": "2002-03",
        "serial": "ZZ-007", "title": "Sample Racer"}, "ZZ-009": {"region": "PAL", "release_date": "2003", "serial": "ZZ-009",
        "title": "Other Game"}, "bad": {"title": "Skipped"}})", gdb) == 2);
    CHECK(gdb[0x5A5A0009].name == "Other Game" && gdb[0x5A5A0009].region == "PAL" && gdb[0x5A5A0007].released == "2002-03");
    CHECK(tdb::add_gamedb(R"({"ZZ-001": {"title": "Cut)", gdb) == 0);
    // Stored as .tsv; loaded with xdb's names first, GameDB filling the rest.
    const fs::path dir = base / "titledb";
    fs::create_directories(dir);
    std::ofstream(dir / "xdb.tsv") << tdb::to_tsv(xdb);
    std::ofstream(dir / "gamedb.tsv") << tdb::to_tsv(gdb);
    std::ofstream(dir / "xdb.source") << "commit=abc\nfetched=2026-12-26T00:00:00Z\ntitles=2\n";
    const tdb::Database db = tdb::load(frontend::path_to_utf8(dir));
    CHECK(db.sources.size() == 2 && db.sources[0].id == "xdb" && db.sources[0].titles == 2);
    const tdb::Info* racer = db.find(0x5A5A0007);
    CHECK(racer && racer->name == "Sample Racer \xc3\xa9" && racer->region == "NTSC-U" && racer->released == "2002-03" &&
          racer->editions == "USA: Original, Rerelease; Europe: Original, Classics");
    CHECK(db.find(0x5A5A0009) && !db.find(0x5A5A0008) && !db.find(0));
    // Known titles renamed and sorted again; others keep their names.
    std::vector<TitleEntry> lib(3);
    lib[0].title = "AAA"; lib[0].title_id = 0x5A5A0009;
    lib[1].title = "BBB"; lib[1].title_id = 0x12340001;
    lib[2].title = "SAMPLE"; lib[2].title_id = 0x5A5A0007;
    tdb::name_titles(db, lib);
    CHECK(lib[0].title == "BBB" && lib[1].title == "Other Game" && lib[2].title == "Sample Racer \xc3\xa9");
    CHECK(tdb::remove_source(frontend::path_to_utf8(dir), "xdb") && !fs::exists(dir / "xdb.tsv") &&
          !tdb::remove_source(frontend::path_to_utf8(dir), "../x"));
    CHECK(tdb::load(frontend::path_to_utf8(dir)).find(0x5A5A0007)->name == "Sample Racer");
}

// Title images (library.hpp decode_xpr_image, title_icons.hpp): made-up XPR0
// resources of a swizzled A8R8G8B8 and a DXT1 texture, scaling to the
// atlas size, and the atlas slots (given away least recently shown first).
static void test_title_icons() {
    printf("=== title images ===\n");
    auto xpr = [](uint32_t format, const std::vector<uint32_t>& texels) {
        std::vector<uint32_t> w(16, 0u);   // a 0x40-byte header
        w[0] = 0x30525058u;                // "XPR0"
        w[2] = 0x40;                       // header size
        w[6] = format;                     // the texture's FORMAT word
        w[8] = 0xFFFFFFFFu;                // end of the headers
        w.insert(w.end(), texels.begin(), texels.end());
        w[1] = uint32_t(w.size() * 4);     // total size
        std::vector<uint8_t> b(w.size() * 4);
        memcpy(b.data(), w.data(), b.size());
        return b;
    };
    // FORMAT: DMA context 1, border from the colour, 2D, one level, 4 x 4.
    auto fmt = [](uint32_t color) { return 0x1u | 0x8u | (2u << 4) | (color << 8) | (1u << 16) | (2u << 20) | (2u << 24); };
    std::vector<uint32_t> sz(16);
    for (uint32_t i = 0; i < 16; ++i) sz[i] = 0xFF000000u | i;   // A8R8G8B8: blue = the swizzled index
    std::vector<uint8_t> res = xpr(fmt(0x06), sz);
    TitleImage img;
    CHECK(decode_xpr_image(res.data(), res.size(), img) && img.width == 4 && img.height == 4);
    if (img.rgba.size() == 16) {   // R in the low byte; texel (x, y) at x0 y0 x1 y1 interleaved
        CHECK(img.rgba[1] == 0xFF010000u && img.rgba[4] == 0xFF020000u && img.rgba[1 * 4 + 2] == 0xFF060000u &&
              img.rgba[15] == 0xFF0F0000u);
    }
    res = xpr(fmt(0x0C), {0x001FF800u, 0x00000001u});   // DXT1: red, blue; texel 0 blue, the rest red
    CHECK(decode_xpr_image(res.data(), res.size(), img) && img.rgba.size() == 16 && img.rgba[0] == 0xFFFF0000u &&
          img.rgba[1] == 0xFF0000FFu && img.rgba[15] == 0xFF0000FFu);
    CHECK(!decode_xpr_image(res.data(), 0x30, img));                      // cut short
    res[0] = 'Y';
    CHECK(!decode_xpr_image(res.data(), res.size(), img));                // not an XPR
    // Scaling: 128 x 128 averaged 2 x 2; 4 x 4 repeated 16 x 16.
    TitleImage big{128, 128, std::vector<uint32_t>(128 * 128)};
    for (uint32_t y = 0; y < 128; ++y)
        for (uint32_t x = 0; x < 128; ++x) big.rgba[y * 128 + x] = (x & 1) ? 0x02020202u : 0u;
    const std::vector<uint32_t> f = TitleIcons::fit(big);
    CHECK(f.size() == 64 * 64 && f[0] == 0x01010101u && f[64 * 64 - 1] == 0x01010101u);
    CHECK(TitleIcons::fit(TitleImage{4, 4, sz})[17 * 64 + 33] == sz[uint32_t(1 * 4 + 2)]);
    // Slots: read on the thread, given out with the uploads.
    TitleIcons icons([](const std::string& path, TitleImage& out) {
        if (path == "none") return false;
        out = TitleImage{1, 1, {uint32_t(path.size())}};
        return true;
    });
    auto drain = [&](size_t want) {
        size_t got = 0;
        for (int i = 0; i < 400 && got < want; ++i) {
            got += icons.take_uploads(64).size();
            if (got < want) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return got;
    };
    CHECK(icons.slot("none") == -1);
    for (int i = 0; i < TitleIcons::kSlots; ++i) icons.slot("t" + std::to_string(i));
    CHECK(drain(size_t(TitleIcons::kSlots)) == size_t(TitleIcons::kSlots));
    CHECK(icons.slot("t0") >= 0 && icons.slot("none") == -1);
    icons.take_uploads(0);                // a frame: t0 shown since, t1 now the least recently shown
    icons.slot("t0");
    icons.slot("extra");
    CHECK(drain(1) == 1 && icons.slot("extra") >= 0 && icons.slot("t0") >= 0);
    CHECK(icons.slot("t1") == -1);        // given away; asked for again
    float u0, v0, u1, v1;
    TitleIcons::uv(17, u0, v0, u1, v1);
    CHECK(u0 == 1.0f / 16 && v0 == 1.0f / 16 && u1 == 2.0f / 16 && v1 == 2.0f / 16);
}

// The game patch database (frontend/patch_db.hpp): scan, matching, import,
// the rules on a title's patches.
static void test_patch_db(const std::filesystem::path& base) {
    printf("=== patch database ===\n");
    namespace fs = std::filesystem;
    namespace pdb = frontend::patches;
    using xbe::patches::Format;
    CHECK(pdb::name_from_file("Rayman Arena (16-9 Widescreen Patch).ips") == "Rayman Arena");
    {   // archive.org metadata: the files' name, size and SHA-1; escapes; other keys skipped; bad JSON gives none.
        const pdb::ArchiveItem it = pdb::archive_item(
            R"({"created":1,"server":"ia8.us.archive.org","dir":"/20/items/X","files":[{"name":"A \"q\" p1.etm","size":"245","sha1":"0123456789abcdef0123456789abcdef01234567",)"
            R"("md5":"x","nested":{"a":[1,2,{"b":null}]}},{"name":"Caf\u00e9 \ud83d\ude00.ETM","size":"7"},{}],"metadata":{"title":"T"},"is_dark":false})");
        const std::vector<pdb::ArchiveFile>& f = it.files;
        CHECK(it.server == "ia8.us.archive.org" && it.dir == "/20/items/X");
        CHECK(f.size() == 3 && f[0].name == "A \"q\" p1.etm" && f[0].size == 245 && f[0].sha1.size() == 40);
        CHECK(f[1].name == "Caf\xC3\xA9 \xF0\x9F\x98\x80.ETM" && f[1].size == 7 && f[1].sha1.empty() && f[2].name.empty());
        CHECK(pdb::archive_item("").files.empty() && pdb::archive_item("{\"files\":[{\"name\":\"x\"").files.empty());
        CHECK(pdb::archive_item(std::string(200, '[')).files.empty());
        const std::string deep = "{\"a\":" + std::string(100, '[') + std::string(100, ']') + ",\"files\":[{\"name\":\"y\"}]}";
        CHECK(pdb::archive_item(deep).files.empty());   // nesting past the bound: rejected, not recursed into
        CHECK(pdb::safe_file_name("Halo 2 [plus13] (NTSCPAL) (v1.5).etm") == "Halo 2 [plus13] (NTSCPAL) (v1.5).etm");
        CHECK(pdb::safe_file_name("a:b?c*.etm") == "a_b_c_.etm" && pdb::safe_file_name(" ..x.etm. ") == "x.etm");
        CHECK(pdb::safe_file_name("../x.etm").empty() && pdb::safe_file_name("a\\b.etm").empty() && pdb::safe_file_name("...").empty());
        CHECK(pdb::safe_file_name("CON.etm") == "_CON.etm" && pdb::safe_file_name("lpt1.ETM") == "_lpt1.ETM" &&
              pdb::safe_file_name("console.etm") == "console.etm");
        CHECK(pdb::safe_file_name(std::string(300, 'a') + ".etm").size() == 120);
    }
    std::string kind;
    pdb::name_from_file("Sonic Heroes (16-9 Widescreen Patch).bps", &kind);
    CHECK(kind == "16-9 Widescreen Patch");
    CHECK(pdb::names_match("Rayman Arena", "RAYMAN ARENA"));
    CHECK(pdb::names_match("Halo - Combat Evolved", "Halo: Combat Evolved"));
    CHECK(pdb::names_match("Disney's Chicken Little", "Chicken Little"));
    CHECK(!pdb::names_match("Halo", "Halo 2"));            // another game of the series
    CHECK(!pdb::names_match("Tak 2 - The Staff of Dreams", "Tak - The Great Juju Challenge"));

    // A minimal XBE (title id at the certificate, file offset 0x180).
    std::vector<uint8_t> x(0x400, 0);
    std::memcpy(x.data(), "XBEH", 4);
    const uint32_t xb = 0x10000, cert = xb + 0x180, tid = 0x55530003u;
    std::memcpy(x.data() + 0x104, &xb, 4);
    std::memcpy(x.data() + 0x118, &cert, 4);
    std::memcpy(x.data() + 0x188, &tid, 4);

    // A download to import: a JMP, an IPS, notes, and an XBE that must not be copied.
    const fs::path dl = base / "patch_download", root = base / "patches";
    fs::create_directories(dl / "Someone");
    { std::ofstream(dl / "Someone" / "Rayman Arena {Widescreen} (NTSC) [Someone].JMP")
          << "#Jay's Magic Patcher (www.jayxbox.com)\nsystem=Xbox\ngame-title=Rayman Arena\nregion=NTSC\n"
             "version=55530003 (US-003)\nauthor=Someone\nnotes=test\n#Default.xbe - 16:9\n0x200:9090\n#Alt [-]\n0x210:01\n"; }
    { std::ofstream f(dl / "Rayman Arena (720p Patch).ips", std::ios::binary);
      const char ips[] = {'P','A','T','C','H',0,2,0x20,0,1,0x42,'E','O','F'};
      f.write(ips, sizeof ips); }
    { std::ofstream(dl / "README.md") << "notes"; }
    { std::ofstream f(dl / "default.xbe", std::ios::binary); f.write(reinterpret_cast<const char*>(x.data()), std::streamsize(x.size())); }
    std::string err;
    CHECK(pdb::import_path(root.string(), dl.string(), err) == 2);
    CHECK(fs::exists(root / "sources" / "import-patch_download" / "README.md"));
    CHECK(!fs::exists(root / "sources" / "import-patch_download" / "default.xbe"));
    CHECK(fs::exists(root / "sources" / "import-patch_download.source"));
    CHECK(pdb::import_path(root.string(), (base / "nothing_here").string(), err) == -1);

    pdb::Database db = pdb::scan(root.string());
    CHECK(db.sources.size() == 1 && db.sources[0].license == "unknown" && db.sources[0].patches == 2);
    CHECK(db.patches.size() == 2);
    const pdb::PatchEntry* jmp = nullptr;
    const pdb::PatchEntry* ips = nullptr;
    for (const pdb::PatchEntry& e : db.patches) (e.fmt == Format::Jmp ? jmp : ips) = &e;
    CHECK(jmp && jmp->title_id == tid && jmp->author == "Someone" && jmp->kind == "Widescreen" && jmp->records.size() == 2);
    CHECK(jmp && jmp->records_default.size() == 2 && jmp->records_default[0] && !jmp->records_default[1]);
    CHECK(ips && ips->game == "Rayman Arena" && ips->kind == "720p Patch");

    auto c = pdb::for_title(db, tid, "Rayman Arena", &x);
    CHECK(c.size() == 2);
    for (const pdb::Candidate& k : c) {
        const pdb::PatchEntry& e = db.patches[size_t(k.index)];
        CHECK((e.fmt == Format::Jmp) == (k.how == pdb::Match::TitleId));
        const auto r = pdb::try_patch(db, e, x, "default.xbe", {});
        CHECK(r.applied);
        if (e.fmt == Format::Ips) CHECK(r.message.find("unverified") == 0);
    }
    CHECK(pdb::for_title(db, 0x12345678u, "Something Else", &x).empty());

    // The rules (game_patch_rules.hpp) on the window's candidates: the
    // widescreen JMP from Settings, the IPS (by name, unverified) only when
    // turned on; the summary says so; patches.ini keeps the choice.
    namespace xp = xbe::patches;
    CHECK(jmp->cat == xp::Category::Widescreen && ips->cat == xp::Category::Hd);
    CHECK(db.choices.mode_of(xp::Category::Widescreen) == xp::Mode::Pick);   // opt-in by default
    db.choices.mode[size_t(xp::Category::Widescreen)] = xp::Mode::Auto;
    pdb::TitlePlan plan = pdb::plan_title(db, db.choices, c, tid, false, {1, 1});
    CHECK(plan.cands.size() == 2 && db.patches[size_t(plan.cands[0].index)].fmt == Format::Jmp);   // verified first
    CHECK(plan.active[0] && !plan.active[1] && plan.decisions[1].why == xp::Why::Settings);   // HD: only when picked
    CHECK(pdb::plan_summary(db, plan) == "Patches: Widescreen (from Settings)");
    db.choices.mode[size_t(xp::Category::Hd)] = xp::Mode::Auto;   // automatic: still not an IPS matched by name
    plan = pdb::plan_title(db, db.choices, c, tid, false, {1, 1});
    CHECK(!plan.active[1] && plan.decisions[1].why == xp::Why::Unverified);
    db.choices.mode[size_t(xp::Category::Hd)] = xp::Mode::Pick;
    db.choices.titles[tid].cat[size_t(xp::Category::Hd)] = xp::Override::On;   // on for this game: still verified ones only
    plan = pdb::plan_title(db, db.choices, c, tid, false, {1, 1});
    CHECK(plan.active[0] && !plan.active[1]);
    db.choices.titles[tid].pick[size_t(xp::Category::Hd)] = ips->rel;          // the IPS picked itself
    CHECK(pdb::save_choices(db, err));
    db = pdb::scan(root.string());
    plan = pdb::plan_title(db, db.choices, pdb::for_title(db, tid, "Rayman Arena", &x), tid, false, {1, 1});
    CHECK(plan.active[0] && plan.active[1]);
    CHECK(pdb::plan_summary(db, plan) == "Patches: Widescreen (from Settings); 720p (this game)");
    plan = pdb::plan_title(db, db.choices, pdb::for_title(db, tid, "Rayman Arena", &x), tid, false, {1, 0});   // the JMP (second by path) does not fit
    CHECK(!plan.active[0] && pdb::plan_summary(db, plan) == "Patches: 720p (this game)");
    CHECK(pdb::remove_source(root.string(), "import-patch_download", err));
    CHECK(pdb::scan(root.string()).patches.empty());
    CHECK(!pdb::remove_source(root.string(), "../x", err));
}

// Input scripts (input_script.hpp): what the recorder writes the parser
// reads back to the same pad at the same guest times; the older press lines.
static void test_input_script(const std::filesystem::path& dir) {
    device::usb::XboxPadInput s1{}, s2{}, s3{};
    s1.buttons = device::usb::XPAD_START | device::usb::XPAD_DPAD_LEFT;
    s1.analog[0] = 200;
    s1.thumb[0] = -12345;
    s2 = s1;
    s2.buttons = device::usb::XPAD_DPAD_LEFT;
    s2.analog[7] = 17;
    s2.thumb[3] = 32767;
    const std::string stem = (dir / "Some_Game").string();
    const std::string path = input_record_unused_path(stem);
    CHECK(path == stem + ".txt");
    {
        InputRecorder r;
        CHECK(r.open(path, "# header\n# " + std::string(300, 'x') + "\n"));   // a long comment line
        r.record(1000, s3);            // no change: nothing written
        r.record(2'500'123, s1);
        r.record(4'000'000, s2);
        r.record(5'000'001, s3);
    }
    CHECK(input_record_unused_path(stem) == stem + "_2.txt");
    InputRecorder again;
    CHECK(!again.open(path, ""));     // never over an existing file
    std::ifstream in(path);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(text.find("2500.123:a=200\n") != std::string::npos);
    CHECK(text.find("2500.123:lx=-12345\n") != std::string::npos);
    CHECK(text.find("4000:start=0\n") != std::string::npos);
    CHECK(text.find("5000.001:left=0\n") != std::string::npos);

    InputScript sc;
    std::string err;
    CHECK(sc.load(path.c_str(), err));
    auto same = [](const device::usb::XboxPadInput& a, const device::usb::XboxPadInput& b) {
        return a.buttons == b.buttons && !memcmp(a.analog, b.analog, sizeof a.analog) && !memcmp(a.thumb, b.thumb, sizeof a.thumb);
    };
    device::usb::XboxPadInput pad{};
    sc.apply(2'500'122, 0, pad); CHECK(same(pad, s3));
    sc.apply(2'500'123, 0, pad); CHECK(same(pad, s1));
    sc.apply(3'999'999, 0, pad); CHECK(same(pad, s1));
    sc.apply(4'000'000, 0, pad); CHECK(same(pad, s2));
    sc.apply(5'000'001, 0, pad); CHECK(same(pad, s3));

    // The press lines of older scripts: held for D ms (150) or N steps (10),
    // on top of the = state.
    InputScript p;
    CHECK(p.add("1000:start:200"));
    CHECK(p.add("1100:lx-"));
    CHECK(p.add("1050:rt=10"));
    CHECK(p.add("3:a", true));
    CHECK(!p.add("10:lx"));           // a stick takes a value
    CHECK(!p.add("10:lx+=5"));        // a direction is a press
    CHECK(!p.add("10:nope"));
    CHECK(!p.add("x:a"));
    pad = {};
    p.apply(1'100'000, 5, pad);
    CHECK(pad.buttons == device::usb::XPAD_START && pad.thumb[0] == -32768 && pad.analog[7] == 10 && pad.analog[0] == 255);
    p.apply(1'250'000, 13, pad);
    CHECK(pad.buttons == 0 && pad.thumb[0] == 0 && pad.analog[7] == 10 && pad.analog[0] == 0);

    CHECK(input_record_name("/x/games/Zapper [!].7z") == "Zapper");
    CHECK(input_record_name("/x/Gauntlet Dark Legacy [!].7z!/Gauntlet/default.xbe") == "Gauntlet_Dark_Legacy");
    CHECK(input_record_name("/x/Halo 2/default.xbe") == "Halo_2");
    CHECK(input_record_name("/x/Crazy Taxi 3.iso") == "Crazy_Taxi_3");

    // A replay in the frontend: the recording's boot clock from its header,
    // and when the script has done everything (its last set, its last timed press).
    CHECK(sc.boot_time.empty() && sc.end_us() == 5'000'001);
    CHECK(p.end_us() == 1'250'000);   // the lx- press ends last (1100 + 150 ms); "3:a" counts steps
    const std::filesystem::path rec = dir / "replay.txt";
    std::ofstream(rec) << "# Xermu input recording\n"
                          "# replay: XERMU_DEVICE_THREADS=0 XERMU_BOOT_TIME=1767225600 XERMU_PUSHER=gpu xermu_capture\n"
                          "1000:a=255\n1500.5:a=0\n";
    InputScript r;
    CHECK(r.load(path_to_utf8(rec).c_str(), err) && r.boot_time == "1767225600" && r.sets.size() == 2);
    CHECK(r.end_us() == 1'500'500 && !r.empty());
    std::ofstream(rec) << "# replay: XERMU_BOOT_TIME= xermu_capture\n1:b=1\n";   // no clock: none taken
    InputScript r2;
    CHECK(r2.load(path_to_utf8(rec).c_str(), err) && r2.boot_time.empty());
    CHECK(InputScript{}.end_us() == 0 && InputScript{}.empty());

    // The badge over the title (input_tools.hpp).
    InputToolsView v;
    CHECK(input_tools_status(v).empty());
    v.record_armed = "/x/next.txt";   // armed: the menus say so, not the badge
    v.replay_armed = "/x/other.txt";
    CHECK(input_tools_status(v).empty());
    v.recording = "/x/perf/input/Halo_2.txt";
    CHECK(input_tools_status(v) == "Recording Halo_2.txt");
    v.recording.clear();
    v.replaying = true;
    v.replay = "C:\\rec\\Halo_2.txt";
    v.replay_done = 12;
    v.replay_total = 40;
    v.replay_us = 3'200'000;
    v.replay_end_us = 9'500'000;
    CHECK(input_tools_status(v) == "Replaying Halo_2.txt: 12 of 40 changes, 3.2 of 9.5 s");
    v.replaying = false;
    v.frame_advance = true;
    CHECK(input_tools_status(v, "F10") == "Frame advance: running to the end of the frame");
    v.frame_waiting = true;
    v.frames = 3;
    CHECK(input_tools_status(v, "F10") == "Frame advance: paused at frame 3 (F10: next frame)");
    v.recording = "rec.txt";
    CHECK(input_tools_status(v) == "Recording rec.txt\nFrame advance: paused at frame 3");
}

// The BIOS-start file finder (boot_files.hpp) on a synthetic tree, with
// synthetic items and their hashes (no real key or ROM).
static void test_boot_files(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    using systems::xbox::sha256;
    using systems::xbox::sha256_hex;
    struct Item { size_t size; uint8_t fill; KnownKind kind; const char* name; std::string hex; };
    Item items[] = {
        { 16, 0x11, KnownKind::key_mcpx10, "test key", {} },
        { 512, 0x22, KnownKind::mcpx10_rom, "test ROM", {} },
        { 256u << 10, 0x33, KnownKind::bios, "test BIOS", {} },
        { 1u << 20, 0x44, KnownKind::bios_mcpx11, "test 1.1 BIOS", {} },
        { 16, 0x55, KnownKind::key_mcpx11, "test 1.1 key", {} },
    };
    std::vector<KnownImage> table;
    for (Item& it : items) {
        const std::vector<uint8_t> d(it.size, it.fill);
        it.hex = sha256_hex(sha256(d.data(), d.size()));
    }
    for (const Item& it : items) table.push_back({ it.hex.c_str(), it.name, it.kind });
    const fs::path root = dir / "boot_files";
    auto put = [&](const fs::path& p, size_t size, uint8_t fill) {
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary).write(std::string(size, char(fill)).data(), std::streamsize(size));
        return path_to_utf8(p);
    };
    const std::string key  = put(root / "a" / "k.bin", 16, 0x11);
    const std::string rom  = put(root / "a" / "b" / "rom.bin", 512, 0x22);
    const std::string bios = put(root / "a" / "b" / "c" / "bios.bin", 256u << 10, 0x33);
    const std::string b11  = put(root / "x" / "new.bin", 1u << 20, 0x44);
    const std::string k11  = put(root / "x" / "k11.bin", 16, 0x55);
    put(root / "a" / "b" / "c" / "d" / "deep.bin", 16, 0x11);       // depth 4: not reached
    put(root / ".hidden" / "k.bin", 16, 0x11);                       // hidden: skipped
    put(root / "a" / "odd.bin", 17, 0x11);                           // a size no such file has

    const KnownImage* t = table.data();
    const size_t n = table.size();
    CHECK(identify_boot_file(key, t, n) && identify_boot_file(key, t, n)->kind == KnownKind::key_mcpx10);
    CHECK(identify_boot_file(path_to_utf8(root / "a" / "odd.bin"), t, n) == nullptr);
    CHECK(boot_file_size_ok(16) && boot_file_size_ok(1u << 20) && !boot_file_size_ok(17));

    // What a start still needs.
    BootNeeds need = boot_needs("", "", "", t, n);
    CHECK(need.bios && !need.rom_or_key && !need.unsupported);
    need = boot_needs(bios, "", "", t, n);
    CHECK(!need.bios && need.rom_or_key);
    CHECK(!boot_needs(bios, "", key, t, n).any());
    CHECK(!boot_needs(bios, rom, "", t, n).any());
    CHECK(!boot_needs(path_to_utf8(root / "a" / "odd.bin"), "", "", t, n).any());   // unknown: maybe an open BIOS
    need = boot_needs(b11, "", "", t, n);
    CHECK(need.bios && need.unsupported);
    CHECK(boot_needs(bios, "", k11, t, n).unsupported);

    // The search: within depth 3, wanted roles only, supported kinds only.
    SearchPlan plan;
    plan.dirs.push_back(path_to_utf8(root));
    bool want[kBootRoles] = { true, true, true };
    SearchResult r = search_boot_files(plan, want, SearchLimits{}, t, n);
    CHECK(r.found[kBootBios].path == bios);
    CHECK(r.found[kBootMcpxRom].path == rom);
    CHECK(r.found[kBootKey].path == key);
    CHECK(!r.cut_short);
    SearchLimits shallow;
    shallow.max_depth = 2;
    r = search_boot_files(plan, want, shallow, t, n);
    CHECK(r.found[kBootBios].path.empty() && r.found[kBootKey].path == key);
    bool only_key[kBootRoles] = { false, false, true };
    r = search_boot_files(plan, only_key, SearchLimits{}, t, n);
    CHECK(r.found[kBootBios].path.empty() && r.found[kBootKey].path == key);
    SearchLimits few;
    few.max_files = 2;
    r = search_boot_files(plan, want, few, t, n);
    CHECK(r.cut_short && r.files_seen <= 2);
    r = search_boot_files(plan, want, SearchLimits{}, t, n, [] { return true; });
    CHECK(r.cut_short && r.found[kBootKey].path.empty());

    // The plan: existing folders only, and the files an emulator's config names.
    HostFolders host;
    host.home = path_to_utf8(root / "home");
    host.data = path_to_utf8(root / "home" / "data");
    host.user = { path_to_utf8(root / "home" / "Downloads"), path_to_utf8(root / "home" / "Documents") };
    fs::create_directories(root / "home" / "Downloads");
    fs::create_directories(root / "home" / "data" / "xemu" / "xemu");
    std::ofstream(root / "home" / "data" / "xemu" / "xemu" / "xemu.toml")
        << "[sys.files]\nbootrom_path = '" << rom << "'\nflashrom_path = \"" << bios << "\"\nhdd_path = 'x'\n";
    plan = search_plan(path_to_utf8(root / "nobios"), host, kOsLinux);
    CHECK(plan.dirs.size() == 2 && plan.dirs[0] == host.user[0]);   // Downloads, xemu's folder
    CHECK(plan.files.size() == 2 && plan.files[0] == rom && plan.files[1] == bios);
    r = search_boot_files(plan, want, SearchLimits{}, t, n);
    CHECK(r.found[kBootMcpxRom].path == rom && r.found[kBootBios].path == bios);

    // Adopting a file copies it under its role's name.
    std::string err;
    CHECK(adopt_boot_file(key, path_to_utf8(root / "bios"), kBootKey, err));
    CHECK(identify_boot_file(path_to_utf8(root / "bios" / "rc4_key.bin"), t, n) != nullptr);
}

// The library's columns (library_columns.hpp) and the play history.
static void test_library_columns() {
    printf("=== library columns ===\n");
    CHECK(format_lib_cols(parse_lib_cols(kDefaultLibCols)) == "title,region,patches,last");
    CHECK(format_lib_cols(parse_lib_cols("size, id,bogus,size")) == "title,size,id");   // Title kept, unknown and repeats dropped
    CHECK(format_lib_cols(parse_lib_cols("region,title")) == "region,title");           // its place kept
    CHECK(region_text(1) == "NTSC-U" && region_text(2) == "NTSC-J" && region_text(4) == "PAL");
    CHECK(region_text(5) == "NTSC-U/PAL" && region_text(7) == "All" && region_text(0x80000007u) == "All" && region_text(0) == "-");
    CHECK(community_id(0x4D530004u) == "MS-004" && community_id(0x45410013u) == "EA-019" && community_id(0) == "-");
    CHECK(community_id(0xFFFF100Du) == "FFFF100D");
    // Publisher codes: first, last and inner entries found (so the table is
    // sorted where the search looks); unknown and non-letter codes not.
    CHECK(publisher_name(0x4D530004u) == "Microsoft" && publisher_name(0x45410013u) == "Electronic Arts");
    CHECK(publisher_name(0x41430001u) == "Acclaim Entertainment" && publisher_name(0x5A440001u) == "Zushi Games");
    CHECK(publisher_name(0x544Bu << 16) == "Takuyo" && publisher_name(0x5444FFFFu) == "3DO");
    CHECK(publisher_name(0x58440001u).empty() && publisher_name(0xFFFF100Du).empty() && publisher_name(0).empty());
    CHECK(play_time_text(0).empty() && play_time_text(30) == "< 1 min" && play_time_text(45 * 60) == "45 min");
    CHECK(play_time_text(2 * 3600 + 5 * 60 + 9) == "2 h 05 min");
    CHECK(size_text(0) == "-" && size_text(512ull << 20) == "512 MB" && size_text(4617089843ull) == "4.3 GB");
    std::tm noon{};
    noon.tm_year = 126; noon.tm_mon = 11; noon.tm_mday = 21; noon.tm_hour = 12; noon.tm_isdst = -1;
    const int64_t now = int64_t(std::mktime(&noon)), day = 86400;
    CHECK(last_played_text(0, now).empty());
    CHECK(last_played_text(now - 3600, now) == "Today" && last_played_text(now - day, now) == "Yesterday");
    CHECK(last_played_text(now - 3 * day, now) == "3 days ago" && last_played_text(now - 20 * day, now) == "2 weeks ago");
    CHECK(last_played_text(now - 100 * day, now) == "3 months ago" && last_played_text(now - 800 * day, now) == "2 years ago");

    // Sorting: numbers or text (case ignored), unknown last both ways, ties in order.
    struct R { const char* name; int64_t n; };
    std::vector<R> rows = {{"b", 5}, {"-", 0}, {"A", 9}, {"c", 5}};
    auto key = [](const R& r) { return LibKey{r.name, r.n}; };
    sort_lib_rows(rows, LibCol::Size, false, key);
    CHECK(std::string(rows[0].name) == "b" && std::string(rows[1].name) == "c" && std::string(rows[2].name) == "A" && rows[3].n == 0);
    sort_lib_rows(rows, LibCol::Size, true, key);
    CHECK(std::string(rows[0].name) == "A" && std::string(rows[1].name) == "b" && std::string(rows[2].name) == "c" && rows[3].n == 0);
    sort_lib_rows(rows, LibCol::Region, false, key);
    CHECK(std::string(rows[0].name) == "A" && std::string(rows[2].name) == "c" && std::string(rows[3].name) == "-");
    sort_lib_rows(rows, LibCol::Region, true, key);
    CHECK(std::string(rows[0].name) == "c" && std::string(rows[2].name) == "A" && std::string(rows[3].name) == "-");

    // The play history and the column choice in the settings file.
    Settings s;
    settings_played(s, "/g/a.iso", 1000);
    settings_add_play_time(s, "/g/a.iso", 90);
    settings_played(s, "/g/b c.iso", 2000);
    settings_played(s, "/g/a.iso", 3000);
    settings_add_play_time(s, "/g/a.iso", 30);
    s.library_columns = "title,size,last";
    Settings t;
    CHECK(settings_from_text(settings_to_text(s), t));
    CHECK(t.played.size() == 2 && t.library_columns == "title,size,last");
    const PlayRecord* a = play_record(t, "/g/a.iso");
    const PlayRecord* b = play_record(t, "/g/b c.iso");
    CHECK(a && a->last == 3000 && a->seconds == 120 && b && b->last == 2000 && b->seconds == 0 && !play_record(t, "/g/x.iso"));
}

static report::CompatReport sample_report() {
    report::CompatReport r;
    r.title = "Halo: Combat Evolved";
    r.title_id = "4D530004";
    r.region = "NTSC-U";
    r.xdk = "5933";
    r.disc = report::disc_kind("/games/halo.7z!/Halo.iso");
    r.xermu_version = "v0.1.0-preview.1-5-gabc";
    r.kernel = "HLE";
    r.renderer = "Vulkan, push buffer parser auto";
    r.render_scale = 2;
    r.os = "Linux";
    r.os_version = "6.1.0";
    r.cpu = "11th Gen Intel(R) Core(TM) i7-1185G7 @ 3.00GHz";
    r.gpu = "Intel(R) Iris(R) Xe Graphics (TGL GT2)";
    r.driver = "Intel open-source Mesa driver Mesa 22.3.6";
    r.ram_mb = 15800;
    r.rating = report::kInGame;
    r.notes = "Training level; \"quotes\" and a\nnew line.";
    return r;
}

// Save-state slots (state_slots.hpp): the folder per title, the menu's
// lines, the thumbnail.
static void test_state_slots(const std::filesystem::path& base) {
    namespace fs = std::filesystem;
    const std::string pref = path_to_utf8(base / "pref");
    const std::string dir = state_slot_dir(pref, 0x4D530004u, "");
    CHECK(path_from_utf8(dir) == base / "pref" / "states" / "4D530004");
    CHECK(path_from_utf8(state_slot_dir(pref, 0, "0123456789abcdef0123")).filename() == "xbe-0123456789abcdef");
    CHECK(state_slot_dir("", 1, "").empty() && state_slot_dir(pref, 0, "").empty());
    CHECK(path_from_utf8(state_slot_dir(pref, 0, "", "bios", "fedcba9876543210fedc")).filename() == "bios-fedcba9876543210");
    CHECK(path_from_utf8(state_slot_dir(pref, 0, "0123456789abcdef0123", "bios", "fedcba9876543210fedc")).filename() ==
          "xbe-0123456789abcdef");
    CHECK(state_slot_dir(pref, 0, "", "bios", "short").empty());
    CHECK(path_from_utf8(state_slot_path(dir, 3)).filename() == "slot3.xsav");
    CHECK(state_slot_label(dir, 2) == "Slot 2: empty");
    fs::create_directories(path_from_utf8(dir));
    { std::ofstream(path_from_utf8(state_slot_path(dir, 2))) << "x"; }
    const std::string l = state_slot_label(dir, 2);
    CHECK(l.rfind("Slot 2: 20", 0) == 0 && l.size() == std::string("Slot 2: 2027-01-01 14:05").size());
    // 640x480 B G R x, left half blue, right half red: 160x120 RGB, the halves kept.
    std::vector<uint8_t> px(640 * 480 * 4);
    for (size_t i = 0; i < 640 * 480; ++i) px[i * 4 + ((i % 640) < 320 ? 0 : 2)] = 200;
    const std::vector<uint8_t> png = state_thumbnail_png(px.data(), 640, 480);
    CHECK(png.size() > 33 && png[1] == 'P' && png[16] == 0 && png[19] == 160 && png[23] == 120);
    CHECK(state_thumbnail_png(nullptr, 0, 0).empty() && !state_thumbnail_png(px.data(), 4, 1).empty());
}

// Rolling snapshots (snapshots.hpp): names, the newest kept, their use, the
// clock, the paths a tool may name, the writer; the settings; the control
// pipe (control_pipe.hpp) end to end on this host.
static void test_snapshots(const std::filesystem::path& base) {
    namespace fs = std::filesystem;
    printf("=== snapshots ===\n");
    uint64_t ms = 0;
    CHECK(snapshot_name(12345) == "guest_0000012345.xsav");
    CHECK(snapshot_guest_ms("guest_0000012345.xsav", ms) && ms == 12345);
    CHECK(!snapshot_guest_ms("guest_12345.xsav", ms) && !snapshot_guest_ms("guest_00000123x5.xsav", ms) &&
          !snapshot_guest_ms("slot1.xsav", ms));
    CHECK(path_from_utf8(snapshot_auto_dir(path_to_utf8(base / "st"))) == base / "st" / "auto" && snapshot_auto_dir("").empty());
    // Five written at guest 1..5 s, the one at 2 s last: kept by when they were
    // written, not by guest time (a load into the past keeps the new run's).
    const fs::path dir = base / "snaps";
    fs::create_directories(dir);
    const auto t0 = fs::file_time_type::clock::now() - std::chrono::hours(1);
    const int order[] = {1, 3, 4, 5, 2};
    for (int i = 0; i < 5; ++i) {
        const fs::path p = dir / snapshot_name(uint64_t(order[i]) * 1000);
        { std::ofstream(p, std::ios::binary) << std::string(size_t(100 * order[i]), 'x'); }
        fs::last_write_time(p, t0 + std::chrono::minutes(i));
    }
    { std::ofstream(dir / "notes.txt") << "kept"; }
    std::vector<SnapshotFile> v = list_snapshots(path_to_utf8(dir));
    CHECK(v.size() == 5 && v[0].guest_ms == 1000 && v[4].guest_ms == 5000 && v[1].bytes == 200 && snapshots_bytes(v) == 1500);
    CHECK(snapshot_label(v[0]).rfind("1.000 s (20", 0) == 0);
    CHECK(snapshot_use_text(8, v) == "5 of 8, 0.0 MB (about 0.0 MB at 8)" && snapshot_use_text(8, {}) == "none yet (8 kept)");
    const std::vector<std::string> gone = prune_snapshots(path_to_utf8(dir), 3);
    CHECK(gone.size() == 2 && gone[0] == snapshot_name(1000) && gone[1] == snapshot_name(3000));
    v = list_snapshots(path_to_utf8(dir));
    CHECK(v.size() == 3 && v[0].guest_ms == 2000 && v[1].guest_ms == 4000 && v[2].guest_ms == 5000);
    CHECK(fs::exists(dir / "notes.txt") && prune_snapshots(path_to_utf8(dir), 3).empty());
    // The clock: at each multiple; from a load's time, the next multiple.
    SnapshotClock c;
    c.start(0, 0);
    CHECK(!c.due(1'000'000));
    c.start(5000, 0);
    CHECK(!c.due(4999) && c.due(5000));
    c.taken(5003);
    CHECK(c.next_ms == 10000 && !c.due(9999));
    c.start(5000, 12345);
    CHECK(c.next_ms == 15000);
    // The paths a tool may name: .xsav inside the roots, nothing else.
    const std::string r0 = path_to_utf8(base / "states"), r1 = path_to_utf8(dir);
    fs::create_directories(base / "states" / "auto");
    std::string out, err;
    {
        fs::path expect;
        std::string why;
        CHECK(resolve_state_path({r0, r1}, "a.xsav", out, err) && real_path(base / "states" / "a.xsav", expect, why) &&
              path_from_utf8(out) == expect);
    }
    CHECK(resolve_state_path({r0, r1}, "auto/" + snapshot_name(5), out, err));
    CHECK(resolve_state_path({r0, r1}, path_to_utf8(dir / snapshot_name(2000)), out, err));   // absolute, in the second root
    CHECK(!resolve_state_path({r0, r1}, "../x.xsav", out, err) && err.find("..") != std::string::npos);
    CHECK(!resolve_state_path({r0, r1}, "auto/../../x.xsav", out, err));
    CHECK(!resolve_state_path({r0, r1}, "a.txt", out, err) && !resolve_state_path({r0, r1}, "", out, err));
    CHECK(!resolve_state_path({r0, r1}, path_to_utf8(base / "x.xsav"), out, err) && err.find("outside") != std::string::npos);
    CHECK(!resolve_state_path({}, "a.xsav", out, err));
#ifdef _WIN32
    CHECK(!resolve_state_path({r0}, "C:x.xsav", out, err) && !resolve_state_path({r0}, "\\x.xsav", out, err));
#endif
    // Below the root no link or junction is followed, out or back inside;
    // the file itself need not be there yet (a save).  A link the host
    // does not show as one (Wine: links to files) is not refused: that
    // check says so and is skipped.
    fs::create_directories(base / "outside" / "deep");
    auto refused_link = [&](const std::string& n) {
        return !resolve_state_path({r0}, n, out, err) && err.find("link or junction") != std::string::npos;
    };
    {   // symbolic links (where they can be made: Windows needs the privilege)
        std::error_code ec;
        fs::create_directory_symlink(base / "outside", base / "states" / "link", ec);
        if (!ec && !host_shows_link(base / "states" / "link")) {
            printf("  (the host does not show the directory link as one; those checks skipped)\n");
        } else if (!ec) {
            CHECK(refused_link("link/x.xsav") && refused_link("link/deep/x.xsav"));
            CHECK(refused_link(path_to_utf8(base / "states" / "link" / "x.xsav")));
            fs::create_directory_symlink(base / "states" / "auto", base / "states" / "in", ec);   // one that stays inside
            CHECK(!ec && refused_link("in/x.xsav"));
            { std::ofstream(base / "outside" / "y.xsav") << "y"; }
            fs::create_symlink(base / "outside" / "y.xsav", base / "states" / "f.xsav", ec);
            fs::create_symlink(base / "outside" / "none.xsav", base / "states" / "dangling.xsav", ec);
            for (const char* n : {"f.xsav", "dangling.xsav"}) {
                if (host_shows_link(base / "states" / n)) CHECK(refused_link(n));
                else printf("  (the host does not show the link %s as one; that check skipped)\n", n);
            }
        } else {
            printf("  (no symbolic link: %s; those checks skipped)\n", ec.message().c_str());
        }
    }
#ifdef _WIN32
    {   // junctions (no privilege needed)
        auto junction = [&](const fs::path& j, const fs::path& to) {
            const std::string cmd = "mklink /J \"" + path_to_utf8(j) + "\" \"" + path_to_utf8(to) + "\" >NUL 2>&1";
            return std::system(cmd.c_str()) == 0 && fs::exists(j);
        };
        const fs::path j = base / "states" / "junction", rj = base / "rootj";
        if (junction(j, base / "outside")) {
            CHECK(host_shows_link(j));
            CHECK(refused_link("junction/x.xsav") && refused_link("junction/deep/x.xsav"));
            std::error_code ec;
            fs::remove(j, ec);   // the junction, not what it leads to
        } else {
            printf("  (no junction: mklink /J failed; that check skipped)\n");
        }
        if (junction(rj, base / "states")) {   // the root itself may be one (a redirected folder)
            CHECK(resolve_state_path({path_to_utf8(rj)}, "a.xsav", out, err));
            CHECK(resolve_state_path({path_to_utf8(rj)}, path_to_utf8(rj / "b.xsav"), out, err));
            std::error_code ec;
            fs::remove(rj, ec);
        }
    }
#endif
    std::string why;
    CHECK(snapshot_room(r1, 1, 0, why) && !snapshot_room(r1, 1, ~0ull >> 1, why) && why.find("free") != std::string::npos);
    // The writer: in order, the folder pruned after each.
    {
        SnapshotWriter w;
        int written = 0, no_room = 0;
        std::vector<std::string> removed;
        for (int i = 6; i <= 8; ++i) {
            SnapshotWriter::Job j;
            j.path = path_to_utf8(dir / snapshot_name(uint64_t(i) * 1000));
            j.bytes.assign(10, uint8_t(i));
            j.keep = 3;
            j.done = [&](SnapshotWriter::Result r, const std::string&, const std::vector<std::string>& gone_now) {
                written += r == SnapshotWriter::Result::Written;
                removed.insert(removed.end(), gone_now.begin(), gone_now.end());
            };
            w.post(std::move(j));
        }
        SnapshotWriter::Job big;
        big.path = path_to_utf8(dir / snapshot_name(9000));
        big.bytes.assign(10, 9);
        big.min_free = ~0ull >> 1;
        big.done = [&](SnapshotWriter::Result r, const std::string&, const std::vector<std::string>&) { no_room += r == SnapshotWriter::Result::NoRoom; };
        w.post(std::move(big));
        w.flush();
        CHECK(written == 3 && no_room == 1 && removed.size() == 3);
        v = list_snapshots(path_to_utf8(dir));
        CHECK(v.size() == 3 && v[0].guest_ms == 6000 && v[2].guest_ms == 8000 && !fs::exists(dir / snapshot_name(9000)));
    }
    // The settings: off by default, 8 kept; read back; out of range refused.
    Settings s0, s1;
    CHECK(s0.snapshot_every == 0 && s0.snapshot_keep == 8);
    s0.snapshot_every = 30;
    s0.snapshot_keep = 5;
    CHECK(settings_from_text(settings_to_text(s0), s1) && s1.snapshot_every == 30 && s1.snapshot_keep == 5);
    Settings s2;
    CHECK(!settings_from_text("[system]\nsnapshot_keep = 0\nsnapshot_every = -1\n", s2) && s2.snapshot_keep == 8 &&
          s2.snapshot_every == 0);
    // The control pipe: its lines, its names, a round trip on this host.
    ControlCommand cc = parse_control_line("  load  \"auto/guest_0000001000.xsav\" \r");
    CHECK(cc.verb == "load" && cc.arg == "auto/guest_0000001000.xsav");
    cc = parse_control_line("list");
    CHECK(cc.verb == "list" && cc.arg.empty());
    CHECK(control_name_ok("xermu-1_a.b") && !control_name_ok("") && !control_name_ok("a/b") && !control_name_ok("..") &&
          !control_name_ok(std::string(65, 'a')) && !control_name_ok("a b"));
    {
        const std::string name = "xermu-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 1000000007);
        ControlServer srv, dup;
        std::string e1, e2;
        CHECK(!srv.start("bad/name", e1));
        CHECK(srv.start(name, e1));
        CHECK(!dup.start(name, e2) && e2.find("in use") != std::string::npos);   // one owner per name
        if (e2.find("in use") == std::string::npos) std::printf("  (the second start: %s)\n", e2.c_str());
        std::atomic<bool> done{false};
        std::thread ui_thread([&] {   // the UI thread's part: answers list, drops the rest
            while (!done) {
                for (const ControlRequestPtr& r : srv.take())
                    if (r->line == "list") r->answer("a line\nok 1 snapshot");
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
        std::string a;
        CHECK(control_request(name, "list", a, e1) && a == "a line\nok 1 snapshot\n");
        CHECK(control_request(name, "other", a, e1) && a.rfind("error", 0) == 0);
        CHECK(control_request(name, "list", a, e1) && a == "a line\nok 1 snapshot\n");   // another connection
        done = true;
        ui_thread.join();
        srv.stop();
        CHECK(!control_request(name, "list", a, e1));   // nothing listens after stop
    }
}

static void test_compat_report() {
    using namespace report;
    const CompatReport r = sample_report();
    CHECK(r.disc == "XISO in an archive");
    CHECK(disc_kind("C:/g/default.xbe") == "XBE folder" && disc_kind("x.CCI") == "CCI" && disc_kind("a.7z!/x") == "archive");
    // The text targets: every field, the target's own label.
    const std::string md = report_text(r, kTargets[2].levels[r.rating], true);
    CHECK(md.find("**Halo: Combat Evolved**: Ingame") == 0);
    CHECK(md.find("- Title ID: 4D530004\n") != std::string::npos && md.find("- RAM: 15 GB\n") != std::string::npos);
    CHECK(md.find("- Render scale: 2x\n") != std::string::npos && md.find("Screenshot") == std::string::npos);
    CHECK(report_text(r, kTargets[3].levels[r.rating], false).find("Halo: Combat Evolved: In-game\n") == 0);
    CompatReport shot = r;
    shot.screenshot = "/home/someone/shots/a.png";
    const std::string st = report_text(shot, "x", true);
    CHECK(st.find("Screenshot: attached separately") != std::string::npos && st.find("/home") == std::string::npos);
    for (int t = 0; t < report::kTargetCount; ++t)
        for (int i = 0; i < kRatings; ++i) CHECK(kTargets[t].levels[i] && *kTargets[t].levels[i]);
    // Model searches.
    CHECK(model_search(r.cpu) == "i7-1185G7");
    CHECK(model_search("NVIDIA GeForce RTX 3060") == "RTX 3060");
    CHECK(model_search("AMD Ryzen 7 5800X 8-Core Processor") == "5800X");
    CHECK(model_search(r.gpu) == "Iris Xe Graphics");
    // EmuReady: the scales by label, the body, the headers.
    std::vector<Item> scales;
    CHECK(parse_items(R"({"result":{"data":{"json":[{"id":49,"label":"Perfect","rank":1},{"id":53,"label":"Ingame","rank":5},)"
                      R"({"id":55,"label":"Loadable","rank":7}]}}})", "", scales));
    CHECK(scales.size() == 3 && scales[1].name == "Ingame" && scales[1].rank == 5);
    CHECK(emuready_performance_id(scales, kInGame) == 53 && emuready_performance_id(scales, kLoads) == 55 &&
          emuready_performance_id(scales, kPlayable) == 0);
    std::vector<Item> cpus;
    CHECK(parse_items(R"({"result":{"data":{"json":{"cpus":[{"id":"c1","brandId":"b","modelName":"Core i7-1185G7",)"
                      R"("createdAt":"2026-01-31T12:00:00.000Z","brand":{"id":"b","name":"Intel"}}]}}}})", "cpus", cpus));
    CHECK(cpus.size() == 1 && cpus[0].id == "c1" && cpus[0].name == "Core i7-1185G7" && cpus[0].group == "Intel");
    std::vector<Item> games;
    CHECK(parse_items(R"({"result":{"data":{"json":{"games":[{"id":"g1","title":"Halo","system":{"id":"s","name":"Microsoft Xbox","key":null},)"
                      R"("_count":{"listings":1}}],"pagination":{"total":1}}}}})", "games", games));
    CHECK(games.size() == 1 && games[0].name == "Halo" && games[0].group == "Microsoft Xbox");
    CHECK(!parse_items("<html>", "", games));
    EmuReadyIds ids{"g1", "e1", "c1", "", 53};
    const std::string body = emuready_create_body(r, ids);
    CHECK(body.find("{\"json\":{") == 0 && body.find("\"gameId\":\"g1\"") != std::string::npos);
    CHECK(body.find("\"performanceId\":53") != std::string::npos && body.find("\"memorySize\":15") != std::string::npos);
    CHECK(body.find("\"os\":\"LINUX\"") != std::string::npos && body.find("\"osVersion\":\"6.1.0\"") != std::string::npos);
    CHECK(body.find("gpuId") == std::string::npos);   // none picked: left out
    CHECK(body.find(R"(\"quotes\" and a\nnew line.\n\nReported from Xermu.)") != std::string::npos);
    CHECK(body.find("Xermu: v0.1.0-preview.1-5-gabc") != std::string::npos && body.find("Kernel: HLE") != std::string::npos);
    CHECK(emuready_os("Windows") == std::string("WINDOWS") && emuready_os("Haiku") == std::string("OTHER"));
    const std::vector<std::string> shown = emuready_headers("v1", "secret-token", "key", true, true);
    const std::vector<std::string> real = emuready_headers("v1", "secret-token", "key", true, false);
    CHECK(shown[0] == "User-Agent: Xermu/v1");
    for (const std::string& h : shown) CHECK(h.find("secret") == std::string::npos);
    CHECK(std::find(real.begin(), real.end(), "Authorization: Bearer secret-token") != real.end());
    const std::vector<std::string> get = emuready_headers("v1", "secret-token", "", false, false);
    for (const std::string& h : get) CHECK(h.find("secret") == std::string::npos);   // lookups: never the token
    const std::string url = lookup_url("https://x/api", "games.get", "{\"search\":\"Halo 2\"}");
    CHECK(url == "https://x/api/games.get?input=%7B%22json%22%3A%7B%22search%22%3A%22Halo%202%22%7D%7D");
    std::string id;
    CHECK(parse_created(R"({"result":{"data":{"json":{"id":"r1","status":"PENDING","game":{"id":"g1"}}}}})", id) && id == "r1");
    CHECK(!parse_created(R"({"error":{"json":{"message":"UNAUTHORIZED","code":-32001}}})", id) && id == "UNAUTHORIZED");
    Settings st0, st1;
    st0.emuready_token = "tok";
    st0.emuready_api_key = "key";
    CHECK(settings_from_text(settings_to_text(st0), st1) && st1.emuready_token == "tok" && st1.emuready_api_key == "key");
    // Only HTTPS, or HTTP to 127.0.0.1.
    CHECK(fetch::http_request({"http://example.com/", "", {}}, std::filesystem::temp_directory_path()).error == "not an HTTPS URL");
}

// One report to a local mock server (tools/compat_report_mock_test.py
// checks what it received); prints the answer's report ID.
static int report_mock(const std::string& base) {
    const report::CompatReport r = sample_report();
    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "xermu_report_mock";
    std::vector<report::Item> scales;
    fetch::HttpResponse h = fetch::http_request(
        {report::lookup_url(base, "general.performanceScales", ""), "", report::emuready_headers("mock", "", "", false, false)}, dir);
    if (h.status != 200 || !report::parse_items(h.body, "", scales)) { printf("lookup failed: %d %s\n", h.status, h.error.c_str()); return 1; }
    report::EmuReadyIds ids{"g1", "e1", "c1", "p1", report::emuready_performance_id(scales, r.rating)};
    h = fetch::http_request({base + "/pcListings.create", report::emuready_create_body(r, ids),
                             report::emuready_headers("mock", "mock-token", "mock-key", true, false)}, dir);
    std::string id;
    const bool ok = h.status == 200 && report::parse_created(h.body, id);
    printf("%s %s\n", ok ? "created" : "failed", id.c_str());
    std::error_code ec;
    const bool clean = std::filesystem::is_empty(dir, ec);   // the request files (the token) are gone
    std::filesystem::remove_all(dir, ec);
    if (!clean) printf("request files left behind\n");
    return ok && clean ? 0 : 1;
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "--report-mock") return report_mock(argv[2]);
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("xermu_test_frontend_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    vfs::set_cache_dir(path_to_utf8(dir / "vfs_cache"));   // archive reads decode here, not in the user's cache

    test_sources();
    test_mapper();
    test_fallback_mapping();
    test_routes();
    test_settings(dir);
    test_library_columns();
    test_library(dir);
    test_network(dir);
    test_log_config();
    test_host_env();
    test_menu_hold();
    test_file_browser(dir);
    test_title_watch(dir);
    test_stop_reason();
    test_title_alerts();
    test_gpu_fault();
    test_disc_set(dir);
    test_patch_db(dir);
    test_title_db(dir);
    test_title_icons();
    test_boot_files(dir);
    test_media_control();
    test_power_watch();
    test_ui_script();
    test_input_script(dir);
    test_present_rect();
    test_hotkeys();
    test_netplay();
    test_background();
    test_setting_classes();
    test_profiles(dir);
    test_settings_layout();
    test_compat_report();
    test_state_slots(dir);
    test_snapshots(dir);
    fs::remove_all(dir, ec);
    if (g_failures) { printf("test_frontend: %d failure(s)\n", g_failures); return 1; }
    printf("test_frontend: all passed\n");
    return 0;
}
