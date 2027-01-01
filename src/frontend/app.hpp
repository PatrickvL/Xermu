// app.hpp — the frontend's application: the running title, its machine, the
// library, input and the front panel (App; the bodies in app.cpp,
// app_boot.cpp, app_input.cpp), the file dialogs' answers, host audio and the
// scripted UI test's host (script_host.cpp).
#pragma once

#include "core/stop_request.hpp"
#include "xermu_version.h"
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/hle/relaunch.hpp"
#include "systems/microsoft/xbox/hle/xbe_integrity.hpp"
#include "systems/microsoft/xbox/xkernel_boot.hpp"
#include "log.hpp"
#include "systems/microsoft/xbox/emu_thread.hpp"
#include "systems/microsoft/xbox/io_activity.hpp"
#include "audio_sdl.hpp"
#include "gpu/nv2a_vk_renderer.hpp"
#include "gpu/nv2a_vk_frame.hpp"
#include "frontend/host_env.hpp"
#include "frontend/patch_db.hpp"
#include "frontend/boot_files.hpp"
#include "gpu/vk_loader.hpp"
#include "frontend/app_icon.hpp"
#include "frontend/input_map.hpp"
#include "frontend/sbc_map.hpp"
#include "frontend/input_script.hpp"
#include "frontend/input_replay.hpp"
#include "frontend/input_tools.hpp"
#include "frontend/state_slots.hpp"
#include "frontend/snapshots.hpp"
#include "frontend/control_pipe.hpp"
#include "frontend/hdd_convert.hpp"
#include "frontend/library.hpp"
#include "frontend/title_db.hpp"
#include "frontend/title_icons.hpp"
#include "frontend/log_config.hpp"
#include "frontend/disc_set.hpp"
#include "frontend/media.hpp"
#include "frontend/display_options.hpp"
#include "frontend/ui_script.hpp"
#include "frontend/paths.hpp"
#include "systems/microsoft/xbox/media/cci_convert.hpp"
#include "frontend/settings.hpp"
#include "frontend/settings_class.hpp"
#include "frontend/profiles.hpp"
#include "frontend/netplay.hpp"
#include "frontend/title_watch.hpp"
#include "frontend/stop_reason.hpp"
#include "gpu/gpu_fault.hpp"
#include "frontend/ui.hpp"
#include "tools/png_write.hpp"

#include <SDL3/SDL.h>
#include <volk.h>

#include <algorithm>
#include <chrono>
#include <atomic>
#include <condition_variable>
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

#include <filesystem>
#include <thread>

// SDL file dialogs answer through a callback, possibly on another thread.
enum DialogKind { DIALOG_XBE = 1, DIALOG_XISO, DIALOG_FOLDER, DIALOG_EEPROM, DIALOG_EEPROM_KEY, DIALOG_DVD, DIALOG_INSERT,
                  DIALOG_PATCH_ARCHIVE, DIALOG_PATCH_FOLDER, DIALOG_DASHBOARD_FOLDER, DIALOG_DASHBOARD_ARCHIVE,
                  DIALOG_HDD, DIALOG_HDD_DIR, DIALOG_BOOT_FILE,   // + a frontend::BootFileRole: a BIOS start's file
                  DIALOG_REPLAY = DIALOG_BOOT_FILE + 16, DIALOG_RECORD };   // input recordings (the Input menu)
struct DialogResult {
    std::mutex  m;
    int         kind = 0;      // 0: nothing pending
    std::string path;
};
extern DialogResult g_dialog;

// Host audio (app.cpp): the sink after the settings, the machine's notices,
// the window in the background, the sink reset (a stopped title) and shut down.
std::string audio_settings_changed(const frontend::Settings& settings, frontend::UiState& ui,
                                   bool devices_changed = false);
void audio_machine_notices(frontend::UiState& ui);
void audio_reset_sink();
void audio_shutdown();

// ---------------------------------------------------------------------------
// Application
// ---------------------------------------------------------------------------

enum class AppState {
    Menu,       // title library
    Starting,   // a title is set up and waits for the renderer's pipelines (start_emu)
    Running,    // emulation active
    Halted,     // guest halted or crashed
};

// SDL's modifier state as hotkey chord bits (frontend/hotkeys.hpp).
inline uint8_t key_mods(SDL_Keymod m) {
    uint8_t out = 0;
    if (m & SDL_KMOD_CTRL) out |= frontend::kModCtrl;
    if (m & SDL_KMOD_ALT) out |= frontend::kModAlt;
    if (m & SDL_KMOD_SHIFT) out |= frontend::kModShift;
    if (m & SDL_KMOD_GUI) out |= frontend::kModSuper;
    return out;
}

// How a title was started (for restart).
struct Launch {
    enum class Kind { None, Hle, Auto, Lle, LleKernel, Nboxkrnl } kind = Kind::None;
    systems::xbox::BootConfig cfg;
    // App::last: cfg before the settings were applied (the command line's,
    // the disc swaps'); a restart applies the settings of now on top of it.
    systems::xbox::BootConfig base;
    bool has_base = false;
    // The disc the user chose when cfg.xiso_path is the image converted from
    // it (media/cci_convert.hpp): the recent and played lists, the disc set
    // and the title's name go by this one.  Only while cfg.xiso_path is
    // still `converted`: a disc swap (Next disc) leaves both behind.
    std::string source, converted;
    // App::last: the title ID of the XBE it loaded (and its name), for a
    // restart whose look at the certificate beforehand fails (profiles.hpp).
    uint32_t title_id = 0;
    std::string title;
    const std::string& chosen() const {
        static const std::string none;
        return !source.empty() && !cfg.xiso_path.empty() && cfg.xiso_path == converted ? source : none;
    }
};

struct App {
    SDL_Window*            window = nullptr;
    frontend::HddConvert   hdd_convert;   // Settings' Convert to qcow2
    VkDevice               device = VK_NULL_HANDLE;
    AppState               state = AppState::Menu;
    systems::xbox::XboxSystem       sys;
    std::unique_ptr<systems::xbox::NboxkrnlState> nbox = std::make_unique<systems::xbox::NboxkrnlState>();
    systems::xbox::BootMode         boot_mode = systems::xbox::BootMode::None;
    systems::xbox::MachineHdd       title_disk;      // a guest kernel's hard disk (boot)
    systems::xbox::EmuThread        emu_thread;  // dedicated emulation thread
    systems::xbox::Nv2aVkRenderer   nv2a_renderer;  // GPU-driven NV2A renderer
    bool                   console_widescreen = false;   // the running console's (boot())
    bool                   gpu_attached = false;   // the machine's RAM is attached to it (start_emu)
    // The emulation thread runs the GPU pusher too (DMA_GET reads): this
    // serialises it and the shared Vulkan queue with the frame loop.
    std::mutex             gpu_lock;
    systems::xbox::PusherSync       pusher_sync;
    std::string            status = "Ready";
    std::vector<std::string> log_lines;
    systems::xbox::BootConfig       detected;   // files found in data/ (other boot modes)
    Launch                 last;
    std::string            title;
    bool                   paused = false;
    bool                   screenshot_requested = false;
    bool                   quit_requested = false;     // the Quit hotkey

    frontend::Settings     settings;
    std::string            settings_path;
    std::string            pref_dir;        // per-user data dir (screenshots/), may be empty
    bool                   settings_dirty = false;
    uint64_t               settings_dirty_ms = 0;
    std::vector<frontend::TitleEntry> library;
    frontend::titles::Database titles;   // fetched title names (Settings > Library)
    frontend::TitleIcons   title_icons;     // the titles' own images (the library)
    frontend::UiState      ui;
    std::vector<int>       extra_boot_ids;   // per ui.extra_boots
    bool                   device_threads_env = false;
    // Input recording (frontend/input_script.hpp): XERMU_INPUT_RECORD (1, 0
    // or a file) overrides Settings > Emulation > Record controller input.
    bool                   record_env = false;
    std::string            record_env_value;
    frontend::InputRecorder recorder;        // written on the emulation thread
    device::usb::XboxPadInput     rec_posted;       // controller 1 as last posted to it
    uint64_t               rec_base_ticks = 0;   // device time of the machines before a relaunch
    bool                   rec_set_boot_time = false;   // XERMU_BOOT_TIME is ours (a recording's or a replay's)
    // Controller 1 while recording, for the emulation thread (rec_commit):
    // the latest pad, taken once.
    std::mutex             rec_mtx;
    device::usb::XboxPadInput     rec_pad;
    bool                   rec_dirty = false;
    // Record input to... (the running bar's Input menu, Settings >
    // Emulation): the next title start records to this file, whatever the
    // setting says ("" none).  A replay armed instead wins: no recording
    // while one replays.
    std::string            record_armed;
    bool record_wanted() const {
        if (!replay_armed.empty() || replaying) return false;
        return !record_armed.empty() || (record_env ? record_env_value != "0" : settings.record_input);
    }
    // Input replay (frontend/input_replay.hpp): Replay input... arms a
    // recording for the next title start, which replays it into controller 1
    // from the boot on (device threads off, the recording's boot clock), each
    // change at its device tick; the host's controller 1 reaches the guest
    // again once its last change is in.  A relaunch goes on replaying.
    std::string            replay_armed;      // for the next start ("" none)
    std::string            replay_path;       // the running title's ("" none)
    frontend::InputScript  replay_script;
    frontend::InputReplay  replay;
    std::atomic<bool>      replaying{false};  // read by the posted presses (CPU thread)
    std::atomic<bool>      replay_posted{false};   // its presses' work queued (one at a time)
    void arm_replay(const std::string& path);
    void arm_record(const std::string& path);
    bool load_replay();                        // replay_armed into replay_script (false: disarmed, told)
    void start_replay(bool relaunch);          // the machine built, not running yet
    void update_replay();                      // each frame: its end gives controller 1 back
    // The emulation thread: the pad set_guest_pad left for it, in and recorded.
    void rec_commit(systems::xbox::XboxSystem& s);
    // Frame advance (systems/microsoft/xbox/frame_advance.hpp): on, the title
    // pauses at the end of each frame until Next frame.  Installed and
    // removed as work the emulation thread runs between slices (never while
    // the guest runs); the pause (frame_paused, on the CPU thread) waits for
    // fa_go, or the machine stopping.  Off again when the title stops.
    systems::xbox::FrameAdvance frame_adv;
    bool                   frame_advance_on = false;
    std::mutex             fa_mtx;
    std::condition_variable fa_cv;
    bool                   fa_want = false;   // under fa_mtx: frame advance is to be on
    bool                   fa_go = false;     // under fa_mtx: the pause may end
    std::atomic<bool>      fa_waiting{false}; // paused at the end of a frame
    std::atomic<uint64_t>  fa_frames{0};      // pauses since it was turned on
    void set_frame_advance(bool on);
    void next_frame();
    static void frame_paused(void* user, uint64_t vblank);
    void input_tools_to_ui();                  // ui.input_tools, each frame
    // Save states (frontend/state_slots.hpp, doc/design/save-states.md): the
    // running title's slots.  A save runs on the emulation thread between
    // slices (also while paused), with a thumbnail of the picture shown
    // (the frame loop reads it back first: state_shot_slot).  A load boots
    // the title again with the state's boot time and loads it before the
    // first slice (state_pending), after the key checks out against this
    // machine's (state_key).  The core's refusal text is shown as it is.
    int                    state_slot = 1;          // the slot the hotkeys use
    int                    state_shot_slot = 0;     // a save waiting for its thumbnail (0 none)
    std::string            state_dir;               // the running title's slot folder ("" none)
    systems::xbox::SaveStateKey state_key;          // the running machine's key, at its mark ({} unmarked)
    systems::xbox::XboxOptions state_opts;          // the options it was booted with
    std::vector<uint8_t>   state_pending;           // a load for the next boot
    std::string            state_pending_name;      // its name ("slot 1", a file name) and file
    std::string            state_pending_path;
    frontend::ControlRequestPtr state_pending_req;  // the control pipe's load, answered when it is done
    std::string            state_pending_boot;      // its boot time (XERMU_BOOT_TIME)
    std::vector<std::string> state_labels;          // the menu's lines, for state_labels_dir
    std::string            state_labels_dir;
    bool                   state_labels_stale = true;
    std::mutex             state_mtx;               // the emulation thread's result
    std::string            state_note;              // under state_mtx: for ui.notify ("" none)
    std::string            state_note_log;          // under state_mtx: for the log
    bool                   state_saving = false;    // a save is on its way (UI thread)
    std::atomic<bool>      state_saved{false};      // set by the emulation thread when it is done
    systems::xbox::SaveStateIdentity state_identity() const;
    void save_state(int slot);                 // asks for the thumbnail first
    void save_state_now(int slot, std::vector<uint8_t> png);
    void load_state(int slot);
    // A state file `name`d so in notices and the log: checked, then the title
    // starts again into it (the checks and refusals of a slot's load).  The
    // control pipe's `req` is answered when it is done.
    void load_state_from(const std::string& path, const std::string& name, frontend::ControlRequestPtr req);
    void mark_state();                         // start_emu: the machine set up, not running
    void states_to_ui();                       // each frame: notes, the menu's view
    // A state made on the emulation thread between slices (also while
    // paused with `even_paused`), retried while the GPU's lag model is not
    // settled (as a slot's save); `done` there gets the bytes and the guest
    // time (ms), or the core's refusal (`busy`: still not settled).
    using StateDone = std::function<void(std::vector<uint8_t> bytes, const std::string& err, bool busy, uint64_t guest_ms)>;
    void make_state(StateDone done, bool even_paused);
    // Rolling snapshots (frontend/snapshots.hpp): a state every
    // snapshot_every() guest seconds, made by make_state and written by
    // snap_writer into snap_dir (the title's states folder's auto/, or
    // --snapshot-dir), the newest snapshot_keep() kept.  A refusal other
    // than "not settled", or a disk running low, stops them until the
    // title starts again (logged once).  No thumbnail: the frame loop's
    // readback is left to the slots.
    int                    snapshot_every_cli = -1;   // --snapshot-every (-1: the setting)
    int                    snapshot_keep_cli = -1;    // --snapshot-keep
    std::string            snapshot_dir_cli;          // --snapshot-dir: their folder; the control pipe's files may be there too
    int snapshot_every() const { return snapshot_every_cli >= 0 ? snapshot_every_cli : settings.snapshot_every; }
    int snapshot_keep() const { return snapshot_keep_cli > 0 ? snapshot_keep_cli : settings.snapshot_keep; }
    std::string            snap_dir;                  // the running title's ("" none)
    frontend::SnapshotClock snap_clock;
    std::atomic<bool>      snap_busy{false};          // one on its way
    bool                   snap_stopped = false;      // until the title starts again
    std::string            snap_stop_note;            // under state_mtx: why they stop ("" none)
    std::vector<std::string> snap_log;                // under state_mtx: the writer's lines for the log
    std::atomic<bool>      snap_list_stale{true};
    uint64_t               snap_list_ms = 0;
    std::vector<frontend::SnapshotFile> snap_list;    // newest guest time first (the menu's order)
    void snapshots_tick();                            // each frame
    void load_snapshot(int index);                    // the State menu's (snap_list)
    frontend::SnapshotWriter snap_writer;             // (after what its jobs touch: its thread ends first)
    // The control pipe (frontend/control_pipe.hpp, --control-pipe NAME): a
    // local tool's save, load and list, answered from the UI thread.
    std::unique_ptr<frontend::ControlServer> control;
    void control_tick();                              // each frame
    std::vector<std::string> control_roots() const;   // where its files resolve
    bool                   network_env = false;       // XERMU_NET set: it decides
    bool                   port_devices_env = false;  // XERMU_PORT_DEVICES set: it decides
    std::string            hdd_format_cli, hdd_dir_cli;   // --hdd-format, --hdd-dir: they decide
    bool                   title_updates_env = false; // XERMU_TITLE_UPDATES set: it decides
    uint32_t               title_update_blocks_seen = 0;   // HleFs refusals told about
    frontend::TitleWatch   title_watch;               // a title that shows nothing (watch_title)
    uint64_t               watch_dev_base = 0;        // device clock at the first watch after a boot
    bool                   watch_dev_based = false;
    int                    blocked_relaunches = 0;    // in a row, this session

    // The console's front panel (frontend/media.hpp): the eject and power
    // buttons, and the disc in the drive with its set (Next disc).
    struct FrontPanel : frontend::MediaPort {
        App* app = nullptr;
        bool tray_open() const override;
        void press_eject() override;
        bool insert(const std::string& path, std::string& err) override;
        uint64_t press_taken_ms() const override { return taken_ms.load(std::memory_order_acquire); }
        std::atomic<uint64_t> taken_ms{0};   // guest ms + 1 when the emulation thread took the press
    } panel;
    frontend::MediaControl media;
    frontend::PowerWatch   power;
    frontend::DiscSet      discs;
    std::string            disc_path;        // the disc in the drive ("" none known)

    // The scripted UI test (--ui-script, frontend/ui_script.hpp).
    std::unique_ptr<frontend::UiScript> script;
    std::vector<std::string> script_picks;   // the next file dialogs' answers
    std::string            script_shot_path;     // "shot PATH": the window with the UI, next frame
    bool                   script_shot_done = false;
    std::vector<SDL_JoystickID> script_pads;     // "pad attach": virtual gamepads

    // Input
    frontend::HostKbm      kbm;
    bool                   kbm_allowed = false;
    std::vector<std::string> held_keys;      // --hold-keys
    bool                   mouse_captured = false;
    std::vector<SDL_Gamepad*> gamepads;      // connection order
    frontend::PadMapper    mappers[device::usb::XBOX_PAD_PORTS];
    // The Steel Battalion controller (a port's device): fed from its
    // port's mapped pad and the panel keys (settings.sbc_keys).
    frontend::SbcMapper    sbc_mapper;
    device::usb::XboxPadInput     pad_out[device::usb::XBOX_PAD_PORTS];
    bool                   port_connected[device::usb::XBOX_PAD_PORTS] = {};
    int                    port_pad[device::usb::XBOX_PAD_PORTS] = {-1, -1, -1, -1};
    uint16_t               rumble_sent[device::usb::XBOX_PAD_PORTS][2] = {};
    uint64_t               rumble_ms[device::usb::XBOX_PAD_PORTS] = {};
    // Gamepads in the UI: after a press the UI acted on (launch, menu
    // closed, binding captured), the guest and ImGui's nav wait until every
    // button is up, so the press does not carry over.
    bool                   pads_wait_release = false;
    bool                   menu_paused = false;      // the controller menu or the settings paused the title
    bool                   ui_over_title = false;    // last frame: the menu, settings or browser were open
    // The library over the running title (F1, "Library"): the title is
    // paused behind it (not during networked play); F1 or Esc goes back to
    // it, a launch replaces it.
    bool                   library_over_title = false;
    frontend::Settings     started_with;             // what the running title started with (boot)
    // Per-game settings (frontend/profiles.hpp, app_profiles.cpp).
    // `settings` is what is in effect: the global settings with the running
    // (or chosen) title's layers on top.  The settings window edits it in
    // "This game" mode, else `settings_view` (the global ones); sync_profile()
    // routes each change to its layer and composes `settings` again.
    frontend::ProfileStack profiles;
    frontend::Settings     settings_view;
    std::string            profile_text_eff, profile_text_view;   // as last composed (changes: the text differs)
    frontend::SettingKeys  profile_keys_eff, profile_keys_view;
    bool                   profile_this_game = false;   // the window's switch
    bool                   profile_online = false;      // composed for networked play (presentation only)
    bool                   profile_dirty = false;       // the user layer changed: write its file
    bool                   profile_from_library = false;   // chosen with Game settings... (no title running)
    // After a relaunch into another title: the session's per-game layers
    // (the title `last` started), which Restart builds the machine from,
    // and those settings (the UI's "pending restart" compares them).
    frontend::ProfileStack session_profile;
    bool                   session_stashed = false;
    frontend::Settings     restart_settings;
    bool                   profile_av_reset = false;    // "Use all games" on the AV pack (a user change)
    bool                   profile_ready = false;       // profile_init() ran: changes are applied
    std::string            profile_shipped_dir;         // <data>/ (its profiles/ folder), "" none
    void profile_init();                                // after the settings are read
    void profile_begin(uint32_t title_id, const std::string& name);
    void profile_end();
    void sync_profile(bool force = false);
    void profile_save();
    bool profile_network_on() const;
    bool launch_title_id(const systems::xbox::BootConfig& cfg, uint32_t& title_id, std::string& name) const;
    void profile_actions();                             // the UI's requests (the switch, resets, Game settings...)
    void profile_to_ui();
    // Networked play (frontend/netplay.hpp): the NIC has a cable and moved
    // frames in the last 10 s.  update_netplay() each frame; the scripted
    // test can force it (netplay on|off|auto).
    frontend::NetPlayWatch netplay;
    int                    netplay_forced = -1;      // -1 the watch decides, 0 off, 1 on
    bool networked_play() const { return netplay_forced >= 0 ? netplay_forced == 1 : netplay.active(); }
    void update_netplay();
    // The window went to the background (no focus, minimised) or came back:
    // offline the title pauses (Settings::pause_in_background) and goes on
    // when it is back, unless something else paused it; the volume follows
    // Settings::audio_background (also in network play).
    bool window_focused = true, window_minimized = false;
    bool background_paused = false;
    void window_state_changed();
    // Pause / resume asked for by the user (hotkey, menu bar): not during
    // networked play.
    void toggle_pause();
    // The restart confirmation (only with a title: in the library alone
    // there is nothing to restart).
    void ask_restart();
    void show_library();
    void back_to_title();
    frontend::HoldTrigger  menu_hold;                // Back + Start held: the controller menu
    std::string            home;                     // $HOME (file browser, suggestions)

    void log(const char* msg);

    void mark_settings();
    void save_settings();

    void resolve_recent();
    // The library folders and recent titles no longer on disk (after each
    // scan): the library offers to remove them.
    void find_stale();
    void remove_stale();
    // The library is scanned on a thread of its own (archives can take
    // minutes the first time); poll_library_scan() takes its results.  A
    // launch cancels it, and it runs again once the library shows.
    frontend::LibraryScan library_scan;
    uint32_t library_partial_version = 0;
    bool     library_stale = false;   // a scan was cancelled: scan again in the library
    void library_scanned(const char* how);
    void rescan_library(bool wait = false);
    void cancel_library_scan();
    void poll_library_scan();

    void capture_mouse(bool on);

    void stop_rumble();

    // How far the machine got, for the log: emulated seconds against wall
    // seconds since it started running.
    std::chrono::steady_clock::time_point run_started{};
    // The kernel the running title started with (compatibility reports).
    std::string kernel_label() const;
    std::string play_path;   // the running title's path in the play history
    // A title in an archive, after its first start: what the scan could not
    // read without decoding the game (title ID, region, XDK) read now, and
    // kept for the next scans (library.cpp learn_entry); from `image`, the
    // disc image converted from it, when it started from that.
    void learn_title(const std::string& path, const std::string& image = {});
    void log_run_time();
    // The recording's guest time in µs (the machines before a relaunch count on).
    uint64_t rec_us() const;
    // A recorded title ended: a "# end: <guest ms> <what>" line closes its recording.
    void end_recording(uint64_t us, const std::string& what);
    // Stop the title and drop the emulated machine (back to the library);
    // a relaunch goes on recording.
    // The machine's hard disk (systems::xbox::attach_hdd): cfg.hdd_path, else
    // the persistent retail disk when `retail`, the generated guest-kernel disk
    // otherwise.  False, logged, when the image cannot be used.
    template <typename Log>
    bool attach_hdd(const systems::xbox::BootConfig& cfg, bool retail, Log&& log_fn) {
        std::string err;
        if (systems::xbox::attach_hdd(sys, title_disk, cfg, retail, err)) {
            if (const std::string m = systems::xbox::provide_hdd_dashboard(sys, cfg); !m.empty()) log_fn(m.c_str());
            return true;
        }
        log_fn(("[boot] hard disk image: " + err).c_str());
        return false;
    }
    // ---- BIOS starts: their files (frontend/boot_files.hpp) ----
    // A BIOS start that lacks its BIOS, or the MCPX ROM / 2BL key its BIOS
    // needs, waits: a bounded search (off the UI thread, only while nothing
    // usable is located) offers what it finds, then the guided dialog asks
    // for the rest.  HLE, guest-kernel and Auto starts never get here.
    Launch bios_launch;                                 // the start that waits
    bool   bios_waiting = false;
    bool   bios_searched = false;                       // this start's search ran
    bool   bios_setup_mode = false;                     // opened from Settings: no start
    std::future<frontend::SearchResult> bios_search;
    std::atomic<bool> bios_search_stop{false};
    std::vector<std::pair<int, frontend::BootFile>> bios_found;   // hits to confirm (role, file)

    std::string bios_dir() const;
    std::string& bios_cfg_path(systems::xbox::BootConfig& c, int role);
    std::string& bios_found_setting(int role);
    frontend::BootNeeds bios_needs(const systems::xbox::BootConfig& c) const;
    // The files a start has: its own, else the per-user BIOS folder's, else
    // the search's cached finds (each only while it exists).
    void bios_fill(systems::xbox::BootConfig& c);
    // The certificate key's BIOS files for a title's boot, when the switch is
    // on (BootConfig::cert_bios_path ...; frontend::cert_key_bios_files).
    void cert_key_files(systems::xbox::BootConfig& c, bool bios_boot);
    bool bios_files_ready(const Launch& l);
    // Settings' "Set up BIOS files...": the same search and dialog, no start.
    void bios_setup();
    void bios_start_search(bool want_bios, bool want_rom_key);
    // Each frame: the search's end, then its hits one at a time.
    void bios_poll();
    void bios_next_found();
    void bios_use_found(int role, const std::string& path);
    // The guided dialog, with what the start has and lacks.
    void bios_show_dialog();
    // A file chosen in the dialog: known (or a BIOS, which may be an open
    // one), then copied into the per-user BIOS folder.
    void bios_file_chosen(int role, const std::string& path);

    void stop_title(bool relaunch = false);

    // Settings that apply when the machine is created (XERMU_DEVICE_THREADS
    // in the environment overrides the device-threads setting).
    void apply_system_settings(systems::xbox::BootConfig& cfg) const;

    // Start the machine set up by boot(): at once when the renderer's
    // pipelines are built, else (a cold driver shader cache) the title
    // waits in AppState::Starting with a progress bar, and the main loop
    // calls this again once they are (or stops the title if one failed).
    void start_emu();
    static void latch_display(void* app);   // the display latch (EmuThread::frame_hook)

    // Run `fn` on the emulation thread between time slices.  A guest
    // kernel's slice can last long while the guest idles (HLT fast-forward
    // advances the device clock inside it), so the slice is ended at once:
    // a button press or a disc swap then reaches the machine without delay.
    void post(std::function<void(systems::xbox::XboxSystem&)> fn);
    void end_guest_slice();

    // The Display settings to the renderer's presentation (host-only; at
    // once).  Authentic picks NTSC or PAL looks by the video standard
    // (NTSC until the video standard setting exists).  The Auto aspect of
    // SD modes follows the console's widescreen setting (console_widescreen).
    void apply_display();

    void set_paused(bool on);

    // `relaunch`: the title rebooted into another image (l.cfg is complete,
    // settings applied); `last` stays what the user started.
    bool boot(const Launch& l, bool relaunch = false);

    static void set_env(const char* name, const char* value);

    // The xermu_capture options for the settings' video modes ("" with none).
    static std::string video_modes_args(const frontend::Settings& s);

    // Controller 1's input from now on to a new script (frontend/input_script.hpp):
    // XERMU_INPUT_RECORD's file, else perf/input/<title>.txt in the data
    // folder; a number added rather than a file overwritten.
    void start_recording(const systems::xbox::BootConfig& cfg);

    // A running title that shows nothing, or can't find its data on D:
    // (frontend/title_watch.hpp): tell the user once a boot.  A few relaxed
    // loads a frame on the UI thread; nothing on the emulation side.
    void watch_title();

    // What Xermu saw of a title that stopped (frontend/stop_reason.hpp):
    // the files it could not find on D: (its folder as D:), its XBE's
    // digests, how it asked the firmware to stop (HLE), the log file.
    frontend::StopFacts stop_facts();
    void show_stop(const frontend::StopFacts& f);

    // One-line alerts while the title runs (frontend/stop_reason.hpp): a
    // title thread that stopped on what nothing handled (HLE), and, once
    // it has run a while, files it could not open on D:.  What happened
    // only, no guessed cause; dismissible.
    static constexpr double kMissAlertSeconds = 20.0;
    uint32_t alert_parked_seen = 0, alert_misses_seen = 0;
    void alert_title(double secs, uint32_t misses);

    // The halted title asked for another image (HalReturnToFirmware with a
    // launch path).  The session is what the user started.
    void relaunch();

    // An EEPROM dump (or its key) chosen or dropped: set it and say what it is.
    void set_eeprom(const std::string& path, bool key);

    // An XBE, or an XISO booted directly (HLE: its default.xbe with D: on
    // the image, no dashboard).
    // (A disc: an image, an archive, a path inside one, an XBE inside one.)
    bool launch_xbe(const std::string& path);

    // ----- Unpacking a game in an archive before its first start -----
    // A game folder in a solid archive (a game packed as one .7z) would make the
    // boot wait while the whole stream decodes up to default.xbe, with the
    // window frozen, and every large file read later decode it again from
    // the start.  So it is decoded into the disc cache first, in one pass, on
    // a thread of its own, with a progress bar (vfs::unpack); later starts
    // find it there at once.
    struct UnpackJob {
        vfs::UnpackStatus status;
        std::atomic<int>  state{0};   // 0 running, 1 done, 2 failed
        std::string       err;        // set before state
    };
    std::shared_ptr<UnpackJob> unpack_job;
    std::thread                unpack_thread;
    std::string                unpack_path;
    // The last unpacked game's files, still decoding in the background
    // (vfs::UnpackStatus::keep): held until another game is unpacked.
    std::shared_ptr<UnpackJob> unpack_keep;

    void start_unpack(const std::string& path);
    void cancel_unpack();
    bool unpack_running() const { return unpack_job && unpack_job->state.load() == 0; }
    void poll_unpack();

    // ----- Converting a disc slow to read before its first start -----
    // A title in an archive or a CHD is converted once into the conversion
    // cache (Settings::convert_format; media/cci_convert.hpp) on a thread of
    // its own, with a progress window; then it boots from the converted
    // image (`l` with xiso_path set to it), and later starts find it there.
    struct ConvertJob {
        vfs::CciProgress progress;
        systems::xbox::media::CciTarget target;   // set before `converting`
        std::atomic<bool> converting{false};       // writing (not found in the cache)
        std::atomic<int>  state{0};                // 0 running, 1 done, 2 failed
        std::string       err;                     // set before state
    };
    std::shared_ptr<ConvertJob> convert_job;
    std::thread                 convert_thread;
    Launch                      convert_launch;   // what boots once converted
    std::chrono::steady_clock::time_point convert_started{};
    bool converting_on() const { return settings.convert_format != "off"; }
    // Converts (or finds) the disc `path` names, then boots `l` from it.
    void start_convert(const std::string& path, const Launch& l);
    void cancel_convert();   // and waits for the thread
    void poll_convert();
    // Settings::convert_cache_gb to the cache (an env override wins: tests,
    // scripts), a lowered limit evicting at once; and the cache's use for the
    // settings.
    void apply_convert_settings();
    void clear_convert_cache();

    // Other boot options from data/ (dashboard, BIOS, LLE kernel, XISO).
    enum ExtraBoot { EXTRA_DASH, EXTRA_XISO, EXTRA_BIOS, EXTRA_DASH_LLE };
    void build_extra_boots();
    void extra_boot(int index);

    // ----- Input -----

    void joystick_added(SDL_JoystickID id);   // no mapping: a guessed one, so it arrives as a gamepad
    void gamepad_added(SDL_JoystickID id);
    // A controller that fed a port went away: offline the title pauses until
    // one is back (a player's controller out mid-game); never in networked
    // play.
    bool   pad_paused = false;
    size_t pad_wait_count = 0;            // gamepads connected to go on with
    void gamepad_removed(SDL_JoystickID id);

    // Controller `p`'s state to the guest.  While recording, controller 1's
    // goes in on the emulation thread between time slices (or during a
    // frame advance pause), stamped there with the device time: the time a
    // replay applies it at.
    static void copy_pad(const device::usb::XboxPadInput& in, device::usb::XboxPadInput& d);
    void set_guest_pad(int p, const device::usb::XboxPadInput& in);

    // Host input → the controller ports, once per frame.
    void update_input(float dt, bool focused);

    // Finish a rebind with `src` (hotkeys take keys only).
    bool bind(const frontend::InputSource& src);

    // Rebind capture: true if the event was used.
    bool rebind_event(const SDL_Event& e);

    // Frontend hotkeys: true if the key (with these modifiers) was one.
    bool hotkey(const std::string& key, uint8_t mods, bool& fullscreen);

    // ----- Front panel -----

    bool panel_live() const { return state == AppState::Running && sys.hw && !emu_thread.halted(); }
    // Guest time in ms (the device clock): the front panel's waits for the
    // kernel's answer, so a host running slower than real time (a loaded
    // machine, a capture) doesn't make them run out early.
    uint64_t guest_ms() const;
    void eject();
    void insert_disc(const std::string& path);
    void next_disc();
    void press_power();
    void media_event(const frontend::MediaControl::Event& ev);
    // Every frame while a title runs: the buttons' answers.
    void tick_front_panel();

    // A file or folder dropped on the window: an XBE starts, a folder with
    // a default.xbe starts it, another folder joins the library, an XISO
    // boots directly (its default.xbe; "Open XISO..." boots one through the
    // dashboard).
    void dropped(const std::string& path);

    // ----- File pickers -----

    // The desktop's file dialog, or with a controller / in Gaming Mode
    // (where a portal dialog may not show, or not take a gamepad) the
    // built-in browser.  The answer comes back through picked().
    void request_pick(int kind);

    static bool folder_dialog(int kind);

    // ----- Dashboards (media/dashboard.hpp): their sources scanned in the background -----
    std::future<std::vector<systems::xbox::media::FoundDashboard>> dashboard_scan;
    bool dashboard_rescan = false;   // the list changed while a scan ran
    void scan_dashboards();
    void poll_dashboards();

    void picked(int kind, const std::string& path);

    // ----- Controller menu -----

    void toggle_quick_menu();

    // The menu, the settings or the browser came over the running title:
    // pause it (resumed when they are all closed, unless the user paused it).
    // Never during networked play: the title keeps running behind them.
    void pause_for_ui();
};

// Settings' Convert to qcow2 (app.cpp).
void poll_hdd_convert(App& app);

// The scripted UI test's actions and checks over the app (ui_script.hpp).
struct ScriptHost : frontend::UiScriptHost {
    App& app;
    explicit ScriptHost(App& a) : app(a) {}
    bool run(const frontend::UiScriptLine& l, bool first, std::string& detail) override;
};
