// ui.cpp — the frontend's ImGui panels (see ui.hpp).
#include "xermu_version.h"
#include "frontend/ui.hpp"
#include "frontend/network.hpp"
#include "frontend/log_config.hpp"
#include "frontend/host_env.hpp"
#include "frontend/display_options.hpp"
#include "frontend/paths.hpp"
#include "frontend/patch_db.hpp"
#include "vfs/vfs.hpp"
#include "frontend/settings_class.hpp"

#include "imgui.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>

namespace frontend {

ScriptClick& script_click() {
    static ScriptClick c;
    return c;
}

namespace {
// The scripted test's click (frontend/ui_script.hpp) on the widget `id`
// ("menu:Eject", "bar:Eject", "power:Force stop", "settings:AV pack=None"),
// if it is drawn and enabled now.
bool scripted(const std::string& id, bool enabled = true) {
    ScriptClick& c = script_click();
    if (!enabled || c.id.empty() || c.id != id) return false;
    c.id.clear();
    c.done = true;
    return true;
}
}  // namespace


namespace {

const ImVec4 kDim(0.55f, 0.55f, 0.6f, 1.0f);
const ImVec4 kAccent(0.45f, 0.85f, 0.45f, 1.0f);
const ImVec4 kWarn(1.0f, 0.6f, 0.2f, 1.0f);
const ImVec4 kGone(0.38f, 0.38f, 0.42f, 1.0f);   // a title or folder no longer on disk: darker than kDim

// Starts a title from the list (not one whose file is gone: its tooltip
// says so).
void launch(UiState& ui, const TitleEntry& e) {
    if (e.available) ui.act.launch = e.path;
}

// Layout pixels at the UI scale (the font is loaded at 13 px x scale).
float px(float v) { return v * ImGui::GetFontSize() / 13.0f; }

// The list the library shows: section headers and titles.
struct Row {
    const TitleEntry* entry = nullptr;   // nullptr: header
    const char*       header = nullptr;
};

std::vector<Row> build_rows(const UiState& ui) {
    std::vector<Row> rows;
    const std::string_view q = ui.search;
    const auto& lib = *ui.library;
    std::vector<const TitleEntry*> recent;
    for (const TitleEntry& e : ui.recent)
        if (title_matches(e, q)) recent.push_back(&e);
    if (!recent.empty()) {
        rows.push_back({nullptr, "Recent"});
        for (const TitleEntry* e : recent) rows.push_back({e, nullptr});
    }
    std::vector<int> all = filter_titles(lib, q);
    if (!all.empty()) {
        rows.push_back({nullptr, "Library"});
        for (int i : all) rows.push_back({&lib[size_t(i)], nullptr});
    }
    return rows;
}

int search_callback(ImGuiInputTextCallbackData* d) {
    auto* ui = static_cast<UiState*>(d->UserData);
    if (d->EventFlag == ImGuiInputTextFlags_CallbackHistory) {
        if (d->EventKey == ImGuiKey_UpArrow) ui->selected -= 1;
        else if (d->EventKey == ImGuiKey_DownArrow) ui->selected += 1;
    } else if (d->EventFlag == ImGuiInputTextFlags_CallbackEdit) {
        ui->selected = 0;   // first match
    }
    return 0;
}

void help_marker(const char* text) {
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    ImGui::SetItemTooltip("%s", text);
}

constexpr const char* kPauseOffTip = "Pause is off during network play: the other players' games keep running.";
constexpr const char* kLockedTip = "Locked during network play for fairness: every player runs the console's "
                                   "original timing and speed.";

// Around a setting's control (settings_class.hpp): read-only while
// networked play locks it (with the reason on hover).
bool begin_setting(const UiState& ui, const char* id) {
    const SettingInfo* info = setting_info(id);
    const bool locked = info && info->fairness_locked && ui.networked_play;
    ImGui::BeginDisabled(locked);
    return locked;
}
void end_setting(bool locked) {
    ImGui::EndDisabled();
    if (locked && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", kLockedTip);
}

// After a setting's control (and its help marker): when it takes effect,
// on the same line if it fits.  Restart settings changed since the running
// title started are marked in the warning colour.
// The note after a setting's control (setting_note), nullptr if none.
const char* setting_note_text(const UiState& ui, const char* id, ImVec4& col) {
    const SettingInfo* info = setting_info(id);
    if (!info) return nullptr;
    const char* text = nullptr;
    col = kDim;
    if (info->fairness_locked && ui.networked_play) {
        text = "locked during network play";
        col = kWarn;
    } else if (info->cls == SettingClass::Restart) {
        const bool pending = ui.started_with && info->differs(*ui.started_with, *ui.settings);
        text = pending ? "changed: applies after restart" : "applies after restart";
        if (pending) col = kWarn;
    } else if (info->cls == SettingClass::XermuRestart) {
        text = "applies when Xermu starts";
    }
    return text;
}

// The width setting_note takes on the line (0 if none).
float setting_note_width(const UiState& ui, const char* id) {
    ImVec4 col;
    const char* text = setting_note_text(ui, id, col);
    return text ? ImGui::GetStyle().ItemSpacing.x + ImGui::CalcTextSize(text).x : 0.0f;
}

void setting_note(const UiState& ui, const char* id) {
    ImVec4 col;
    const char* text = setting_note_text(ui, id, col);
    if (!text) return;
    const SettingInfo* info = setting_info(id);
    ImGui::SameLine();
    if (ImGui::GetContentRegionAvail().x < ImGui::CalcTextSize(text).x) ImGui::NewLine();
    ImGui::TextColored(col, "%s", text);
    if (info->fairness_locked && ui.networked_play) ImGui::SetItemTooltip("%s", kLockedTip);
}

// A binding cell: click to rebind, right-click for more.
bool binding_button(UiState& ui, InputSource& src, bool hotkey, int target, int slot, float width) {
    bool changed = false;
    const bool waiting = ui.rebind.active && ui.rebind.hotkey == hotkey && ui.rebind.target == target &&
                         ui.rebind.slot == slot;
    std::string label = waiting ? "press..." : (src.empty() ? "-" : source_label(src));
    label += "##b";
    if (waiting) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    if (ImGui::Button(label.c_str(), ImVec2(width, 0))) {
        ui.rebind = {true, hotkey, target, slot};
    }
    if (waiting) ImGui::PopStyleColor();
    ImGui::SetItemTooltip(waiting ? "Press a key, mouse button or gamepad control (Esc cancels)"
                                  : "Click to rebind; right-click (a controller's Y) for mouse axes or to clear");
    if (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false)) ImGui::OpenPopup("ctx");
    if (ImGui::BeginPopupContextItem("ctx")) {
        if (ImGui::MenuItem("Clear")) { src = InputSource{}; changed = true; }
        if (!hotkey) {
            ImGui::Separator();
            struct Opt { const char* name; InputSource s; };
            const Opt opts[] = {
                {"Mouse X+ (right)", InputSource::mouse_axis(0, +1)},
                {"Mouse X- (left)", InputSource::mouse_axis(0, -1)},
                {"Mouse Y- (up)", InputSource::mouse_axis(1, -1)},
                {"Mouse Y+ (down)", InputSource::mouse_axis(1, +1)},
                {"Wheel up", InputSource::mouse_wheel(+1)},
                {"Wheel down", InputSource::mouse_wheel(-1)},
            };
            for (const Opt& o : opts)
                if (ImGui::MenuItem(o.name)) { src = o.s; changed = true; }
        }
        ImGui::EndPopup();
    }
    return changed;
}

// The hard disk of BIOS and guest-kernel boots: the persistent disk
// (qcow2 or raw), one in RAM, or an image file; and the hard disk folder.
void hard_disk_settings(UiState& ui) {
    frontend::Settings& s = *ui.settings;
    // A path field takes what its button, (?) and the note leave.
    auto path_width = [&](const char* note) {
        const ImGuiStyle& st = ImGui::GetStyle();
        const float rest = ImGui::CalcTextSize("Browse...").x + st.FramePadding.x * 2 + st.ItemSpacing.x * 2 +
                           ImGui::CalcTextSize("(?)").x + setting_note_width(ui, note);
        ImGui::SetNextItemWidth(std::max(ImGui::GetContentRegionAvail().x - rest, px(160)));
    };
    static const char* const kinds[] = {"Persistent disk (qcow2)", "Persistent disk (raw)", "In memory", "Image file"};
    const int kind = s.hdd_image.empty() ? (s.hdd_raw ? 1 : 0) : s.hdd_image == ":memory:" ? 2 : 3;
    auto choose = [&](int k) {
        if (k == 3) { ui.act.browse_hdd = true; return; }   // set when a file is picked
        s.hdd_image = k == 2 ? ":memory:" : "";
        if (k < 2) s.hdd_raw = k == 1;
        ui.act.settings_changed = true;
    };
    for (int i = 0; i < 4; ++i)
        if (scripted(std::string("settings:Hard disk=") + kinds[i]) && i != kind) choose(i);
    ImGui::SetNextItemWidth(px(240));
    if (ImGui::BeginCombo("Hard disk", kinds[kind])) {
        for (int i = 0; i < 4; ++i)
            if (ImGui::Selectable(kinds[i], i == kind) && (i != kind || i == 3)) choose(i);
        ImGui::EndCombo();
    }
    help_marker("The hard disk of BIOS and guest-kernel boots.  Persistent: retail_disk.qcow2 in the hard disk "
                "folder (holds only what was written; qemu-img opens it too), or retail_disk.img (raw, sparse "
                "where the file system allows); made and formatted on first boot.  An older retail_disk.img "
                "stays in use while there is no retail_disk.qcow2.  In memory: a fresh disk each start, "
                "dropped at exit.  Image file: a raw or qcow2 image of yours, written in place (a path that "
                "does not exist gets a new formatted disk).  Applies when a title starts; --hdd and "
                "--hdd-format on the command line override it.");
    setting_note(ui, "hdd");
    if (kind == 3) {
        char path[1024];
        snprintf(path, sizeof path, "%s", s.hdd_image.c_str());
        path_width("hdd");
        if (ImGui::InputTextWithHint("##hdd", "Hard disk image (.qcow2, .img)", path, sizeof path) && path[0]) {
            s.hdd_image = path;
            ui.act.settings_changed = true;
        }
        ImGui::SameLine();
        ImGui::PushID("hdd");
        if (ImGui::Button("Browse...")) ui.act.browse_hdd = true;
        ImGui::PopID();
    }
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", s.hdd_dir.c_str());
    path_width("hdd_dir");
    const std::string hint = "Hard disk folder: " + ui.hdd_dir_default;
    if (ImGui::InputTextWithHint("##hdd_dir", hint.c_str(), dir, sizeof dir)) {
        s.hdd_dir = dir;
        ui.act.settings_changed = true;
    }
    ImGui::SameLine();
    ImGui::PushID("hdd_dir");
    if (ImGui::Button("Browse...")) ui.act.browse_hdd_dir = true;
    ImGui::PopID();
    help_marker("Where the hard disk lives: the HLE's C:, E: ... folders (Partition1-5) and the persistent "
                "disks.  Empty: the per-user default shown.  Applies when a title starts; --hdd-dir on the "
                "command line overrides it.");
    setting_note(ui, "hdd_dir");
}

// Dashboard sources (folders, archives) with what each holds, and the
// dashboard a hard disk without one gets.
void tab_dashboards(UiState& ui) {
    namespace media = systems::xbox::media;
    Settings& s = *ui.settings;
    const auto& found = ui.dashboards.found;
    ImGui::SeparatorText("Dashboards");
    int remove = -1, up = -1;
    for (size_t i = 0; i < s.dashboards.size(); ++i) {
        ImGui::PushID(int(i));
        if (ImGui::SmallButton("Remove")) remove = int(i);
        ImGui::SameLine();
        ImGui::BeginDisabled(i == 0);
        if (ImGui::SmallButton("Up")) up = int(i);
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextUnformatted(s.dashboards[i].c_str());
        ImGui::SameLine();
        std::string versions;
        for (const media::FoundDashboard& d : found)
            if (d.source == i) versions += (versions.empty() ? "" : ", ") + media::dashboard_label(d.version);
        if (ui.dashboards.scanning) ImGui::TextColored(kDim, "(looking...)");
        else if (versions.empty()) ImGui::TextColored(kWarn, "(no dashboard found)");
        else ImGui::TextColored(kDim, "(%s)", versions.c_str());
        ImGui::PopID();
    }
    if (s.dashboards.empty()) ImGui::TextColored(kDim, "None: titles that reboot into the dashboard stop there.");
    if (remove >= 0) s.dashboards.erase(s.dashboards.begin() + remove);
    if (up > 0) std::swap(s.dashboards[size_t(up)], s.dashboards[size_t(up) - 1]);
    ImGui::SetNextItemWidth(-px(300));
    const bool enter = ImGui::InputTextWithHint("##dashboard", "Folder or archive (a.zip!/inner.zip for nested ones)",
                                                ui.dashboard_input, sizeof ui.dashboard_input,
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    ImGui::PushID("dashboards");
    bool added = false;
    if ((ImGui::Button("Add") || enter) && ui.dashboard_input[0]) {
        if (std::find(s.dashboards.begin(), s.dashboards.end(), ui.dashboard_input) == s.dashboards.end())
            s.dashboards.emplace_back(ui.dashboard_input);
        ui.dashboard_input[0] = 0;
        added = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Folder...")) ui.act.browse_dashboard_folder = true;
    ImGui::SameLine();
    if (ImGui::Button("Archive...")) ui.act.browse_dashboard_archive = true;
    ImGui::PopID();
    if (remove >= 0 || up > 0 || added) ui.act.settings_changed = ui.act.dashboards_changed = true;
    help_marker("Folders and archives with your dashboards (xboxdash.xbe and the files beside it), "
                "searched in this order.  An archive inside an archive is not opened: name it as "
                "outer.zip!/inner.zip.  A hard disk without a dashboard gets the one chosen below "
                "when a title starts; one already there is never replaced.  --dashboard on the "
                "command line overrides the list.");

    const int chosen = media::pick_dashboard(found, s.dashboard, 0);
    const int best = media::pick_dashboard(found, "", 0);
    auto label = [&](int i) {
        const media::FoundDashboard& d = found[size_t(i)];
        return media::dashboard_label(d.version) + "  " + d.xbe;
    };
    const std::string highest = best < 0 ? std::string("Highest version") : "Highest version (" + label(best) + ")";
    const std::string preview = s.dashboard.empty() || chosen < 0 ? highest : label(chosen);
    ImGui::SetNextItemWidth(-px(160));
    if (ImGui::BeginCombo("Dashboard", preview.c_str())) {
        if (ImGui::Selectable(highest.c_str(), s.dashboard.empty())) { s.dashboard.clear(); ui.act.settings_changed = true; }
        for (int i = 0; i < int(found.size()); ++i)
            if (ImGui::Selectable(label(i).c_str(), !s.dashboard.empty() && i == chosen)) {
                s.dashboard = found[size_t(i)].xbe;
                ui.act.settings_changed = true;
            }
        ImGui::EndCombo();
    }
    help_marker("The dashboard a new hard disk gets (and any whose system partition has none): the "
                "versions are those the dashboards show themselves.");
}

void tab_general(UiState& ui) {
    Settings& s = *ui.settings;

    ImGui::SeparatorText("Library folders");
    int remove = -1;
    for (size_t i = 0; i < s.library_dirs.size(); ++i) {
        ImGui::PushID(int(i));
        if (ImGui::SmallButton("Remove")) remove = int(i);
        ImGui::SameLine();
        const bool gone = std::find(ui.stale.dirs.begin(), ui.stale.dirs.end(), s.library_dirs[i]) != ui.stale.dirs.end();
        if (gone) {
            ImGui::TextColored(kGone, "%s", s.library_dirs[i].c_str());
            ImGui::SameLine();
            ImGui::TextColored(kWarn, "(not found)");
        } else {
            ImGui::TextUnformatted(s.library_dirs[i].c_str());
        }
        ImGui::PopID();
    }
    if (s.library_dirs.empty()) ImGui::TextColored(kDim, "No folders yet: add one that holds your titles.");
    if (remove >= 0) {
        s.library_dirs.erase(s.library_dirs.begin() + remove);
        ui.act.settings_changed = ui.act.library_changed = true;
    }
    ImGui::SetNextItemWidth(-px(160));
    const bool enter = ImGui::InputTextWithHint("##folder", "Folder path", ui.folder_input, sizeof ui.folder_input,
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if ((ImGui::Button("Add") || enter) && ui.folder_input[0]) {
        std::string dir = ui.folder_input;
        if (std::find(s.library_dirs.begin(), s.library_dirs.end(), dir) == s.library_dirs.end())
            s.library_dirs.push_back(dir);
        ui.folder_input[0] = 0;
        ui.act.settings_changed = ui.act.library_changed = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Browse...")) ui.act.browse_folder = true;

    tab_dashboards(ui);

    ImGui::SeparatorText("System");
    ImGui::TextUnformatted("RAM");
    for (int mb : kRamSizesMb) {
        ImGui::SameLine();
        char label[16];
        snprintf(label, sizeof label, "%d MB", mb);
        ImGui::BeginDisabled(!ram_size_supported(mb));
        if (ImGui::RadioButton(label, s.ram_mb == mb)) { s.ram_mb = mb; ui.act.settings_changed = true; }
        ImGui::EndDisabled();
    }
    help_marker("64 MB as a retail Xbox, 128 MB as a development kit, 256 MB as an upgraded "
                "unit (titles flagged for 64 MB still see 64 MB).  Applies when a title starts.");
    setting_note(ui, "ram_mb");

    ImGui::SetNextItemWidth(px(160));
    const char* scales[] = {"1x (native)", "2x", "3x", "4x"};
    int scale = std::clamp(s.render_scale, 1, kMaxRenderScale) - 1;
    if (ImGui::Combo("Render scale", &scale, scales, kMaxRenderScale)) {
        s.render_scale = scale + 1;
        ui.act.settings_changed = true;
    }
    help_marker("Internal render-target pixels per Xbox pixel.  Applies when Xermu starts.  Not visible "
                "yet: the picture is shown from the frame buffer in RAM, at the console's resolution.  "
                "The picture's size in the window is the Display settings' (Presentation).");
    setting_note(ui, "render_scale");

    ImGui::BeginDisabled(ui.pusher_env);
    ImGui::SetNextItemWidth(px(160));
    {
        const char* modes[] = {"Auto (measured)", "CPU", "GPU"};
        const char* names[] = {"auto", "cpu", "gpu"};
        int m = s.pusher == "cpu" ? 1 : s.pusher == "gpu" ? 2 : 0;
        if (ImGui::Combo("Push buffer parser", &m, modes, 3)) {
            s.pusher = names[m];
            ui.act.settings_changed = true;
        }
    }
    ImGui::EndDisabled();
    help_marker(ui.pusher_env ? "Set by XERMU_PUSHER in the environment."
                              : "Where the NV2A's command stream is parsed: on the CPU, or on the GPU in a "
                                "compute shader (the same parser either way, the same picture).  Auto measures "
                                "both on the running title and keeps the faster.  Applies when a title starts.");
    setting_note(ui, "pusher");

    ImGui::BeginDisabled(ui.device_threads_env);
    if (ImGui::Checkbox("Device threads", &s.device_threads)) ui.act.settings_changed = true;
    ImGui::EndDisabled();
    help_marker(ui.device_threads_env ? "Set by XERMU_DEVICE_THREADS in the environment."
                                      : "Emulate devices (audio, ...) on their own threads; off is "
                                        "deterministic.  Applies when a title starts.");
    setting_note(ui, "device_threads");

    ImGui::BeginDisabled(ui.record_input_env);
    if (ImGui::Checkbox("Record controller input", &s.record_input)) ui.act.settings_changed = true;
    ImGui::EndDisabled();
    help_marker(ui.record_input_env ? "Set by XERMU_INPUT_RECORD in the environment."
                                    : "Write controller 1's input, stamped with the guest time, to a script "
                                      "xermu_capture replays (--input-script): one new file per title start, "
                                      "in perf/input of Xermu's data folder.  Runs the title with device "
                                      "threads off (deterministic).  Applies when a title starts.");
    setting_note(ui, "record_input");

    char dvd[1024];
    snprintf(dvd, sizeof dvd, "%s", s.dvd_path.c_str());
    {   // The path takes what the buttons, (?) and the note leave.
        const ImGuiStyle& st = ImGui::GetStyle();
        auto button_w = [&](const char* label) { return ImGui::CalcTextSize(label).x + st.FramePadding.x * 2 + st.ItemSpacing.x; };
        const float rest = button_w("Browse...") + button_w("Eject") + st.ItemSpacing.x + ImGui::CalcTextSize("(?)").x +
                           setting_note_width(ui, "dvd");
        ImGui::SetNextItemWidth(std::max(ImGui::GetContentRegionAvail().x - rest, px(160)));
    }
    if (ImGui::InputTextWithHint("##dvd", "DVD drive: disc image (.iso), BIOS / kernel boots", dvd, sizeof dvd)) {
        s.dvd_path = dvd;
        ui.act.settings_changed = true;
    }
    ImGui::SameLine();
    ImGui::PushID("dvd");
    if (ImGui::Button("Browse...")) ui.act.browse_dvd = true;
    ImGui::SameLine();
    ImGui::BeginDisabled(s.dvd_path.empty());
    if (ImGui::Button("Eject")) { s.dvd_path.clear(); ui.act.settings_changed = true; }
    ImGui::EndDisabled();
    ImGui::PopID();
    help_marker("An Xbox disc image (XISO or full dump) or other ISO in the emulated DVD drive, read "
                "by a BIOS or guest-kernel boot; also a disc or game folder in an archive (zip, 7z, "
                "rar, ...).  HLE boots read the title's folder as D:.  Applies when a title starts; "
                "--dvd on the command line overrides it.");
    setting_note(ui, "dvd");
    hard_disk_settings(ui);
    if (ImGui::Button("Set up BIOS files...") || scripted("settings:Set up BIOS files")) ui.act.setup_bios_files = true;
    help_marker("The BIOS image, MCPX boot ROM and 2BL key a BIOS start uses: what Xermu has, a search of "
                "your folders and other emulators' folders, and files to choose.  A BIOS start that lacks "
                "one opens this by itself.");
    if (ImGui::Checkbox("Use found BIOS files without asking", &s.use_found_bios_files)) ui.act.settings_changed = true;
    help_marker("A BIOS start that lacks its BIOS, MCPX boot ROM or 2BL key looks for your copies in your "
                "folders and other emulators' folders.  Off: it asks before using one it found.");

    {
        int pack = std::max(av_pack_index(s.av_pack), 0);
        ImGui::SetNextItemWidth(px(240));
        for (int i = 0; i < kAvPackCount; ++i)
            if (scripted(std::string("settings:AV pack=") + kAvPacks[i].label) && i != pack) {
                s.av_pack = kAvPacks[i].id;
                ui.act.settings_changed = ui.act.av_pack_changed = true;
            }
        if (ImGui::BeginCombo("AV pack", kAvPacks[pack].label)) {
            for (int i = 0; i < kAvPackCount; ++i)
                if (ImGui::Selectable(kAvPacks[i].label, i == pack) && i != pack) {
                    s.av_pack = kAvPacks[i].id;
                    ui.act.settings_changed = ui.act.av_pack_changed = true;
                }
            ImGui::EndCombo();
        }
        help_marker("The cable in the console's AV port.  The kernel and the dashboard offer video modes by it: "
                    "480p, 720p and 1080i only with HDTV (480p also with VGA), interlaced SDTV with the others; "
                    "none shows no picture.  Applies when a title starts; changed while one runs it is a "
                    "cable swap: the title keeps its video mode until it restarts.");
        // The video standard (the EEPROM's factory setting) and PAL 60 Hz.
        {
            int vs = std::max(video_standard_index(s.video_standard), 0);
            for (int i = 0; i < kVideoStandardCount; ++i)
                if (scripted(std::string("settings:Video standard=") + kVideoStandards[i].label) && i != vs) {
                    s.video_standard = kVideoStandards[i].id;
                    ui.act.settings_changed = true;
                    vs = i;
                }
            // Auto shows what it resolved to in the running machine ("Auto (NTSC-M)").
            std::string shown = kVideoStandards[vs].label;
            if (vs == 0 && !ui.video_standard_now.empty()) shown += " (" + ui.video_standard_now + ")";
            ImGui::SetNextItemWidth(px(240));
            if (ImGui::BeginCombo("Video standard", shown.c_str())) {
                for (int i = 0; i < kVideoStandardCount; ++i)
                    if (ImGui::Selectable(kVideoStandards[i].label, i == vs) && i != vs) {
                        s.video_standard = kVideoStandards[i].id;
                        ui.act.settings_changed = true;
                    }
                ImGui::EndCombo();
            }
            help_marker("The console's video standard, which games read (NTSC-M North America, NTSC-J Japan, PAL-I "
                        "Europe, PAL-M Brazil).  Auto: the imported console EEPROM's, else NTSC-M.  It is not the "
                        "game region.  Applies when a title starts.");
            setting_note(ui, "video_standard");
            // PAL 60 Hz: only with PAL-I (chosen, or what Auto resolved to).
            const bool pal_i = s.video_standard == "pal-i" || (vs == 0 && ui.video_standard_now == "PAL-I");
            if (pal_i) {
                if (scripted("settings:PAL 60 Hz")) { s.pal60 = !s.pal60; ui.act.settings_changed = true; }
                if (ImGui::Checkbox("PAL 60 Hz", &s.pal60)) ui.act.settings_changed = true;
                help_marker("Lets PAL games that offer it run at 60 Hz (the dashboard's PAL 60 setting).  Off with "
                            "Auto keeps the EEPROM's own choice.  Applies when a title starts.");
                setting_note(ui, "pal60");
            }
        }
        // HDTV modes: the EEPROM's VideoFlags, as the dashboard's Video settings set them.
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Video modes");
        for (const VideoModeChoice& m : kVideoModes) {
            ImGui::SameLine();
            bool on = (s.video_modes & m.flag) != 0;
            const bool click = scripted(std::string("settings:Video modes=") + m.label);
            if (click) on = !on;
            if (ImGui::Checkbox(m.label, &on) || click) {
                s.video_modes = on ? (s.video_modes | m.flag) : (s.video_modes & ~m.flag);
                ui.act.settings_changed = true;
            }
        }
        ImGui::SameLine();
        if (scripted("settings:Override EEPROM")) { s.video_override = !s.video_override; ui.act.settings_changed = true; }
        if (ImGui::Checkbox("Override EEPROM", &s.video_override)) ui.act.settings_changed = true;
        help_marker("The console's video settings (the dashboard's 480p / 720p / 1080i / widescreen), written into "
                    "the EEPROM when a title starts.  The kernel offers the HD modes only with an HDTV AV pack "
                    "(480p also with VGA).  A choice the dashboard saved in the EEPROM wins, unless Override "
                    "EEPROM is on.  Nothing ticked and no override: the EEPROM's own setting.");
        setting_note(ui, "video_modes");
        // Fast disc loading: off while the network is connected (online fairness).
        {
            // Shown at its fair value (off) while the network is on, which
            // keeps the accurate timing anyway (apply_system_settings).
            const bool locked = begin_setting(ui, "fast_disc");
            ImGui::BeginDisabled(ui.network_on);
            bool fast = s.fast_disc && !ui.network_on && !locked;
            const char* label = "Fast disc loading (inaccurate)";
            const bool click = scripted(std::string("settings:") + label, !ui.network_on && !locked);
            if (click) fast = !fast;
            if (ImGui::Checkbox(label, &fast) || click) {
                s.fast_disc = fast;
                ui.act.settings_changed = true;
            }
            ImGui::EndDisabled();
            end_setting(locked);
            if (ui.fast_disc_effect >= 0) {   // what the running title has (set when it started)
                ImGui::SameLine();
                ImGui::TextColored(kDim, ui.fast_disc_effect ? "(running: fast)" : "(running: accurate)");
            }
            help_marker(ui.network_on
                            ? "Loading skips the real disc and hard-disk transfer time, so games load faster than on a "
                              "console; timing-sensitive behaviour may differ.  Off while the network is connected "
                              "(online and system-link play keep the console's timing for everyone)."
                            : "Loading skips the real disc and hard-disk transfer time, so games load faster than on a "
                              "console; timing-sensitive behaviour may differ.  Never used while the network is "
                              "connected (online and system-link play).  Applies when a title starts.");
            setting_note(ui, "fast_disc");
        }
        // The console language (the EEPROM's, as the dashboard sets it).
        {
            int li = std::max(language_index(s.language), 0);
            for (int i = 0; i < kLanguageCount; ++i)
                if (scripted(std::string("settings:Language=") + kLanguages[i].label) && i != li) {
                    s.language = kLanguages[i].id;
                    ui.act.settings_changed = true;
                    li = i;
                }
            ImGui::SetNextItemWidth(px(240));
            if (ImGui::BeginCombo("Language", kLanguages[li].label)) {
                for (int i = 0; i < kLanguageCount; ++i)
                    if (ImGui::Selectable(kLanguages[i].label, i == li) && i != li) {
                        s.language = kLanguages[i].id;
                        ui.act.settings_changed = true;
                    }
                ImGui::EndCombo();
            }
            help_marker("The console's language, as the dashboard sets it; titles that offer it show their text in "
                        "it.  Auto: the imported console EEPROM's, else English.  A language a title saves "
                        "since wins.  Applies when a title starts.");
            setting_note(ui, "language");
        }
        if (scripted("settings:Game region follows the title")) {
            s.region_follow_title = !s.region_follow_title;
            ui.act.settings_changed = true;
        }
        if (ImGui::Checkbox("Game region follows the title", &s.region_follow_title)) ui.act.settings_changed = true;
        help_marker("A console has one game region (North America, Japan or the rest of the world) and never "
                    "switches.  With this on, a title that does not allow the console's region is told one it "
                    "allows.  HLE mode only; the guest kernels read the region from the EEPROM.  Applies when "
                    "a title starts.");
        setting_note(ui, "region_follow_title");
    }

    ImGui::SeparatorText("Display");
    {
        // Host-side presentation (gpu/present_params.hpp): changes apply at once.
        auto changed = [&] { ui.act.settings_changed = ui.act.display_changed = true; };
        const auto* cur = display_choice(kPresentPresets, s.display_preset);
        for (int i = 0; i < kPresentPresetsInUi; ++i)
            if (scripted(std::string("settings:Display=") + kPresentPresets[i].label) && kPresentPresets[i].value != s.display_preset) {
                s.display_preset = kPresentPresets[i].value;
                changed();
            }
        ImGui::SetNextItemWidth(px(240));
        if (ImGui::BeginCombo("Presentation", cur->label)) {
            for (int i = 0; i < kPresentPresetsInUi; ++i)
                if (ImGui::Selectable(kPresentPresets[i].label, kPresentPresets[i].value == s.display_preset) &&
                    kPresentPresets[i].value != s.display_preset) {
                    s.display_preset = kPresentPresets[i].value;
                    changed();
                }
            ImGui::EndCombo();
        }
        help_marker("How the console's picture is shown on this screen (never seen by the game).  Faithful: the "
                    "right display aspect and pixel shape, sharp scaling.  "
                    "Authentic: Faithful plus the look of the AV pack's cable and a CRT television (approximations).  "
                    "Custom: the settings under Advanced.");
        if (s.display_preset == systems::xbox::PresentPreset::Custom) {
            ImGui::SetNextItemOpen(true, ImGuiCond_FirstUseEver);
            if (ImGui::TreeNode("Advanced")) {
                systems::xbox::PresentParams& c = s.display_custom;
                auto combo = [&](const char* label, auto& table, auto& value) {
                    const std::string id = std::string("settings:") + label + "=";
                    for (const auto& ch : table)
                        if (scripted(id + ch.label)) { value = ch.value; changed(); }
                    ImGui::SetNextItemWidth(px(240));
                    if (ImGui::BeginCombo(label, display_choice(table, value)->label)) {
                        for (const auto& ch : table)
                            if (ImGui::Selectable(ch.label, ch.value == value) && ch.value != value) { value = ch.value; changed(); }
                        ImGui::EndCombo();
                    }
                };
                auto slider = [&](const char* label, float& v, float lo, float hi) {
                    ImGui::SetNextItemWidth(px(240));
                    if (ImGui::SliderFloat(label, &v, lo, hi, "%.2f")) changed();
                };
                auto check = [&](const char* label, bool& v) {
                    if (scripted(std::string("settings:") + label)) { v = !v; changed(); }
                    if (ImGui::Checkbox(label, &v)) changed();
                };
                // The monitor model sets the CRT knobs below at once.
                systems::xbox::MonitorPreset m = c.monitor;
                combo("Monitor", kMonitorPresets, m);
                if (m != c.monitor) c = systems::xbox::apply_monitor(c, m);
                combo("Aspect", kAspectModes, c.aspect);
                check("Pixel aspect correction", c.par_correct);
                slider("Overscan", c.overscan, 0.0f, 0.15f);
                combo("Scaling", kScaleFilters, c.scaling);
                combo("Cable", kCableLooks, c.cable);
                check("Cable softness and bleed", c.cable_effects);
                slider("Luma bandwidth", c.luma_bandwidth, 0.25f, 1.0f);
                slider("Chroma bleed", c.chroma_bleed, 0.0f, 1.0f);
                combo("Flicker filter", kFlickerModes, c.flicker);
                help_marker("Not applied yet: the picture has no flicker filter, whatever is chosen here.");
                if (c.flicker == systems::xbox::FlickerMode::Forced) {
                    int lv = c.flicker_level;
                    ImGui::SetNextItemWidth(px(240));
                    if (ImGui::SliderInt("Flicker level", &lv, 0, 5)) { c.flicker_level = uint8_t(lv); changed(); }
                }
                combo("Interlace", kInterlaceModes, c.interlace);
                combo("Colour space", kColorSpaces, c.color_space);
                slider("Gamma", c.gamma, 2.2f, 2.5f);
                check("Video levels (16-235)", c.video_levels);
                slider("Scanlines", c.scanline_strength, 0.0f, 1.0f);
                slider("Scanline gap", c.scanline_gap, 0.0f, 1.0f);
                combo("Mask", kMaskTypes, c.mask);
                slider("Mask strength", c.mask_strength, 0.0f, 1.0f);
                slider("Bloom", c.bloom, 0.0f, 1.0f);
                slider("Curvature", c.curvature, 0.0f, 1.0f);
                slider("Vignette", c.vignette, 0.0f, 1.0f);
                if (ImGui::Button("Reset to Faithful")) { c = systems::xbox::present_params_for(systems::xbox::PresentPreset::Faithful); changed(); }
                ImGui::TreePop();
            }
        }
    }

    ImGui::SeparatorText("Audio");
    ImGui::SetNextItemWidth(px(240));
    char dev[128];
    snprintf(dev, sizeof dev, "%s", s.audio_device.c_str());
    if (ImGui::InputTextWithHint("Output device", "System default", dev, sizeof dev)) {
        s.audio_device = dev;
        ui.act.settings_changed = ui.act.audio_changed = true;
    }
    ImGui::SetNextItemWidth(px(240));
    if (ImGui::SliderInt("Volume", &s.audio_volume, 0, 100, "%d%%")) ui.act.settings_changed = ui.act.audio_changed = true;
    ImGui::SameLine();
    if (ImGui::Checkbox("Mute", &s.audio_muted)) ui.act.settings_changed = ui.act.audio_changed = true;
    {
        // The window in the background: keep, lower or mute the volume.
        const char* ids[] = {"keep", "lower", "mute"};
        const char* labels[] = {"Keep the volume", "Lower it", "Mute"};
        int cur = 0;
        for (int i = 0; i < 3; ++i)
            if (s.audio_background == ids[i]) cur = i;
        for (int i = 0; i < 3; ++i)
            if (scripted(std::string("settings:In the background=") + labels[i]) && i != cur) {
                s.audio_background = ids[i];
                ui.act.settings_changed = ui.act.audio_changed = true;
                cur = i;
            }
        ImGui::SetNextItemWidth(px(160));
        if (ImGui::Combo("In the background", &cur, labels, 3)) {
            s.audio_background = ids[cur];
            ui.act.settings_changed = ui.act.audio_changed = true;
        }
        help_marker("The volume while Xermu's window has no focus or is minimised: as it is, a quarter of it, "
                    "or muted.  Applies at once.");
    }
    {
        // Only what the device can service: 5.1 needs six channels.
        const bool can51 = ui.audio_device_channels >= 6;
        const bool is51 = s.audio_output_51 && can51;
        ImGui::SetNextItemWidth(px(160));
        if (ImGui::BeginCombo("Speakers", is51 ? "5.1" : "Stereo")) {
            if (ImGui::Selectable("Stereo", !is51) && s.audio_output_51) {
                s.audio_output_51 = false;
                ui.act.settings_changed = ui.act.audio_changed = true;
            }
            if (ImGui::Selectable("5.1", is51, can51 ? 0 : ImGuiSelectableFlags_Disabled) && !s.audio_output_51) {
                s.audio_output_51 = true;
                ui.act.settings_changed = ui.act.audio_changed = true;
            }
            if (!can51 && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("This output device offers %d channels; 5.1 needs six.",
                                  ui.audio_device_channels);
            ImGui::EndCombo();
        }
        char tip[400];
        snprintf(tip, sizeof tip, "%s%s",
                 "Stereo or 5.1 speakers on the output device; 5.1 is offered only when the device has six "
                 "channels.  Whatever the console audio mode, the title is heard: stereo titles on the front "
                 "pair, 5.1 mixes downmixed for stereo speakers.",
                 s.audio_output_51 && !can51 ? "  (5.1 is kept for when a 5.1 device is back: stereo now.)" : "");
        help_marker(tip);
        const char* modes[] = {"Stereo", "Surround", "Dolby Digital"};
        ImGui::SetNextItemWidth(px(160));
        if (ImGui::Combo("Console audio mode", &s.audio_mode, modes, 3)) ui.act.settings_changed = true;
        help_marker("The emulated console's audio setting, which titles read.  Stereo leaves the EEPROM's "
                    "own setting.  Surround and Dolby Digital: the console's encoder program needs data Xermu "
                    "doesn't have, so Xermu plays the title's own 5.1 mix instead (DirectSound titles).  Applies when a title starts.");
        setting_note(ui, "audio_mode");
    }

    ImGui::SeparatorText("Interface");
    {
        static const int kScales[] = {0, 100, 125, 150, 175, 200, 250, 300};
        const char* names[] = {"Auto", "100%", "125%", "150%", "175%", "200%", "250%", "300%"};
        static_assert(std::size(names) == std::size(kScales));
        int cur = 0;
        for (int i = 0; i < int(std::size(kScales)); ++i)
            if (s.ui_scale == kScales[i]) cur = i;
        for (int i = 0; i < int(std::size(kScales)); ++i)
            if (scripted(std::string("settings:UI scale=") + names[i]) && i != cur) {
                cur = i;
                s.ui_scale = kScales[cur];
                ui.act.settings_changed = true;
            }
        ImGui::SetNextItemWidth(px(160));
        if (ImGui::Combo("UI scale", &cur, names, int(std::size(names)))) {
            s.ui_scale = kScales[cur];
            ui.act.settings_changed = true;
        }
        char tip[256];
        snprintf(tip, sizeof tip, "Size of the menus and text (now %.0f%%, with the text size).  Auto follows "
                 "the screen's size: the same in a window as in fullscreen, smaller only if the window gets too "
                 "small.  Applies at once.", ui.ui_scale * 100.0f);
        help_marker(tip);
    }
    {
        static const char* names[] = {"Small", "Normal", "Large", "Huge"};
        static_assert(std::size(names) == frontend::kTextSizes);
        for (int i = 0; i < frontend::kTextSizes; ++i)
            if (scripted(std::string("settings:Text size=") + names[i]) && i != s.text_size) {
                s.text_size = i;
                ui.act.settings_changed = true;
            }
        int cur = std::clamp(s.text_size, 0, frontend::kTextSizes - 1);
        ImGui::SetNextItemWidth(px(160));
        if (ImGui::Combo("Text size", &cur, names, frontend::kTextSizes)) {
            s.text_size = cur;
            ui.act.settings_changed = true;
        }
        help_marker("Larger menus and text for a TV or a handheld, or for reading at a distance.  Small is the "
                    "classic density.  Over the UI scale; applies at once.");
    }

    {
        if (scripted("settings:Pause in the background")) { s.pause_in_background = !s.pause_in_background; ui.act.settings_changed = true; }
        if (ImGui::Checkbox("Pause in the background", &s.pause_in_background)) ui.act.settings_changed = true;
        help_marker("Pause the title while Xermu's window has no focus or is minimised, and go on when it is back.  "
                    "Never during network play: the other players' games keep running.");
    }

    ImGui::SeparatorText("Logging");
    ImGui::SetNextItemWidth(px(160));
    const char* levels[] = {"Default", "Off", "Error", "Warning", "Info", "Debug"};
    static_assert(std::size(levels) == std::size(kLogLevelNames));
    int level = 0;
    for (int i = 0; i < int(std::size(kLogLevelNames)); ++i)
        if (s.log_level == kLogLevelNames[i]) level = i;
    if (ImGui::Combo("Log level", &level, levels, int(std::size(levels)))) {
        s.log_level = kLogLevelNames[level];
        ui.act.settings_changed = ui.act.log_changed = true;
    }
    help_marker(kProductionLogging
                    ? "Default is off.  When on, the log goes to xermu.log next to xermu.ini ([log] file "
                      "in xermu.ini picks another); --debug also shows it on the console."
                    : "Default is debug, on the console only.  Any other choice (Debug too) also writes "
                      "xermu.log next to xermu.ini; [log] file in xermu.ini (or --log-file) picks another file.");
    if (!ui.log_file_path.empty()) {
        ImGui::TextColored(kDim, "Log file:");
        ImGui::SameLine();
        ImGui::TextWrapped("%s", ui.log_file_path.c_str());
        if (ImGui::Button("Open its folder")) ui.act.open_log_folder = true;
    } else {
        ImGui::TextColored(kDim, "No log file is written%s", ui.log_file_default.empty() ? "." : "; with a level chosen:");
        if (!ui.log_file_default.empty()) {
            ImGui::SameLine();
            ImGui::TextWrapped("%s", ui.log_file_default.c_str());
        }
    }
}

// Network: one toggle for the common case, then what going online needs.
void tab_network(UiState& ui) {
    Settings& s = *ui.settings;
    const bool online = s.network_nat;

    ImGui::SeparatorText("Connection");
    ImGui::BeginDisabled(ui.network_env);
    bool nat = s.network_nat;
    if (ImGui::Checkbox("Online (NAT)", &nat)) { s.network_nat = nat; ui.act.settings_changed = true; }
    ImGui::EndDisabled();
    if (ui.network_env) {
        ImGui::SameLine();
        ImGui::TextColored(kDim, "set by the environment (XERMU_NET=%s)", ui.network_env_value.c_str());
    }
    help_marker("Off: no network cable.  Online: the console reaches the internet through Xermu "
                "(DHCP, DNS from this computer, UDP and TCP), as behind a home router; system link to "
                "other consoles is not bridged.");
    setting_note(ui, "network_nat");
    ImGui::TextColored(kDim, "Online, titles run unmodified at real-time speed: patched or sped-up games "
                             "fall out of step with other players.");

    // The guest's network right now.
    if (ui.running) {
        const std::string line = format_net_status(ui.net_status);
        const bool bad = ui.net_status.nat && (!ui.net_status.link_up || !ui.net_status.last_error.empty());
        ImGui::TextColored(bad ? kWarn : (ui.net_status.nat ? kAccent : kDim), "Now: %s", line.c_str());
    }

    ImGui::SeparatorText("Title updates");
    ImGui::BeginDisabled(ui.title_updates_env);
    if (ImGui::RadioButton("Block", !s.title_updates_allow)) { s.title_updates_allow = false; ui.act.settings_changed = true; }
    ImGui::SameLine();
    if (ImGui::RadioButton("Allow", s.title_updates_allow)) { s.title_updates_allow = true; ui.act.settings_changed = true; }
    ImGui::EndDisabled();
    if (ui.title_updates_env) {
        ImGui::SameLine();
        ImGui::TextColored(kDim, "set by the environment (XERMU_TITLE_UPDATES=%s)", ui.title_updates_env_value.c_str());
    }
    help_marker("Block: a title cannot install an update it downloads, and an update already on the hard "
                "disk is not run (nothing is deleted); the disc version runs.  Online services may refuse "
                "sign-in to titles that need an update.  Allow: as a console.");
    setting_note(ui, "title_updates");

    ImGui::SeparatorText("EEPROM");
    auto path_field = [&](const char* label, const char* hint, std::string& value, bool& browse) {
        char buf[512];
        snprintf(buf, sizeof buf, "%s", value.c_str());
        ImGui::SetNextItemWidth(-px(170));
        if (ImGui::InputTextWithHint(label, hint, buf, sizeof buf)) {
            value = buf;
            ui.act.settings_changed = true;
        }
        ImGui::SameLine();
        ImGui::PushID(label);
        if (ImGui::Button("Browse...")) browse = true;
        ImGui::SameLine();
        ImGui::BeginDisabled(value.empty());
        if (ImGui::Button("Clear")) { value.clear(); ui.act.settings_changed = true; }
        ImGui::EndDisabled();
        ImGui::PopID();
    };
    path_field("##eeprom", "eeprom.bin: browse or drop it on the window", s.eeprom_path, ui.act.browse_eeprom);
    path_field("##eeprom_key", "EEPROM key (optional)", s.eeprom_key_path, ui.act.browse_eeprom_key);
    help_marker("Your own BIOS's 16-byte EEPROM key (or a 32-byte key file) decrypts the EEPROM's HDD "
                "key and game region.  Nothing ships with Xermu.");
    setting_note(ui, "eeprom");
    // What the file is (re-read when a path changes).
    const std::string key = s.eeprom_path + '\n' + s.eeprom_key_path;
    if (key != ui.eeprom_checked_for) {
        ui.eeprom = describe_eeprom(s.eeprom_path, s.eeprom_key_path);
        ui.eeprom_checked_for = key;
    }
    const EepromSummary& e = ui.eeprom;
    if (s.eeprom_path.empty()) {
        ImGui::TextColored(online ? kWarn : kDim, "No EEPROM: built-in defaults%s.",
                           online ? " (online services will not know this console)" : "");
    } else if (!e.loaded) {
        ImGui::TextColored(kWarn, "%s", e.error.c_str());
    } else {
        const bool ok = e.factory_ok && e.user_ok;
        ImGui::TextColored(ok ? kAccent : kWarn, "Serial %s  MAC %s  checksums %s, security section %s",
                           e.serial.c_str(), e.mac.c_str(),
                           ok ? "ok" : (!e.factory_ok ? "BAD (factory)" : "BAD (user settings)"), e.security.c_str());
    }

    ImGui::SeparatorText("Insignia");
    ImGui::TextWrapped("Insignia revives Xbox Live for the original Xbox.  It needs your own console's "
                       "EEPROM (above), and its hard disk to sign up; you sign up with Insignia, never in Xermu.");
    ImGui::TextLinkOpenURL("insignia.live", "https://insignia.live/");

    if (ui.modified_xbe && online) {
        ImGui::Spacing();
        ImGui::TextColored(kWarn, "The running title's XBE is modified (%s): other players may see it misbehave.",
                           ui.modified_xbe_detail.c_str());
    }
    if (!ui.running) ImGui::TextColored(kDim, "Applies when a title starts.");
}

void tab_input(UiState& ui) {
    Settings& s = *ui.settings;

    ImGui::SeparatorText("Controller ports");
    static const char* kPortLabels[] = {"Auto", "Keyboard & mouse", "Gamepad 1", "Gamepad 2", "Gamepad 3",
                                        "Gamepad 4", "Unplugged"};
    constexpr int kPortOptions = int(sizeof kPortLabels / sizeof kPortLabels[0]);
    if (ImGui::BeginTable("ports", device::usb::XBOX_PAD_PORTS, ImGuiTableFlags_SizingStretchSame)) {
        for (int p = 0; p < device::usb::XBOX_PAD_PORTS; ++p) {
            ImGui::TableNextColumn();
            ImGui::PushID(p);
            int cur = 0;
            for (int i = 0; i < kPortOptions; ++i)
                if (s.ports[size_t(p)] == kPortSettings[i]) cur = i;
            ImGui::Text("Port %d", p + 1);
            if (ui.running) {
                ImGui::SameLine();
                ImGui::TextColored(ui.port_connected[p] ? kAccent : kDim, ui.port_connected[p] ? "(plugged in)" : "(empty)");
            }
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::Combo("##port", &cur, kPortLabels, kPortOptions)) {
                s.ports[size_t(p)] = kPortSettings[cur];
                ui.act.settings_changed = true;
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::TextColored(kDim, "Auto: port 1 = keyboard/mouse + gamepad 1, port N = gamepad N.");
    if (ui.gamepads.empty()) ImGui::TextColored(kDim, "No gamepads connected.");
    for (size_t i = 0; i < ui.gamepads.size(); ++i)
        ImGui::Text("Gamepad %d: %s", int(i) + 1, ui.gamepads[i].c_str());

    ImGui::SeparatorText("Tuning");
    ImGui::SetNextItemWidth(px(160));
    if (ImGui::SliderFloat("Mouse sensitivity", &s.tuning.mouse_sensitivity, 0.1f, 5.0f, "%.2f")) ui.act.settings_changed = true;
    ImGui::SameLine();
    if (ImGui::Checkbox("Invert mouse Y", &s.tuning.mouse_invert_y)) ui.act.settings_changed = true;
    ImGui::SetNextItemWidth(px(160));
    if (ImGui::SliderFloat("Key smoothing", &s.tuning.stick_smoothing, 0.0f, 0.5f, s.tuning.stick_smoothing > 0 ? "%.2f s" : "off"))
        ui.act.settings_changed = true;
    help_marker("Time for keys and the mouse to sweep a stick from centre to full; off = instant.");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(px(120));
    if (ImGui::SliderFloat("Pad deadzone", &s.tuning.pad_deadzone, 0.0f, 0.5f, "%.2f")) ui.act.settings_changed = true;

    const device::usb::XboxPadInput& p = ui.pad_preview[0];
    ImGui::TextColored(kDim, "Port 1 now: buttons %04X  A %d B %d X %d Y %d  LT %d RT %d  L %d,%d  R %d,%d",
                       p.buttons, p.analog[0], p.analog[1], p.analog[2], p.analog[3], p.analog[6], p.analog[7],
                       p.thumb[0], p.thumb[1], p.thumb[2], p.thumb[3]);

    ImGui::SeparatorText("Bindings");
    if (ImGui::Button("Reset to defaults")) {
        s.bindings = Bindings::defaults();
        ui.act.settings_changed = true;
    }
    ImGui::SameLine();
    ImGui::TextColored(kDim, "Click a cell, then press the input.");
    if (ImGui::BeginTable("bindings", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                         ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0, ImGui::GetContentRegionAvail().y))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Control", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("Primary", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Alternate", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Gamepad", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableHeadersRow();
        for (int t = 0; t < kTargetCount; ++t) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(target_label(PadTarget(t)));
            for (int slot = 0; slot < kSlots; ++slot) {
                ImGui::TableSetColumnIndex(slot + 1);
                ImGui::PushID(t * kSlots + slot);
                if (binding_button(ui, s.bindings.map[size_t(t)][size_t(slot)], false, t, slot, -1))
                    ui.act.settings_changed = true;
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
}

// A hotkey cell: click, then press the chord (modifiers first); right-click clears.
bool chord_button(UiState& ui, KeyChord& chord, int action, int slot, float width) {
    bool changed = false;
    const bool waiting = ui.rebind.active && ui.rebind.hotkey && ui.rebind.target == action && ui.rebind.slot == slot;
    std::string label = waiting ? "press..." : (chord.empty() ? "-" : chord_display(chord));
    label += "##h";
    if (waiting) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    if (ImGui::Button(label.c_str(), ImVec2(width, 0)) ||
        scripted(std::string("hotkey:") + kHotkeyInfo[action].id + (slot ? "_alt" : "")))
        ui.rebind = {true, true, action, slot};
    if (waiting) ImGui::PopStyleColor();
    ImGui::SetItemTooltip(waiting ? "Press a key, with Ctrl / Alt / Shift / %s if you like, or two or more of those "
                                    "alone and let go (Esc cancels)"
                                  : "Click to rebind; right-click (a controller's Y) to clear",
                          host_os() == HostOs::MacOS ? "Cmd" : host_os() == HostOs::Windows ? "Win" : "Super");
    if (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false)) ImGui::OpenPopup("ctx");
    if (ImGui::BeginPopupContextItem("ctx")) {
        if (ImGui::MenuItem("Clear")) { chord = KeyChord{}; changed = true; }
        ImGui::EndPopup();
    }
    return changed;
}

void tab_hotkeys(UiState& ui) {
    Settings& s = *ui.settings;
    ImGui::TextColored(kDim, "Frontend shortcuts; they never reach the title.  Each has a primary and an alternative.");
    if (ImGui::BeginTable("hotkeys", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Primary", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Alternative", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableHeadersRow();
        for (int i = 0; i < kHotkeyCount; ++i) {
            HotkeyBinding& b = s.hotkeys.bindings[size_t(i)];
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(kHotkeyInfo[i].label);
            for (int slot = 0; slot < 2; ++slot) {
                ImGui::TableSetColumnIndex(slot + 1);
                ImGui::PushID(i * 2 + slot);
                if (chord_button(ui, b.slot(slot), i, slot, -1)) ui.act.settings_changed = true;
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Reset hotkeys")) {
        s.hotkeys = Hotkeys{};
        ui.act.settings_changed = true;
    }
}

} // namespace

void draw_library(UiState& ui) {
    const Settings& s = *ui.settings;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("Library", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);

    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(kAccent, "Xermu");
    ImGui::SameLine();
    ImGui::TextDisabled("%s", XERMU_VERSION);
    ImGui::SameLine();
    const float buttons_w = px(330);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - buttons_w);
    // Typing goes to the search box unless another widget is in use.
    // With a gamepad the nav focus stays in the list.
    const bool overlay_open = ui.show_settings || ui.show_quick_menu || ui.browser.open;
    if (ui.focus_search ||
        (!ui.gamepad_mode && !overlay_open && !ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)))
        ImGui::SetKeyboardFocusHere();
    ui.focus_search = false;
    const bool enter = ImGui::InputTextWithHint(
        "##search", "Type to search titles; Enter launches the selection", ui.search, sizeof ui.search,
        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackHistory | ImGuiInputTextFlags_CallbackEdit |
            ImGuiInputTextFlags_EscapeClearsAll,
        search_callback, &ui);
    ImGui::SameLine();
    if (ImGui::Button("Open...")) ui.act.open_xbe = true;
    ImGui::SetItemTooltip("Start an XBE, or a disc image (.iso) through the dashboard");
    ImGui::SameLine();
    if (ImGui::Button("Rescan")) ui.act.rescan = true;
    ImGui::SameLine();
    char settings_label[64];
    snprintf(settings_label, sizeof settings_label, "Settings (%s)###settings", s.hotkeys.shown(HotkeyAction::Settings).c_str());
    if (ImGui::Button(settings_label)) ui.show_settings = !ui.show_settings;
    ImGui::SameLine();
    if (ImGui::Button("?")) ui.show_shortcuts = true;
    ImGui::SetItemTooltip("The shortcuts (%s)", s.hotkeys.shown_both(HotkeyAction::Shortcuts).c_str());

    if (ui.library_over_title) {
        // Networked play: the title keeps running behind the library.
        ImGui::TextColored(kAccent, ui.networked_play ? "%s keeps running (network play)." : "%s is paused.",
                           ui.title.empty() ? "The title" : ui.title.c_str());
        ImGui::SameLine();
        char back[80];
        snprintf(back, sizeof back, "Back to it (%s / Esc)###back", s.hotkeys.shown(HotkeyAction::Library).c_str());
        if (ImGui::Button(back)) ui.act.back_to_title = true;
        ImGui::SameLine();
        if (ImGui::Button("Stop it")) ui.act.stop_title = true;
        ImGui::SameLine();
        ImGui::TextColored(kDim, "Starting another title stops it.");
    }

    if (ui.scan.active) {
        // The scan fills the list in as it goes (archives last: each is
        // opened to find its disc).
        const float frac = ui.scan.total ? float(ui.scan.done) / float(ui.scan.total) : 0.0f;
        char overlay[64];
        if (ui.scan.total) snprintf(overlay, sizeof overlay, "%d / %d", ui.scan.done, ui.scan.total);
        else snprintf(overlay, sizeof overlay, "listing folders...");
        ImGui::ProgressBar(frac, ImVec2(px(160), 0), overlay);
        ImGui::SameLine();
        std::string item = ui.scan.current;
        const size_t slash = item.find_last_of("/\\");
        if (slash != std::string::npos && slash + 1 < item.size()) item = item.substr(slash + 1);
        ImGui::TextColored(kDim, "Scanning the library: %d titles so far  %s", ui.scan.found, item.c_str());
        if (ImGui::IsItemHovered() && !ui.scan.current.empty()) ImGui::SetTooltip("%s", ui.scan.current.c_str());
    }

    // A title unpacking from its archive before its first start.
    if (ui.unpack.active && !ImGui::IsPopupOpen("Unpacking")) ImGui::OpenPopup("Unpacking");
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Unpacking", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        if (!ui.unpack.active) {
            ImGui::CloseCurrentPopup();
        } else {
            ImGui::Text("Starting %s", ui.unpack.title.c_str());
            ImGui::TextColored(kDim, "Decoding the archive up to the game's default.xbe (a solid archive stores it last).");
            ImGui::TextColored(kDim, "First start only: what is decoded stays in the disc cache; the rest follows in the background.");
            const double gb = 1024.0 * 1024.0 * 1024.0;
            char overlay[64];
            if (ui.unpack.total)
                snprintf(overlay, sizeof overlay, "%.2f / %.2f GB", double(ui.unpack.done) / gb, double(ui.unpack.total) / gb);
            else
                snprintf(overlay, sizeof overlay, "opening the archive...");
            const float frac = ui.unpack.total ? float(double(ui.unpack.done) / double(ui.unpack.total)) : 0.0f;
            ImGui::ProgressBar(frac, ImVec2(px(420), 0), overlay);
            if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight))
                ui.act.cancel_unpack = true;
        }
        ImGui::EndPopup();
    }

    if (ui.stale.any() && !ui.stale.dismissed && !ui.scan.active) {
        const size_t nd = ui.stale.dirs.size(), nr = ui.stale.recent.size();
        std::string what;
        if (nd) what = std::to_string(nd) + (nd == 1 ? " library folder" : " library folders");
        if (nd && nr) what += " and ";
        if (nr) what += std::to_string(nr) + (nr == 1 ? " recent title" : " recent titles");
        ImGui::TextColored(kWarn, "%s %s no longer found.", what.c_str(), nd + nr == 1 ? "is" : "are");
        if (ImGui::IsItemHovered()) {
            std::string list;
            for (const std::string& d : ui.stale.dirs) list += d + "\n";
            for (const std::string& r : ui.stale.recent) list += r + "\n";
            ImGui::SetTooltip("%s", list.c_str());
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Remove them")) ui.act.remove_stale = true;
        ImGui::SameLine();
        if (ImGui::SmallButton("Keep")) ui.stale.dismissed = true;
    }

    std::vector<Row> rows = build_rows(ui);
    std::vector<int> selectable;
    for (size_t i = 0; i < rows.size(); ++i)
        if (rows[i].entry) selectable.push_back(int(i));
    const int nsel = int(selectable.size());
    if (nsel) ui.selected = std::clamp(ui.selected, 0, nsel - 1);
    else ui.selected = 0;
    if (enter && nsel) launch(ui, *rows[size_t(selectable[size_t(ui.selected)])].entry);

    const float footer = ImGui::GetFrameHeightWithSpacing() * (ui.extra_boots.empty() ? 1.0f : 2.0f) + 4;
    if (ImGui::BeginTable("titles", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                       ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersOuterH,
                          ImVec2(0, ImGui::GetContentRegionAvail().y - footer))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Title", ImGuiTableColumnFlags_WidthStretch, 2.5f);
        ImGui::TableSetupColumn("Folder", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Title ID", ImGuiTableColumnFlags_WidthFixed, px(80));
        ImGui::TableHeadersRow();
        int sel_index = 0;
        for (size_t i = 0; i < rows.size(); ++i) {
            const Row& r = rows[i];
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            if (!r.entry) {
                ImGui::TextColored(kAccent, "%s", r.header);
                continue;
            }
            const TitleEntry& e = *r.entry;
            const bool sel = sel_index == ui.selected;
            ImGui::PushID(int(i));
            const bool dim = !e.valid || !e.available;
            if (dim) ImGui::PushStyleColor(ImGuiCol_Text, e.available ? kDim : kGone);
            if (sel && ui.focus_library && ui.gamepad_mode && !overlay_open) {
                ImGui::SetKeyboardFocusHere();   // the gamepad's nav starts at the selection
                ui.focus_library = false;
            }
            if (ImGui::Selectable(e.title.c_str(), sel, ImGuiSelectableFlags_SpanAllColumns)) {
                ui.selected = sel_index;
                launch(ui, e);
            }
            if (ui.gamepad_mode && ImGui::IsItemFocused() && ui.selected != sel_index) {
                ui.selected = sel_index;
                ImGui::SetScrollHereY();
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(e.available ? "%s" : "Not found: %s", e.path.c_str());
            if (ImGui::BeginPopupContextItem("title_menu")) {
                if (ImGui::MenuItem("Launch", nullptr, false, e.available)) launch(ui, e);
                if (ImGui::MenuItem("Game patches...")) open_patches(ui, e);
                ImGui::EndPopup();
            }
            if (scripted("library:patches=" + e.title)) open_patches(ui, e);
            if (ImGui::IsItemFocused() && ui.gamepad_mode && !overlay_open && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false))
                open_patches(ui, e);
            if (sel && ImGui::IsWindowAppearing()) ImGui::SetScrollHereY();
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(e.folder.c_str());
            ImGui::TableSetColumnIndex(2);
            if (e.title_id) ImGui::Text("%08X", e.title_id);
            if (dim) ImGui::PopStyleColor();
            ImGui::PopID();
            if (sel && (ImGui::IsKeyPressed(ImGuiKey_UpArrow) || ImGui::IsKeyPressed(ImGuiKey_DownArrow)))
                ImGui::SetScrollHereY();
            ++sel_index;
        }
        if (rows.empty()) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            if (s.library_dirs.empty())
                ImGui::TextColored(kWarn, "No library folders.  Add one under Settings > General, or open an XBE.");
            else if (ui.library->empty() && ui.scan.active)
                ImGui::TextColored(kDim, "Looking for titles in the library folders...");
            else if (ui.library->empty())
                ImGui::TextColored(kWarn, "No XBEs found in the library folders.");
            else
                ImGui::TextColored(kDim, "No title matches \"%s\".", ui.search);
        }
        ImGui::EndTable();
    }

    if (!ui.extra_boots.empty()) {
        ImGui::TextColored(kDim, "Other:");
        for (size_t i = 0; i < ui.extra_boots.size(); ++i) {
            ImGui::SameLine();
            if (ImGui::SmallButton(ui.extra_boots[i].c_str())) ui.act.extra_boot = int(i);
        }
    }
    // The hints and the last status line, in what the Log checkbox leaves:
    // the hints shortened, the status cut with "..." (larger text sizes).
    const float log_w = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize("Log").x;
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float line_end = ImGui::GetContentRegionMax().x - log_w - gap;
    char hint[256];
    if (ui.gamepad_mode)
        snprintf(hint, sizeof hint, "%zu titles  |  D-pad select, A launches  |  hold Back + Start or press Guide: menu  |",
                 ui.library->size());
    else
        snprintf(hint, sizeof hint, "%zu titles  |  Up/Down select, Enter or click launches  |  %s: library  %s: settings  |",
                 ui.library->size(), s.hotkeys.shown(HotkeyAction::Library).c_str(),
                 s.hotkeys.shown(HotkeyAction::Settings).c_str());
    if (ImGui::GetCursorPosX() + ImGui::CalcTextSize(hint).x > line_end)
        snprintf(hint, sizeof hint, "%zu titles  |", ui.library->size());
    ImGui::TextColored(kDim, "%s", hint);
    ImGui::SameLine();
    {
        const float room = line_end - ImGui::GetCursorPosX();
        const std::string& st = ui.status;
        if (ImGui::CalcTextSize(st.c_str()).x <= room) {
            ImGui::TextUnformatted(st.c_str());
        } else if (room > ImGui::CalcTextSize("...").x) {
            // The longest prefix that fits with "..." (binary search).
            const float avail = room - ImGui::CalcTextSize("...").x;
            size_t lo = 0, hi = st.size();
            while (lo < hi) {
                const size_t mid = (lo + hi + 1) / 2;
                if (ImGui::CalcTextSize(st.data(), st.data() + mid).x <= avail) lo = mid; else hi = mid - 1;
            }
            while (lo > 0 && lo < st.size() && (uint8_t(st[lo]) & 0xC0) == 0x80) --lo;   // not inside a UTF-8 sequence
            const std::string cut = st.substr(0, lo) + "...";
            ImGui::TextUnformatted(cut.c_str());
            ImGui::SetItemTooltip("%s", st.c_str());
        }
    }
    ImGui::SameLine(ImGui::GetContentRegionMax().x - log_w);
    bool show_log = ui.settings->show_log;
    if (ImGui::Checkbox("Log", &show_log)) { ui.settings->show_log = show_log; ui.act.settings_changed = true; }
    ImGui::End();
}

void draw_running_bar(UiState& ui) {
    // Playing with a gamepad: the picture stays clear (the controller menu
    // has these); the mouse or a key brings the bar back.
    if (ui.mouse_captured || ui.gamepad_mode || ui.show_quick_menu) return;
    const Hotkeys& h = ui.settings->hotkeys;
    auto key = [&](HotkeyAction a) { return h.shown(a); };
    if (!ImGui::BeginMainMenuBar()) return;
    if (ImGui::MenuItem("Library", key(HotkeyAction::Library).c_str())) ui.act.library = true;
    if (ImGui::MenuItem("Restart...", key(HotkeyAction::Restart).c_str()) || scripted("bar:Restart"))
        ui.confirm_restart = true;
    if (ImGui::MenuItem("Settings", key(HotkeyAction::Settings).c_str(), ui.show_settings)) ui.show_settings = !ui.show_settings;
    if (!ui.halted) {
        // Networked play: no pause (the other players' consoles keep going).
        const bool can_pause = !ui.networked_play || ui.paused;
        if (ImGui::MenuItem(ui.paused ? "Resume" : "Pause", key(HotkeyAction::Pause).c_str(), false, can_pause) ||
            scripted("bar:Pause", can_pause))
            ui.act.pause = true;
        if (!can_pause && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s", kPauseOffTip);
    }
    if (ImGui::MenuItem("Screenshot", key(HotkeyAction::Screenshot).c_str())) ui.act.screenshot = true;
    if (!ui.halted && (ImGui::MenuItem(ui.tray_open ? "Close tray" : "Eject", key(HotkeyAction::Eject).c_str(), false, !ui.tray_busy) ||
                       scripted(ui.tray_open ? "bar:Close tray" : "bar:Eject", !ui.tray_busy)))
        ui.act.eject = true;
    if (ImGui::MenuItem("Fullscreen", key(HotkeyAction::Fullscreen).c_str())) ui.act.fullscreen = true;
    if (ImGui::MenuItem("FPS", key(HotkeyAction::Overlay).c_str(), ui.settings->show_overlay)) {
        ui.settings->show_overlay = !ui.settings->show_overlay;
        ui.act.settings_changed = true;
    }
    if (ImGui::MenuItem("Log", nullptr, ui.settings->show_log)) {
        ui.settings->show_log = !ui.settings->show_log;
        ui.act.settings_changed = true;
    }
    if (ImGui::MenuItem("?", key(HotkeyAction::Shortcuts).c_str(), ui.show_shortcuts)) ui.show_shortcuts = !ui.show_shortcuts;
    ImGui::SetItemTooltip("The shortcuts");
    ImGui::Separator();
    ImGui::TextColored(kAccent, "%s", ui.title.c_str());
    if (ui.halted) {
        ImGui::SameLine();
        ImGui::TextColored(kWarn, "%s", ui.status.c_str());
    } else if (ui.paused) {
        ImGui::SameLine();
        ImGui::TextColored(kWarn, "Paused (%s resumes)", key(HotkeyAction::Pause).c_str());
    } else if (ui.networked_play) {
        ImGui::SameLine();
        ImGui::TextColored(kAccent, "Network play");
    } else {
        ImGui::SameLine();
        ImGui::TextColored(kDim, "Click the game to capture the mouse; %s releases it", key(HotkeyAction::ReleaseMouse).c_str());
    }
    ImGui::EndMainMenuBar();
}

// ----- Game patches (frontend/patch_db.hpp) -----

namespace {

namespace pdb = frontend::patches;

struct PatchUi {
    pdb::Database db;
    bool          loaded = false;
    pdb::Fetcher  fetcher;
    std::string   status;
    // The per-title window.
    bool          open = false;
    bool          focus = false;
    TitleEntry    entry;
    std::vector<uint8_t> xbe;
    std::string   xbe_name, xbe_note;
    std::vector<pdb::Candidate> cands;
    std::vector<std::string>    checks;   // per candidate: "" matches, else why not
    std::vector<int>            check_ok; // 1 applies, 0 does not, -1 not checked
    std::vector<pdb::Enabled>   enabled;
};

PatchUi& pui() {
    static PatchUi p;
    return p;
}

void patches_reload(PatchUi& p) {
    p.db = pdb::scan();
    p.enabled = pdb::load_enabled(p.db.dir);
    p.loaded = true;
}

int enabled_index(const PatchUi& p, const std::string& rel, uint32_t title_id) {
    for (size_t i = 0; i < p.enabled.size(); ++i)
        if (p.enabled[i].path == rel && (!p.enabled[i].title_id || !title_id || p.enabled[i].title_id == title_id)) return int(i);
    return -1;
}

void patches_save(PatchUi& p, UiState& ui) {
    std::string err;
    if (!pdb::save_enabled(p.db.dir, p.enabled, err)) ui.notify("Patches: " + err);
}

void patches_check(PatchUi& p) {
    p.checks.assign(p.cands.size(), "");
    p.check_ok.assign(p.cands.size(), -1);
    if (p.xbe.empty()) return;
    for (size_t i = 0; i < p.cands.size(); ++i) {
        const pdb::PatchEntry& e = p.db.patches[size_t(p.cands[i].index)];
        const int k = enabled_index(p, e.rel, p.entry.title_id);
        const pdb::Enabled how = k >= 0 ? p.enabled[size_t(k)] : pdb::Enabled{};
        const xbe::patches::ApplyResult r = pdb::try_patch(p.db, e, p.xbe, p.xbe_name, how);
        p.check_ok[i] = r.applied ? 1 : 0;
        p.checks[i] = r.message;
    }
}

void patches_open_for(UiState& ui, const TitleEntry& e) {
    PatchUi& p = pui();
    if (!p.loaded) patches_reload(p);
    p.open = true;
    p.focus = true;
    p.entry = e;
    std::string err;
    if (pdb::read_title_xbe(e.path, p.xbe, err)) {
        const std::string ext = vfs::extension(e.path);
        p.xbe_name = ext == ".xbe" || ext == ".XBE" ? vfs::filename(e.path) : "default.xbe";
        char b[96];
        snprintf(b, sizeof b, "XBE CRC32 %08X, %zu bytes", xbe::patches::crc32(p.xbe.data(), p.xbe.size()), p.xbe.size());
        p.xbe_note = b;
        if (!p.entry.title_id) p.entry.title_id = xbe::patches::xbe_title_id(p.xbe);
    } else {
        p.xbe.clear();
        p.xbe_name = "default.xbe";
        p.xbe_note = err + ": the patches are checked when the title starts.";
    }
    p.cands = pdb::for_title(p.db, p.entry.title_id, p.entry.title, p.xbe.empty() ? nullptr : &p.xbe);
    patches_check(p);
    (void)ui;
}

const char* format_name(xbe::patches::Format f) {
    switch (f) {
    case xbe::patches::Format::Jmp: return "JMP";
    case xbe::patches::Format::Ips: return "IPS";
    case xbe::patches::Format::Bps: return "BPS";
    default: return "?";
    }
}

void patch_tooltip(const PatchUi& p, const pdb::PatchEntry& e) {
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(px(520));
    ImGui::Text("%s  {%s}  %s", e.game.c_str(), e.kind.c_str(), e.region.c_str());
    ImGui::Text("Author: %s", e.author.empty() ? "not named" : e.author.c_str());
    if (!e.notes.empty()) ImGui::TextColored(kWarn, "Notes: %s", e.notes.c_str());
    if (e.title_id) ImGui::Text("Title ID %08X", e.title_id);
    if (e.crc) ImGui::Text("%s CRC32 %08X", e.fmt == xbe::patches::Format::Bps ? "Source" : "XBE", *e.crc);
    for (const pdb::SourceState& s : p.db.sources)
        if (s.id == e.source) {
            ImGui::Separator();
            ImGui::Text("Source: %s", s.name.c_str());
            if (!s.url.empty()) ImGui::TextColored(kDim, "%s", s.url.c_str());
            if (!s.commit.empty()) ImGui::TextColored(kDim, "commit %s, fetched %s", s.commit.c_str(), s.fetched.c_str());
            ImGui::Text("License: %s", s.license.c_str());
            if (!s.license_note.empty()) ImGui::TextColored(kDim, "%s", s.license_note.c_str());
        }
    ImGui::TextColored(kDim, "%s", e.rel.c_str());
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

void tab_patches(UiState& ui) {
    PatchUi& p = pui();
    if (!p.loaded || ui.patches_db_dirty) { patches_reload(p); ui.patches_db_dirty = false; }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kDim, "Community patches (widescreen, 720p, 480p, frame rate, fixes) applied to a title's XBE as it "
                             "starts, never to the file. They are their authors' work and come without a license: Xermu "
                             "ships none; fetch or import them for your own use. Off while the network is on. "
                             "Enable them per title: right-click a title in the library (gamepad: X).");
    ImGui::PopTextWrapPos();
    ImGui::Text("Folder: %s", p.db.dir.c_str());
    if (ui.network_on) ImGui::TextColored(kWarn, "The network is on: patches are not applied.");
    ImGui::Separator();
    ImGui::TextColored(kAccent, "Sources");
    if (ImGui::BeginTable("psrc", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("License", ImGuiTableColumnFlags_WidthStretch, 0.8f);
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("##act", ImGuiTableColumnFlags_WidthFixed, px(150));
        ImGui::TableHeadersRow();
        std::vector<std::string> shown;
        auto row = [&](const std::string& id, const std::string& name, const std::string& license, const std::string& note,
                       const std::string& url, const pdb::KnownSource* known) {
            const pdb::SourceState* st = nullptr;
            for (const pdb::SourceState& s : p.db.sources) if (s.id == id) st = &s;
            ImGui::PushID(id.c_str());
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(name.c_str());
            if (ImGui::IsItemHovered() && (!url.empty() || !note.empty())) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(px(480));
                if (!url.empty()) ImGui::TextUnformatted(url.c_str());
                if (!note.empty()) ImGui::TextColored(kDim, "%s", note.c_str());
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(license.c_str());
            ImGui::TableSetColumnIndex(2);
            const bool fetching = p.fetcher.running() && p.fetcher.source_id() == id;
            if (fetching) ImGui::TextColored(kAccent, "fetching...");
            else if (st) ImGui::Text("%d patches%s%s", st->patches, st->commit.empty() ? "" : ", ", st->commit.substr(0, 10).c_str());
            else ImGui::TextColored(kDim, "not fetched");
            ImGui::TableSetColumnIndex(3);
            if (known) {
                ImGui::BeginDisabled(p.fetcher.running());
                if (ImGui::SmallButton(st ? "Update" : "Fetch") || scripted("patches:fetch=" + id, !p.fetcher.running())) {
                    p.fetcher.start(p.db.dir, *known);
                    p.status = std::string("Fetching ") + known->name + " with git...";
                }
                ImGui::EndDisabled();
                ImGui::SetItemTooltip("Downloads it with git (a shallow clone) into the patch folder");
            }
            if (st) {
                if (known) ImGui::SameLine();
                ImGui::BeginDisabled(fetching);
                if (ImGui::SmallButton("Remove")) {
                    std::string err;
                    pdb::remove_source(p.db.dir, id, err);
                    ui.patches_db_dirty = true;
                }
                ImGui::EndDisabled();
            }
            ImGui::PopID();
            shown.push_back(id);
        };
        for (const pdb::KnownSource& k : pdb::known_sources()) row(k.id, k.name, k.license, k.license_note, k.url, &k);
        for (const pdb::SourceState& s : p.db.sources)
            if (std::find(shown.begin(), shown.end(), s.id) == shown.end()) row(s.id, s.name, s.license, s.license_note, s.url, nullptr);
        ImGui::EndTable();
    }
    if (ImGui::Button("Import archive...") || scripted("patches:import archive")) ui.act.import_patch_archive = true;
    ImGui::SetItemTooltip("A .zip / .7z you downloaded (e.g. a repository's \"Download ZIP\"): its .jmp, .ips and .bps files are copied");
    ImGui::SameLine();
    if (ImGui::Button("Import folder...") || scripted("patches:import folder")) ui.act.import_patch_folder = true;
    ImGui::SameLine();
    if (ImGui::Button("Rescan##patches")) ui.patches_db_dirty = true;
    if (!p.status.empty()) ImGui::TextColored(kDim, "%s", p.status.c_str());

    ImGui::Separator();
    ImGui::TextColored(kAccent, "Enabled (%zu)", p.enabled.size());
    int remove = -1;
    for (size_t i = 0; i < p.enabled.size(); ++i) {
        ImGui::PushID(int(i));
        if (ImGui::SmallButton("Remove")) remove = int(i);
        ImGui::SameLine();
        const pdb::Enabled& e = p.enabled[i];
        const size_t slash = e.path.find_last_of('/');
        if (e.title_id) ImGui::Text("%08X  %s", e.title_id, e.path.substr(slash == std::string::npos ? 0 : slash + 1).c_str());
        else ImGui::Text("%s", e.path.substr(slash == std::string::npos ? 0 : slash + 1).c_str());
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", xbe::patches::format_enabled(e).c_str());
        ImGui::PopID();
    }
    if (remove >= 0) {
        p.enabled.erase(p.enabled.begin() + remove);
        patches_save(p, ui);
    }
}

} // namespace

void open_patches(UiState& ui, const TitleEntry& e) { patches_open_for(ui, e); }

void draw_patches(UiState& ui) {
    PatchUi& p = pui();
    bool ok = false;
    std::string msg;
    if (p.fetcher.take_result(ok, msg)) {
        p.status = msg;
        ui.notify(ok ? "Patches fetched: " + msg : "Patch fetch failed: " + msg);
        ui.patches_db_dirty = true;
    }
    if (ui.patches_db_dirty && p.open) {
        patches_reload(p);
        ui.patches_db_dirty = false;
        patches_open_for(ui, p.entry);
    }
    if (!p.open) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(vp->WorkSize.x * 0.9f, px(900)), std::min(vp->WorkSize.y * 0.85f, px(560))), ImGuiCond_Appearing);
    if (p.focus) { ImGui::SetNextWindowFocus(); p.focus = false; }
    ImGui::SetNextWindowBgAlpha(1.0f);   // over the library: no rows showing through
    char title[192];
    snprintf(title, sizeof title, "Patches: %s###patches", p.entry.title.c_str());
    if (!ImGui::Begin(title, &p.open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) { ImGui::End(); return; }
    if (p.entry.title_id) ImGui::Text("Title ID %08X", p.entry.title_id);
    else ImGui::TextColored(kWarn, "Title ID unknown");
    ImGui::SameLine();
    ImGui::TextColored(kDim, "  %s", p.xbe_note.c_str());
    if (ui.network_on) ImGui::TextColored(kWarn, "The network is on: patches are not applied.");
    if (ui.running && ui.title == p.entry.title) ImGui::TextColored(kWarn, "Changes take effect when the title starts again.");
    if (p.db.patches.empty()) {
        ImGui::TextColored(kWarn, "The patch database is empty: fetch or import a source under Settings > Patches.");
        if (ImGui::Button("Open Settings > Patches")) { ui.show_settings = true; ui.settings_tab = 4; p.open = false; }
    } else if (p.cands.empty()) {
        ImGui::TextColored(kDim, "No patches for this title in the database (%zu patches).", p.db.patches.size());
    }
    bool changed = false;
    if (!p.cands.empty() &&
        ImGui::BeginTable("pc", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 2))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed, px(28));
        ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("Region", ImGuiTableColumnFlags_WidthStretch, 0.8f);
        ImGui::TableSetupColumn("Author", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, px(36));
        ImGui::TableSetupColumn("This XBE", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < p.cands.size(); ++i) {
            const pdb::PatchEntry& e = p.db.patches[size_t(p.cands[i].index)];
            const int k = enabled_index(p, e.rel, p.entry.title_id);
            ImGui::PushID(int(i));
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            bool on = k >= 0;
            if (ImGui::Checkbox("##on", &on)) {
                if (on) {
                    pdb::Enabled en;
                    en.path = e.rel;
                    en.title_id = p.entry.title_id;   // only ever for this title
                    p.enabled.push_back(en);
                } else {
                    p.enabled.erase(p.enabled.begin() + k);
                }
                changed = true;
            }
            ImGui::TableSetColumnIndex(1);
            bool tree = false;
            if (e.records.size() > 1) tree = ImGui::TreeNodeEx("##rec", ImGuiTreeNodeFlags_SpanAvailWidth, "%s", e.kind.empty() ? e.file.c_str() : e.kind.c_str());
            else ImGui::TextUnformatted(e.kind.empty() ? e.file.c_str() : e.kind.c_str());
            if (ImGui::IsItemHovered()) patch_tooltip(p, e);
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(e.region.c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(e.author.c_str());
            ImGui::TableSetColumnIndex(4);
            ImGui::TextUnformatted(format_name(e.fmt));
            ImGui::TableSetColumnIndex(5);
            const char* how = p.cands[i].how == pdb::Match::Name ? " (matched by name)" : "";
            if (p.check_ok[i] == 1 && e.fmt == xbe::patches::Format::Ips)
                ImGui::TextColored(kWarn, "%s%s", p.checks[i].c_str(), how);
            else if (p.check_ok[i] == 1)
                ImGui::TextColored(kAccent, "applies%s%s", how,
                                   p.checks[i].rfind("certificate edited", 0) == 0 ? " (copy with an edited certificate)" : "");
            else if (p.check_ok[i] == 0)
                ImGui::TextColored(kWarn, "does not apply: %s", p.checks[i].c_str());
            else
                ImGui::TextColored(kDim, "checked at start%s", how);
            if (ImGui::IsItemHovered() && !p.checks[i].empty()) ImGui::SetTooltip("%s", p.checks[i].c_str());
            if (tree) {
                // The records: on by default unless marked [-]; toggles go to enabled.txt.
                for (size_t r = 0; r < e.records.size(); ++r) {
                    ImGui::TableNextRow();
                    ImGui::TableSetColumnIndex(1);
                    ImGui::PushID(int(r));
                    const std::string& name = e.records[r];
                    pdb::Enabled* en = k >= 0 ? &p.enabled[size_t(k)] : nullptr;
                    auto has = [&](const std::vector<std::string>& v) { return std::find(v.begin(), v.end(), name) != v.end(); };
                    bool rec_on = e.records_default[r] ? !(en && has(en->sel.disable)) : (en && has(en->sel.enable));
                    ImGui::BeginDisabled(!en);
                    if (ImGui::Checkbox(name.c_str(), &rec_on) && en) {
                        std::vector<std::string>& v = e.records_default[r] ? en->sel.disable : en->sel.enable;
                        const bool want_in_list = e.records_default[r] ? !rec_on : rec_on;
                        v.erase(std::remove(v.begin(), v.end(), name), v.end());
                        if (want_in_list) v.push_back(name);
                        changed = true;
                    }
                    ImGui::EndDisabled();
                    ImGui::PopID();
                }
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (changed) {
        patches_save(p, ui);
        patches_check(p);
    }
    ImGui::TextColored(kDim, "Hover a patch for its notes, author, source and license.  Read the notes: many are untested.");
    if (ImGui::Button("Close") || (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::IsAnyItemActive() &&
                                   (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || (ui.gamepad_mode && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))))
        p.open = false;
    ImGui::End();
    if (!p.open) ui.focus_library = true;
}

void draw_settings(UiState& ui) {
    if (!ui.show_settings) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    // Over a visible title: the right 65 %, the game seen on the left and
    // through it; over the library (or nothing): the whole window.
    const bool title_visible = ui.running && !ui.library_over_title;
    const SettingsLayout l = settings_layout(vp->WorkPos.x, vp->WorkPos.y, vp->WorkSize.x, vp->WorkSize.y,
                                             title_visible, px(420));
    ImGui::SetNextWindowPos(ImVec2(l.x, l.y), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(l.w, l.h), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(l.bg_alpha);
    const bool open = ImGui::Begin("Settings", &ui.show_settings, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                                                    ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize);
    {   // where it is (the scripted test's "expect settings")
        const ImVec2 p = ImGui::GetWindowPos(), sz = ImGui::GetWindowSize();
        ui.settings_rect[0] = p.x; ui.settings_rect[1] = p.y; ui.settings_rect[2] = sz.x; ui.settings_rect[3] = sz.y;
        ui.settings_alpha = l.bg_alpha;
    }
    if (!open) {
        ImGui::End();
        return;
    }
    if (ui.networked_play)
        ImGui::TextColored(kAccent, "Network play: the title keeps running; fairness settings are locked.");
    // Restart settings changed since the title started: what, and a restart
    // (which asks first).
    if (ui.running && ui.started_with) {
        const std::vector<std::string> pending = pending_restart_settings(*ui.started_with, *ui.settings);
        if (!pending.empty()) {
            std::string list;
            for (const std::string& p : pending) list += (list.empty() ? "" : ", ") + p;
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(kWarn, "Applies after restart: %s", list.c_str());
            ImGui::SameLine();
            if (ImGui::Button("Restart now") || scripted("settings:Restart now")) ui.confirm_restart = true;
            ImGui::Separator();
        }
    }
    if (scripted("settings:tab=General")) ui.settings_tab = 0;
    if (scripted("settings:tab=Input")) ui.settings_tab = 1;
    if (scripted("settings:tab=Hotkeys")) ui.settings_tab = 2;
    if (scripted("settings:tab=Network")) ui.settings_tab = 3;
    if (scripted("settings:tab=Patches")) ui.settings_tab = 4;
    if (ImGui::BeginTabBar("tabs")) {
        auto flags = [&](int tab) { return ui.settings_tab == tab ? ImGuiTabItemFlags_SetSelected : 0; };
        if (ImGui::BeginTabItem("General", nullptr, flags(0))) { tab_general(ui); ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("Network", nullptr, flags(3))) { tab_network(ui); ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("Input", nullptr, flags(1))) { tab_input(ui); ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("Hotkeys", nullptr, flags(2))) { tab_hotkeys(ui); ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("Patches", nullptr, flags(4))) { tab_patches(ui); ImGui::EndTabItem(); }
        ui.settings_tab = -1;
        ImGui::EndTabBar();
    }
    // B (the gamepad's cancel) or Escape closes it (the title bar's X is out
    // of nav's reach); what was behind it shows again: the library if it was
    // up, else the title.
    if (!ui.rebind.active && !ui.confirm_restart && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
        !ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup) &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || (ui.gamepad_mode && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))))
        ui.show_settings = false;
    ImGui::End();
    if (!ui.show_settings) {
        ui.rebind.active = false;
        if (ui.library_over_title || !ui.running) ui.focus_library = true;
    }
}
void draw_log_window(UiState& ui) {
    if (!ui.settings->show_log || !ui.log) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + 10, vp->WorkPos.y + vp->WorkSize.y - px(230)), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(std::min(px(760), vp->WorkSize.x - 20), px(220)), ImGuiCond_FirstUseEver);
    bool open = true;
    if (ImGui::Begin("Log", &open)) {
        for (const std::string& line : *ui.log) ImGui::TextUnformatted(line.c_str());
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) ImGui::SetScrollHereY(1.0f);
    }
    ImGui::End();
    if (!open) { ui.settings->show_log = false; ui.act.settings_changed = true; }
}

namespace {
// A borderless, input-transparent box at a corner of the work area.
bool begin_corner(const char* id, int corner, float y_offset = 0) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float pad = 10;
    const bool right = corner & 1, bottom = corner & 2;
    ImVec2 pos(right ? vp->WorkPos.x + vp->WorkSize.x - pad : vp->WorkPos.x + pad,
               bottom ? vp->WorkPos.y + vp->WorkSize.y - pad - y_offset : vp->WorkPos.y + pad + y_offset);
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always, ImVec2(right ? 1.0f : 0.0f, bottom ? 1.0f : 0.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
    return ImGui::Begin(id, nullptr, flags);
}
}  // namespace

void draw_overlay(UiState& ui) {
    ui.netplay_badge_shown = false;
    if (!ui.running) return;
    // Networked play: a badge in the top-left corner (below the menu bar),
    // over the title and over the library alike; it explains why Pause is
    // off and some settings are locked.
    if (ui.networked_play) {
        if (begin_corner("##netplay", 0)) {
            ImGui::TextColored(kAccent, "Network play");
            ImGui::TextColored(kDim, "No pause; fairness settings locked");
        }
        ImGui::End();
        ui.netplay_badge_shown = true;
    }
    if (ui.settings->show_overlay) {
        if (begin_corner("##overlay", 1)) {
            ImGui::Text("%.0f FPS", ui.host_fps);
            if (ui.emu_speed > 0) ImGui::Text("%.0f%% speed", ui.emu_speed * 100.0f);
            // What runs: a stall shows as all of it going quiet.
            ImGui::Text("CPU %.0f%%  GPU %.0f%%  APU %.0f%%", ui.cpu_load * 100.0f, ui.gpu_load * 100.0f, ui.apu_load * 100.0f);
            ImGui::Text("DVD %.1f  HDD %.1f / %.1f MB/s", ui.dvd_mbs, ui.hdd_read_mbs, ui.hdd_write_mbs);
        }
        ImGui::End();
    }
    if (ui.no_av_pack && !ui.paused) {
        // No cable in the AV port: the console shows nothing.
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowBgAlpha(0.0f);
        if (ImGui::Begin("##noav", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs |
                                                ImGuiWindowFlags_NoNav))
            ImGui::TextColored(kDim, "No AV pack connected (Settings > General > AV pack)");
        ImGui::End();
    }
    if (ui.shader_progress >= 0) {
        // The title starts once the GPU shaders are compiled: say so rather
        // than show a black screen (the driver keeps them: normally once).
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(std::min(vp->WorkSize.x * 0.8f, 460.0f * ui.ui_scale), 0.0f));
        ImGui::SetNextWindowBgAlpha(0.85f);
        if (ImGui::Begin("##shaders", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                                                   ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav)) {
            ImGui::TextColored(kAccent, "Preparing the GPU shaders");
            ImGui::TextWrapped("The graphics driver compiles them on the first start (and after a driver "
                               "update), then keeps them. The title starts when they are ready.");
            ImGui::Spacing();
            char label[32];
            snprintf(label, sizeof label, "%.0f s", ui.shader_seconds);
            ImGui::ProgressBar(ui.shader_progress, ImVec2(-1.0f, 0.0f), label);
        }
        ImGui::End();
    }
    if (ui.paused && !ui.halted && !ui.show_settings) {   // the settings cover the middle
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                                ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowBgAlpha(0.7f);
        if (ImGui::Begin("##paused", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs |
                                                 ImGuiWindowFlags_NoNav))
            ImGui::TextColored(kAccent, "Paused  (%s resumes)", ui.settings->hotkeys.shown(HotkeyAction::Pause).c_str());
        ImGui::End();
    }
}

void draw_alerts(UiState& ui) {
    if (!ui.running) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    float y = 0;
    for (size_t i = 0; i < ui.alerts.size(); ++i) {
        UiState::Alert& a = ui.alerts[i];
        if (a.dismissed) continue;
        char id[32];
        snprintf(id, sizeof id, "##alert%zu", i);
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + 10, vp->WorkPos.y + vp->WorkSize.y - 10 - y), ImGuiCond_Always,
                                ImVec2(0.0f, 1.0f));
        ImGui::SetNextWindowBgAlpha(0.7f);
        if (ImGui::Begin(id, nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                          ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                          ImGuiWindowFlags_NoNav)) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(kWarn, "%s", a.text.c_str());
            ImGui::SameLine();
            ImGui::PushID(int(i));
            if (ImGui::SmallButton("x") || scripted(("alert:" + a.kind + ":x").c_str())) a.dismissed = true;
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Dismiss");
            ImGui::PopID();
            y += ImGui::GetWindowHeight() + 6;
        }
        ImGui::End();
    }
}

void draw_toasts(UiState& ui) {
    constexpr double kShowSeconds = 4.0;
    const double now = ImGui::GetTime();
    std::erase_if(ui.toasts, [&](const UiState::Toast& t) { return t.shown_at >= 0 && now - t.shown_at > kShowSeconds; });
    float y = 0;
    for (size_t i = 0; i < ui.toasts.size(); ++i) {
        UiState::Toast& t = ui.toasts[ui.toasts.size() - 1 - i];   // newest at the bottom
        if (t.shown_at < 0) t.shown_at = now;
        char id[32];
        snprintf(id, sizeof id, "##toast%zu", i);
        if (begin_corner(id, 3, y)) {
            ImGui::TextUnformatted(t.text.c_str());
            y += ImGui::GetWindowHeight() + 6;
        }
        ImGui::End();
    }
}

void draw_error(UiState& ui) {
    if (ui.error_title.empty() && ui.power_no_answer) {
        // The power button was pressed and the guest has not shut down.
        const char* id = "##power";
        if (!ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                                ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        if (ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
            ImGui::TextColored(kWarn, "The console didn't power off");
            ImGui::Separator();
            ImGui::TextUnformatted("Its kernel hasn't answered the power button.");
            ImGui::Spacing();
            bool close = false;
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            if (ImGui::Button("Force stop", ImVec2(px(120), 0)) || scripted("power:Force stop")) { ui.act.force_stop = true; close = true; }
            ImGui::SameLine();
            if (ImGui::Button("Keep waiting", ImVec2(px(120), 0)) || scripted("power:Keep waiting") ||
                ImGui::IsKeyPressed(ImGuiKey_Escape) ||
                ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)) {
                ui.act.keep_waiting = true;
                close = true;
            }
            if (close) { ui.power_no_answer = false; ImGui::CloseCurrentPopup(); }
            ImGui::EndPopup();
        }
        return;
    }
    if (ui.error_title.empty()) return;
    const char* id = "##error";
    if (!ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(px(360), vp->WorkSize.x - 20), 0), ImVec2(std::min(px(640), vp->WorkSize.x - 20), vp->WorkSize.y - 20));
    if (ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::TextColored(kWarn, "%s", ui.error_title.c_str());
        ImGui::Separator();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + px(600));
        ImGui::TextUnformatted(ui.error_text.c_str());
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        bool close = false;
        if (ImGui::Button("OK", ImVec2(px(90), 0)) || scripted("error:OK") || ImGui::IsKeyPressed(ImGuiKey_Enter) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape))
            close = true;
        ImGui::SameLine();
        if (ImGui::Button("Show the log")) {
            ui.settings->show_log = true;
            ui.act.settings_changed = true;
            close = true;
        }
        if (close) {
            ui.error_title.clear();
            ui.error_text.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}


namespace {
// A centred window that takes the focus when it appears.
bool begin_centered(const char* name, ImVec2 size, bool* open, ImGuiWindowFlags extra = 0) {
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (size.x > 0) ImGui::SetNextWindowSize(size, ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.95f);
    return ImGui::Begin(name, open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | extra);
}

// B or Escape in the focused window, nothing being edited.
bool cancel_pressed() {
    return ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::IsAnyItemActive() &&
           (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false));
}
}  // namespace

void draw_quick_menu(UiState& ui) {
    static bool shown = false;   // last frame: take the focus when it appears
    if (!ui.show_quick_menu) { shown = false; return; }
    if (!shown) ImGui::SetNextWindowFocus();
    shown = true;
    const float w = px(300);
    bool open = true;
    if (begin_centered("Xermu", ImVec2(0, 0), &open, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (!ui.title.empty() && ui.running) ImGui::TextColored(kAccent, "%s", ui.title.c_str());
        // The first button has the nav focus when the menu appears.
        auto btn = [&](const char* label, bool enabled = true) {
            return ImGui::Button(label, ImVec2(w, 0)) || scripted(std::string("menu:") + label, enabled);
        };
        auto item = [&](const char* label) {
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            return btn(label);
        };
        bool close = false;
        if (ui.running) {
            // Everything the menu bar and the mouse offer, for a controller.
            if (item(ui.library_over_title ? "Back to the library" : "Back to the game")) close = true;
            if (!ui.halted) {
                // Pause: the title stays paused once the menu closes (the
                // menu holds it meanwhile); not during networked play.
                const bool user_paused = ui.paused && !ui.menu_paused;
                const bool can = !ui.networked_play || user_paused;
                ImGui::BeginDisabled(!can);
                if (btn(user_paused ? "Resume" : "Pause", can)) { ui.act.menu_pause = true; close = true; }
                ImGui::EndDisabled();
                if (!can) ImGui::SetItemTooltip("%s", kPauseOffTip);
            }
            if (btn("Restart...")) { ui.confirm_restart = true; close = true; }
            if (btn("Screenshot")) { ui.act.screenshot = true; close = true; }
            if (!ui.halted) {
                // The front panel: the tray, the next disc of a set, another disc, power.
                ImGui::BeginDisabled(ui.tray_busy);
                if (btn(ui.tray_open ? "Close the tray" : "Eject", !ui.tray_busy)) { ui.act.eject = true; close = true; }
                if (!ui.next_disc.empty()) {
                    const std::string label = "Next disc (" + ui.next_disc + ")";
                    if (btn(label.c_str(), !ui.tray_busy)) { ui.act.next_disc = true; close = true; }
                }
                if (btn("Insert a disc...", !ui.tray_busy)) { ui.act.insert_disc = true; close = true; }
                ImGui::EndDisabled();
                ImGui::BeginDisabled(ui.power_pending);
                if (btn(ui.power_pending ? "Powering off..." : "Power off", !ui.power_pending)) { ui.act.power = true; close = true; }
                ImGui::EndDisabled();
            }
            if (ui.library_over_title) {
                if (btn("Back to the title")) { ui.act.back_to_title = true; close = true; }
                if (btn("Stop the title")) { ui.act.stop_title = true; close = true; }
            } else if (btn("The library")) {
                ui.act.library = true;
                close = true;
            }
        } else {
            if (item("Open a title or disc image...")) { ui.act.open_xbe = true; close = true; }
            if (btn("Add a library folder...")) { ui.act.browse_folder = true; close = true; }
            if (btn("Rescan the library")) { ui.act.rescan = true; close = true; }
        }
        if (btn("Settings")) { ui.show_settings = true; close = true; }
        if (btn("Shortcuts")) { ui.show_shortcuts = true; close = true; }
        if (btn("Fullscreen on / off")) ui.act.fullscreen = true;
        if (btn(ui.settings->show_overlay ? "Hide FPS" : "Show FPS")) {
            ui.settings->show_overlay = !ui.settings->show_overlay;
            ui.act.settings_changed = true;
        }
        if (btn(ui.settings->show_log ? "Hide the log" : "Show the log")) {
            ui.settings->show_log = !ui.settings->show_log;
            ui.act.settings_changed = true;
        }
        ImGui::Separator();
        if (btn("Quit Xermu")) ui.act.quit = true;
        ImGui::TextColored(kDim, "B closes this menu");
        if (cancel_pressed()) close = true;
        if (close) open = false;
    }
    ImGui::End();
    if (!open) { ui.show_quick_menu = false; ui.focus_library = true; }
}

void draw_restart_confirm(UiState& ui) {
    // A restart loses what the title has not saved: it always asks.  Keep it
    // so until save states exist (then it can offer to save one first).
    const char* id = "##restart";
    if (!ui.running) ui.confirm_restart = false;
    if (ui.confirm_restart && !ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) return;
    if (!ui.confirm_restart) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    ImGui::TextColored(kWarn, "Restart %s?", ui.title.empty() ? "the title" : ui.title.c_str());
    ImGui::TextUnformatted("Unsaved progress is lost.");
    ImGui::Spacing();
    bool restart = false, cancel = false;
    if (ImGui::Button("Restart", ImVec2(px(110), 0)) || scripted("restart:Restart")) restart = true;
    ImGui::SameLine();
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();   // Cancel has the focus: the safe choice
    if (ImGui::Button("Cancel", ImVec2(px(110), 0)) || scripted("restart:Cancel") ||
        ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
        cancel = true;
    if (restart) ui.act.restart = true;
    if (restart || cancel) {
        ui.confirm_restart = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void draw_shortcuts(UiState& ui) {
    static bool shown = false;   // last frame: take the focus when it appears
    if (!ui.show_shortcuts) { shown = false; return; }
    if (!shown) ImGui::SetNextWindowFocus();
    shown = true;
    const Hotkeys& h = ui.settings->hotkeys;
    bool open = true;
    if (begin_centered("Shortcuts", ImVec2(0, 0), &open, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ImGui::BeginTable("keys", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn("Action");
            ImGui::TableSetupColumn("Keys");
            ImGui::TableHeadersRow();
            auto row = [](const char* what, const std::string& keys) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(what);
                ImGui::TableSetColumnIndex(1);
                ImGui::TextUnformatted(keys.empty() ? "-" : keys.c_str());
            };
            for (int i = 0; i < kHotkeyCount; ++i) row(kHotkeyInfo[i].label, h.shown_both(HotkeyAction(i)));
            row("Capture the mouse", "click in the game");
            ImGui::EndTable();
        }
        ImGui::SeparatorText("Controller");
        ImGui::TextUnformatted("Guide, or hold Back + Start: the controller menu");
        ImGui::TextUnformatted("D-pad / left stick: move   A: choose   B: back / close");
        ImGui::TextUnformatted("Y on a binding: more (clear, mouse axes)");
        ImGui::Spacing();
        ImGui::TextColored(kDim, "Change the keys under Settings > Hotkeys.");
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        if (ImGui::Button("Close", ImVec2(px(110), 0)) || scripted("shortcuts:Close") || cancel_pressed()) open = false;
    }
    ImGui::End();
    if (!open) { ui.show_shortcuts = false; ui.focus_library = true; }
}

void UiState::open_browser(int kind, std::string title_, std::vector<std::string> exts, bool folders_only,
                           std::string start_dir, std::string home) {
    browser.open = true;
    browser.kind = kind;
    browser.title = std::move(title_);
    browser.exts = std::move(exts);
    browser.folders_only = folders_only;
    browser.places = browser_places(home);
    // Start where asked if that is a folder, else at home.
    std::error_code ec;
    if (start_dir.empty() || !std::filesystem::is_directory(path_from_utf8(start_dir), ec))
        start_dir = home.empty() ? std::string("/") : home;
    browser.dir = start_dir;
    browser.entries = list_dir(browser.dir, browser.exts, browser.folders_only);
    browser.refocus = true;
}

void draw_file_browser(UiState& ui) {
    UiState::Browser& b = ui.browser;
    if (!b.open) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    bool open = true;
    std::string go;   // a folder to change to
    if (b.refocus) ImGui::SetNextWindowFocus();
    if (begin_centered("##browser", ImVec2(std::min(px(820), vp->WorkSize.x - 20), std::min(px(600), vp->WorkSize.y - 20)),
                       &open, ImGuiWindowFlags_NoTitleBar)) {
        ImGui::TextColored(kAccent, "%s", b.title.c_str());
        ImGui::TextWrapped("%s", b.dir.c_str());
        const std::string up = parent_dir(b.dir);
        ImGui::BeginDisabled(up.empty());
        if (ImGui::Button("Up")) go = up;
        ImGui::EndDisabled();
        for (const auto& [label, path] : b.places) {
            ImGui::SameLine();
            if (ImGui::Button(label.c_str())) go = path;
        }
        if (b.folders_only) {
            ImGui::SameLine();
            if (ImGui::Button("Use this folder")) { ui.act.picked_kind = b.kind; ui.act.picked_path = b.dir; open = false; }
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) open = false;

        const float footer = ImGui::GetTextLineHeightWithSpacing() + 4;
        if (ImGui::BeginChild("entries", ImVec2(0, ImGui::GetContentRegionAvail().y - footer), ImGuiChildFlags_Borders)) {
            if (b.entries.empty()) ImGui::TextColored(kDim, b.folders_only ? "No folders here." : "Nothing to open here.");
            for (size_t i = 0; i < b.entries.size(); ++i) {
                const BrowserEntry& e = b.entries[i];
                if (i == 0 && b.refocus) { ImGui::SetKeyboardFocusHere(); ImGui::SetScrollHereY(0.0f); }
                const std::string label = (e.dir ? "[" + e.name + "]" : e.name) + "##" + std::to_string(i);
                if (ImGui::Selectable(label.c_str())) {
                    if (e.dir) go = e.path;
                    else { ui.act.picked_kind = b.kind; ui.act.picked_path = e.path; open = false; }
                }
            }
        }
        ImGui::EndChild();
        b.refocus = false;
        ImGui::TextColored(kDim, "A opens  |  B or Cancel closes  |  Y goes up");
        if (cancel_pressed()) open = false;
        if (!up.empty() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false))
            go = up;
    }
    ImGui::End();
    if (!go.empty() && open) {
        b.dir = go;
        b.entries = list_dir(b.dir, b.exts, b.folders_only);
        b.refocus = true;
    }
    if (!open) { b.open = false; ui.focus_library = true; }
}

void draw_boot_files(UiState& ui) {
    UiState::BootFilesView& v = ui.boot_files;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 mid(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f);
    if (v.searching) {
        ImGui::SetNextWindowPos(mid, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowBgAlpha(0.85f);
        if (ImGui::Begin("##bootsearch", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                                      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs |
                                                      ImGuiWindowFlags_NoNav))
            ImGui::TextColored(kAccent, "Looking for your BIOS files...");
        ImGui::End();
    }
    // A file the search found: ask once.
    const char* ask_id = "##bootfound";
    if (!v.ask.empty() && !ImGui::IsPopupOpen(ask_id)) ImGui::OpenPopup(ask_id);
    ImGui::SetNextWindowPos(mid, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal(ask_id, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        if (v.ask.empty()) {
            ImGui::CloseCurrentPopup();
        } else {
            ImGui::TextColored(kAccent, "Found %s", v.ask.c_str());
            ImGui::TextUnformatted("Use it?");
            ImGui::Spacing();
            if (ImGui::Button("Use it", ImVec2(px(110), 0)) || scripted("bootfound:Use")) ui.act.boot_found_yes = true;
            ImGui::SameLine();
            if (ImGui::Button("No", ImVec2(px(110), 0)) || scripted("bootfound:No") ||
                ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
                ui.act.boot_found_no = true;
            if (ui.act.boot_found_yes || ui.act.boot_found_no) ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    // The guided dialog: what is there, what is missing.
    const char* id = "##bootfiles";
    if (v.open && v.ask.empty() && !ui.browser.open && !ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);
    ImGui::SetNextWindowPos(mid, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) return;
    if (!v.open || ui.browser.open) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    ImGui::TextColored(kAccent, "Files for a BIOS start");
    ImGui::PushTextWrapPos(px(520));
    ImGui::TextUnformatted("Xermu includes no BIOS, boot ROM or key. Choose your own copies; "
                           "they are copied into Xermu's BIOS folder.");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    if (ImGui::BeginTable("##bootroles", 3, ImGuiTableFlags_SizingFixedFit)) {
        for (int r = 0; r < 3; ++r) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(v.role_name[r].c_str());
            ImGui::TableNextColumn();
            ImGui::TextColored(v.missing[r] ? kWarn : kAccent, "%s", v.status[r].c_str());
            ImGui::TableNextColumn();
            ImGui::PushID(r);
            if (ImGui::SmallButton("Choose...") || scripted("bootfiles:Choose " + std::to_string(r))) ui.act.boot_files_pick = r;
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (!v.unsupported.empty()) ImGui::TextColored(kWarn, "%s is not supported yet.", v.unsupported.c_str());
    ImGui::Spacing();
    if (v.setup) {
        if (ImGui::Button("Close", ImVec2(px(110), 0)) || scripted("bootfiles:Close") ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ui.act.boot_files_cancel = true;
    } else {
        ImGui::BeginDisabled(!v.can_start);
        if (ImGui::Button("Start", ImVec2(px(110), 0)) || (v.can_start && scripted("bootfiles:Start"))) ui.act.boot_files_start = true;
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(px(110), 0)) || scripted("bootfiles:Cancel") ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ui.act.boot_files_cancel = true;
    }
    if (ui.act.boot_files_start || ui.act.boot_files_cancel) {
        v.open = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

} // namespace frontend
