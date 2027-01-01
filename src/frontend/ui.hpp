#pragma once
// ---------------------------------------------------------------------------
// ui.hpp — the frontend's ImGui panels: the title library (start screen),
// the bar over a running title, and the settings window.  They draw from
// UiState and report what the user asked for in UiState::act; main.cpp
// owns the emulator, SDL and Vulkan and acts on it.
// ---------------------------------------------------------------------------

#include "frontend/compat_report.hpp"
#include "frontend/file_browser.hpp"
#include "frontend/input_tools.hpp"
#include "frontend/library.hpp"
#include "frontend/network.hpp"
#include "frontend/settings.hpp"
#include "frontend/title_db.hpp"
#include "frontend/title_icons.hpp"
#include "systems/microsoft/xbox/media/dashboard.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace frontend {

// Waiting for the next host input to bind (captured by main.cpp's event
// loop): a pad control's slot, or a hotkey.
struct RebindRequest {
    bool active = false;
    bool hotkey = false;
    int  target = 0;     // PadTarget, or the HotkeyAction
    int  slot = 0;       // the binding's slot (hotkeys: 0 primary, 1 alternative)
    uint8_t mods_peak = 0;   // hotkeys: the modifiers held so far (a modifiers-only chord on release)
    bool sbc = false;        // a Steel Battalion panel button's key (target: its SBC_* bit)
};

// The scripted UI test's next click (frontend/ui_script.hpp): the widget
// with this id consumes it when it is drawn and enabled, and sets done.
struct ScriptClick {
    std::string id;
    bool done = false;
};
ScriptClick& script_click();

// The settings panel's sections, in the order of its section list.
enum class SettingsSection : int {
    Library, Patches, Display, Audio, Input, Hotkeys, Console, Drives, DashboardBios, Network, Interface, Emulation,
};
// group: the heading of the group the section starts (nullptr: none).
// summary: what the section holds (the footer, while its name is pointed
// at or focused).
struct SettingsSectionName { SettingsSection section; const char* name; const char* group; const char* summary; };
inline constexpr SettingsSectionName kSettingsSections[] = {
    {SettingsSection::Library, "Library", "Games", "The folders the library looks in for your titles."},
    {SettingsSection::Patches, "Patches", nullptr,
     "Title updates, and community game patches: how each category applies, sources and import."},
    {SettingsSection::Display, "Display", "Play", "How the picture is shown on this screen: presets and custom CRT looks."},
    {SettingsSection::Audio, "Audio", nullptr,
     "Output device, volume, the sound in the background, speakers and the console's audio mode."},
    {SettingsSection::Input, "Input", nullptr, "Controller ports, mouse and stick tuning, and the button bindings."},
    {SettingsSection::Hotkeys, "Hotkeys", nullptr, "Xermu's keyboard shortcuts."},
    {SettingsSection::Console, "Console", "Console",
     "What the emulated console tells games: AV pack, video standard and modes, language, game region."},
    {SettingsSection::Drives, "Drives", nullptr,
     "The DVD drive's disc, fast disc loading, the hard disk and the hard disk folder."},
    {SettingsSection::DashboardBios, "Dashboard & BIOS", nullptr,
     "The dashboard a hard disk gets and where your dashboards are; the BIOS files for BIOS starts."},
    {SettingsSection::Network, "Network", nullptr, "Going online, your console's EEPROM, and Insignia."},
    {SettingsSection::Interface, "Interface", "Xermu",
     "UI scale, text size, pausing in the background, the FPS overlay, the log window and logging."},
    {SettingsSection::Emulation, "Emulation", nullptr,
     "RAM size, render scale, the push buffer parser, device threads and input recording."},
};
inline constexpr int kSettingsSectionCount = int(sizeof kSettingsSections / sizeof kSettingsSections[0]);
static_assert([] {
    for (int i = 0; i < kSettingsSectionCount; ++i)
        if (int(kSettingsSections[i].section) != i) return false;
    return true;
}(), "kSettingsSections follows SettingsSection's order");
// The section whose name starts with `name` (any case: "dashboard",
// "Patches"), -1 if none.
inline int settings_section_from_name(std::string_view name) {
    if (name.empty()) return -1;
    for (int i = 0; i < kSettingsSectionCount; ++i) {
        const std::string_view n = kSettingsSections[i].name;
        bool match = name.size() <= n.size();
        for (size_t k = 0; match && k < name.size(); ++k)
            match = (name[k] | 0x20) == (n[k] | 0x20);
        if (match) return i;
    }
    return -1;
}

struct UiState {
    // ---- Model (set by main.cpp every frame) ----
    Settings*                       settings = nullptr;
    const std::vector<TitleEntry>*  library = nullptr;
    const titles::Database*         titles = nullptr;  // fetched title names
    TitleIcons*                     icons = nullptr;   // the titles' images, in the atlas
    uint64_t                        icon_texture = 0;  // the atlas (ImTextureID); 0 none
    std::vector<TitleEntry>         recent;            // resolved Settings::recent (gone ones: available false)
    // After a scan (main.cpp): library folders and recent titles no longer
    // on disk; the library offers to remove them until dismissed.
    struct StaleView {
        std::vector<std::string> dirs, recent;
        bool dismissed = false;
        bool any() const { return !dirs.empty() || !recent.empty(); }
    } stale;
    // A library scan running in the background (main.cpp copies its
    // progress here every frame): a progress bar over the list.
    struct LibraryScanView {
        bool active = false;
        int  done = 0, total = 0, found = 0;
        std::string current;
    } scan;
    // The dashboards in Settings::dashboards (main.cpp scans them in the
    // background when the list changes): for the sources list and the choice.
    struct DashboardsView {
        std::vector<systems::xbox::media::FoundDashboard> found;
        bool scanning = false;
    } dashboards;
    // A title in a solid archive unpacking into the disc cache before its
    // first start (main.cpp): a modal progress window with a Cancel button.
    struct UnpackView {
        bool active = false;
        std::string title;
        uint64_t done = 0, total = 0;   // bytes of the archive file read
    } unpack;
    // A disc slow to read converting before its first start (App::start_convert):
    // a modal progress window with a Cancel button.
    struct ConvertView {
        bool active = false;
        bool writing = false;            // converting (false: finding the disc)
        std::string title, format;       // format: "CCI", "CSO", "XISO"
        uint64_t done = 0, total = 0;    // image bytes
        double mb_per_s = 0;
        bool replaces = false;           // a title is running: it stops for this one
    } convert;
    // The conversion cache, for the settings: its use in bytes, its folder.
    uint64_t    convert_cache_used = 0;
    std::string convert_cache_dir;
    bool library_over_title = false;   // the library shows over the running title (paused unless networked play)
    // Networked play (frontend/netplay.hpp): the library and the settings
    // do not pause the title, Pause is off, the fairness settings are locked.
    bool networked_play = false;
    bool netplay_badge_shown = false;   // the badge was drawn (draw_overlay), for the scripted test
    // The settings the running title started with (Restart-class settings
    // that differ are pending: settings_class.hpp); nullptr: no title.
    const Settings* started_with = nullptr;
    // What Restart builds the machine from when it is not what is in
    // effect (a relaunch into another title: the session's); nullptr: it is.
    const Settings* restart_with = nullptr;
    // The settings in effect (with the title's per-game ones): `settings`
    // is the global ones while the window shows "All games" for a title.
    const Settings* effective = nullptr;
    // Per-game settings (profiles.hpp): the title they are for (0: none,
    // the switch is hidden), the window's switch, and the settings that have
    // a per-game value (settings_class.hpp ids: the user's, the shipped).
    // online: only the presentation ones apply (networked play).
    struct ProfileView {
        uint32_t title_id = 0;
        std::string title;
        bool this_game = false;
        bool online = false;
        std::vector<std::string> own, shipped;
        bool has(const std::vector<std::string>& v, std::string_view id) const {
            for (const std::string& s : v) if (s == id) return true;
            return false;
        }
    } profile;
    bool        running = false;                       // a title is loaded
    bool        halted = false;
    bool        paused = false;
    bool        menu_paused = false;                   // paused only while a menu is open
    bool        mouse_captured = false;
    std::string title;                                 // running title
    std::string status;                                // last status line
    const std::vector<std::string>* log = nullptr;
    std::vector<std::string> gamepads;                 // host gamepad names, connection order
    device::usb::XboxPadInput pad_preview[device::usb::XBOX_PAD_PORTS];
    bool        port_connected[device::usb::XBOX_PAD_PORTS] = {};
    bool        device_threads_env = false;            // XERMU_DEVICE_THREADS overrides
    bool        record_input_env = false;              // XERMU_INPUT_RECORD overrides
    bool        port_devices_env = false;              // XERMU_PORT_DEVICES overrides
    std::string port_devices_env_value;                // its value (the devices shown)
    bool        pusher_env = false;                    // XERMU_PUSHER overrides
    int         board_running = -1;                    // the running machine's board (systems::xbox::Board), -1: none
    bool        network_env = false;                   // XERMU_NET overrides
    bool        title_updates_env = false;             // XERMU_TITLE_UPDATES overrides
    std::string network_env_value, title_updates_env_value;   // their values
    NetStatusView net_status;                          // the running machine's network
    InputToolsView input_tools;                        // recording, replay, frame advance (App::input_tools_to_ui)
    // Save states (App::states_to_ui): the slots' lines, the hotkeys' slot,
    // and whether this machine can save and load (an HLE boot, not halted;
    // the core says why not when it refuses).
    struct StateSlotsView {
        std::vector<std::string> labels;   // "Slot 1: 2027-01-01 14:05" / "Slot 2: empty"
        int  slot = 1;
        bool usable = false;
        bool busy = false;                 // a save on its way
        std::vector<std::string> snapshots;   // the rolling snapshots, newest guest time first (snapshot_label)
    } state_slots;
    std::string snapshot_use;                          // the rolling snapshots' use ("" no title: snapshot_use_text)
    bool        snapshot_cli = false;                  // --snapshot-every / --snapshot-keep override the settings
    bool        modified_xbe = false;                  // the running title's XBE fails its digests
    std::string modified_xbe_detail;
    std::vector<std::string> extra_boots;              // other boot options (labels)
    float       host_fps = 0;                          // overlay: frames presented per second
    float       emu_speed = 0;                         // overlay: device clock / wall clock (1 = full speed)
    // Overlay activity (share of the wall time, MB/s): the emulation
    // thread busy, the GPU's submissions, the APU's frames; disc reads, hard
    // disk reads and writes.
    float       cpu_load = 0, gpu_load = 0, apu_load = 0;
    float       dvd_mbs = 0, hdd_read_mbs = 0, hdd_write_mbs = 0;
    bool        gamepad_mode = false;                  // the last input came from a gamepad
    bool        gaming_mode = false;                   // Steam Gaming Mode (frontend/host_env.hpp)
    std::string log_file_path;                         // the log file written now ("" none)
    std::string log_file_default;                      // xermu.log next to xermu.ini ("" no settings dir)
    float       ui_scale = 1.0f;                       // in effect (Settings::ui_scale, main.cpp set_ui_scale)
    // The console's front panel (frontend/media.hpp), while a title runs.
    bool        tray_open = false;                     // the SMC's tray state
    bool        tray_busy = false;                     // a button press waits for the kernel
    std::string next_disc;                             // "Disc 2 of 3" next; "" no disc set
    bool        power_pending = false;                 // the power button waits for the shutdown
    bool        power_no_answer = false;               // ask: force-stop or keep waiting
    bool        no_av_pack = false;                    // AV pack "none": no picture
    std::string video_standard_now;                    // the running machine's (resolved) standard label, "" none
    bool        network_on = false;                    // the network is or will be connected (fast disc: off)
    int         fast_disc_effect = -1;                 // the running machine's IDE timing: 1 instant, 0 accurate, -1 none
    // A title waits for the renderer's pipeline builds (a cold driver shader
    // cache: the first start, or after a driver update): their progress
    // 0..1, and the seconds they have taken so far.  -1: not waiting.
    float       shader_progress = -1;
    float       shader_seconds = 0;

    // Compatibility reports (compat_report.hpp; main.cpp sets these): the
    // host and Xermu's version, the running title's file and kernel, the
    // last screenshot, the folder for the request files.
    report::CompatReport report_base;
    std::string running_path, running_kernel, last_screenshot, report_dir;

    // ---- UI state ----
    char  search[128] = {};
    int   selected = 0;
    bool  focus_search = true;
    bool  show_settings = false;
    // The restart confirmation (draw_restart_confirm): asked for by the
    // Restart items, the hotkey, "Restart now"; only a confirmed restart
    // sets act.restart.
    bool  confirm_restart = false;
    float settings_rect[4] = {};                       // the settings window as last drawn: x, y, w, h
    float settings_alpha = 1.0f;                       // and its background's opacity
    int   settings_section = 0;                        // the section shown (SettingsSection)
    int   settings_section_pick = -1;                  // a section to show once (SettingsSection), -1 none
    EepromSummary eeprom;                              // Network section: the EEPROM chosen
    std::string   eeprom_checked_for;                  // the paths it describes
    char          mac_edit[24] = {};                   // Network section: the MAC address being typed
    std::string   mac_edit_for;                        // the setting it was last synced from
    RebindRequest rebind;
    char  folder_input[512] = {};
    char  dashboard_input[512] = {};
    std::string hdd_dir_default;   // the hard disk folder when the setting is empty
    bool  hdd_convert_delete = false;  // Convert to qcow2: delete the raw image once the copy is verified
    float hdd_convert_progress = -1;   // the conversion's progress 0-1 while it runs (app.cpp), else -1
    // Short notices in a corner (controller plugged in, screenshot saved).
    struct Toast { std::string text; double shown_at = -1; };
    std::vector<Toast> toasts;
    // Channels the host audio device can be used with (app.cpp sets it:
    // 0 no device, 2 stereo, 6 or more 5.1 possible).
    int   audio_device_channels = 2;
    // A modal error (boot failed, title halted) until dismissed.
    std::string error_title, error_text;
    // The controller menu (Guide, or Back + Start): the running bar's and
    // the library's actions in big buttons, reachable with a gamepad.
    bool  show_quick_menu = false;
    int   lib_sort_col = -1;                           // the library's sort (library_columns.hpp LibCol; -1 none)
    bool  lib_sort_desc = false;
    std::string lib_first;                             // the Library section's first title's path, as sorted
    std::string lib_first_patches;                     // its Patches cell ("off": none on; "": none available)
    bool  patches_db_dirty = false;                    // the patch folder changed (import): read it again
    bool  show_shortcuts = false;                      // the shortcut list (draw_shortcuts)
    bool  focus_library = false;                       // give the selected title the nav focus once
    // The built-in file browser (controller / Gaming Mode, instead of the
    // desktop's dialog).  `kind` is handed back with the pick (main.cpp's
    // DialogKind).
    struct Browser {
        bool open = false;
        bool folders_only = false;
        bool refocus = false;                          // the listing changed: focus its first row
        int  kind = 0;
        std::string title;
        std::string dir;
        std::vector<std::string> exts;                 // lower case, no dot; empty: all files
        std::vector<BrowserEntry> entries;
        std::vector<std::pair<std::string, std::string>> places;
    } browser;
    // A BIOS start's files (boot_files.hpp): the launch-time search, a hit
    // to confirm, and the guided dialog for what is still missing (roles:
    // BIOS, MCPX ROM, 2BL key).
    struct BootFilesView {
        bool        searching = false;
        bool        open = false;              // the guided dialog
        std::string role_name[3], status[3];
        bool        missing[3] = {};
        std::string unsupported;               // a supplied 4817+ item
        bool        can_start = false;
        bool        setup = false;             // opened from Settings: Close, no start
        std::string ask;                       // "<name> at <path>": use it? (empty: no question)
    } boot_files;
    void open_browser(int kind, std::string title_, std::vector<std::string> exts, bool folders_only,
                      std::string start_dir, std::string home);

    // ---- Requests from this frame (cleared by begin_frame) ----
    struct Actions {
        std::string launch;           // XBE path to start (HLE)
        int  extra_boot = -1;         // index into extra_boots
        bool library = false;         // stop the title, show the library
        bool restart = false;         // confirmed: restart the title (boot it again)
        bool open_xbe = false;        // file dialog
        bool browse_folder = false;   // folder dialog for the library
        bool browse_eeprom = false;   // file dialogs for the EEPROM and its key
        bool browse_eeprom_key = false;
        bool browse_dvd = false;      // file dialog for the DVD drive's disc image
        bool browse_hdd = false;      // dialogs: the hard disk image file, the hard disk folder
        bool browse_hdd_dir = false;
        bool convert_hdd = false;     // convert the raw hard disk image to qcow2
        bool rescan = false;
        bool remove_stale = false;    // drop the library folders and recent titles that are gone
        bool cancel_unpack = false;   // stop unpacking the title from its archive
        bool cancel_convert = false;  // stop converting the title's disc
        bool clear_convert_cache = false;   // remove the conversion cache's images
        bool back_to_title = false;   // close the library over the running title
        bool stop_title = false;      // stop the title (from the library over it)
        bool fullscreen = false;
        bool pause = false;           // toggle pause
        bool menu_pause = false;      // the controller menu's Pause / Resume (after the menu closes)
        bool screenshot = false;
        bool settings_changed = false;
        bool library_changed = false; // folders changed: rescan
        bool titles_changed = false;  // title names fetched or removed: read them, rescan
        bool audio_changed = false;
        bool log_changed = false;     // [log] level: apply the log configuration
        bool open_log_folder = false; // the log file's folder in the desktop's file manager
        bool quit = false;            // close Xermu
        bool eject = false;           // the console's eject button
        bool next_disc = false;       // swap to the next disc of the set
        bool insert_disc = false;     // file dialog: a disc for the drive (tray open, swap, close)
        bool power = false;           // the console's power button
        bool force_stop = false;      // the guest did not power off: stop it
        bool keep_waiting = false;    // the guest did not power off yet: wait again
        bool display_changed = false; // the Display settings changed: new presentation parameters
        bool import_patch_archive = false;   // file dialog: an archive of game patches to import
        bool import_patch_folder = false;    // folder dialog: a folder of game patches to import
        bool browse_dashboard_folder = false;    // dialogs: a dashboard source (folder, archive)
        bool browse_dashboard_archive = false;
        bool dashboards_changed = false;         // the sources changed: scan them again
        bool setup_bios_files = false;   // Settings: the BIOS files dialog, no start
        int  boot_files_pick = -1;    // the guided dialog: choose the file for this role
        bool boot_files_start = false;
        bool boot_files_cancel = false;
        bool boot_found_yes = false;  // the search's hit (BootFilesView::ask): use it, or not
        bool boot_found_no = false;
        int  profile_mode = 0;        // the This game / All games switch: 1 all games, 2 this game
        std::string profile_reset;    // a setting (settings_class.hpp id): back to the all-games value
        uint32_t game_settings = 0;   // the library's Game settings...: this title's (title ID)
        std::string game_settings_title;
        bool record_to = false;       // Record input to...: a file for the next start's recording
        bool replay_pick = false;     // Replay input...: a recording for the next start
        bool record_disarm = false;   // the next start does not record / replay after all
        bool replay_disarm = false;
        bool frame_advance = false;   // frame advance on / off
        bool next_frame = false;      // frame advance: the next frame
        int  state_save = 0;          // save states: save to / load from this slot (0 none)
        int  state_load = 0;
        int  state_slot = 0;          // the hotkeys' slot becomes this one
        int  snapshot_load = 0;       // load the rolling snapshot at this index + 1 (state_slots.snapshots; 0 none)
        int  picked_kind = 0;        // the built-in browser picked picked_path (Browser::kind)
        std::string picked_path;
    } act;

    void begin_frame() { act = Actions{}; }
    std::vector<std::string> notice_history;           // every notice so far (capped), for the scripted test
    void notify(std::string text) {
        if (notice_history.size() >= 256) notice_history.erase(notice_history.begin());
        notice_history.push_back(text);
        if (toasts.size() >= 4) toasts.erase(toasts.begin());
        toasts.push_back({std::move(text)});
    }
    void error(std::string title_, std::string text) { error_title = std::move(title_); error_text = std::move(text); }
    // One-line alerts about the running title (a thread that stopped, files
    // missing on D:), bottom left until dismissed; one per kind a boot.
    struct Alert { std::string kind, text; bool dismissed = false; };
    std::vector<Alert> alerts;
    void alert(const std::string& kind, std::string text) {
        for (Alert& a : alerts)
            if (a.kind == kind) { if (!a.dismissed) a.text = std::move(text); return; }
        alerts.push_back({kind, std::move(text)});
    }
};

void draw_library(UiState& ui);
void draw_running_bar(UiState& ui);
void draw_settings(UiState& ui);
void draw_log_window(UiState& ui);
void draw_overlay(UiState& ui);   // FPS / speed (Settings::show_overlay), paused banner, shader progress
void draw_toasts(UiState& ui);
void draw_alerts(UiState& ui);    // UiState::alerts, bottom left
void draw_error(UiState& ui);     // modal while error_title is set (or power_no_answer)
void draw_quick_menu(UiState& ui);
void draw_file_browser(UiState& ui);
void draw_restart_confirm(UiState& ui);
void draw_unpack(UiState& ui);            // UiState::unpack: the Unpacking window, Cancel
void draw_convert(UiState& ui);           // UiState::convert: the Converting window, Cancel
void draw_boot_files(UiState& ui);        // UiState::boot_files: the search banner, a hit to confirm, the guided dialog
void draw_patches(UiState& ui);           // the per-title game patches window (open_patches), and fetch results
void open_patches(UiState& ui, const TitleEntry& e);
std::string patches_window_summary();
// The page shown in the last tab bar of the settings (the scripted test).
std::string settings_page_shown();   // the open Game patches window's summary line, "" when closed
void draw_report(UiState& ui);            // the Report compatibility dialog (open_report)
void open_report(UiState& ui, const TitleEntry& e);
void draw_shortcuts(UiState& ui);         // the shortcut list (the Shortcuts hotkey, "?"; the menus)   // modal while confirm_restart is set (and a title runs)

// The settings window's place: over a visible title the right 65 % of the
// window, full height, translucent; else the whole window, opaque.
struct SettingsLayout { float x, y, w, h, bg_alpha; };
// min_w: the narrowest it gets (a small window at a large UI scale).
inline constexpr float kSettingsSideShare = 0.65f;   // of the window's width, over a title
inline constexpr float kSettingsSideAlpha = 0.85f;   // its background's opacity there
inline SettingsLayout settings_layout(float work_x, float work_y, float work_w, float work_h, bool title_visible,
                                      float min_w) {
    if (!title_visible) return {work_x, work_y, work_w, work_h, 1.0f};
    const float side = work_w * kSettingsSideShare;
    const float w = work_w < min_w ? work_w : (side > min_w ? side : min_w);
    return {work_x + work_w - w, work_y, w, work_h, kSettingsSideAlpha};
}

} // namespace frontend
