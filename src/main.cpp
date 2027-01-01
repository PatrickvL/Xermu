// ---------------------------------------------------------------------------
// main.cpp — Xermu: Xbox emulator with SDL3 / ImGui / Vulkan UI.
//
// Starts on the title library (src/frontend/ui.cpp): type to search, Enter
// or a click launches (HLE).  A title path on the command line launches
// directly, with the boot modes below.  Host keyboard, mouse and gamepads
// drive the emulated controllers through the binding table in the settings
// file (src/frontend/input_map.hpp); click the game to capture the mouse.
//
//   xermu [<title.xbe>]                          library, or boot the XBE
//   xermu <game.iso>                             boot an XISO's default.xbe (HLE)
//   xermu --nboxkrnl <nboxkrnl.exe> <game.xbe>   nboxkrnl mode
//   xermu --kernel <xboxkrnl.exe> <game.xbe>     LLE-kernel mode
//   xermu --bios [<bios.bin>] [--mcpx <mcpx.bin>] [--rc4-key <key.bin>] LLE BIOS boot
//   xermu --headless ... <xbe>                   off-screen capture (capture.cpp)
//   --hdd <disk>      (BIOS and guest-kernel boots) a raw or qcow2 hard-disk image
//                     as the hard disk, written in place.  Without it a BIOS boot
//                     uses the persistent retail_disk.qcow2 in the hard disk
//                     directory (made on first boot; an older retail_disk.img stays
//                     in use while there is no qcow2); --hdd :memory: gives a disk
//                     in RAM, dropped at exit
//   --hdd-format qcow2|raw  the persistent disk's format (raw: retail_disk.img)
//   --hdd-dir <dir>   the hard disk directory (HLE C:, E: ... folders, persistent disks)
//   --dashboard <path>  (repeatable) a folder or archive with dashboards; a hard
//                     disk without one gets the chosen (else the highest) version
//   xermu --input-test <script> <xbe>            scripted input test (input_test.cpp)
//   xermu --vulkan-info                          Vulkan library and devices, then quit
//   xermu --import-hdd <disk.qcow2> [<disk.img>] import a qcow2 into a sparse raw image, then quit
// Frontend options:
//   --config FILE            settings file (default: the platform config dir)
//   --screenshot-ui PNG      write the window to PNG after N frames and quit
//   --screenshot-frames N    (default 10)
//   --settings-tab NAME      open the settings panel at that section (its name
//                            or the start of it: display, input, dashboard, ...)
//   --ui-script FILE         test: run a script of UI actions and checks
//                            (frontend/ui_script.hpp); the exit code: 0
//                            passed, 1 a check failed, 2 a bad script
//   --hold-keys K1,K2,...    test: hold these keys (scancode names) for the
//                            title, focus or not (with --screenshot-ui)
//   --fullscreen, --windowed start so (default: fullscreen on a Steam Deck
//                            or in Steam's Gaming Mode, frontend/host_env.hpp)
//   --snapshot-every S       rolling save states every S guest seconds (the
//   --snapshot-keep N        setting's, for this session; frontend/snapshots.hpp),
//   --snapshot-dir DIR       the newest N kept in DIR (default: the title's
//                            states folder, auto/)
//   --control-pipe NAME      debugging: take save / load / list of states from
//                            a local tool on a named pipe (Windows) or a socket
//                            (frontend/control_pipe.hpp); off without it
// A gamepad drives the UI too: Guide, or Back + Start held for a second,
// opens the controller menu (pausing the title); the library and the
// settings take the D-pad.
// ---------------------------------------------------------------------------

#include "frontend/app.hpp"
#include "cpu/log.hpp"
#include "vfs/vfs.hpp"
#include "xermu_version.h"
#include "frontend/icon_atlas.hpp"
#include "frontend/vk_context.hpp"
#include "gamecontrollerdb.h"

#include "imgui.h"
#include "imgui_impl_sdl3.h"
#include "imgui_impl_vulkan.h"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <future>
#include <cctype>
#include <cmath>
#include <ctime>
#include <fstream>
#include <functional>
#include <sstream>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <mutex>
#include <string>
#include <vector>

// The overlay's activity counters: totals that only grow while one machine
// runs (a new one starts them over; activity_rates takes that as no work).
struct ActivityTotals {
    uint64_t paced_ns = 0, gpu_ns = 0, apu_ns = 0;   // the emulation thread asleep, GPU and APU busy
    uint64_t dvd = 0, hdd_read = 0, hdd_write = 0;   // bytes
};

// Over `secs` of wall time from `a` to `b`: the overlay's shares and MB/s.
static void activity_rates(frontend::UiState& ui, const ActivityTotals& a, const ActivityTotals& b, double secs, bool paused) {
    auto d = [secs](uint64_t x, uint64_t y) { return y > x ? double(y - x) / secs : 0.0; };
    auto share = [](double v) { return float(std::clamp(v, 0.0, 1.0)); };
    ui.cpu_load = paused ? 0.0f : share(1.0 - d(a.paced_ns, b.paced_ns) * 1e-9);
    ui.gpu_load = share(d(a.gpu_ns, b.gpu_ns) * 1e-9);
    ui.apu_load = share(d(a.apu_ns, b.apu_ns) * 1e-9);
    ui.dvd_mbs = float(d(a.dvd, b.dvd) * 1e-6);
    ui.hdd_read_mbs = float(d(a.hdd_read, b.hdd_read) * 1e-6);
    ui.hdd_write_mbs = float(d(a.hdd_write, b.hdd_write) * 1e-6);
}

// ---------------------------------------------------------------------------
// find_data_root — locate the project data/ directory (BIOS, kernels,
// dashboard for the other boot modes).  Walks up from the executable's
// directory until a "data" subfolder with boot files is found, then tries
// `extra` (the AppImage's folder, the per-user data folder).  Else an empty
// "data" folder next to the executable (a portable copy, as the .zip ships
// it), else the per-user one, created (an installed copy cannot write next
// to its executable).
// ---------------------------------------------------------------------------
static std::string find_data_root(const char* argv0, const std::vector<std::string>& extra) {
    std::string exe_dir;
    if (argv0) {
        exe_dir = argv0;
        size_t sep = exe_dir.find_last_of("/\\");
        if (sep != std::string::npos) exe_dir = exe_dir.substr(0, sep);
        else exe_dir = ".";
    } else {
        exe_dir = ".";
    }

    // A "data" folder with at least one expected file (nboxkrnl.exe or a
    // dashboard), to avoid stale/empty data directories in build folders.
    auto is_valid_data_dir = [](const std::string& path) {
        std::string probe = path + "/nboxkrnl.exe";
        FILE* f = fopen(probe.c_str(), "rb");
        if (f) { fclose(f); return true; }
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(path, ec)) {
            if (!entry.is_directory(ec)) continue;
            if (entry.path().filename().string().starts_with(".")) continue;
            if (std::filesystem::exists(entry.path() / "xboxdash.xbe", ec))
                return true;
        }
        return false;
    };

    std::string dir = exe_dir;
    for (int i = 0; i < 5; ++i) {
        std::string candidate = dir + "/data";
        std::error_code ec;
        if (std::filesystem::is_directory(candidate, ec) && is_valid_data_dir(candidate))
            return candidate;
        size_t sep = dir.find_last_of("/\\");
        if (sep == std::string::npos) break;
        dir = dir.substr(0, sep);
    }
    for (const std::string& candidate : extra) {
        std::error_code ec;
        if (!candidate.empty() && std::filesystem::is_directory(candidate, ec) && is_valid_data_dir(candidate))
            return candidate;
    }
    std::error_code ec;
    if (std::filesystem::is_directory(exe_dir + "/data", ec)) return exe_dir + "/data";
    // The per-user folder: %APPDATA%\Xermu\Xermu\data, $XDG_DATA_HOME/Xermu/Xermu/data
    // (per app in a Flatpak), ~/Library/Application Support/Xermu/Xermu/data
    // (Xermu.app is signed and possibly run from a translocated copy).
    if (char* pref = SDL_GetPrefPath("Xermu", "Xermu")) {
        std::string data = std::string(pref) + "data";
        SDL_free(pref);
        std::filesystem::create_directories(data, ec);
        return data;
    }
    return "data";
}

// ---------------------------------------------------------------------------
// Main loop
// ---------------------------------------------------------------------------

int capture_main(int argc, char** argv, const char* version);   // src/tools/capture.cpp
int input_test_main(int argc, char** argv);   // src/frontend/input_test.cpp

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--version") || !strcmp(argv[i], "-V")) {
            xlog::console("xermu %s\n", XERMU_VERSION);
            return 0;
        }
        if (!strcmp(argv[i], "--vulkan-info"))
            return vulkan_info();
        if (!strcmp(argv[i], "--import-hdd") && i + 1 < argc) {   // <src.qcow2> [<dst.img>]
            const std::string src = argv[i + 1];
            const std::string dst = i + 2 < argc ? argv[i + 2] : vfs::disk_import_path(src);
            std::string err;
            if (!vfs::qcow2_import(src, dst, err)) {
                xlog::console("import failed: %s\n", err.c_str());
                return 1;
            }
            xlog::console("imported to %s\n", dst.c_str());
            return 0;
        }
    }
    // Headless (no window): only on request — --headless, or any of the
    // capture options.  Same renderer and GPU pusher as the window.
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        if (!strcmp(a, "--input-test"))
            return input_test_main(argc, argv);
        if (!strcmp(a, "--headless") || !strcmp(a, "--capture-at") || !strcmp(a, "--capture-every") ||
            !strcmp(a, "--out") || !strcmp(a, "--ramfb"))
            return capture_main(argc, argv, XERMU_VERSION);
    }

    // Command line:
    //   xermu [<game.xbe>]                           library, or auto-detect a boot
    //                                                 mode for the XBE: nboxkrnl → BIOS → HLE
    //   xermu <game.iso>                             HLE: the XISO's default.xbe, D: on the image
    //   xermu --nboxkrnl <nboxkrnl.exe> <game.xbe>   explicit nboxkrnl mode
    //   xermu --kernel <xboxkrnl.exe> <game.xbe>     LLE-kernel mode: the kernel
    //                                                 boots from its entry point
    //   xermu --xkernel <xboxkrnl.exe> [<game.xbe>]  the same, the title optional
    //                                                 (the open kernel, oxkrnl/)
    //   xermu --bios [<bios.bin>] [--mcpx <mcpx.bin>] [--rc4-key <key.bin>] LLE BIOS boot
    //   --dvd <image.iso>                            disc image in the DVD drive
    //                                                 (BIOS and kernel boots)
    //   --log-level off|error|warning|info|debug     overrides [log] level
    //   --log-file <path>                            overrides [log] file
    //   --debug, --log-console                       log to the console as well
    std::string cli_kernel, cli_nboxkrnl, cli_bios, cli_mcpx, cli_rc4_key, cli_hdd, cli_hdd_format, cli_hdd_dir, cli_xbe, cli_xiso, cli_config, cli_tab, cli_dvd;
    std::string cli_ui_script;
    std::string cli_snapshot_dir, cli_control_pipe;
    int cli_snapshot_every = -1, cli_snapshot_keep = -1;
    std::vector<std::string> cli_dashboards;  // --dashboard, repeated: dashboard sources
    bool explicit_mode = false, cli_bios_auto = false, cli_xkernel = false;
    int cli_fullscreen = 0;   // +1 --fullscreen, -1 --windowed
    UiScreenshot shot;
    std::vector<std::string> app_held_keys;
    frontend::LogCli log_cli;
    for (int i = 1; i < argc; ++i) {
        std::string flag = argv[i];
        auto value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (flag == "--nboxkrnl" && i + 1 < argc) { cli_nboxkrnl = value(); explicit_mode = true; }
        else if (flag == "--kernel" && i + 1 < argc) { cli_kernel = value(); explicit_mode = true; }
        else if (flag == "--xkernel" && i + 1 < argc) { cli_kernel = value(); cli_xkernel = explicit_mode = true; }
        else if (flag == "--bios") {
            if (i + 1 < argc && argv[i + 1][0] != '-') cli_bios = value();
            else cli_bios_auto = true;
            explicit_mode = true;
        }
        else if (flag == "--mcpx" && i + 1 < argc) cli_mcpx = value();
        else if (flag == "--rc4-key" && i + 1 < argc) cli_rc4_key = value();
        else if (flag == "--dvd" && i + 1 < argc) cli_dvd = value();
        else if (flag == "--hdd" && i + 1 < argc) cli_hdd = value();
        else if (flag == "--hdd-format" && i + 1 < argc) cli_hdd_format = value();
        else if (flag == "--hdd-dir" && i + 1 < argc) cli_hdd_dir = value();
        else if (flag == "--dashboard" && i + 1 < argc) cli_dashboards.push_back(value());
        else if (flag == "--config" && i + 1 < argc) cli_config = value();
        else if (flag == "--log-level" && i + 1 < argc) log_cli.level = value();
        else if (flag == "--log-file" && i + 1 < argc) log_cli.file = value();
        else if (flag == "--debug" || flag == "--log-console") log_cli.console = true;
        else if (flag == "--screenshot-ui" && i + 1 < argc) shot.path = value();
        else if (flag == "--screenshot-frames" && i + 1 < argc) shot.frames = std::max(1, atoi(value().c_str()));
        else if (flag == "--settings-tab" && i + 1 < argc) cli_tab = value();
        else if (flag == "--ui-script" && i + 1 < argc) cli_ui_script = value();
        else if (flag == "--snapshot-every" && i + 1 < argc) cli_snapshot_every = std::max(0, atoi(value().c_str()));
        else if (flag == "--snapshot-keep" && i + 1 < argc) cli_snapshot_keep = std::clamp(atoi(value().c_str()), 1, 64);
        else if (flag == "--snapshot-dir" && i + 1 < argc) cli_snapshot_dir = value();
        else if (flag == "--control-pipe" && i + 1 < argc) cli_control_pipe = value();
        else if (flag == "--fullscreen") cli_fullscreen = +1;
        else if (flag == "--windowed") cli_fullscreen = -1;
        else if (flag == "--hold-keys" && i + 1 < argc) {
            const std::string list = value();
            size_t p = 0;
            while (p <= list.size()) {
                size_t q = std::min(list.find(',', p), list.size());
                if (q > p) app_held_keys.push_back(list.substr(p, q - p));
                p = q + 1;
            }
        }
        else if (!flag.empty() && flag[0] != '-') {
            std::string ext = frontend::path_from_utf8(flag).extension().string();
            for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
            if (vfs::is_disc_path(flag)) cli_xiso = flag;   // booted directly (HLE); also an archive, a path inside one
            else if (ext == ".xbe") cli_xbe = flag;
        }
    }

    // Logging (frontend/log_config.hpp): the build's default and the command
    // line until the settings are read.
    frontend::apply_log_config(frontend::resolve_log_config("default", "", log_cli, ""));

    // Init SDL
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        xlog::print(xlog::Level::error, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    // SIGTERM, SIGINT, SIGHUP, console close: quit through the cleanup below
    // (after SDL_Init: these replace SDL's handlers). The guard, declared
    // before the App, tells a waiting console handler once the App is gone.
    xermu::install_stop_handlers();
    struct StopFinished { ~StopFinished() { xermu::stop_finished(); } } stop_finished_guard;

    // Settings: the platform's config dir unless --config.
    App app;
    app.panel.app = &app;
    if (char* pref = SDL_GetPrefPath("Xermu", "Xermu")) {
        app.pref_dir = pref;
        SDL_free(pref);
    }
    // Gamepad mappings beyond SDL's own: the community database (built in),
    // then the user's gamecontrollerdb.txt (the same format) beside the
    // settings. A joystick without a mapping never arrives as a gamepad
    // (App::joystick_added guesses one for those).
    SDL_AddGamepadMappingsFromIO(SDL_IOFromConstMem(gamecontrollerdb_txt, sizeof gamecontrollerdb_txt), true);
    if (!app.pref_dir.empty()) SDL_AddGamepadMappingsFromFile((app.pref_dir + "gamecontrollerdb.txt").c_str());
    app.settings_path = cli_config;
    if (app.settings_path.empty() && !app.pref_dir.empty()) app.settings_path = app.pref_dir + "xermu.ini";
    const bool first_run = !frontend::settings_load(app.settings_path, app.settings);
    {
        const char* home = SDL_getenv("HOME");
        if (!home) home = SDL_getenv("USERPROFILE");
        if (home) app.home = home;
    }
    if (first_run) app.settings.library_dirs = frontend::suggested_library_dirs(app.home);
    // The console's MAC address: this install's own, made once (also for
    // settings from before there was one) and saved with the settings.
    const bool mac_made = frontend::ensure_console_mac(app.settings);

    // The data/ folder (other boot modes): up from the executable, next to
    // an AppImage, or in the per-user data folder.
    std::vector<std::string> data_dirs;
    if (const char* appimage = SDL_getenv("APPIMAGE"))
        data_dirs.push_back(frontend::path_to_utf8(frontend::path_from_utf8(appimage).parent_path() / "data"));
    if (!app.pref_dir.empty()) data_dirs.push_back(app.pref_dir + "data");
    const std::string data_root = find_data_root(argv[0], data_dirs);

    // A Steam Deck or Steam's Gaming Mode: controller first, fullscreen, larger UI.
    const frontend::HostEnv host_env = frontend::detect_host_env([](const char* n) { return SDL_getenv(n); });
    app.ui.gaming_mode = host_env.gaming_mode;
    app.ui.gamepad_mode = host_env.steam_deck || host_env.gaming_mode;
    if (app.ui.gamepad_mode) { app.ui.focus_search = false; app.ui.focus_library = true; }
    auto apply_log_settings = [&] {
        const frontend::LogConfig lc = frontend::resolve_log_config(app.settings.log_level, app.settings.log_file,
                                                                    log_cli, app.pref_dir);
        const bool ok = frontend::apply_log_config(lc);
        if (!ok) xlog::print(xlog::Level::warning, "[log] cannot open the log file %s\n", lc.file.c_str());
        app.ui.log_file_path = ok && (lc.sinks & xlog::SINK_FILE) ? lc.file : std::string();
        app.ui.log_file_default = app.pref_dir.empty() ? std::string() : app.pref_dir + frontend::kLogFileName;
    };
    apply_log_settings();
    vfs::set_log([](const std::string& line) { xlog::print(xlog::Level::warning, "%s\n", line.c_str()); });
    app.device_threads_env = SDL_getenv("XERMU_DEVICE_THREADS") != nullptr;
    if (const char* e = SDL_getenv("XERMU_INPUT_RECORD"); e && *e) {
        app.record_env = true;
        app.record_env_value = e;
    }
    app.ui.record_input_env = app.record_env;
    app.network_env = SDL_getenv("XERMU_NET") != nullptr;
    app.port_devices_env = SDL_getenv("XERMU_PORT_DEVICES") != nullptr;
    app.ui.port_devices_env = app.port_devices_env;
    if (app.port_devices_env) app.ui.port_devices_env_value = SDL_getenv("XERMU_PORT_DEVICES");
    app.hdd_format_cli = cli_hdd_format;
    app.ui.hdd_dir_default = xbe::HleFs::default_hdd_dir();
    app.hdd_dir_cli = cli_hdd_dir;
    app.snapshot_every_cli = cli_snapshot_every;
    app.snapshot_keep_cli = cli_snapshot_keep;
    if (!cli_snapshot_dir.empty()) {   // (absolute: the control pipe's paths resolve against it)
        std::error_code ec;
        app.snapshot_dir_cli = frontend::path_to_utf8(std::filesystem::absolute(frontend::path_from_utf8(cli_snapshot_dir), ec));
    }
    // The control pipe: nothing listens without the flag.
    if (!cli_control_pipe.empty()) {
        app.control = std::make_unique<frontend::ControlServer>();
        std::string err;
        if (app.control->start(cli_control_pipe, err)) {
            xlog::print(xlog::Level::info, "[ui] control pipe: listening on %s\n", app.control->endpoint().c_str());
        } else {
            xlog::print(xlog::Level::error, "[ui] control pipe: %s\n", err.c_str());
            app.control.reset();
        }
    }
    app.title_updates_env = SDL_getenv("XERMU_TITLE_UPDATES") != nullptr;
    if (app.network_env) app.ui.network_env_value = SDL_getenv("XERMU_NET");
    if (app.title_updates_env) app.ui.title_updates_env_value = SDL_getenv("XERMU_TITLE_UPDATES");
    app.held_keys = app_held_keys;
    app.ui.settings = &app.settings;
    // Per-game settings: the user's beside xermu.ini, the shipped ones in data/.
    if (!data_root.empty()) app.profile_shipped_dir = data_root;
    app.profile_init();
    app.ui.library = &app.library;
    app.titles = frontend::titles::load();
    app.ui.titles = &app.titles;
    app.ui.log = &app.log_lines;
    app.ui.device_threads_env = app.device_threads_env;
    app.ui.pusher_env = SDL_getenv("XERMU_PUSHER") != nullptr;
    app.ui.network_env = app.network_env;
    app.ui.title_updates_env = app.title_updates_env;
    if (!cli_tab.empty()) {
        app.ui.show_settings = true;
        app.ui.settings_section_pick = frontend::settings_section_from_name(cli_tab);
    }

    // SDL loads the Vulkan library for the window's surface: the same one as
    // the renderer (the bundled MoltenVK on macOS).
    if (xvk::load_library() && xvk::bundled_library())
        SDL_SetHint(SDL_HINT_VULKAN_LIBRARY, xvk::bundled_library());
    // SDL's dummy or offscreen video driver: no display to present to.
    const char* video_driver = SDL_GetCurrentVideoDriver();
    const bool headless = video_driver && (!strcmp(video_driver, "dummy") || !strcmp(video_driver, "offscreen"));
    SDL_WindowFlags window_flags = (headless ? 0 : SDL_WINDOW_VULKAN) | SDL_WINDOW_RESIZABLE;
    if (frontend::start_fullscreen(cli_fullscreen, host_env)) window_flags |= SDL_WINDOW_FULLSCREEN;
    // The window's size from the screen's (two thirds of it), 1280x720
    // without a display (headless: the UI tests' fixed size).
    int window_w = 1280, window_h = 720;
    if (!headless) {
        SDL_Rect bounds{};
        if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &bounds))
            frontend::initial_window_size(bounds.w, bounds.h, window_w, window_h);
    }
    SDL_Window* window = SDL_CreateWindow("Xermu " XERMU_VERSION, window_w, window_h, window_flags);
    if (!window) {
        xlog::print(xlog::Level::error, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    app.window = window;
#ifndef __APPLE__
    // The title bar and switcher icon (X11; Windows before the exe's icon
    // resource is used).  macOS shows the bundle's icon in the Dock.
    if (SDL_Surface* icon = SDL_CreateSurfaceFrom(frontend::APP_ICON_SIZE, frontend::APP_ICON_SIZE,
                                                  SDL_PIXELFORMAT_RGBA32,
                                                  const_cast<uint8_t*>(frontend::APP_ICON_RGBA),
                                                  frontend::APP_ICON_SIZE * 4)) {
        SDL_SetWindowIcon(window, icon);
        SDL_DestroySurface(icon);
    }
#endif

    // Init Vulkan
    VulkanContext vk;
    vk.headless = headless;
    if (!init_vulkan(vk, window) || !create_render_pass(vk) || !create_frame_resources(vk)) {
        xlog::print(xlog::Level::error, "Vulkan init failed\n");
        cleanup_vulkan(vk);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    if (!create_swapchain(vk, window)) {
        xlog::print(xlog::Level::error, "Swapchain creation failed\n");
        cleanup_vulkan(vk);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    app.device = vk.device;
    vk.queue_lock = &app.nv2a_renderer.queue_m;   // (one queue: the renderer's submissions and ours)

    // Init ImGui
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;   // the gamepad's: per frame, below
    io.IniFilename = nullptr;   // layout is fixed; settings live in xermu.ini
    // UI scale: the font rasterised at the size (sharp, unlike a scaled
    // atlas) and the style's sizes with it, from the unscaled style each
    // time.  At start, and again (before a frame) whenever the setting or
    // the display's scale changes: the font texture is then rebuilt.
    auto display_scale = [&] {
#if defined(__APPLE__)
        return 1.0f;   // the window is in points: macOS scales it
#else
        return SDL_GetWindowDisplayScale(window);
#endif
    };
    // The scale's inputs: the settings, the display's scale and size and
    // the window's (window units, as the display scale's).  Per frame:
    // F11, a resize or a move to another display changes them.
    auto ui_scale_want = [&] {
        frontend::UiScaleInput in;
        in.setting_percent = app.settings.ui_scale;
        in.text_size = app.settings.text_size;
        in.display_scale = display_scale();
        SDL_Rect bounds{};
        if (SDL_GetDisplayBounds(SDL_GetDisplayForWindow(window), &bounds))
            in.screen_w = bounds.w, in.screen_h = bounds.h;
        SDL_GetWindowSize(window, &in.window_w, &in.window_h);
        return frontend::ui_scale_for(in, host_env);
    };
    auto set_ui_scale = [&](float scale) {
        app.ui.ui_scale = scale;
        ImGuiStyle& style = ImGui::GetStyle();
        style = ImGuiStyle();
        ImGui::StyleColorsDark();
        style.FrameRounding = 3.0f;
        // The keyboard / controller focus ring: amber, apart from the blue
        // of selected and hovered items.
        style.Colors[ImGuiCol_NavCursor] = ImVec4(1.0f, 0.75f, 0.2f, 1.0f);
        style.ScaleAllSizes(scale);
        io.Fonts->Clear();
        ImFontConfig font;
        font.SizePixels = std::floor(13.0f * scale);
        io.Fonts->AddFontDefault(&font);
    };
    set_ui_scale(ui_scale_want());

    ImGui_ImplSDL3_InitForVulkan(window);
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_AutoAll);   // any controller drives the UI

    ImGui_ImplVulkan_InitInfo init_info = {};
    init_info.Instance = vk.instance;
    init_info.PhysicalDevice = vk.physical;
    init_info.Device = vk.device;
    init_info.QueueFamily = vk.queue_family;
    init_info.Queue = vk.queue;
    init_info.DescriptorPool = vk.descriptor_pool;
    init_info.RenderPass = vk.render_pass;
    init_info.MinImageCount = 2;
    init_info.ImageCount = std::max(vk.image_count, VulkanContext::FRAMES);
    init_info.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ImGui_ImplVulkan_Init(&init_info);
    {   // The host and Xermu as a compatibility report shows them (compat_report.hpp).
        frontend::report::CompatReport& r = app.ui.report_base;
        r.xermu_version = XERMU_VERSION;
        r.os = SDL_GetPlatform();
        r.os_version = frontend::report::host_os_version();
        r.cpu = frontend::report::host_cpu_name();
        r.ram_mb = SDL_GetSystemRAM();
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(vk.physical, &props);
        r.gpu = props.deviceName;
        VkPhysicalDeviceDriverProperties drv = {};
        drv.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        if (props.apiVersion >= VK_API_VERSION_1_2) {
            VkPhysicalDeviceProperties2 p2 = {};
            p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            p2.pNext = &drv;
            vkGetPhysicalDeviceProperties2(vk.physical, &p2);
        }
        r.driver = std::string(drv.driverName) + (drv.driverInfo[0] ? std::string(" ") + drv.driverInfo : std::string());
        app.ui.report_dir = app.pref_dir.empty() ? std::string() : app.pref_dir + "report";
    }
    IconAtlas icon_atlas;   // the library's title images
    if (icon_atlas.init(vk)) {
        app.ui.icons = &app.title_icons;
        app.ui.icon_texture = icon_atlas.texture_id();
    }

    // NV2A renderer (render scale applies from here on).  First: its
    // pipelines build on background threads from here, while the library
    // is scanned and the user picks a title (see start_emu()).
    app.nv2a_renderer.render_scale = uint32_t(std::clamp(app.settings.render_scale, 1, frontend::kMaxRenderScale));
    systems::xbox::Nv2aVkRenderer::pusher_mode_from_name(app.settings.pusher.c_str(), app.nv2a_renderer.pusher_mode);
    app.nv2a_renderer.cpu_puller = systems::xbox::Nv2aState::gpu_model_lag();
    app.nv2a_renderer.gpu_cost = systems::xbox::Nv2aState::gpu_model_cost();
    if (!vk.caps.supported) {
        xlog::print(xlog::Level::error, "[nv2a_vk] the Vulkan device cannot run the NV2A renderer (see above)\n");
    } else if (!app.nv2a_renderer.init(vk.device, vk.physical, vk.queue, vk.queue_family,
                                       vk.render_pass, vk.caps)) {
        xlog::print(xlog::Level::warning, "[nv2a_vk] Renderer init failed (non-fatal)\n");
    }

    // Boot files in data/ (other boot modes), the library, audio.
    systems::xbox::scan_boot_files(app.detected, data_root);
    app.build_extra_boots();
    // In the background (the window and UI are up meanwhile); not at all
    // when the command line starts a title (then once the library shows).
    if (!cli_xbe.empty() || !cli_xiso.empty() || explicit_mode) app.library_stale = true;
    else app.rescan_library(/*wait=*/!cli_ui_script.empty());
    if (std::string m = audio_settings_changed(app.settings, app.ui); !m.empty()) app.ui.notify(m);
    if (first_run || mac_made) app.save_settings();
    app.apply_convert_settings();
    if (!app.settings.dashboards.empty()) app.scan_dashboards();

    app.apply_display();

    // Command-line boot.
    {
        Launch l;
        l.cfg = app.detected;
        if (!cli_xbe.empty()) l.cfg.xbe_path = cli_xbe;
        l.cfg.dvd_path = cli_dvd;
        l.cfg.hdd_path = cli_hdd;
        l.cfg.dashboards = cli_dashboards;
        if (explicit_mode) {
            if (!cli_bios.empty() || cli_bios_auto) {
                l.kind = Launch::Kind::Lle;
                if (!cli_bios.empty()) l.cfg.bios_path = cli_bios;
                if (!cli_mcpx.empty()) l.cfg.mcpx_path = cli_mcpx;
                if (!cli_rc4_key.empty()) l.cfg.rc4_key_path = cli_rc4_key;
            } else if (!cli_nboxkrnl.empty() && !l.cfg.xbe_path.empty()) {
                l.kind = Launch::Kind::Nboxkrnl;
                l.cfg.nboxkrnl_path = cli_nboxkrnl;
            } else if (!cli_kernel.empty() && (cli_xkernel || !l.cfg.xbe_path.empty())) {
                l.kind = Launch::Kind::LleKernel;
                l.cfg.kernel_path = cli_kernel;
                if (cli_xkernel && cli_xbe.empty()) l.cfg.xbe_path.clear();   // the kernel alone
            }
        } else if (!cli_xbe.empty()) {
            l.kind = Launch::Kind::Auto;   // nboxkrnl → BIOS → HLE, as found in data/
        } else if (!cli_xiso.empty()) {
            l.kind = Launch::Kind::Hle;    // the image's default.xbe, D: on the image
            l.cfg.xbe_path.clear();
            l.cfg.xiso_path = cli_xiso;
        }
        // A disc slow to read (a file association opens an archive or a
        // CHD) starts from its converted image.
        if (l.kind == Launch::Kind::Hle && !cli_xiso.empty() && app.converting_on() &&
            systems::xbox::media::converts_to_cci(cli_xiso)) {
            l.cfg.xiso_path.clear();
            app.start_convert(cli_xiso, l);
        } else if (l.kind != Launch::Kind::None) {
            app.boot(l);
        }
    }

    // The scripted UI test (--ui-script): its exit code is the result.
    int exit_code = 0;
    ScriptHost script_host(app);
    if (!cli_ui_script.empty()) {
        std::ifstream f(frontend::path_from_utf8(cli_ui_script));
        std::stringstream text;
        text << f.rdbuf();
        std::string err;
        app.script = std::make_unique<frontend::UiScript>();
        if (!f || !app.script->parse(text.str(), err)) {
            xlog::print(xlog::Level::error, "[ui-script] %s: %s\n", cli_ui_script.c_str(), f ? err.c_str() : "can't be read");
            return 2;
        }
    }

    // Main loop
    bool quit = false;
    bool swapchain_stale = false;
    std::string last_window_title;
    uint64_t last_ticks = SDL_GetTicksNS();
    int frame_number = 0;
    int frame_slot[VulkanContext::FRAMES] = {-1, -1};   // the display slot each frame's scanout holds
    constexpr uint64_t FRAME_WAIT_NS = 16'000'000;       // a window frame's wait for the GPU, at most
    uint64_t gpu_wait_since = 0;                         // the window's frames waiting for the GPU since (ns)
    constexpr uint64_t ACQUIRE_STALL_NS = 1'000'000'000, ACQUIRE_STALL_MAX_NS = 8'000'000'000;
    uint64_t acquire_stall_since = 0;                    // no swapchain image, the window's frames done, since (ns)
    uint64_t acquire_stall_limit = ACQUIRE_STALL_NS;     // how long that may last before the swapchain is made again
    uint64_t stats_start = 0, stats_dev = 0;   // overlay
    int stats_frames = 0;
    ActivityTotals stats_act;
    auto activity_totals = [&app] {
        ActivityTotals t;
        t.paced_ns = app.emu_thread.paced_ns();
        for (const S0Counter& c : app.nv2a_renderer.s0_submit_gpu_ns) t.gpu_ns += c.get();
        t.apu_ns = app.sys.hw ? app.sys.hw->apu.busy_ns.get() : 0;
        t.dvd = systems::xbox::io_activity::dvd_read.get();
        t.hdd_read = systems::xbox::io_activity::hdd_read.get();
        t.hdd_write = systems::xbox::io_activity::hdd_write.get();
        return t;
    };
    UiScreenshot user_shot;                    // the screenshot hotkey
    UiScreenshot script_shot;                  // the scripted test's "shot PATH" (the window with the UI)
    // While recording input, a request that ends the title (another title,
    // stop, restart) waits a frame: that frame, without the UI, is saved
    // next to the recording as the title's last picture (quitting saves the
    // frame it quits in), with a "# end:" line in the recording.  Other
    // ends (a power-off, a reset, a quit with no frame drawn) write the line
    // without a picture (App::stop_title, the cleanup).
    UiScreenshot end_shot;
    UiScreenshot state_shot;                   // a save state's thumbnail (the picture shown)
    std::optional<frontend::UiState::Actions> end_act;   // the request, carried out once the picture is taken
    bool end_taken = false;
    uint64_t end_us = 0;                                  // its guest time
    auto end_line = [&](const std::string& what) { app.end_recording(end_us, what); };
    auto defer_end = [&](const frontend::UiState::Actions& a) {
        if (end_act || !app.recorder.on() || app.state == AppState::Menu) return false;
        if (a.launch.empty() && a.extra_boot < 0 && !a.stop_title && !a.force_stop && !a.restart &&
            a.picked_kind != DIALOG_XBE && a.picked_kind != DIALOG_XISO)
            return false;
        end_act = a;
        return true;
    };
    while (!quit) {
        bool want_fullscreen = false;
        const bool focused = (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) != 0;
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            bool used = false;   // not for ImGui
            switch (event.type) {
            case SDL_EVENT_QUIT:
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                quit = true;
                break;
            case SDL_EVENT_WINDOW_FOCUS_LOST:
                app.capture_mouse(false);
                app.kbm.clear();
                app.window_focused = false;
                app.window_state_changed();
                break;
            case SDL_EVENT_WINDOW_FOCUS_GAINED:
                app.window_focused = true;
                app.window_state_changed();
                break;
            case SDL_EVENT_WINDOW_MINIMIZED:
                app.window_minimized = true;
                app.window_state_changed();
                break;
            case SDL_EVENT_WINDOW_RESTORED:
            case SDL_EVENT_WINDOW_MAXIMIZED:
                app.window_minimized = false;
                app.window_state_changed();
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
                swapchain_stale = true;
                break;
            case SDL_EVENT_JOYSTICK_ADDED:
                app.joystick_added(event.jdevice.which);
                break;
            case SDL_EVENT_GAMEPAD_ADDED:
                app.gamepad_added(event.gdevice.which);
                break;
            // Audio devices came, went or changed format: what the chosen
            // device can service again (the sink is reopened if that changed).
            case SDL_EVENT_AUDIO_DEVICE_ADDED:
            case SDL_EVENT_AUDIO_DEVICE_REMOVED:
            case SDL_EVENT_AUDIO_DEVICE_FORMAT_CHANGED:
                if (!event.adevice.recording)
                    if (std::string m = audio_settings_changed(app.settings, app.ui, true); !m.empty())
                        app.ui.notify(m);
                break;
            case SDL_EVENT_GAMEPAD_REMOVED:
                app.gamepad_removed(event.gdevice.which);
                break;
            case SDL_EVENT_DROP_FILE:
                if (event.drop.data) {
                    frontend::UiState::Actions a;   // (picked as an XBE is a drop)
                    a.picked_kind = DIALOG_XBE;
                    a.picked_path = event.drop.data;
                    if (!defer_end(a)) app.dropped(event.drop.data);
                }
                break;
            // The last input decides how the UI presents itself (frontend/ui.hpp).
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
                if (!app.ui.gamepad_mode) { app.ui.gamepad_mode = true; app.ui.focus_library = true; }
                break;
            case SDL_EVENT_GAMEPAD_AXIS_MOTION:
                if (!app.ui.gamepad_mode && std::abs(int(event.gaxis.value)) > 16000) {
                    app.ui.gamepad_mode = true;
                    app.ui.focus_library = true;
                }
                break;
            case SDL_EVENT_KEY_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_WHEEL:
                app.ui.gamepad_mode = false;
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (!app.mouse_captured && std::abs(event.motion.xrel) + std::abs(event.motion.yrel) > 4)
                    app.ui.gamepad_mode = false;
                break;
            default:
                break;
            }
            if (app.ui.rebind.active && app.rebind_event(event)) continue;
            // The controller menu: Guide at once (Back + Start held: update_input).
            if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && event.gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE) {
                app.toggle_quick_menu();
                continue;
            }
            switch (event.type) {
            case SDL_EVENT_KEY_DOWN: {
                const std::string key = SDL_GetScancodeName(event.key.scancode);
                const uint8_t mods = key_mods(event.key.mod);
                // The library over the title: F1 or Esc go back to it (before
                // the search box, which has the keyboard there).
                if (app.library_over_title && !event.key.repeat &&
                    (app.settings.hotkeys.is(frontend::HotkeyAction::Library, key, mods) || (key == "Escape" && !mods)) &&
                    !app.ui.show_settings && !app.ui.show_quick_menu && !app.ui.browser.open && !app.ui.unpack.active && !app.ui.convert.active &&
                    !app.ui.confirm_restart && !app.ui.show_shortcuts) {
                    app.back_to_title();
                    used = true;
                    break;
                }
                // While a text field has the keyboard (the library's search
                // box) only chords that type nothing act: F-keys, Ctrl / Alt
                // / Super combinations.
                const bool typing = io.WantTextInput && !app.mouse_captured &&
                                    !frontend::chord_works_while_typing(frontend::KeyChord{mods, key});
                if (!event.key.repeat && !typing && app.hotkey(key, mods, want_fullscreen)) {
                    used = true;
                    break;
                }
                if (app.kbm_allowed) app.kbm.key(key, true);
                used = app.mouse_captured;
                break;
            }
            case SDL_EVENT_KEY_UP:
                app.kbm.key(SDL_GetScancodeName(event.key.scancode), false);
                used = app.mouse_captured;
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
                if (app.mouse_captured) { app.kbm.button(event.button.button, true); used = true; }
                else if (app.state == AppState::Running && !io.WantCaptureMouse && !app.ui.show_settings &&
                         !app.ui.show_quick_menu && !app.ui.browser.open && !app.ui.confirm_restart &&
                         !app.ui.show_shortcuts) {
                    app.capture_mouse(true);   // this click only captures
                    used = true;
                }
                break;
            case SDL_EVENT_MOUSE_BUTTON_UP:
                app.kbm.button(event.button.button, false);
                used = app.mouse_captured;
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (app.mouse_captured) { app.kbm.mouse_dx += event.motion.xrel; app.kbm.mouse_dy += event.motion.yrel; used = true; }
                break;
            case SDL_EVENT_MOUSE_WHEEL:
                if (app.mouse_captured) { app.kbm.wheel += event.wheel.y; used = true; }
                break;
            default:
                break;
            }
            if (!used) ImGui_ImplSDL3_ProcessEvent(&event);
        }

        // File dialog results.
        {
            int kind = 0;
            std::string path;
            {
                std::lock_guard<std::mutex> lock(g_dialog.m);
                std::swap(kind, g_dialog.kind);
                path.swap(g_dialog.path);
            }
            frontend::UiState::Actions a;
            a.picked_kind = kind;
            a.picked_path = path;
            if (kind && !defer_end(a)) app.picked(kind, path);
        }

        // A title waiting for the renderer's pipelines: start it once they are.
        if (app.state == AppState::Starting && app.nv2a_renderer.pipelines_ready()) app.start_emu();

        // A title rebooting into another image (XLaunchNewImage): boot it,
        // or the disc image when it is a blocked title update.
        if (app.state == AppState::Running && app.emu_thread.halted() &&
            app.boot_mode == systems::xbox::BootMode::Hle && app.sys.hle_heap.relaunch.pending)
            app.relaunch();

        // A title update the file system kept out: say so once a title.
        if (app.state == AppState::Running && app.boot_mode == systems::xbox::BootMode::Hle) {
            const uint32_t blocks = app.sys.hle_heap.fs.title_update_blocks();
            if (blocks > app.title_update_blocks_seen) {
                if (app.title_update_blocks_seen == 0) {
                    app.log("[ui] Title update blocked (Settings > Patches > Title updates)");
                    app.ui.notify("Title update blocked (Settings > Patches)");
                }
                app.title_update_blocks_seen = blocks;
            }
        }

        if (app.state == AppState::Running && !app.emu_thread.halted()) app.watch_title();
        app.tick_front_panel();   // before the halt check: a power-off halts too

        // Check if emulation thread reported a halt
        if (app.state == AppState::Running && app.emu_thread.halted()) {
            app.state = AppState::Halted;
            app.capture_mouse(false);
            char msg[128];
            snprintf(msg, sizeof(msg), "[emu] Halted: EIP=0x%08X EAX=0x%08X",
                     app.emu_thread.halt_eip(), app.emu_thread.halt_eax());
            app.log(msg);
            app.show_stop(app.stop_facts());
        }

        // Update window title when runtime XBE metadata arrives (I/O read interception).
        if (app.state == AppState::Running
            && app.nbox->io.xbe_title_ready.load(std::memory_order_acquire)
            && last_window_title != app.nbox->io.xbe_title) {
            last_window_title = app.nbox->io.xbe_title;
            app.title = last_window_title;
            std::string caption = "Xermu \xe2\x80\x94 " + last_window_title;
            SDL_SetWindowTitle(window, caption.c_str());
        }

        // Input: keys reach the guest while a title runs, the window has
        // focus and no ImGui widget wants them; the mouse only when captured.
        const uint64_t ticks = SDL_GetTicksNS();
        const float dt = std::clamp(float(double(ticks - last_ticks) * 1e-9), 1e-4f, 0.1f);
        // The UI thread held up (a blocking call on it): say so, it shows as
        // a frozen window.  Not for the first frames (the window comes up).
        if (frame_number > 2 && ticks - last_ticks > 250'000'000ull) {
            char msg[96];
            snprintf(msg, sizeof msg, "[ui] the window did not update for %.0f ms",
                     double(ticks - last_ticks) * 1e-6);
            app.log(msg);
            xlog::print(xlog::Level::warning, "%s\n", msg);
        }
        last_ticks = ticks;
        // (The scripted test's gamepads: by its focus lines, SDL's dummy
        // video driver gives the window no input focus.)
        app.update_input(dt, focused || (app.script && app.window_focused));

        // A gamepad drives ImGui's nav while the UI is in front: the
        // library, the controller menu, the settings, the browser, an error.
        // Not while a binding is captured or a press the UI acted on is held.
        // Over a running title the UI pauses it and has the pad
        // (update_input), however it was opened (pad, F2, the menu bar).
        {
            const bool over = app.ui.show_quick_menu || app.ui.show_settings || app.ui.browser.open || app.library_over_title ||
                              app.ui.confirm_restart || app.ui.show_shortcuts;
            if (over && !app.ui_over_title) app.pause_for_ui();
            app.ui_over_title = over;
            if (app.ui.rebind.active) app.pads_wait_release = true;
            const frontend::UiState& u = app.ui;
            const bool ui_front = app.state == AppState::Menu || app.library_over_title || u.show_quick_menu || u.show_settings ||
                                  u.browser.open || !u.error_title.empty() || u.confirm_restart || u.show_shortcuts;
            if (ui_front && !u.rebind.active && !app.pads_wait_release)
                io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
            else
                io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
        }

        // The UI scale's inputs changed (settings, display, window size): the new
        // font texture (the backend's upload waits for the queue: under the
        // queue lock, as the renderer's submissions).
        if (const float want = ui_scale_want();
            want != app.ui.ui_scale) {
            set_ui_scale(want);
            QueueLock g(vk);
            ImGui_ImplVulkan_CreateFontsTexture();
        }

        // UI
        ImGui_ImplVulkan_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        // Overlay numbers, over half-second windows: frames presented, the
        // device clock against the wall clock (1 = real-time speed), and the
        // activity (ActivityTotals).
        {
            const uint64_t dev = app.state == AppState::Running && app.sys.hw
                ? std::atomic_ref<uint64_t>(app.sys.hw->device_time).load(std::memory_order_relaxed) : 0;
            if (stats_start == 0 || dev < stats_dev) {
                stats_start = ticks; stats_dev = dev; stats_frames = 0; stats_act = activity_totals();
            }
            ++stats_frames;
            const double secs = double(ticks - stats_start) * 1e-9;
            if (secs >= 0.5) {
                app.ui.host_fps = float(stats_frames / secs);
                app.ui.emu_speed = dev && !app.paused ? float(double(dev - stats_dev) / systems::xbox::DEVICE_TICKS_PER_SECOND / secs) : 0.0f;
                const ActivityTotals now = activity_totals();
                activity_rates(app.ui, stats_act, now, secs, app.paused || !dev);
                stats_start = ticks; stats_dev = dev; stats_frames = 0; stats_act = now;
            }
        }

        frontend::UiState& ui = app.ui;
        ui.begin_frame();
        ui.running = app.state != AppState::Menu;
        ui.library_over_title = app.library_over_title;
        app.update_netplay();
        ui.networked_play = app.networked_play();
        ui.started_with = app.state != AppState::Menu ? &app.started_with : nullptr;
        ui.restart_with = app.state != AppState::Menu && app.session_stashed ? &app.restart_settings : nullptr;
        app.poll_library_scan();
        app.poll_unpack();
        app.poll_convert();
        app.update_replay();
        app.input_tools_to_ui();
        app.states_to_ui();
        // The conversion cache's use, for the settings (a folder listing).
        static uint64_t convert_usage_ms = 0;
        if (ui.show_settings && SDL_GetTicks() - convert_usage_ms > 2000) {
            convert_usage_ms = SDL_GetTicks();
            ui.convert_cache_used = vfs::cci_cache_usage();
        }
        ui.halted = app.state == AppState::Halted;
        ui.paused = app.paused;
        ui.menu_paused = app.menu_paused;
        ui.shader_progress = app.state == AppState::Starting ? app.nv2a_renderer.pipeline_progress() : -1.0f;
        ui.shader_seconds = float(app.nv2a_renderer.pipeline_build_seconds());
        ui.tray_open = app.state == AppState::Running && app.panel.tray_open();
        ui.tray_busy = app.media.busy();
        {
            frontend::DiscSet next = app.discs;
            next.current = next.empty() ? -1 : (next.current + 1) % int(next.discs.size());
            ui.next_disc = next.label();
        }
        ui.power_pending = app.power.pending();
        ui.fast_disc_effect = app.state == AppState::Menu || !app.sys.hw ? -1
                              : app.sys.hw->ide_timing == systems::xbox::IdeTiming::Instant ? 1 : 0;
        ui.video_standard_now.clear();
        if (app.state != AppState::Menu && app.sys.hw) {
            const int vi = frontend::video_standard_index(systems::xbox::video_standard_name(app.sys.hw->video_standard));
            if (vi > 0) ui.video_standard_now = frontend::kVideoStandards[vi].label;
        }
        ui.network_on = (app.network_env ? systems::xbox::network_mode_from_env() != systems::xbox::NetworkMode::Off
                                         : app.settings.network_nat) ||
                        systems::xbox::online_session_active();
        ui.no_av_pack = app.state != AppState::Menu && app.sys.hw &&
                        app.sys.hw->smbus.smc.av_pack == chip::pic16lc_smc::AVPACK_NONE;
        ui.mouse_captured = app.mouse_captured;
        ui.title = app.title;
        ui.running_path = app.play_path;
        ui.running_kernel = app.state == AppState::Menu ? "" : app.kernel_label();
        ui.board_running = app.state != AppState::Menu && app.sys.hw ? int(app.sys.hw->board.board) : -1;
        ui.status = app.status;
        // The network's status: the Network section's line and the overlay's
        // (only while one can show).  The mode is the machine's, as it started.
        if (ui.show_settings || app.settings.show_overlay) {
            ui.net_status = {};
            if (ui.running && app.sys.hw) {
                systems::xbox::XboxHardware& hw = *app.sys.hw;
                frontend::NetStatusView& n = ui.net_status;
                using Mode = frontend::NetStatusView::Mode;
                const systems::xbox::XboxOptions& o = app.last.cfg.options;
                n.mode = o.network == systems::xbox::NetworkMode::Nat ? Mode::Nat
                       : o.network == systems::xbox::NetworkMode::Tap ? Mode::Tap : Mode::Off;
                n.tap_name = o.tap_name;
                n.up = hw.net != nullptr;
                n.down_reason = hw.net_error;
                n.link_up =
                    (std::atomic_ref<uint16_t>(hw.nvnet.phy[systems::xbox::nvnet::MII_BMSR]).load(std::memory_order_relaxed) &
                     systems::xbox::nvnet::BMSR_LINK) != 0;
                if (hw.net) {
                    const systems::xbox::NetBackend::Status st = hw.net->status();
                    n.dhcp_leased = st.dhcp_leased;
                    n.dns_answered = st.dns_answered;
                    n.dns_failed = st.dns_failed;
                    n.udp_in = st.udp_in;
                    n.udp_out = st.udp_out;
                    n.tcp_connects = st.tcp_connects;
                    n.frames_in = st.frames_in;
                    n.frames_out = st.frames_out;
                    n.last_error = st.last_error;
                }
                // The console's MAC address: an imported EEPROM's, the HLE's, else the SMBus EEPROM's.
                using Eeprom = systems::xbox::XboxEeprom;
                const uint8_t* mac = app.sys.eeprom.imported ? app.sys.eeprom.raw + Eeprom::MAC
                                   : app.boot_mode == systems::xbox::BootMode::Hle ? app.sys.hle_heap.mac
                                   : hw.smbus.eeprom.data + Eeprom::MAC;
                n.mac = Eeprom::format_mac(mac);
            }
        }
        ui.gamepads.clear();
        for (SDL_Gamepad* g : app.gamepads) {
            const char* n = SDL_GetGamepadName(g);
            ui.gamepads.push_back(n ? n : "Gamepad");
        }
        if (app.script && app.script->status() == frontend::UiScript::Status::Running) {
            const frontend::UiScriptLine* at = app.script->current();
            const int line = at ? at->number : 0;
            switch (app.script->tick(script_host, SDL_GetTicks())) {
            case frontend::UiScript::Status::Running:
                if (const frontend::UiScriptLine* now = app.script->current(); now && now->number != line)
                    xlog::print(xlog::Level::info, "[ui-script] line %d: %s %s\n", now->number, now->verb.c_str(), now->arg.c_str());
                break;
            case frontend::UiScript::Status::Passed:
                xlog::print(xlog::Level::info, "[ui-script] PASS (%s)\n", app.script->message().c_str());
                quit = true;
                break;
            case frontend::UiScript::Status::Failed:
                xlog::print(xlog::Level::error, "[ui-script] FAIL %s\n", app.script->message().c_str());
                // What the frontend saw last (its log lines), for the failure.
                xlog::print(xlog::Level::error, "[ui-script] state %s; the frontend's last log lines:\n",
                            app.state == AppState::Menu ? "menu" : app.state == AppState::Running ? "running"
                            : app.state == AppState::Starting ? "starting" : "halted");
                for (size_t i = app.log_lines.size() > 12 ? app.log_lines.size() - 12 : 0; i < app.log_lines.size(); ++i)
                    xlog::print(xlog::Level::error, "[ui-script]   %s\n", app.log_lines[i].c_str());
                exit_code = 1;
                quit = true;
                break;
            }
        }
        if (app.state == AppState::Menu || app.library_over_title) frontend::draw_library(ui);
        else frontend::draw_running_bar(ui);
        frontend::draw_settings(ui);
        frontend::draw_patches(ui);
        frontend::draw_report(ui);
        frontend::draw_log_window(ui);
        frontend::draw_overlay(ui);
        frontend::draw_quick_menu(ui);
        frontend::draw_file_browser(ui);
        frontend::draw_toasts(ui);
        frontend::draw_alerts(ui);
        frontend::draw_error(ui);
        frontend::draw_shortcuts(ui);
        frontend::draw_restart_confirm(ui);
        frontend::draw_boot_files(ui);
        frontend::draw_unpack(ui);
        frontend::draw_convert(ui);
        ImGui::Render();

        app.kbm_allowed = app.state == AppState::Running && !app.library_over_title && focused && !ui.rebind.active &&
                          (app.mouse_captured || !io.WantCaptureKeyboard);

        // Requests from the UI (one that ends a recorded title after its last picture).
        if (end_act && end_taken) { ui.act = std::move(*end_act); end_act.reset(); end_taken = false; }
        else if (defer_end(ui.act)) ui.act = {};
        // The window's edits to their layer (per-game settings), its requests.
        app.sync_profile();
        app.profile_actions();
        const auto& act = ui.act;
        if (act.settings_changed) {
            app.mark_settings();
            app.apply_convert_settings();
        }
        if (act.clear_convert_cache) app.clear_convert_cache();
        if (act.cancel_convert) app.cancel_convert();
        audio_machine_notices(ui);
        if (act.audio_changed)
            if (std::string m = audio_settings_changed(app.settings, ui); !m.empty()) ui.notify(m);
        if (act.log_changed) apply_log_settings();
        if (act.open_log_folder && !ui.log_file_path.empty()) {
            // file:// URL of the folder (forward slashes, a leading / before a drive letter).
            std::string dir = frontend::path_to_utf8(frontend::path_from_utf8(ui.log_file_path).parent_path());
            for (char& c : dir) if (c == '\\') c = '/';
            if (dir.empty() || dir[0] != '/') dir = "/" + dir;
            std::string url = "file://";
            for (char c : dir) url += c == ' ' ? std::string("%20") : c == '%' ? std::string("%25") : c == '#' ? std::string("%23") : std::string(1, c);
            if (!SDL_OpenURL(url.c_str()))
                xlog::print(xlog::Level::warning, "[log] cannot open %s: %s\n", dir.c_str(), SDL_GetError());
        }
        if (act.remove_stale) app.remove_stale();
        if (act.titles_changed) app.titles = frontend::titles::load(app.titles.dir);
        if (act.library_changed || act.rescan || act.titles_changed) { app.save_settings(); app.rescan_library(); }
        if (act.open_xbe) app.request_pick(DIALOG_XBE);
        if (act.browse_eeprom) app.request_pick(DIALOG_EEPROM);
        if (act.browse_eeprom_key) app.request_pick(DIALOG_EEPROM_KEY);
        if (act.browse_dvd) app.request_pick(DIALOG_DVD);
        if (act.browse_hdd) app.request_pick(DIALOG_HDD);
        if (act.browse_hdd_dir) app.request_pick(DIALOG_HDD_DIR);
        if (act.convert_hdd && !app.ui.running)
            app.hdd_convert.start(app.settings.hdd_image, frontend::qcow2_path_for(app.settings.hdd_image),
                                  app.ui.hdd_convert_delete);
        poll_hdd_convert(app);
        if (act.setup_bios_files) app.bios_setup();
        if (act.import_patch_archive) app.request_pick(DIALOG_PATCH_ARCHIVE);
        if (act.import_patch_folder) app.request_pick(DIALOG_PATCH_FOLDER);
        if (act.browse_folder) app.request_pick(DIALOG_FOLDER);
        if (act.browse_dashboard_folder) app.request_pick(DIALOG_DASHBOARD_FOLDER);
        if (act.browse_dashboard_archive) app.request_pick(DIALOG_DASHBOARD_ARCHIVE);
        if (act.dashboards_changed) app.scan_dashboards();
        app.poll_dashboards();
        if (act.picked_kind) { app.picked(act.picked_kind, act.picked_path); app.pads_wait_release = true; }
        app.bios_poll();
        if (act.quit || app.quit_requested || xermu::stop_requested()) quit = true;
        if (act.fullscreen) want_fullscreen = true;
        if (act.pause) app.toggle_pause();
        if (act.menu_pause) {
            // From the controller menu (which holds the title while open):
            // Pause keeps it paused once the menu closes, Resume lets it go.
            if (app.paused && app.menu_paused) app.menu_paused = false;
            else if (app.paused) { app.background_paused = app.pad_paused = false; app.menu_paused = true; }
            else app.toggle_pause();
        }
        if (act.screenshot) app.screenshot_requested = true;
        if (act.library && app.state != AppState::Menu) app.show_library();
        if (act.back_to_title) app.back_to_title();
        if (act.stop_title && app.state != AppState::Menu) { app.stop_title(); app.log("[ui] Stopped the title"); }
        if (act.restart && app.state != AppState::Menu && app.last.kind != Launch::Kind::None) app.boot(app.last);
        if (act.extra_boot >= 0) app.extra_boot(act.extra_boot);
        if (act.eject) app.eject();
        if (act.next_disc) app.next_disc();
        if (act.insert_disc) app.request_pick(DIALOG_INSERT);
        if (act.record_to) app.request_pick(DIALOG_RECORD);
        if (act.replay_pick) app.request_pick(DIALOG_REPLAY);
        if (act.record_disarm) app.record_armed.clear();
        if (act.replay_disarm) app.replay_armed.clear();
        if (act.frame_advance) app.set_frame_advance(!app.frame_advance_on);
        if (act.next_frame) app.next_frame();
        if (act.state_slot) app.state_slot = act.state_slot;
        if (act.state_save) app.save_state(act.state_save);
        if (act.state_load) app.load_state(act.state_load);
        if (act.snapshot_load) app.load_snapshot(act.snapshot_load - 1);
        if (act.power) app.press_power();
        if (act.force_stop && app.state != AppState::Menu) { app.stop_title(); app.log("[ui] Stopped (no power-off answer)"); }
        if (act.keep_waiting) app.power.keep_waiting(SDL_GetTicks());
        if (act.display_changed) app.apply_display();
        if (act.cancel_unpack) app.cancel_unpack();
        if (!act.launch.empty()) app.launch_xbe(act.launch);
        if (want_fullscreen) {
            const bool fs = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
            SDL_SetWindowFullscreen(window, !fs);
        }
        // The controller menu paused the title: resume once the menu and
        // what it opened (settings, browser) are closed.
        if (app.menu_paused && !ui.show_quick_menu && !ui.show_settings && !ui.browser.open && !app.library_over_title &&
            !ui.confirm_restart && !ui.show_shortcuts) {
            app.menu_paused = false;
            app.set_paused(false);
            app.pads_wait_release = true;
        }
        if (app.settings_dirty && SDL_GetTicks() - app.settings_dirty_ms > 500) app.save_settings();

        // Vulkan rendering
        if (swapchain_stale) {
            // An acquire still pending belongs to the old swapchain: let its
            // fence signal (bounded) and forget the image.
            for (uint32_t f = 0; f < VulkanContext::FRAMES; ++f) {
                if (vk.acquired_image[f] < 0) continue;
                if (vkWaitForFences(vk.device, 1, &vk.image_acquired[f], VK_TRUE, FRAME_WAIT_NS) != VK_SUCCESS) break;
                vkResetFences(vk.device, 1, &vk.image_acquired[f]);
                vk.acquired_image[f] = -1;
            }
            bool pending = false;
            for (uint32_t f = 0; f < VulkanContext::FRAMES; ++f) pending |= vk.acquired_image[f] >= 0;
            if (pending) continue;
            if (!create_swapchain(vk, window)) { SDL_Delay(16); continue; }   // minimized
            swapchain_stale = false;
        }
        // A lost device (gpu/gpu_fault.hpp): nothing can be drawn any more.
        // Say so once in a desktop message box (ImGui needs the GPU), then
        // only keep the window responsive until it is closed.
        if (systems::xbox::gpu_fault::take_notice()) {
            app.set_paused(true);
            const std::string text = systems::xbox::gpu_fault::notice_text();
            app.log("[ui] Vulkan device lost (see the log)");
            ui.error("The GPU driver reset the device", text);
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Xermu: GPU device lost", text.c_str(), window);
        }
        if (systems::xbox::gpu_fault::device_lost()) { SDL_Delay(16); continue; }
        uint32_t fi = vk.current_frame;
        // The frame's last use done, and a swapchain image: each waited
        // for one window frame at most.  The queue is the renderer's too:
        // our frame's work runs after the guest's GPU work queued before it,
        // which can take seconds.  Meanwhile the loop goes on (the window's
        // messages, the UI), showing the last frame presented.  Past
        // gpu_fault's limits the device counts as lost.
        {
            const VkResult wr = vkWaitForFences(vk.device, 1, &vk.in_flight[fi], VK_TRUE, FRAME_WAIT_NS);
            if (wr == VK_TIMEOUT) {
                if (!gpu_wait_since) gpu_wait_since = SDL_GetTicksNS();
                const double waited = double(SDL_GetTicksNS() - gpu_wait_since) * 1e-9;
                if (waited >= 2.0) systems::xbox::gpu_fault::report_fence_timeout("presenter fence", waited);
                systems::xbox::gpu_fault::fence_wait_gives_up("the presenter's vkWaitForFences", waited);
                acquire_stall_since = 0;   // (the GPU holds this thread's frames)
                continue;
            }
            if (wr == VK_ERROR_DEVICE_LOST) { systems::xbox::gpu_fault::report_device_lost("the presenter's vkWaitForFences"); continue; }
        }
        app.nv2a_renderer.display_release(frame_slot[fi]);   // (that frame's scanout is done)
        frame_slot[fi] = -1;

        uint32_t img_idx = 0;
        VkResult acq = VK_SUCCESS;
        if (vk.headless) img_idx = fi % vk.image_count;
        else {
            // (An image acquired in an earlier pass whose fence had not
            // signalled yet is still this frame's.)
            if (vk.acquired_image[fi] < 0) {
                acq = vkAcquireNextImageKHR(vk.device, vk.swapchain, FRAME_WAIT_NS,
                                            VK_NULL_HANDLE, vk.image_acquired[fi], &img_idx);
                if (acq == VK_SUCCESS || acq == VK_SUBOPTIMAL_KHR) vk.acquired_image[fi] = int(img_idx);
            }
            if (vk.acquired_image[fi] >= 0) {
                const VkResult fr = vkWaitForFences(vk.device, 1, &vk.image_acquired[fi], VK_TRUE, FRAME_WAIT_NS);
                if (fr == VK_TIMEOUT) acq = VK_TIMEOUT;
                else if (fr == VK_ERROR_DEVICE_LOST) acq = fr;
                else {
                    vkResetFences(vk.device, 1, &vk.image_acquired[fi]);
                    img_idx = uint32_t(vk.acquired_image[fi]);
                    vk.acquired_image[fi] = -1;
                }
            }
        }
        if (acq == VK_TIMEOUT || acq == VK_NOT_READY) {   // (as the fence above)
            const uint64_t now = SDL_GetTicksNS();
            if (!gpu_wait_since) gpu_wait_since = now;
            // No image while every frame this thread submitted is done (so
            // each image it presented can be shown): under FIFO one comes
            // back within a few refreshes.  When none has for a second, the
            // presentation engine no longer shows this swapchain (seen in
            // fullscreen on an Iris Xe after the window had been "not
            // responding": no image until the window left fullscreen, which
            // makes the swapchain again): it is made again, as a resize
            // does, then after 2, 4 and at most 8 s if that did not help (a
            // window the compositor keeps hidden).
            const bool frames_done = vk.acquired_image[fi] < 0 &&
                                     vkGetFenceStatus(vk.device, vk.in_flight[(fi + 1) % VulkanContext::FRAMES]) == VK_SUCCESS;
            if (!frames_done) acquire_stall_since = 0;
            else if (!acquire_stall_since) acquire_stall_since = now;
            else if (now - acquire_stall_since >= acquire_stall_limit) {
                xlog::print(xlog::Level::warning, "[ui] no swapchain image for %llu ms with the window's frames done: "
                            "the swapchain is made again\n", (unsigned long long)((now - acquire_stall_since) / 1'000'000ull));
                swapchain_stale = true;
                acquire_stall_since = 0;
                acquire_stall_limit = std::min<uint64_t>(acquire_stall_limit * 2, ACQUIRE_STALL_MAX_NS);
            }
            continue;
        }
        acquire_stall_since = 0;
        acquire_stall_limit = ACQUIRE_STALL_NS;
        if (gpu_wait_since) {   // the frames the GPU held up: said once they go on
            const uint64_t ms = (SDL_GetTicksNS() - gpu_wait_since) / 1'000'000ull;
            gpu_wait_since = 0;
            if (ms >= 250) xlog::print(xlog::Level::warning, "[ui] the GPU's queue held the window's frames for %llu ms\n",
                                       (unsigned long long)ms);
        }
        if (acq == VK_ERROR_DEVICE_LOST) { systems::xbox::gpu_fault::report_device_lost("vkAcquireNextImageKHR"); continue; }
        if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
            swapchain_stale = true;
            continue;
        }
        if (acq == VK_SUBOPTIMAL_KHR) swapchain_stale = true;
        vkResetFences(vk.device, 1, &vk.in_flight[fi]);

        VkCommandBuffer cmd = vk.cmd_buffers[fi];
        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo begin = {};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &begin);
        icon_atlas.record(cmd, fi, app.title_icons);

        // NV2A: the GPU pusher consumes the pending push buffer (and draws
        // what it finds); the display latch reads the framebuffer from RAM,
        // and the scanout below shows the latest latch.
        const bool has_display = app.state != AppState::Menu && app.sys.hw && app.nv2a_renderer.guest_ram;
        // Both run on the emulation thread (EmuThread::request_gpu_pusher,
        // request_frame_hook: App::latch_display): this thread neither
        // waits for the renderer lock nor reads guest RAM, whose guarded
        // pages wait for the GPU's work.  Without that thread (halted,
        // stopped) they run here.
        if (has_display && app.state == AppState::Running) {
            // (A guest kernel idling in a long slice does not wait for it:
            // its HLT runs the pusher, Nv2aState::sync_for_halt.)
            const bool on_emu_thread = app.emu_thread.request_gpu_pusher();
            if (!app.emu_thread.request_frame_hook()) {
                if (!on_emu_thread && !app.sys.hw->nv2a.pusher_input) {   // (the lag model runs it at kicks)
                    systems::xbox::RendererLock g(&app.gpu_lock);
                    app.sys.hw->nv2a.s0.runs_by_cause[systems::xbox::Nv2aS0Stats::UI_FRAME].add();
                    systems::xbox::run_gpu_pusher(app.nv2a_renderer, app.sys.hw->nv2a);
                }
                App::latch_display(&app);
            }
        }

        VkClearValue clear = {{{0.1f, 0.1f, 0.12f, 1.0f}}};
        VkRenderPassBeginInfo rp_begin = {};
        rp_begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rp_begin.renderPass = vk.render_pass;
        rp_begin.framebuffer = vk.framebuffers[img_idx];
        rp_begin.renderArea.extent = vk.swapchain_extent;
        rp_begin.clearValueCount = 1;
        rp_begin.pClearValues = &clear;
        vkCmdBeginRenderPass(cmd, &rp_begin, VK_SUBPASS_CONTENTS_INLINE);

        // NV2A: scanout Xbox framebuffer to swapchain (inside render pass).
        // The display slot it reads stays unwritten until this frame's
        // fence; the display buffer stays as it is until the submit.
        std::unique_lock<std::mutex> display_use(app.nv2a_renderer.display_use_m, std::defer_lock);
        if (has_display && !ui.no_av_pack) {   // no cable: no picture
            display_use.lock();
            frame_slot[fi] = app.nv2a_renderer.scanout(cmd, vk.swapchain_extent, /*hold=*/true);
        }

        // The screenshot hotkey captures the title's picture alone: this
        // frame goes out without the UI.
        bool user_shot_now = false;
        if (app.screenshot_requested) {
            app.screenshot_requested = false;
            if (!has_display) ui.notify("Start a title to take a screenshot");
            else if (!vk.swapchain_readable) ui.notify("Screenshots are not possible on this display");
            else if (!user_shot.buffer) user_shot_now = true;
        }

        // A save state's thumbnail: this frame's picture without the UI,
        // read back after the present (no picture: the save goes on without).
        bool state_shot_now = false;
        if (app.state_shot_slot && !user_shot_now) {
            if (has_display && !ui.no_av_pack && vk.swapchain_readable && !state_shot.buffer) {
                state_shot_now = true;
            } else {
                app.save_state_now(app.state_shot_slot, {});
                app.state_shot_slot = 0;
            }
        }

        bool end_now = false;
        if (!end_taken && (end_act || quit)) {
            end_taken = true;
            end_now = app.recorder.on() && app.state != AppState::Menu;
        }

        // ImGui overlay on top of scanout.
        if (!user_shot_now && !end_now && !state_shot_now) ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);

        vkCmdEndRenderPass(cmd);
        ++frame_number;
        const bool take_shot = !shot.path.empty() && frame_number >= shot.frames && !shot.recorded;
        if (take_shot && !(vk.swapchain_readable && record_screenshot(vk, shot, cmd, img_idx))) {
            xlog::print(xlog::Level::error, "[ui] screenshot not possible on this swapchain\n");
            quit = true;
        }
        if (!app.script_shot_path.empty() && !user_shot_now && !script_shot.recorded) {
            script_shot.path = app.script_shot_path;
            app.script_shot_path.clear();
            if (!(vk.swapchain_readable && record_screenshot(vk, script_shot, cmd, img_idx))) {
                discard_screenshot(vk, script_shot);
                xlog::print(xlog::Level::error, "[ui-script] screenshot not possible on this swapchain\n");
            }
        }
        if (user_shot_now) {
            user_shot.path = screenshot_path(app.pref_dir, app.title);
            if (user_shot.path.empty() || !record_screenshot(vk, user_shot, cmd, img_idx)) {
                discard_screenshot(vk, user_shot);
                ui.notify("Screenshot failed: cannot create the screenshots folder or buffer");
            }
        }
        if (state_shot_now && !record_screenshot(vk, state_shot, cmd, img_idx)) {
            discard_screenshot(vk, state_shot);
            app.save_state_now(app.state_shot_slot, {});
            app.state_shot_slot = 0;
        }
        if (end_now) {
            end_us = app.rec_us();
            std::string png = app.recorder.path();
            if (png.size() > 4 && png.compare(png.size() - 4, 4, ".txt") == 0) png.resize(png.size() - 4);
            end_shot.path = png + ".png";
            if (!(has_display && vk.swapchain_readable && record_screenshot(vk, end_shot, cmd, img_idx))) {
                discard_screenshot(vk, end_shot);
                end_line("no picture");
            }
        }
        vkEndCommandBuffer(cmd);

        // No wait semaphore: the image's acquire fence was waited for above.
        // The queue is the renderer's too, and a GPU-side wait for the
        // presentation engine would hold the guest's GPU work behind the
        // compositor.
        VkSubmitInfo submit = {};
        submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        submit.signalSemaphoreCount = vk.headless ? 0 : 1;
        submit.pSignalSemaphores = vk.headless ? nullptr : &vk.render_finished[img_idx];
        QueueLock queue_lock(vk);   // (the queue alone: not the renderer lock, which a render holds)
        const VkResult sub = vkQueueSubmit(vk.queue, 1, &submit, vk.in_flight[fi]);
        if (display_use.owns_lock()) display_use.unlock();
        if (sub == VK_ERROR_DEVICE_LOST) {
            queue_lock.unlock();
            systems::xbox::gpu_fault::report_device_lost("the presenter's vkQueueSubmit");
            continue;
        }

        if (vk.headless) {   // nothing to present; about 60 frames a second
            queue_lock.unlock();
            SDL_Delay(16);
        }
        VkPresentInfoKHR present = {};
        present.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &vk.render_finished[img_idx];
        present.swapchainCount = 1;
        present.pSwapchains = &vk.swapchain;
        present.pImageIndices = &img_idx;
        VkResult pres = vk.headless ? VK_SUCCESS : vkQueuePresentKHR(vk.queue, &present);
        if (!vk.headless) queue_lock.unlock();
        if (pres == VK_ERROR_DEVICE_LOST) { systems::xbox::gpu_fault::report_device_lost("vkQueuePresentKHR"); continue; }
        if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) swapchain_stale = true;

        if (shot.recorded && shot.buffer) {
            const bool ok = write_screenshot(vk, shot);
            // --screenshot-ui: the result is the output asked for.
            xlog::console("[ui] screenshot %s: %s (%ux%u)\n", ok ? "written" : "FAILED", shot.path.c_str(),
                          vk.swapchain_extent.width, vk.swapchain_extent.height);
            quit = true;
        }
        if (script_shot.recorded && script_shot.buffer) {
            const bool ok = write_screenshot(vk, script_shot);   // (the queue lock alone)
            xlog::print(xlog::Level::info, "[ui-script] screenshot %s: %s (%ux%u)\n", ok ? "written" : "FAILED",
                        script_shot.path.c_str(), vk.swapchain_extent.width, vk.swapchain_extent.height);
            script_shot.recorded = false;
            app.script_shot_done = ok;
        }
        if (user_shot.recorded && user_shot.buffer) {
            const bool ok = write_screenshot(vk, user_shot);   // (the queue lock alone)
            app.log(((ok ? "[ui] Screenshot saved: " : "[ui] Screenshot FAILED: ") + user_shot.path).c_str());
            ui.notify(ok ? "Screenshot saved: " + user_shot.path : "Screenshot failed: " + user_shot.path);
            if (ok) ui.last_screenshot = user_shot.path;
            user_shot.recorded = false;
        }
        if (state_shot.recorded && state_shot.buffer) {
            std::vector<uint8_t> bgrx;
            uint32_t w = 0, h = 0;
            const bool ok = read_screenshot(vk, state_shot, bgrx, w, h);   // (the queue lock alone)
            if (app.state_shot_slot)
                app.save_state_now(app.state_shot_slot, ok ? frontend::state_thumbnail_png(bgrx.data(), w, h) : std::vector<uint8_t>{});
            app.state_shot_slot = 0;
        }
        if (end_shot.recorded && end_shot.buffer) {
            const bool ok = write_screenshot(vk, end_shot);   // (the queue lock alone)
            end_shot.recorded = false;
            end_line(ok ? frontend::path_to_utf8(frontend::path_from_utf8(end_shot.path).filename()) : "no picture");
            app.log(((ok ? "[ui] The title's last picture: " : "[ui] The title's last picture FAILED: ") + end_shot.path).c_str());
        }

        vk.current_frame = (fi + 1) % VulkanContext::FRAMES;
    }

    // Cleanup
    xermu::log_stop_request();
    app.end_recording(app.rec_us(), "no picture");   // a quit that drew no last frame
    app.library_scan.cancel();   // ends at its next archive
    app.cancel_unpack();         // ends at its next file
    app.cancel_convert();        // ends at its next block; its temporary file goes
    if (app.settings_dirty) app.save_settings();
    app.log_run_time();
    app.emu_thread.stop();
    app.pusher_sync.lag_stop();   // (the render thread)
    audio_shutdown();
    app.stop_rumble();
    for (SDL_Gamepad* g : app.gamepads) SDL_CloseGamepad(g);
    app.gamepads.clear();
    vkDeviceWaitIdle(vk.device);
    app.nv2a_renderer.destroy();
    // The machine, then its hard disk (a qcow2 image writes what it gathered
    // and returns its reservation): before the early exit below can skip it.
    app.sys.shutdown();
    app.title_disk.disk.reset();
    app.title_disk.file.close();
    icon_atlas.destroy(vk.device);
    ImGui_ImplVulkan_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    cleanup_vulkan(vk);
    SDL_DestroyWindow(window);
    SDL_Quit();
    // A library scan still in an archive (a solid one can take minutes):
    // end the process now rather than wait, or run the static destructors
    // under it.  What it scanned so far is in the cache already.
    // So does an unpack still decoding a file.
    if (!app.library_scan.wait(500) || app.unpack_running() || app.unpack_thread.joinable()) {
        std::fflush(nullptr);
        xermu::stop_finished();
        std::_Exit(exit_code);
    }
    return exit_code;
}
