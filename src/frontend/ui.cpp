// ui.cpp — the frontend's ImGui panels (see ui.hpp).
#include "xermu_version.h"
#include "frontend/ui.hpp"
#include "frontend/network.hpp"
#include "frontend/log_config.hpp"
#include "frontend/host_env.hpp"
#include "frontend/display_options.hpp"
#include "frontend/paths.hpp"
#include "frontend/library_columns.hpp"
#include "frontend/patch_db.hpp"
#include "frontend/fetch.hpp"
#include "systems/microsoft/xbox/board_profiles.hpp"
#include "vfs/vfs.hpp"
#include "frontend/settings_class.hpp"
#include "frontend/profiles.hpp"
#include "systems/microsoft/xbox/board_profiles.hpp"

#include "imgui.h"
#include "imgui_internal.h"   // GImGui: the focused row (row_end)

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <ctime>
#include <iterator>
#include <map>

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
const ImVec4 kPicked(0.45f, 0.7f, 1.0f, 1.0f);   // a patch picked for the game, a setting of its own (kAccent: from Settings)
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

// ---- The settings panel's layout --------------------------------------
// A setting is a row: its name in the label column (one width for the
// panel), its control(s) in the control column, then a tag when it matters
// (takes effect after a restart, locked, set by the environment).  What the
// setting does shows in the panel's footer while the mouse is over the row
// or the keyboard / controller focus is in it.

constexpr const char* kPauseOffTip = "Pause is off during network play: the other players' games keep running.";
constexpr const char* kLockedTip = "Locked during network play for fairness: every player runs the console's "
                                   "original timing and speed.";
constexpr const char* kProfileOnlineTip = "This game's own value is off while the network is on: in networked play "
                                          "only presentation and volume come from a game's settings.";
constexpr const char* kFooterHint = "Point at a setting, or move to it with the keyboard or a controller, to see "
                                    "what it does.  Ctrl+PageUp / PageDown or the shoulder buttons change the section.";

std::string g_help;   // the footer's text this frame: the row pointed at or focused
// A row's "Use all games" pressed this frame (draw_settings hands it to UiState::act).
std::string& s_ui_reset_request() { static std::string id; return id; }
bool g_restart_marks = false;   // a row this frame has kRestartMark (the footer explains it)
constexpr const char* kRestartMark = " *";
constexpr const char* kRestartLegend = "* applies after the title restarts";
constexpr int kFooterLines = 2;   // the help line's height
constexpr float kListMinPanel = 600;   // px(): a narrower panel lists its sections in a dropdown
constexpr float kCompactFrame = 0.6f;   // the sections' frame padding, of the style's (compact rows)

struct RowState {
    const char* tip = nullptr;
    bool label_hovered = false;
    bool nav_seen = false;     // the focused item was drawn before the row
    bool disabled = false;     // the control column is read-only (row_end ends it)
};
RowState g_row;
// The next row's per-game setting (row(ui, ...)): a "Use all games" button
// under its name, and its control read-only (networked play).
const char* g_row_reset = nullptr;
bool g_row_disable = false;
std::string g_row_note;   // the row's note when built from parts

// The width of a row's control (a combo, a slider, a short field).
float control_width() { return std::min(px(260), ImGui::GetContentRegionAvail().x); }

// The label column of the section drawn: as wide as its longest name
// (measured while drawing, used from the next frame), at most kLabelShare
// of the content; longer names wrap.
constexpr float kLabelShare = 0.35f;
float g_label_w[kSettingsSectionCount] = {};   // per section, last frame
float g_label_need = 0;                        // this frame's longest name
int   g_section = 0;                           // the section drawn

// A table of rows (end it with ImGui::EndTable when this is true).  The
// tables of a section share their label column, so they line up.
bool begin_rows(const char* id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingFixedFit)) return false;
    const float want = g_label_w[g_section] > 0 ? g_label_w[g_section] : px(170);
    ImGui::TableSetupColumn("##name", ImGuiTableColumnFlags_WidthFixed,
                            std::min(want, ImGui::GetContentRegionAvail().x * kLabelShare));
    ImGui::TableSetupColumn("##control", ImGuiTableColumnFlags_WidthStretch);
    return true;
}

// A block that is not a row (a list editor under its heading): its tip
// goes to the footer as a row's does.  End it with row_end.
void begin_block(const char* tip) {
    g_row = {tip, false, GImGui->NavIdIsAlive};
    ImGui::BeginGroup();
}

// A list's box under its heading: as tall as `rows` rows, at most what
// leaves `reserve` below it; only a longer list scrolls, inside the box.
void begin_list_box(const char* id, int rows, float reserve) {
    const float row_h = ImGui::GetFrameHeightWithSpacing();
    const float h = std::max(row_h, std::min(float(std::max(rows, 1)) * row_h, ImGui::GetContentRegionAvail().y - reserve));
    ImGui::BeginChild(id, ImVec2(0, h), ImGuiChildFlags_NavFlattened);
}

// Starts a row: the name (and `note` under it, in `note_col`), then the
// control column (its first control's width set).  `tip` (kept until
// row_end) says what it does.
void row(const char* label, const char* tip, const char* note = nullptr, const ImVec4& note_col = kDim) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(label);
    g_label_need = std::max(g_label_need, ImGui::CalcTextSize(label).x);
    g_row = {tip, ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled), GImGui->NavIdIsAlive};
    if (note) {
        ImGui::TextColored(note_col, "%s", note);
        g_row.label_hovered |= ImGui::IsItemHovered();
    }
    ImGui::PopTextWrapPos();
    if (g_row_reset) {   // a per-game value: back to the all-games one
        const std::string id = g_row_reset;
        if (ImGui::SmallButton(("Use all games##" + id).c_str()) || scripted("settings:reset=" + id))
            s_ui_reset_request() = id;
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Drop this game's own value: it follows the setting for all games again.");
    }
    g_row_reset = nullptr;
    ImGui::TableSetColumnIndex(1);
    ImGui::BeginGroup();
    g_row.disabled = g_row_disable;
    g_row_disable = false;
    if (g_row.disabled) ImGui::BeginDisabled();
    ImGui::SetNextItemWidth(control_width());
}

// Ends the row; its tip goes to the footer when it is pointed at (mouse)
// or holds the focus (keyboard, controller).
void row_end() {
    const bool disabled = g_row.disabled;
    if (disabled) ImGui::EndDisabled();
    g_row.disabled = false;
    ImGui::EndGroup();
    if (disabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", kProfileOnlineTip);
    const ImGuiContext& g = *GImGui;
    const bool here = g.NavCursorVisible ? !g_row.nav_seen && g.NavIdIsAlive
                                         : g_row.label_hovered ||
                                               (ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows) &&
                                                ImGui::IsMouseHoveringRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax()));
    if (here && g_row.tip) g_help = g_row.tip;
}

// A short tag after a row's control: on the same line if it fits.  The
// words carry the meaning; the colour only stresses it.
// A raw hard disk image by its name (.img), which Convert to qcow2 takes.
bool is_raw_image(const std::string& path) {
    if (path.size() < 4) return false;
    std::string ext = path.substr(path.size() - 4);
    for (char& c : ext) c = char(std::tolower((unsigned char)c));
    return ext == ".img";
}

void tag(const char* text, const ImVec4& col) {
    ImGui::SameLine();
    if (ImGui::GetContentRegionAvail().x < ImGui::CalcTextSize(text).x) ImGui::NewLine();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(col, "%s", text);
}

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

// The note of a setting (settings_class.hpp), nullptr if none: locked
// during network play; a Restart setting changed since the running title
// started (the others are marked, restart_marked); render scale's Xermu
// restart.
const char* setting_note_text(const UiState& ui, const char* id, ImVec4& col) {
    const SettingInfo* info = setting_info(id);
    col = kDim;
    if (!info) return nullptr;
    if (info->fairness_locked && ui.networked_play) {
        col = kWarn;
        return "locked during network play";
    }
    const Settings& now = ui.effective ? *ui.effective : *ui.settings;
    const Settings& next = ui.restart_with ? *ui.restart_with : now;
    if (ui.started_with && setting_pending_restart(*info, *ui.started_with, next)) {
        col = kWarn;
        return "changed: applies after restart";
    }
    // A relaunched title's own value: Restart starts the session's title.
    if (ui.started_with && setting_pending_restart(*info, next, now))
        return "applies when this game is started directly";
    return info->cls == SettingClass::XermuRestart ? "applies when Xermu starts" : nullptr;
}

// Per-game settings (profiles.hpp): the setting's per-game note, with the
// other note (`note`) after it; sets the row's reset button and its lock.
// `ids`: the row's settings_class.hpp ids, comma separated (a row can
// hold two, as Volume and Mute).
const char* profile_note(const UiState& ui, const char* ids, const char* note, ImVec4& col) {
    const UiState::ProfileView& p = ui.profile;
    if (!p.title_id) return note;
    bool own = false, shipped = false, profilable = false, presentation = true;
    for (std::string_view rest = ids; !rest.empty();) {
        const size_t comma = rest.find(',');
        const std::string_view id = rest.substr(0, comma);
        rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
        own |= p.has(p.own, id);
        shipped |= p.has(p.shipped, id);
        profilable |= setting_profilable(id);
        presentation &= setting_presentation(id);
    }
    const bool held = p.online && !presentation;   // networked play: presentation only
    const char* mine = nullptr;
    bool coloured = false;
    if (own || shipped) {
        mine = held ? (own ? "this game's value: off while online" : "shipped for this game: off while online")
                    : (own ? (p.this_game ? "this game" : "set for this game") : "shipped for this game");
        coloured = true;
        if (own) g_row_reset = ids;
    } else if (p.this_game && !profilable) {
        mine = "all games";
    }
    if (p.this_game && held && profilable) g_row_disable = true;
    if (!mine) return note;
    const ImVec4 mine_col = !coloured ? kDim : held ? kWarn : kPicked;
    if (!note) { col = mine_col; return mine; }
    g_row_note = std::string(mine) + "; " + note;
    if (coloured) col = mine_col;
    return g_row_note.c_str();
}

// A Restart setting while a title runs (offline every setting is read at
// the next start anyway): its name ends in kRestartMark, explained once
// in the footer.
bool restart_marked(const UiState& ui, const char* id) {
    const SettingInfo* info = setting_info(id);
    return ui.running && info && info->cls == SettingClass::Restart;
}

// A setting's row (settings_class.hpp `id`): the restart mark after its
// name, its note under it.
void row(const UiState& ui, const char* id, const char* label, const char* tip, const char* ids = nullptr) {
    ImVec4 col;
    const char* note = profile_note(ui, ids ? ids : id, setting_note_text(ui, id, col), col);
    if (!restart_marked(ui, id)) return row(label, tip, note, col);
    g_restart_marks = true;
    const std::string marked = std::string(label) + kRestartMark;
    row(marked.c_str(), tip, note, col);
}

// A control the environment overrides: disabled, with the variable named.
void env_note(bool env, const char* var) {
    if (!env) return;
    char text[64];
    snprintf(text, sizeof text, "set by %s", var);
    tag(text, kDim);
}

// `text` shortened in the middle to fit `width` ("/home/.../Games"), on a
// UTF-8 character boundary.
std::string middle_ellipsis(const std::string& text, float width) {
    if (ImGui::CalcTextSize(text.c_str()).x <= width) return text;
    auto boundary = [&](size_t i) {   // back to a character's first byte
        while (i > 0 && i < text.size() && (uint8_t(text[i]) & 0xC0) == 0x80) --i;
        return i;
    };
    for (size_t keep = text.size(); keep > 2; --keep) {
        const size_t head = boundary(keep / 3), tail = boundary(text.size() - (keep - keep / 3));
        std::string s = text.substr(0, head) + "..." + text.substr(tail);
        if (ImGui::CalcTextSize(s.c_str()).x <= width) return s;
    }
    return "...";
}

// One entry of a path list: Remove (and Up), the path shortened to fit
// (the full path on hover), then `status`.  1: Remove pressed, 2: Up.
int path_entry(int i, const std::string& path, bool with_up, const ImVec4& path_col, const char* status,
               const ImVec4& status_col) {
    int act = 0;
    ImGui::PushID(i);
    if (ImGui::Button("Remove")) act = 1;
    if (with_up) {
        ImGui::SameLine();
        ImGui::BeginDisabled(i == 0);
        if (ImGui::Button("Up")) act = 2;
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    float status_w = status ? ImGui::CalcTextSize(status).x + ImGui::GetStyle().ItemSpacing.x : 0.0f;
    if (ImGui::GetContentRegionAvail().x - status_w < px(160)) status_w = 0;   // the status goes below
    const std::string shown = middle_ellipsis(path, ImGui::GetContentRegionAvail().x - status_w);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(path_col, "%s", shown.c_str());
    if (shown != path) ImGui::SetItemTooltip("%s", path.c_str());
    if (status) {
        if (status_w > 0) ImGui::SameLine();
        ImGui::TextColored(status_col, "%s", status);
    }
    ImGui::PopID();
    return act;
}

// The width a row's buttons take after a field (each with its spacing).
float buttons_width(std::initializer_list<const char*> labels) {
    const ImGuiStyle& st = ImGui::GetStyle();
    float w = 0;
    for (const char* l : labels) w += ImGui::CalcTextSize(l).x + st.FramePadding.x * 2 + st.ItemSpacing.x;
    return w;
}

// The width a field gets beside buttons `rest` wide; negative when that
// would be narrower than a short path (the buttons then go below it).
float field_width(float rest) {
    const float w = ImGui::GetContentRegionAvail().x - rest;
    return w < px(160) ? -1.0f : w;
}

// The field under a path list: type a path and Add (or Enter), or the
// dialog buttons.  True with `out` set when a path is added.
bool add_path_field(const char* id, char* buf, size_t size, const char* hint,
                    std::initializer_list<std::pair<const char*, bool*>> dialogs, std::string& out) {
    float rest = buttons_width({"Add"});
    for (const auto& d : dialogs) rest += buttons_width({d.first});
    ImGui::PushID(id);
    const bool wrap = field_width(rest) < 0;
    ImGui::SetNextItemWidth(wrap ? -FLT_MIN : field_width(rest));
    const bool enter = ImGui::InputTextWithHint("##path", hint, buf, size, ImGuiInputTextFlags_EnterReturnsTrue);
    if (!wrap) ImGui::SameLine();
    const bool add = (ImGui::Button("Add") || enter) && buf[0];
    for (const auto& d : dialogs) {
        ImGui::SameLine();
        if (ImGui::Button(d.first)) *d.second = true;
    }
    ImGui::PopID();
    if (!add) return false;
    out = buf;
    buf[0] = 0;
    return true;
}

// A path setting's field with Browse... (and `clear`, e.g. "Eject", when
// given): the field takes what the buttons leave.  True when typed into.
bool path_field(const char* id, const char* hint, std::string& value, bool& browse, const char* clear = nullptr) {
    ImGui::PushID(id);
    const float rest = buttons_width({"Browse..."}) + (clear ? buttons_width({clear}) : 0.0f);
    const bool wrap = field_width(rest) < 0;
    ImGui::SetNextItemWidth(wrap ? -FLT_MIN : field_width(rest));
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", value.c_str());
    bool changed = false;
    if (ImGui::InputTextWithHint("##path", hint, buf, sizeof buf)) { value = buf; changed = true; }
    const char* shown = value.empty() ? hint : value.c_str();   // clipped: the whole text on hover
    if (ImGui::CalcTextSize(shown).x > ImGui::GetItemRectSize().x - 2 * ImGui::GetStyle().FramePadding.x)
        ImGui::SetItemTooltip("%s", shown);
    if (!wrap) ImGui::SameLine();
    if (ImGui::Button("Browse...")) browse = true;
    if (clear) {
        ImGui::SameLine();
        ImGui::BeginDisabled(value.empty());
        if (ImGui::Button(clear)) { value.clear(); changed = true; }
        ImGui::EndDisabled();
    }
    ImGui::PopID();
    return changed;
}

// A section's pages: a tab strip (keyboard and controller reach it; the
// scripted test's click "settings:page=<name>" picks one).  The page
// shown, -1 if none.
std::string& page_shown() {   // the last tab bar's page shown (the scripted test)
    static std::string name;
    return name;
}

int section_pages(const char* id, std::initializer_list<const char*> pages) {
    int shown = -1, i = 0;
    if (!ImGui::BeginTabBar(id)) return -1;
    for (const char* name : pages) {
        const bool pick = scripted(std::string("settings:page=") + name);
        if (ImGui::BeginTabItem(name, nullptr, pick ? ImGuiTabItemFlags_SetSelected : 0)) {
            shown = i;
            page_shown() = name;
            ImGui::EndTabItem();
        }
        ++i;
    }
    ImGui::EndTabBar();
    return shown;
}

// A combo over a table of choices with .label (the scripted test's click
// "settings:<script_id>=<label>" picks one too).  True when changed.
template <class Table, class Set>
bool choice_combo(const char* id, const char* script_id, const Table& table, int count, int cur, const char* preview,
                  Set set) {
    bool changed = false;
    for (int i = 0; i < count; ++i)
        if (scripted(std::string("settings:") + script_id + "=" + table[i].label) && i != cur) { set(i); changed = true; }
    if (ImGui::BeginCombo(id, preview)) {
        for (int i = 0; i < count; ++i)
            if (ImGui::Selectable(table[i].label, i == cur) && i != cur) { set(i); changed = true; }
        ImGui::EndCombo();
    }
    return changed;
}

// A checkbox (the scripted test's click "settings:<script_id>" toggles it
// when enabled).  True when changed.
bool check(const char* id, const char* script_id, bool& v, bool enabled = true) {
    if (scripted(std::string("settings:") + script_id, enabled)) { v = !v; return true; }
    return ImGui::Checkbox(id, &v);
}

// A binding cell: click to rebind, right-click for more.  `sbc`: a Steel
// Battalion panel button's key (keys, mouse buttons and the wheel only);
// `script_id`: the scripted test's click that starts the rebind.
bool binding_button(UiState& ui, InputSource& src, bool hotkey, int target, int slot, float width, bool sbc = false,
                    const char* script_id = nullptr) {
    bool changed = false;
    const bool waiting = ui.rebind.active && ui.rebind.hotkey == hotkey && ui.rebind.sbc == sbc &&
                         ui.rebind.target == target && ui.rebind.slot == slot;
    std::string label = waiting ? "press..." : (src.empty() ? "-" : source_label(src));
    label += "##b";
    if (waiting) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    if (ImGui::Button(label.c_str(), ImVec2(width, 0)) || (script_id && scripted(script_id))) {
        ui.rebind = {true, hotkey, target, slot, 0, sbc};
    }
    if (waiting) ImGui::PopStyleColor();
    if (sbc)
        ImGui::SetItemTooltip(waiting ? "Press a key or mouse button (Esc cancels)"
                                      : "Click to rebind; right-click (a controller's Y) for the wheel or to clear");
    else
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
                if ((!sbc || o.s.kind == SourceKind::MouseWheel) && ImGui::MenuItem(o.name)) { src = o.s; changed = true; }
        }
        ImGui::EndPopup();
    }
    return changed;
}


// ---- The settings sections ----------------------------------------------

// ----- Title names (frontend/title_db.hpp) -----

namespace tdb = frontend::titles;

struct TitleUi {
    tdb::Fetcher fetcher;
    std::string  status;
};

TitleUi& tui() {
    static TitleUi t;
    return t;
}

// A finished fetch: its message; the names are read again.
void poll_title_fetch(UiState& ui) {
    TitleUi& t = tui();
    bool ok = false;
    std::string msg;
    if (!t.fetcher.take_result(ok, msg)) return;
    t.status = msg;
    ui.notify(ok ? "Title names fetched: " + msg : "Title names fetch failed: " + msg);
    if (ok) ui.act.titles_changed = true;
}

// A title's image (its XBE's, title_icons.hpp) `size` square; false when it
// has none (yet).
bool title_icon(UiState& ui, const TitleEntry& e, float size) {
    const int slot = ui.icons && ui.icon_texture && e.valid && e.available ? ui.icons->slot(e.path) : -1;
    if (slot < 0) return false;
    float u0, v0, u1, v1;
    TitleIcons::uv(slot, u0, v0, u1, v1);
    ImGui::Image(ImTextureID(ui.icon_texture), ImVec2(size, size), ImVec2(u0, v0), ImVec2(u1, v1));
    return true;
}

// A library title's tooltip: its image, its path, and what the title names
// know of it.
void title_tooltip(UiState& ui, const TitleEntry& e) {
    const tdb::Info* in = ui.titles ? ui.titles->find(e.title_id) : nullptr;
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(px(480));
    title_icon(ui, e, px(float(TitleIcons::kSize)));
    ImGui::Text(e.available ? "%s" : "Not found: %s", e.path.c_str());
    const std::string_view pub = publisher_name(e.title_id);
    if (in || !pub.empty()) {
        std::string facts = community_id(e.title_id);
        if (!pub.empty()) facts += " (" + std::string(pub) + ")";
        if (in && !in->region.empty()) facts += ", " + in->region;
        if (in && !in->released.empty()) facts += ", released " + in->released;
        ImGui::TextUnformatted(facts.c_str());
        if (in && !in->editions.empty()) ImGui::TextColored(kDim, "Editions: %s", in->editions.c_str());
    }
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

// The title name sources: fetch, update, remove.
void title_names(UiState& ui) {
    TitleUi& t = tui();
    ImGui::SeparatorText("Title names");
    begin_block("The library's names for your titles, with region, release date and editions (point at a title), from "
                "community databases by each title's ID; a title they do not know keeps its XBE's name.  Xermu includes "
                "none of their data: Fetch downloads a source over HTTPS (curl) into your folder; nothing is downloaded "
                "otherwise.  Update fetches only what changed.");
    if (ImGui::BeginTable("tsrc", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("License", ImGuiTableColumnFlags_WidthStretch, 0.8f);
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("##act", ImGuiTableColumnFlags_WidthFixed, buttons_width({"Update", "Remove"}));
        ImGui::TableHeadersRow();
        for (const tdb::KnownSource& k : tdb::known_sources()) {
            const tdb::SourceState* st = nullptr;
            if (ui.titles)
                for (const tdb::SourceState& s : ui.titles->sources) if (s.id == k.id) st = &s;
            ImGui::PushID(k.id);
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextWrapped("%s", k.name);
            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(px(480));
                ImGui::TextUnformatted(k.url);
                ImGui::TextColored(kDim, "%s", k.note);
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::TextWrapped("%s", k.license);
            ImGui::TableSetColumnIndex(2);
            const bool fetching = t.fetcher.running() && t.fetcher.id() == k.id;
            if (fetching) ImGui::TextColored(kAccent, "fetching...");
            else if (st) ImGui::TextWrapped("%d titles, %s", st->titles, st->fetched.substr(0, 10).c_str());
            else ImGui::TextColored(kDim, "not fetched");
            ImGui::TableSetColumnIndex(3);
            ImGui::BeginDisabled(t.fetcher.running() || !ui.titles);
            if (ImGui::Button(st ? "Update" : "Fetch") || scripted(std::string("titles:fetch=") + k.id, !t.fetcher.running())) {
                if (ui.titles) t.fetcher.start(ui.titles->dir, k);
                t.status = std::string("Fetching ") + k.name + "...";
            }
            ImGui::EndDisabled();
            if (st) {
                ImGui::SameLine();
                ImGui::BeginDisabled(fetching);
                if (ImGui::Button("Remove")) {
                    tdb::remove_source(ui.titles->dir, k.id);
                    ui.act.titles_changed = true;
                }
                ImGui::EndDisabled();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (!t.status.empty()) ImGui::TextColored(kDim, "%s", t.status.c_str());
    row_end();
}

void section_library(UiState& ui) {
    Settings& s = *ui.settings;
    ImGui::SeparatorText("Library folders");
    begin_block("The folders the library looks in for your titles.  Remove one, or add one: type its path and press "
                "Add (or Enter), or choose it with Browse....  Applies at once.");
    begin_list_box("folders", int(s.library_dirs.size()), ImGui::GetFrameHeightWithSpacing());
    int remove = -1;
    const ImVec4 text = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    for (size_t i = 0; i < s.library_dirs.size(); ++i) {
        const bool gone = std::find(ui.stale.dirs.begin(), ui.stale.dirs.end(), s.library_dirs[i]) != ui.stale.dirs.end();
        if (path_entry(int(i), s.library_dirs[i], false, gone ? kGone : text, gone ? "(not found)" : nullptr, kWarn) == 1)
            remove = int(i);
    }
    if (s.library_dirs.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(kDim, "No folders yet: add one that holds your titles.");
    }
    ImGui::EndChild();
    if (remove >= 0) {
        s.library_dirs.erase(s.library_dirs.begin() + remove);
        ui.act.settings_changed = ui.act.library_changed = true;
    }
    std::string dir;
    if (add_path_field("folder", ui.folder_input, sizeof ui.folder_input, "Folder path",
                       {{"Browse...", &ui.act.browse_folder}}, dir)) {
        if (std::find(s.library_dirs.begin(), s.library_dirs.end(), dir) == s.library_dirs.end())
            s.library_dirs.push_back(dir);
        ui.act.settings_changed = ui.act.library_changed = true;
    }
    row_end();
    title_names(ui);
}

void section_emulation(UiState& ui) {
    Settings& s = *ui.settings;
    if (!begin_rows("emulation")) return;
    row(ui, "ram_mb", "RAM", "64 MB as a retail console, 128 MB as a development kit, 256 MB as an upgraded unit (titles "
               "flagged for 64 MB still see 64 MB).  Applies when a title starts.");
    for (int mb : kRamSizesMb) {
        if (mb != kRamSizesMb[0]) ImGui::SameLine();
        char label[16];
        snprintf(label, sizeof label, "%d MB", mb);
        ImGui::BeginDisabled(!ram_size_supported(mb));
        if (ImGui::RadioButton(label, s.ram_mb == mb)) { s.ram_mb = mb; ui.act.settings_changed = true; }
        ImGui::EndDisabled();
    }
    row_end();

    {   // The console board: Auto or one of the table's (board_profiles.hpp).
        namespace sx = systems::xbox;
        static std::string tip;
        sx::Board sel = sx::Board::Auto;
        sx::parse_board(s.board.c_str(), sel);
        const sx::Board shown = sel != sx::Board::Auto ? sel
                                : ui.board_running >= 0 ? sx::Board(ui.board_running) : sx::DEFAULT_BOARD;
        const sx::BoardProfile& b = sx::board_profile(shown);
        static const char* const enc[] = {"Conexant", "Focus", "Xcalibur"};
        char vals[400];
        snprintf(vals, sizeof vals,
                 "%s%s board: MCPX revision 0x%02X%s, SMC %s%s, NV2A revision 0x%02X%s, %s encoder, %s, MCPX %s boot ROM, "
                 "kernels %u-%u.",
                 sel == sx::Board::Auto ? (ui.board_running >= 0 ? "Running: the " : "Without a hint: the ") : "The ",
                 b.key, b.mcpx_revision, b.verified & sx::BOARD_MCPX ? "" : " (unverified)", b.smc_version,
                 b.verified & sx::BOARD_SMC ? "" : " (unverified)", b.gpu_revision,
                 b.verified & sx::BOARD_GPU ? "" : " (unverified)", enc[int(b.encoder)],
                 b.internal_usb_hub ? "internal USB hub" : "no internal USB hub", b.boot_rom == 10 ? "1.0" : "1.1",
                 b.first_kernel, b.last_kernel);
        tip = std::string("The console board the machine shows the guest.  Auto: a real BIOS's kernel decides; "
                          "under the HLE kernel and oxkrnl, the title's XDK (which also sets the kernel version "
                          "they report).  ") +
              vals + (b.missing ? std::string("  Partly supported: ") + b.missing + "." : std::string()) +
              "  Applies when a title starts.";
        row(ui, "board", "Console board", tip.c_str());
        int i = int(sel);
        auto item = [](void*, int k) -> const char* {
            return k == 0 ? "Auto" : systems::xbox::board_key(systems::xbox::Board(k));
        };
        if (ImGui::Combo("##board", &i, item, nullptr, int(std::size(sx::BOARD_PROFILES)) + 1)) {
            s.board = sx::board_key(sx::Board(i));
            ui.act.settings_changed = true;
        }
        if (sel != sx::Board::Auto && b.missing) {
            ImGui::SameLine();
            ImGui::TextColored(kDim, "partly supported");
        }
        row_end();

        row(ui, "video_encoder", "Video encoder", "The video encoder on the board's SMBus: the board's own (Conexant "
                                 "on 1.0-1.3, Focus on 1.4 and 1.5, Xcalibur on 1.6), or a custom one.  The HLE kernel "
                                 "and oxkrnl program only the Conexant.  Applies when a title starts.");
        static const char* const encs[] = {"The board's", "Conexant", "Focus", "Xcalibur"};
        static const char* const keys[] = {"board", "conexant", "focus", "xcalibur"};
        int e = 0;
        for (int k = 0; k < 4; ++k)
            if (s.video_encoder == keys[k]) e = k;
        if (ImGui::Combo("##video_encoder", &e, encs, 4)) {
            s.video_encoder = keys[e];
            ui.act.settings_changed = true;
        }
        row_end();
    }

    row(ui, "render_scale", "Render scale", "Internal render-target pixels per console pixel.  Not visible yet: the picture is shown "
                        "from the frame buffer in RAM, at the console's resolution.  The picture's size in the "
                        "window is the Display section's.  Applies when Xermu starts.");
    static const char* const scales[] = {"1x (native)", "2x", "3x", "4x"};
    static_assert(std::size(scales) == kMaxRenderScale);
    int scale = std::clamp(s.render_scale, 1, kMaxRenderScale) - 1;
    if (ImGui::Combo("##render_scale", &scale, scales, kMaxRenderScale)) {
        s.render_scale = scale + 1;
        ui.act.settings_changed = true;
    }
    row_end();

    row(ui, "pusher", "Push buffer parser", "Where the GPU's command stream is parsed: on the CPU, or on the GPU in a compute "
                              "shader (the same parser either way, the same picture).  Auto measures both on the "
                              "running title and keeps the faster.  Applies when a title starts.");
    {
        static const char* const modes[] = {"Auto (measured)", "CPU", "GPU"};
        static const char* const names[] = {"auto", "cpu", "gpu"};
        int m = s.pusher == "cpu" ? 1 : s.pusher == "gpu" ? 2 : 0;
        ImGui::BeginDisabled(ui.pusher_env);
        if (ImGui::Combo("##pusher", &m, modes, int(std::size(modes)))) {
            s.pusher = names[m];
            ui.act.settings_changed = true;
        }
        ImGui::EndDisabled();
    }
    env_note(ui.pusher_env, "XERMU_PUSHER");
    row_end();

    row(ui, "device_threads", "Device threads", "Emulate devices (the GPU's renderer) on their own threads.  Off is slower and deterministic, "
                          "for debugging.  Applies when a title starts.");
    ImGui::BeginDisabled(ui.device_threads_env);
    if (ImGui::Checkbox("##device_threads", &s.device_threads)) ui.act.settings_changed = true;
    ImGui::EndDisabled();
    env_note(ui.device_threads_env, "XERMU_DEVICE_THREADS");
    row_end();

    row(ui, "record_input", "Record controller input", "Write controller 1's input, stamped with the guest time, to a script that "
                                   "xermu_capture replays (--input-script): one new file per title start, in "
                                   "perf/input of Xermu's data folder.  The title then runs with device threads "
                                   "off (deterministic).  Applies when a title starts.");
    ImGui::BeginDisabled(ui.record_input_env);
    if (ImGui::Checkbox("##record_input", &s.record_input)) ui.act.settings_changed = true;
    ImGui::EndDisabled();
    env_note(ui.record_input_env, "XERMU_INPUT_RECORD");
    row_end();

    row(ui, "snapshot_every", "Rolling snapshots", "For debugging: a save state every N seconds of guest time while a title "
                                "runs (0: off), the newest kept (older ones deleted) in the title's states folder, auto/.  "
                                "The State menu's Snapshots starts the title again into one.  A save the core refuses stops "
                                "them until the title starts again, as does a disk that would have less than 1 GB free.  "
                                "The use shown is the running title's.  --snapshot-every and --snapshot-keep override these.");
    {
        ImGui::BeginDisabled(ui.snapshot_cli);
        int every = s.snapshot_every, keep = s.snapshot_keep;
        ImGui::SetNextItemWidth(px(100));
        if (ImGui::InputInt("s##snapshot_every", &every, 1, 10) && std::max(0, every) != s.snapshot_every) {
            s.snapshot_every = std::max(0, every);
            ui.act.settings_changed = true;
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(px(100));
        if (ImGui::InputInt("kept##snapshot_keep", &keep, 1, 4) && std::clamp(keep, 1, 64) != s.snapshot_keep) {
            s.snapshot_keep = std::clamp(keep, 1, 64);
            ui.act.settings_changed = true;
        }
        ImGui::EndDisabled();
        const std::string use = (ui.snapshot_cli ? std::string("set on the command line") + (ui.snapshot_use.empty() ? "" : "; ")
                                                 : std::string()) + ui.snapshot_use;
        if (!use.empty()) tag(use.c_str(), kDim);
    }
    row_end();

    // One start recorded to a file of the user's, or a recording replayed
    // (as the running bar's Input menu does).
    const InputToolsView& v = ui.input_tools;
    row("Record to a file", "Record controller 1 from the next title start to a file you choose (a number is added "
                            "rather than a file overwritten), whatever the setting above says.  Once.");
    if (ImGui::Button("Record input to...") || scripted("settings:Record input to...")) ui.act.record_to = true;
    if (!v.record_armed.empty()) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Don't##record")) ui.act.record_disarm = true;
        tag(("the next start records to " + input_tools_file_name(v.record_armed)).c_str(), kAccent);
    } else if (!v.recording.empty()) {
        tag(("recording to " + input_tools_file_name(v.recording)).c_str(), kAccent);
    }
    row_end();
    row("Replay a recording", "Replay a recording into controller 1 from the next title start, each change at the device "
                              "tick it was recorded at, with device threads off and the recording's boot clock; your "
                              "controller 1 takes over after its last change.  The title starts with the settings of "
                              "now: the recording's header names those it had.  Once.");
    if (ImGui::Button("Replay input...") || scripted("settings:Replay input...")) ui.act.replay_pick = true;
    if (!v.replay_armed.empty()) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Don't##replay")) ui.act.replay_disarm = true;
        tag(("the next start replays " + input_tools_file_name(v.replay_armed)).c_str(), kAccent);
    } else if (v.replaying) {
        tag(("replaying " + input_tools_file_name(v.replay)).c_str(), kAccent);
    }
    row_end();
    ImGui::EndTable();
}

// The DVD drive, the disc timing, the hard disk of BIOS and guest-kernel
// boots and the hard disk folder.
void section_drives(UiState& ui) {
    Settings& s = *ui.settings;
    if (!begin_rows("drives")) return;
    row(ui, "dvd", "DVD drive", "BIOS and guest-kernel boots: the disc in the emulated drive, a disc image (XISO or full "
                     "dump) or other ISO, also a disc or game folder in an archive (zip, 7z, rar, ...).  HLE "
                     "boots read the title's own folder or image as D: instead.  Applies when a title starts; "
                     "--dvd on the command line overrides it.");
    if (path_field("dvd", "Disc image (.iso), BIOS and kernel boots", s.dvd_path, ui.act.browse_dvd, "Eject"))
        ui.act.settings_changed = true;
    row_end();

    row(ui, "fast_disc", "Fast disc loading", "Skips the real disc and hard-disk transfer time, so games load faster than on a "
                             "console (inaccurate: timing-sensitive behaviour may differ).  Never used while the "
                             "network is connected: online and system-link play keep the console's timing for "
                             "everyone.  Applies when a title starts.");
    {
        // Shown at its fair value (off) while the network is on, which keeps
        // the accurate timing anyway (apply_system_settings).
        const bool locked = begin_setting(ui, "fast_disc");
        ImGui::BeginDisabled(ui.network_on);
        bool fast = s.fast_disc && !ui.network_on && !locked;
        if (check("Inaccurate##fast_disc", "Fast disc loading (inaccurate)", fast, !ui.network_on && !locked)) {
            s.fast_disc = fast;
            ui.act.settings_changed = true;
        }
        ImGui::EndDisabled();
        end_setting(locked);
        if (ui.network_on && !locked) tag("off while the network is on", kDim);
        if (ui.fast_disc_effect >= 0) tag(ui.fast_disc_effect ? "(running: fast)" : "(running: accurate)", kDim);
    }
    row_end();

    row(ui, "convert_format", "Disc conversion", "A disc slow to read (a title in an archive such as .7z or .zip, or a "
                                  "CHD image) is converted once before its first start, into the conversion cache, and "
                                  "every start after that reads the converted image.  CCI: LZ4-compressed, compact and "
                                  "fast to read.  CSO: the same LZ4 blocks in the CSO container.  XISO: uncompressed, "
                                  "the fastest to read and the most disk.  Off: titles start from their source as they "
                                  "are (an archive decodes again each time).  Plain images (.iso, .xiso), CCI and CSO "
                                  "images and XBEs are fast already and are never converted.  Images of another format "
                                  "stay in the cache until it needs their room.");
    {
        static const char* const ids[] = {"cci", "cso", "xiso", "off"};
        static const char* const labels[] = {"CCI (compressed, recommended)", "CSO (compressed)", "XISO (uncompressed)", "Off"};
        int cur = 0;
        for (int i = 0; i < int(std::size(ids)); ++i) if (s.convert_format == ids[i]) cur = i;
        for (int i = 0; i < int(std::size(ids)); ++i)
            if (scripted(std::string("settings:Disc conversion=") + ids[i]) && i != cur) {
                s.convert_format = ids[i];
                ui.act.settings_changed = true;
            }
        ImGui::SetNextItemWidth(px(260));
        if (ImGui::BeginCombo("##convert_format", labels[cur])) {
            for (int i = 0; i < int(std::size(ids)); ++i)
                if (ImGui::Selectable(labels[i], i == cur) && i != cur) {
                    s.convert_format = ids[i];
                    ui.act.settings_changed = true;
                }
            ImGui::EndCombo();
        }
    }
    row_end();

    row(ui, "convert_cache_gb", "Conversion cache", "The most the conversion cache keeps, in GB: before a conversion the "
                                    "least recently started images go until the new one fits, and the disk always keeps "
                                    "2 GB free.  A lower limit applies at once.  Clear cache removes the cache's images "
                                    "(not the one a running title reads); nothing else in its folder is touched.");
    {
        static int edit = -1;          // the field's value while it is edited
        static bool editing = false;   // the field was active last frame
        if (!editing) edit = s.convert_cache_gb;
        ImGui::SetNextItemWidth(px(120));
        const bool typing = ImGui::GetIO().WantTextInput;
        bool commit = ImGui::InputInt("GB##convert_cache_gb", &edit, 1, 10) && !typing;   // the +/- buttons
        editing = ImGui::IsItemActive();
        if (ImGui::IsItemDeactivatedAfterEdit()) commit = true;   // typed, then Enter or a click elsewhere
        ScriptClick& c = script_click();
        static const std::string kScripted = "settings:Conversion cache=";
        if (c.id.compare(0, kScripted.size(), kScripted) == 0) {
            edit = std::atoi(c.id.c_str() + kScripted.size());
            c.id.clear();
            c.done = true;
            commit = true;
        }
        if (edit < 1) edit = 1;
        if (commit && edit != s.convert_cache_gb) {
            s.convert_cache_gb = edit;
            ui.act.settings_changed = true;
        }
        char used[64];
        std::snprintf(used, sizeof used, "%.1f GB used", double(ui.convert_cache_used) / double(1ull << 30));
        tag(used, kDim);
        if (ImGui::IsItemHovered() && !ui.convert_cache_dir.empty()) ImGui::SetTooltip("%s", ui.convert_cache_dir.c_str());
        ImGui::SameLine();
        if (ImGui::Button("Clear cache") || scripted("settings:Clear conversion cache")) ui.act.clear_convert_cache = true;
    }
    row_end();

    static const char* const kinds[] = {"Persistent disk (qcow2)", "Persistent disk (raw)", "In memory", "Image file"};
    constexpr int kImageFile = 3, kInMemory = 2;
    const int kind = s.hdd_image.empty() ? (s.hdd_raw ? 1 : 0) : s.hdd_image == ":memory:" ? kInMemory : kImageFile;
    row(ui, "hdd", "Hard disk", "BIOS boots: Persistent keeps retail_disk.qcow2 in the hard disk folder (it holds only what "
                     "was written; qemu-img opens it too), or retail_disk.img (raw, sparse where the file system "
                     "allows); made and formatted on first boot.  An older retail_disk.img stays in use while "
                     "there is no retail_disk.qcow2.  In memory: a fresh disk each start, dropped at exit.  Image "
                     "file (BIOS and guest-kernel boots): a raw or qcow2 image of yours, written in place (a path "
                     "that does not exist gets a new formatted disk).  Applies when a title starts; --hdd and "
                     "--hdd-format on the command line override it.");
    {
        auto choose = [&](int k) {
            if (k == kImageFile) { ui.act.browse_hdd = true; return; }   // set when a file is picked
            s.hdd_image = k == kInMemory ? ":memory:" : "";
            if (k < kInMemory) s.hdd_raw = k == 1;
            ui.act.settings_changed = true;
        };
        for (int i = 0; i < int(std::size(kinds)); ++i)
            if (scripted(std::string("settings:Hard disk=") + kinds[i]) && i != kind) choose(i);
        if (ImGui::BeginCombo("##hdd", kinds[kind])) {
            for (int i = 0; i < int(std::size(kinds)); ++i)
                if (ImGui::Selectable(kinds[i], i == kind) && (i != kind || i == kImageFile)) choose(i);
            ImGui::EndCombo();
        }
    }
    tag(kind == kImageFile ? "BIOS and kernel boots" : "BIOS boots", kDim);
    row_end();
    if (kind == kImageFile) {
        row("Hard disk image", "The raw or qcow2 image the Image file choice uses, written in place.");
        std::string path = s.hdd_image;
        if (path_field("hdd_image", "Hard disk image (.qcow2, .img)", path, ui.act.browse_hdd) && !path.empty()) {
            s.hdd_image = path;
            ui.act.settings_changed = true;
        }
        row_end();
    }
    if (kind == kImageFile && is_raw_image(s.hdd_image)) {
        row("Convert to qcow2", "Copies the raw image to a qcow2 image next to it (only what holds data is stored), "
                                "reads the copy back and compares it, then uses it.  The raw image is kept unless "
                                "the box is ticked; it is deleted only after the copy was verified.  Not while a "
                                "title runs.");
        ImGui::BeginDisabled(ui.running || ui.hdd_convert_progress >= 0);
        if (ImGui::Button("Convert to qcow2") || scripted("settings:Convert to qcow2")) ui.act.convert_hdd = true;
        ImGui::SameLine();
        ImGui::Checkbox("Delete the .img after verifying", &ui.hdd_convert_delete);
        ImGui::EndDisabled();
        if (ui.hdd_convert_progress >= 0) tag(("converting " + std::to_string(int(ui.hdd_convert_progress * 100)) + "%").c_str(), kDim);
        row_end();
    }

    row(ui, "hdd_dir", "Hard disk folder", "Where the hard disk lives: the HLE's C:, E: ... folders (Partition1-5) and the "
                            "persistent disks.  Empty: the per-user default shown in the field.  Applies when a "
                            "title starts; --hdd-dir on the command line overrides it.");
    if (path_field("hdd_dir", ui.hdd_dir_default.c_str(), s.hdd_dir, ui.act.browse_hdd_dir))
        ui.act.settings_changed = true;
    row_end();
    ImGui::EndTable();
}

// Dashboard sources (folders, archives) with what each holds, the
// dashboard a hard disk without one gets, and the BIOS files.
void section_dashboard_bios(UiState& ui) {
    namespace media = systems::xbox::media;
    Settings& s = *ui.settings;
    const auto& found = ui.dashboards.found;
    ImGui::SeparatorText("Dashboard");
    if (begin_rows("dashboard")) {
        const int chosen = media::pick_dashboard(found, s.dashboard, 0);
        const int best = media::pick_dashboard(found, "", 0);
        auto label = [&](int i) {
            const media::FoundDashboard& d = found[size_t(i)];
            return media::dashboard_label(d.version) + "  " + d.xbe;
        };
        row("Dashboard", "The dashboard a new hard disk gets (and any whose system partition has none) when a "
                         "title starts; one already on the disk is never replaced.  The versions are those the "
                         "dashboards show themselves.  Titles that restart the console into the dashboard need one.");
        const std::string highest = best < 0 ? std::string("Highest version") : "Highest version (" + label(best) + ")";
        const std::string preview = s.dashboard.empty() || chosen < 0 ? highest : label(chosen);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        if (ImGui::BeginCombo("##dashboard", preview.c_str())) {
            if (ImGui::Selectable(highest.c_str(), s.dashboard.empty())) { s.dashboard.clear(); ui.act.settings_changed = true; }
            for (int i = 0; i < int(found.size()); ++i)
                if (ImGui::Selectable(label(i).c_str(), !s.dashboard.empty() && i == chosen)) {
                    s.dashboard = found[size_t(i)].xbe;
                    ui.act.settings_changed = true;
                }
            ImGui::EndCombo();
        }
        row_end();

        ImGui::EndTable();
    }
    ImGui::SeparatorText("Dashboard sources");
    begin_block("Folders and archives with your dashboards (xboxdash.xbe and the files beside "
                "it), searched in this order; the versions found in each are listed.  An archive "
                "inside an archive is not opened: name it as outer.zip!/inner.zip.  No dashboard "
                "comes with Xermu.  --dashboard on the command line overrides the list.");
    // A box that leaves room for the field and the BIOS rows below it.
    begin_list_box("sources", int(s.dashboards.size()), ImGui::GetFrameHeightWithSpacing() * 5);
    int remove = -1, up = -1;
    const ImVec4 text = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    for (size_t i = 0; i < s.dashboards.size(); ++i) {
        std::string versions;
        for (const media::FoundDashboard& d : found)
            if (d.source == i) versions += (versions.empty() ? "" : ", ") + media::dashboard_label(d.version);
        const std::string status = ui.dashboards.scanning ? "(looking...)"
                                   : versions.empty()     ? "(no dashboard found)"
                                                          : "(" + versions + ")";
        const int act = path_entry(int(i), s.dashboards[i], true, text, status.c_str(),
                                   versions.empty() && !ui.dashboards.scanning ? kWarn : kDim);
        if (act == 1) remove = int(i);
        if (act == 2) up = int(i);
    }
    if (s.dashboards.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(kDim, "None: titles that restart into the dashboard stop there.");
    }
    ImGui::EndChild();
    if (remove >= 0) s.dashboards.erase(s.dashboards.begin() + remove);
    if (up > 0) std::swap(s.dashboards[size_t(up)], s.dashboards[size_t(up) - 1]);
    std::string added;
    if (add_path_field("dashboards", ui.dashboard_input, sizeof ui.dashboard_input, "Folder or archive",
                       {{"Folder...", &ui.act.browse_dashboard_folder}, {"Archive...", &ui.act.browse_dashboard_archive}},
                       added) &&
        std::find(s.dashboards.begin(), s.dashboards.end(), added) == s.dashboards.end())
        s.dashboards.push_back(added);
    if (remove >= 0 || up > 0 || !added.empty()) ui.act.settings_changed = ui.act.dashboards_changed = true;
    row_end();

    ImGui::SeparatorText("BIOS");
    if (begin_rows("bios")) {
        row("BIOS files", "The BIOS image, MCPX boot ROM and 2BL key a BIOS start uses: what Xermu has, a search of "
                          "your folders and other emulators' folders, and files to choose.  A BIOS start that lacks "
                          "one opens this by itself.");
        if (ImGui::Button("Set up BIOS files...") || scripted("settings:Set up BIOS files")) ui.act.setup_bios_files = true;
        row_end();
        row("Use found files", "A BIOS start that lacks its BIOS, MCPX boot ROM or 2BL key looks for your copies in "
                               "your folders and other emulators' folders.  On: it uses one it finds.  Off: it "
                               "asks first.");
        if (ImGui::Checkbox("Without asking##use_found", &s.use_found_bios_files)) ui.act.settings_changed = true;
        row_end();
        ImGui::EndTable();
    }
}

// What the emulated console reports to games: the AV pack, the video
// standard and modes, the language and the game region.
void section_console(UiState& ui) {
    Settings& s = *ui.settings;
    if (!begin_rows("console")) return;
    row(ui, "av_pack", "AV pack", "The cable in the console's AV port.  The kernel and the dashboard offer video modes by it: "
                   "480p, 720p and 1080i only with HDTV (480p also with VGA), interlaced SDTV with the others; "
                   "none shows no picture.  Changed while a title runs it is a cable swap: the title keeps its "
                   "video mode until it restarts.");
    {
        const int pack = std::max(av_pack_index(s.av_pack), 0);
        if (choice_combo("##av_pack", "AV pack", kAvPacks, kAvPackCount, pack, kAvPacks[pack].label,
                         [&](int i) { s.av_pack = kAvPacks[i].id; }))
            ui.act.settings_changed = true;   // (App::sync_profile: a cable swap when the AV pack in effect changes)
    }
    row_end();

    row(ui, "video_standard", "Video standard", "The console's video standard, which games read: NTSC-M North America, NTSC-J Japan, "
                          "PAL-I Europe, PAL-M Brazil.  Auto: the imported console EEPROM's, else NTSC-M.  It is "
                          "not the game region.  Applies when a title starts.");
    const int vs = std::max(video_standard_index(s.video_standard), 0);
    {
        // Auto shows what it resolved to in the running machine ("Auto (NTSC-M)").
        std::string shown = kVideoStandards[vs].label;
        if (vs == 0 && !ui.video_standard_now.empty()) shown += " (" + ui.video_standard_now + ")";
        if (choice_combo("##video_standard", "Video standard", kVideoStandards, kVideoStandardCount, vs, shown.c_str(),
                         [&](int i) { s.video_standard = kVideoStandards[i].id; }))
            ui.act.settings_changed = true;
    }
    row_end();
    // PAL 60 Hz: only with PAL-I (chosen, or what Auto resolved to).
    if (s.video_standard == "pal-i" || (vs == 0 && ui.video_standard_now == "PAL-I")) {
        row(ui, "pal60", "PAL 60 Hz", "Lets PAL games that offer it run at 60 Hz (the dashboard's PAL 60 setting).  Off with "
                         "Auto keeps the EEPROM's own choice.  Applies when a title starts.");
        if (check("##pal60", "PAL 60 Hz", s.pal60)) ui.act.settings_changed = true;
        row_end();
    }

    // HDTV modes: the EEPROM's VideoFlags, as the dashboard's Video settings set them.
    row(ui, "video_modes", "Video modes", "The console's video settings (the dashboard's 480p / 720p / 1080i / widescreen), written "
                       "into the EEPROM when a title starts.  The kernel offers the HD modes only with an HDTV AV "
                       "pack (480p also with VGA).  Nothing ticked: the EEPROM's own setting.");
    for (const VideoModeChoice& m : kVideoModes) {
        if (&m != &kVideoModes[0]) ImGui::SameLine();
        bool on = (s.video_modes & m.flag) != 0;
        if (check(m.label, (std::string("Video modes=") + m.label).c_str(), on)) {
            s.video_modes = on ? (s.video_modes | m.flag) : (s.video_modes & ~m.flag);
            ui.act.settings_changed = true;
        }
    }
    row_end();
    row(ui, "video_override", "Override EEPROM", "A video choice the dashboard saved in the EEPROM wins over Video modes, unless this "
                           "is on.  Applies when a title starts.");
    if (check("##video_override", "Override EEPROM", s.video_override)) ui.act.settings_changed = true;
    row_end();

    row(ui, "language", "Language", "The console's language, as the dashboard sets it; titles that offer it show their text in "
                    "it.  Auto: the imported console EEPROM's, else English.  A language a title saves since "
                    "wins.  Applies when a title starts.");
    {
        const int li = std::max(language_index(s.language), 0);
        if (choice_combo("##language", "Language", kLanguages, kLanguageCount, li, kLanguages[li].label,
                         [&](int i) { s.language = kLanguages[i].id; }))
            ui.act.settings_changed = true;
    }
    row_end();

    row(ui, "region_follow_title", "Game region", "A console has one game region (North America, Japan or the rest of the world) and never "
                       "switches.  Follows the title: a title that does not allow the console's region is told "
                       "one it allows.  HLE boots only; the guest kernels read the region from the EEPROM.  "
                       "Applies when a title starts.");
    if (check("Follows the title (HLE)##region", "Game region follows the title", s.region_follow_title))
        ui.act.settings_changed = true;
    row_end();
    ImGui::EndTable();
}

// Host-side presentation (gpu/present_params.hpp): changes apply at once.
void section_display(UiState& ui) {
    Settings& s = *ui.settings;
    auto changed = [&] { ui.act.settings_changed = ui.act.display_changed = true; };
    if (!begin_rows("display")) return;
    row(ui, "display", "Presentation", "How the console's picture is shown on this screen (the game never sees it, so it is "
                        "allowed online).  Faithful: the right display aspect and pixel shape, sharp scaling.  "
                        "Authentic: Faithful plus the look of the AV pack's cable and a CRT television "
                        "(approximations).  Custom: the settings below.  Applies at once.");
    const bool custom = s.display_preset == systems::xbox::PresentPreset::Custom;
    if (custom)   // the combo leaves room for Reset to Faithful
        ImGui::SetNextItemWidth(std::max(px(100), std::min(control_width(), ImGui::GetContentRegionAvail().x -
                                                                                buttons_width({"Reset to Faithful"}))));
    {
        int cur = 0;
        for (int i = 0; i < kPresentPresetsInUi; ++i)
            if (kPresentPresets[i].value == s.display_preset) cur = i;
        if (choice_combo("##presentation", "Display", kPresentPresets, kPresentPresetsInUi, cur,
                         display_choice(kPresentPresets, s.display_preset)->label,
                         [&](int i) { s.display_preset = kPresentPresets[i].value; }))
            changed();
    }
    // What the preset does now (gpu/present_params.hpp: the scanout pass applies geometry and scaling only).
    const char* what = s.display_preset == systems::xbox::PresentPreset::Faithful
        ? "The picture at its real shape: 4:3, or 16:9 when the title asks for widescreen; the console's non-square "
          "pixels shown at their real width; nothing cropped; enlarged with sharp bilinear scaling."
        : s.display_preset == systems::xbox::PresentPreset::Authentic
        ? "Faithful with a television's framing: 5% cropped from each edge (overscan) and smooth scaling.  It also "
          "chooses the AV pack's cable look, SD colours with CRT gamma and a consumer CRT's scanlines and mask; "
          "those are not drawn yet."
        : nullptr;
    if (what) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kDim, "%s", what);
        ImGui::PopTextWrapPos();
    }
    systems::xbox::PresentParams& c = s.display_custom;
    if (custom) {
        ImGui::SameLine();
        if (ImGui::Button("Reset to Faithful")) {
            c = systems::xbox::present_params_for(systems::xbox::PresentPreset::Faithful);
            changed();
        }
    }
    row_end();
    ImGui::EndTable();
    if (!custom) return;

    const int page = section_pages("custom", {"Picture", "Signal", "CRT"});
    if (page < 0 || !begin_rows("custom")) return;
    auto combo = [&](const char* label, const char* tip, auto& table, auto& value) {
        row(label, tip);
        int cur = 0, n = int(std::size(table));
        for (int i = 0; i < n; ++i)
            if (table[i].value == value) cur = i;
        if (choice_combo((std::string("##") + label).c_str(), label, table, n, cur, table[cur].label,
                         [&](int i) { value = table[i].value; }))
            changed();
        row_end();
    };
    auto slider = [&](const char* label, const char* tip, float& v, float lo, float hi) {
        row(label, tip);
        if (ImGui::SliderFloat((std::string("##") + label).c_str(), &v, lo, hi, "%.2f")) changed();
        row_end();
    };
    auto toggle = [&](const char* label, const char* tip, bool& v) {
        row(label, tip);
        if (check((std::string("##") + label).c_str(), label, v)) changed();
        row_end();
    };
    if (page == 0) {
        // The monitor model sets the CRT settings at once.
        systems::xbox::MonitorPreset m = c.monitor;
        combo("Monitor", "A screen model; it sets the CRT page's settings at once.", kMonitorPresets, m);
        if (m != c.monitor) c = systems::xbox::apply_monitor(c, m);
        combo("Aspect", "The picture's shape: as the title's video mode says, or forced.", kAspectModes, c.aspect);
        toggle("Pixel aspect correction", "Show the console's pixels at their real width (they are not square).",
               c.par_correct);
        slider("Overscan", "How much of the picture's edges to crop, as a television hides them.", c.overscan, 0.0f, 0.15f);
        combo("Scaling", "How the picture is enlarged to the window.", kScaleFilters, c.scaling);
    } else if (page == 1) {
        combo("Cable", "The look of which AV cable.", kCableLooks, c.cable);
        toggle("Cable softness and bleed", "Blur and colour bleed as the cable gives them.", c.cable_effects);
        slider("Luma bandwidth", "Sharpness of brightness detail (lower: softer).", c.luma_bandwidth, 0.25f, 1.0f);
        slider("Chroma bleed", "How far colours smear sideways.", c.chroma_bleed, 0.0f, 1.0f);
        combo("Flicker filter", "Not applied yet: the picture has no flicker filter, whatever is chosen here.",
              kFlickerModes, c.flicker);
        if (c.flicker == systems::xbox::FlickerMode::Forced) {
            row("Flicker level", "The forced flicker filter's strength (not applied yet).");
            int lv = c.flicker_level;
            if (ImGui::SliderInt("##flicker_level", &lv, 0, 5)) { c.flicker_level = uint8_t(lv); changed(); }
            row_end();
        }
        combo("Interlace", "How interlaced video modes are shown.", kInterlaceModes, c.interlace);
        toggle("Video levels (16-235)", "Treat black as 16 and white as 235, as video signals do.", c.video_levels);
    } else {
        combo("Colour space", "The television's colour standard to convert to.", kColorSpaces, c.color_space);
        slider("Gamma", "The display gamma to match (a CRT is about 2.4).", c.gamma, 2.2f, 2.5f);
        slider("Scanlines", "Strength of the dark lines between a CRT's rows.", c.scanline_strength, 0.0f, 1.0f);
        slider("Scanline gap", "Height of the gap between rows.", c.scanline_gap, 0.0f, 1.0f);
        combo("Mask", "The CRT's phosphor pattern.", kMaskTypes, c.mask);
        slider("Mask strength", "How visible the phosphor pattern is.", c.mask_strength, 0.0f, 1.0f);
        slider("Bloom", "Glow around bright areas.", c.bloom, 0.0f, 1.0f);
        slider("Curvature", "Bend of the CRT's glass.", c.curvature, 0.0f, 1.0f);
        slider("Vignette", "Darkening towards the corners.", c.vignette, 0.0f, 1.0f);
    }
    ImGui::EndTable();
}

void section_audio(UiState& ui) {
    Settings& s = *ui.settings;
    auto changed = [&] { ui.act.settings_changed = ui.act.audio_changed = true; };
    if (!begin_rows("audio")) return;
    row("Output device", "The sound device's name as the system lists it; empty: the system's default.  "
                         "Applies at once.");
    char dev[128];
    snprintf(dev, sizeof dev, "%s", s.audio_device.c_str());
    if (ImGui::InputTextWithHint("##audio_device", "System default", dev, sizeof dev)) {
        s.audio_device = dev;
        changed();
    }
    row_end();

    row(ui, "audio_volume", "Volume", "Xermu's volume, and Mute to silence it.  Applies at once.", "audio_volume,audio_muted");
    if (ImGui::SliderInt("##volume", &s.audio_volume, 0, 100, "%d%%")) changed();
    ImGui::SameLine();
    if (ImGui::Checkbox("Mute", &s.audio_muted)) changed();
    row_end();

    row("In the background", "The volume while Xermu's window has no focus or is minimised: as it is, a quarter "
                             "of it, or muted.  Applies at once.");
    {
        struct Choice { const char* id; const char* label; };
        static const Choice kBackground[] = {{"keep", "Keep the volume"}, {"lower", "Lower it"}, {"mute", "Mute"}};
        int cur = 0;
        for (int i = 0; i < int(std::size(kBackground)); ++i)
            if (s.audio_background == kBackground[i].id) cur = i;
        if (choice_combo("##background", "In the background", kBackground, int(std::size(kBackground)), cur,
                         kBackground[cur].label, [&](int i) { s.audio_background = kBackground[i].id; }))
            changed();
    }
    row_end();

    // Only what the device can service: 5.1 needs six channels.
    const bool can51 = ui.audio_device_channels >= 6;
    const bool is51 = s.audio_output_51 && can51;
    char tip[400];
    snprintf(tip, sizeof tip, "%s%s",
             "Stereo or 5.1 speakers on the output device; 5.1 is offered only when the device has six channels.  "
             "Whatever the console audio mode, the title is heard: stereo titles on the front pair, 5.1 mixes "
             "downmixed for stereo speakers.  Applies at once.",
             s.audio_output_51 && !can51 ? "  (5.1 is kept for when a 5.1 device is back: stereo now.)" : "");
    row(ui, "audio_output", "Speakers", tip);
    if (ImGui::BeginCombo("##speakers", is51 ? "5.1" : "Stereo")) {
        if (ImGui::Selectable("Stereo", !is51) && s.audio_output_51) { s.audio_output_51 = false; changed(); }
        if (ImGui::Selectable("5.1", is51, can51 ? 0 : ImGuiSelectableFlags_Disabled) && !s.audio_output_51) {
            s.audio_output_51 = true;
            changed();
        }
        if (!can51 && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("This output device offers %d channels; 5.1 needs six.", ui.audio_device_channels);
        ImGui::EndCombo();
    }
    if (!can51) tag("5.1 needs a six-channel device", kDim);
    row_end();

    row(ui, "audio_mode", "Console audio mode", "The emulated console's audio setting, which titles read.  Stereo leaves the "
                              "EEPROM's own setting.  Surround and Dolby Digital: the console's encoder program "
                              "needs data Xermu does not have, so Xermu plays the title's own 5.1 mix instead "
                              "(DirectSound titles).  Applies when a title starts.");
    static const char* const modes[] = {"Stereo", "Surround", "Dolby Digital"};
    if (ImGui::Combo("##audio_mode", &s.audio_mode, modes, int(std::size(modes)))) ui.act.settings_changed = true;
    row_end();
    ImGui::EndTable();
}

void section_interface(UiState& ui) {
    Settings& s = *ui.settings;
    if (begin_rows("interface")) {
        char tip[256];
        snprintf(tip, sizeof tip, "Size of the menus and text (now %.0f%%, with the text size).  Auto follows the "
                 "screen's size: the same in a window as in fullscreen, smaller only if the window gets too small.  "
                 "Applies at once.", ui.ui_scale * 100.0f);
        row("UI scale", tip);
        {
            struct Choice { int percent; const char* label; };
            static const Choice kScales[] = {{0, "Auto"},   {100, "100%"}, {125, "125%"}, {150, "150%"},
                                             {175, "175%"}, {200, "200%"}, {250, "250%"}, {300, "300%"}};
            int cur = 0;
            for (int i = 0; i < int(std::size(kScales)); ++i)
                if (s.ui_scale == kScales[i].percent) cur = i;
            if (choice_combo("##ui_scale", "UI scale", kScales, int(std::size(kScales)), cur, kScales[cur].label,
                             [&](int i) { s.ui_scale = kScales[i].percent; }))
                ui.act.settings_changed = true;
        }
        row_end();

        row("Text size", "Larger menus and text for a TV or a handheld, or for reading at a distance.  Small is the "
                         "classic density.  On top of the UI scale; applies at once.");
        {
            struct Choice { const char* label; };
            static const Choice kNames[] = {{"Small"}, {"Normal"}, {"Large"}, {"Huge"}};
            static_assert(std::size(kNames) == frontend::kTextSizes);
            const int cur = std::clamp(s.text_size, 0, frontend::kTextSizes - 1);
            if (choice_combo("##text_size", "Text size", kNames, frontend::kTextSizes, cur, kNames[cur].label,
                             [&](int i) { s.text_size = i; }))
                ui.act.settings_changed = true;
        }
        row_end();

        row("Pause in the background", "Pause the title while Xermu's window has no focus or is minimised, and go "
                                       "on when it is back.  Never during network play: the other players' games "
                                       "keep running.");
        if (check("##pause_bg", "Pause in the background", s.pause_in_background)) ui.act.settings_changed = true;
        row_end();
        row("FPS overlay", "Frames per second and emulation speed in a corner (also in the View menu, and its "
                           "hotkey).");
        if (ImGui::Checkbox("##overlay", &s.show_overlay)) ui.act.settings_changed = true;
        row_end();
        row("Log window", "The log in a window over the picture (also in the View menu).");
        if (ImGui::Checkbox("##log_window", &s.show_log)) ui.act.settings_changed = true;
        row_end();
        ImGui::EndTable();
    }

    ImGui::SeparatorText("Logging");
    if (!begin_rows("logging")) return;
    row("Log level", kProductionLogging
                         ? "Default is off.  When on, the log goes to xermu.log next to xermu.ini ([log] file in "
                           "xermu.ini picks another); --debug also shows it on the console."
                         : "Default is debug, on the console only.  Any other choice (Debug too) also writes "
                           "xermu.log next to xermu.ini; [log] file in xermu.ini (or --log-file) picks another file.");
    {
        struct Choice { const char* label; };
        static const Choice kLevels[] = {{"Default"}, {"Off"}, {"Error"}, {"Warning"}, {"Info"}, {"Debug"}};
        static_assert(std::size(kLevels) == std::size(kLogLevelNames));
        int level = 0;
        for (int i = 0; i < int(std::size(kLogLevelNames)); ++i)
            if (s.log_level == kLogLevelNames[i]) level = i;
        if (choice_combo("##log_level", "Log level", kLevels, int(std::size(kLevels)), level, kLevels[level].label,
                         [&](int i) { s.log_level = kLogLevelNames[i]; }))
            ui.act.settings_changed = ui.act.log_changed = true;
    }
    row_end();
    row("Log file", "The file the log is written to now, or where it goes once a level is chosen.");
    const std::string& file = ui.log_file_path.empty() ? ui.log_file_default : ui.log_file_path;
    if (!ui.log_file_path.empty()) {
        if (ImGui::Button("Open its folder")) ui.act.open_log_folder = true;
        ImGui::SameLine();
    }
    ImGui::AlignTextToFramePadding();
    if (file.empty()) {
        ImGui::TextColored(kDim, "None (no settings folder)");
    } else {
        const std::string shown = middle_ellipsis(file, ImGui::GetContentRegionAvail().x);
        ImGui::TextColored(ui.log_file_path.empty() ? kDim : ImGui::GetStyleColorVec4(ImGuiCol_Text), "%s", shown.c_str());
        if (shown != file) ImGui::SetItemTooltip("%s", file.c_str());
        if (ui.log_file_path.empty()) tag("(not written now)", kDim);
    }
    row_end();
    ImGui::EndTable();
}

// Network's second page: the console's own EEPROM, which online services read.
void network_eeprom(UiState& ui) {
    Settings& s = *ui.settings;
    const bool online = s.network_nat;
    if (begin_rows("eeprom")) {
        row(ui, "eeprom", "EEPROM", "Your own console's EEPROM dump (256 bytes): its serial number, MAC address and online key "
                      "identify the console to online services.  Browse, or drop the file on the window.  Applies "
                      "when a title starts.");
        if (path_field("eeprom", "eeprom.bin", s.eeprom_path, ui.act.browse_eeprom, "Clear")) ui.act.settings_changed = true;
        row_end();
        row(ui, "eeprom_key", "EEPROM key", "Optional: your own BIOS's 16-byte EEPROM key (or a 32-byte key file) decrypts the "
                          "EEPROM's HDD key and game region.  Nothing ships with Xermu.  Applies when a title starts.");
        if (path_field("eeprom_key", "Optional", s.eeprom_key_path, ui.act.browse_eeprom_key, "Clear"))
            ui.act.settings_changed = true;
        row_end();
        row(ui, "cert_key_from_bios", "Certificate key from BIOS",
            "Take the console's certificate key from your own BIOS (the BIOS Xermu found, with its MCPX 1.0 ROM), "
            "when no key file gives one.  Titles derive their system-link and save-signature keys from it: off, "
            "they use a zero key that matches no console.  Read locally, never stored or sent.  Applies when a "
            "title starts.");
        if (ImGui::Checkbox("##cert_key_from_bios", &s.cert_key_from_bios)) ui.act.settings_changed = true;
        tag("saves made with the other key may not load", kWarn);
        row_end();
        // What the file is (re-read when a path changes).
        const std::string key = s.eeprom_path + '\n' + s.eeprom_key_path;
        if (key != ui.eeprom_checked_for) {
            ui.eeprom = describe_eeprom(s.eeprom_path, s.eeprom_key_path);
            ui.eeprom_checked_for = key;
        }
        const EepromSummary& e = ui.eeprom;
        row("Contents", "What the EEPROM file holds, and whether its checksums are right.");
        ImGui::PushTextWrapPos(0.0f);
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
        ImGui::PopTextWrapPos();
        row_end();
        ImGui::EndTable();
    }
}

// The console's MAC address (the built-in EEPROM's): this install's own,
// typed (kept only when it is a unicast address) or made anew.
void network_mac(UiState& ui) {
    Settings& s = *ui.settings;
    if (s.mac != ui.mac_edit_for) {   // changed elsewhere (New random, a reload): show it
        snprintf(ui.mac_edit, sizeof ui.mac_edit, "%s", s.mac.c_str());
        ui.mac_edit_for = s.mac;
    }
    row(ui, "mac", "MAC address", "The console's network address without an EEPROM file: each Xermu install has its own, "
                   "made at its first start, so that two on one network do not collide.  Six hex pairs, a unicast "
                   "address (the first byte even).  An EEPROM file keeps its console's own.  Applies when a title starts.");
    const float rest = buttons_width({"New random"});
    const bool wrap = field_width(rest) < 0;
    const float fit = ImGui::CalcTextSize("00:00:00:00:00:00__").x + 2 * ImGui::GetStyle().FramePadding.x;
    ImGui::SetNextItemWidth(wrap ? -FLT_MIN : std::min(field_width(rest), fit));
    if (ImGui::InputTextWithHint("##mac", "02:12:34:56:78:9A", ui.mac_edit, sizeof ui.mac_edit)) {
        const std::string m = normalize_mac(ui.mac_edit);
        if (!m.empty() && m != s.mac) {
            s.mac = m;
            ui.mac_edit_for = m;   // keep the text as typed
            ui.act.settings_changed = true;
        }
    }
    if (!wrap) ImGui::SameLine();
    if (ImGui::Button("New random") || scripted("settings:MAC address=New random")) {
        s.mac.clear();
        ensure_console_mac(s);
        ui.act.settings_changed = true;
    }
    const char* env = getenv("XERMU_MAC");
    const std::string env_mac = env ? normalize_mac(env) : std::string();
    if (normalize_mac(ui.mac_edit).empty()) tag("not a unicast MAC address: not saved", kWarn);
    else if (!s.eeprom_path.empty()) tag("not used: the EEPROM file's own", kDim);
    else if (!env_mac.empty()) tag(("not used: XERMU_MAC=" + env_mac).c_str(), kDim);
    row_end();
}

// Network: one toggle for the common case, then what going online needs
// (pages: Connection, EEPROM).
void section_network(UiState& ui) {
    const int page = section_pages("network", {"Connection", "EEPROM"});
    if (page == 1) network_eeprom(ui);
    if (page != 0) return;
    Settings& s = *ui.settings;
    const bool online = s.network_nat;
    if (begin_rows("network")) {
        row(ui, "network_nat", "Online (NAT)", "Off: no network cable.  Online: the console reaches the internet through Xermu (DHCP, "
                            "DNS from this computer, UDP and TCP), as behind a home router; system link to other "
                            "consoles is not bridged.  Online, titles run unmodified at real-time speed: patched or "
                            "sped-up games fall out of step with other players.  Applies when a title starts.");
        ImGui::BeginDisabled(ui.network_env);
        if (ImGui::Checkbox("##nat", &s.network_nat)) ui.act.settings_changed = true;
        ImGui::EndDisabled();
        if (ui.network_env) tag(("set by XERMU_NET=" + ui.network_env_value).c_str(), kDim);
        row_end();
        network_mac(ui);
        // System link over a bridge (net_tap.hpp): no setting yet, only
        // XERMU_NET=tap:NAME; said plainly where the build has none.
        row("Bridge (tap)", "System link: the console's network bridged to a tap device you set up (on a LAN "
                            "segment with other consoles or Xermus), instead of the NAT.  Started with "
                            "XERMU_NET=tap:NAME; Xermu opens an existing tap only.  Linux only so far.");
        ImGui::PushTextWrapPos(0.0f);
        ImGui::AlignTextToFramePadding();
        if (!net_tap_supported())
            ImGui::TextColored(kDim, "Not available on this system: bridged networking is Linux-only so far");
        else if (ui.network_env && ui.network_env_value.rfind("tap:", 0) == 0)
            ImGui::TextColored(kAccent, "On: %s (XERMU_NET)", ui.network_env_value.c_str());
        else
            ImGui::TextColored(kDim, "Off: start Xermu with XERMU_NET=tap:NAME to bridge to tap device NAME");
        ImGui::PopTextWrapPos();
        row_end();
        if (ui.running) {   // the guest's network right now
            row("Now", "The running console's network: NAT or the bridge, the link, the DHCP lease, DNS answers or "
                       "frames, the last error, and the console's MAC address.");
            const NetStatusView& n = ui.net_status;
            const bool on = n.mode != NetStatusView::Mode::Off;
            const bool bad = on && (!n.up || !n.link_up || !n.last_error.empty());
            ImGui::PushTextWrapPos(0.0f);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(bad ? kWarn : (on ? kAccent : kDim), "%s", format_net_status(n).c_str());
            ImGui::PopTextWrapPos();
            row_end();
        }
        ImGui::EndTable();
    }

    ImGui::SeparatorText("Insignia");
    ImGui::TextWrapped("Insignia revives Xbox Live for the original Xbox.  It needs your own console's EEPROM "
                       "(EEPROM page), and its hard disk to sign up; you sign up with Insignia, never in Xermu.");
    ImGui::TextLinkOpenURL("insignia.live", "https://insignia.live/");
    if (ui.modified_xbe && online) {
        ImGui::Spacing();
        ImGui::TextColored(kWarn, "The running title's XBE is modified (%s): other players may see it misbehave.",
                           ui.modified_xbe_detail.c_str());
    }
}

// Input's first page: what feeds each port, and the mouse and stick tuning.
void input_ports(UiState& ui) {
    Settings& s = *ui.settings;
    ImGui::SeparatorText("Controller ports");
    begin_block("What feeds each of the console's four controller ports.  Auto: port 1 = keyboard/mouse + "
                "gamepad 1, port N = gamepad N.  Applies at once.");
    static const char* kPortLabels[] = {"Auto", "Keyboard & mouse", "Gamepad 1", "Gamepad 2", "Gamepad 3",
                                        "Gamepad 4", "Unplugged"};
    constexpr int kPortOptions = int(std::size(kPortLabels));
    if (ImGui::BeginTable("ports", device::usb::XBOX_PAD_PORTS, ImGuiTableFlags_SizingStretchSame)) {
        for (int p = 0; p < device::usb::XBOX_PAD_PORTS; ++p) {
            ImGui::TableNextColumn();
            ImGui::PushID(p);
            int cur = 0;
            for (int i = 0; i < kPortOptions; ++i)
                if (s.ports[size_t(p)] == kPortSettings[i]) cur = i;
            ImGui::Text("Port %d", p + 1);
            if (ui.running) {   // under the name: the columns are narrow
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
    if (ui.gamepads.empty()) ImGui::TextColored(kDim, "No gamepads connected.");
    for (size_t i = 0; i < ui.gamepads.size(); ++i)
        ImGui::Text("Gamepad %d: %s", int(i) + 1, ui.gamepads[i].c_str());
    row_end();

    // The device each port holds (XboxOptions::port_devices): plugged in
    // when the title starts.
    ImGui::SeparatorText("Devices in the ports");
    if (begin_rows("port_devices")) {
        struct Dev { const char* label; const char* value; };
        static const Dev kDevs[] = {{"Xbox controller", "controller"}, {"Steel Battalion controller", "sbc"}};
        // XERMU_PORT_DEVICES: its devices, shown (not saved).
        std::array<std::string, device::usb::XBOX_PAD_PORTS> env_devs;
        if (ui.port_devices_env) env_devs = port_devices_from_spec(ui.port_devices_env_value);
        for (int p = 0; p < device::usb::XBOX_PAD_PORTS; ++p) {
            std::string& cur = ui.port_devices_env ? env_devs[size_t(p)] : s.port_devices[size_t(p)];
            char label[32];
            snprintf(label, sizeof label, "Port %d", p + 1);
            ImGui::PushID(p);
            row(ui, "port_devices", label,
                "The device in this port: an Xbox controller, or the Steel Battalion controller (its sticks, pedals "
                "and main buttons from the port's bindings, its panel buttons from the Steel Battalion page).  "
                "Applies when the title starts.");
            ImGui::BeginDisabled(ui.port_devices_env);
            const std::string script = "settings:port" + std::to_string(p + 1) + "_device=";
            for (const Dev& d : kDevs)
                if (scripted(script + d.value, !ui.port_devices_env) && cur != d.value) {
                    cur = d.value;
                    ui.act.settings_changed = true;
                }
            const bool usb = cur.rfind("usb:", 0) == 0;   // a host USB device (the settings file)
            std::string preview = usb ? "USB device " + cur.substr(4) : "Xbox controller";
            for (const Dev& d : kDevs)
                if (cur == d.value) preview = d.label;
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##dev", preview.c_str())) {
                for (const Dev& d : kDevs)
                    if (ImGui::Selectable(d.label, cur == d.value) && cur != d.value) {
                        cur = d.value;
                        ui.act.settings_changed = true;
                    }
                if (usb) ImGui::Selectable(preview.c_str(), true);
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            env_note(ui.port_devices_env, "XERMU_PORT_DEVICES");
            row_end();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    ImGui::SeparatorText("Tuning");
    if (begin_rows("tuning")) {
        row(ui, "mouse_sensitivity", "Mouse sensitivity", "How far the stick moves for a mouse movement.");
        if (ImGui::SliderFloat("##mouse_sens", &s.tuning.mouse_sensitivity, 0.1f, 5.0f, "%.2f")) ui.act.settings_changed = true;
        row_end();
        row(ui, "mouse_invert_y", "Invert mouse Y", "Moving the mouse up moves the stick down, as some players prefer for aiming.");
        if (ImGui::Checkbox("##invert_y", &s.tuning.mouse_invert_y)) ui.act.settings_changed = true;
        row_end();
        row(ui, "stick_smoothing", "Key smoothing", "Time for keys and the mouse to sweep a stick from centre to full; off = instant.");
        if (ImGui::SliderFloat("##smoothing", &s.tuning.stick_smoothing, 0.0f, 0.5f,
                               s.tuning.stick_smoothing > 0 ? "%.2f s" : "off"))
            ui.act.settings_changed = true;
        row_end();
        row(ui, "pad_deadzone", "Pad deadzone", "How far a gamepad's stick must move before it counts (against drift).");
        if (ImGui::SliderFloat("##deadzone", &s.tuning.pad_deadzone, 0.0f, 0.5f, "%.2f")) ui.act.settings_changed = true;
        row_end();
        ImGui::EndTable();
    }
}

// Input's Steel Battalion page: the keys of the controller's panel buttons.
void input_sbc(UiState& ui) {
    Settings& s = *ui.settings;
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kDim, "For a port holding the Steel Battalion controller (Ports page).  The port's controller "
                             "bindings drive its sticks, pedals and main buttons: left stick aim, right stick sight, "
                             "d-pad left / right the rotation lever, d-pad up / down the gears, the triggers the "
                             "left and right pedals, A main weapon, B fire, X lock-on, Y sight change, Black weapon "
                             "sub, White magazine change, Start, Back ignition.  The keys below press the panel's "
                             "buttons as well.");
    ImGui::PopTextWrapPos();
    // Per-game keys (profiles.hpp), as the bindings.
    ImVec4 note_col = kDim;
    const char* note = profile_note(ui, "sbc_keys", nullptr, note_col);
    const char* reset = g_row_reset;
    const bool held = g_row_disable;
    g_row_reset = nullptr;
    g_row_disable = false;
    if (note) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(note_col, "Keys: %s", note);
        if (reset) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Use all games##sbc_keys") || scripted("settings:reset=sbc_keys"))
                s_ui_reset_request() = "sbc_keys";
        }
    }
    ImGui::BeginDisabled(held);
    if (ImGui::Button("Reset to defaults##sbc") || scripted("settings:sbc_defaults", !held)) {
        s.sbc_keys = SbcKeys::defaults();
        ui.act.settings_changed = true;
    }
    ImGui::SameLine();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kDim, "Click a cell (or press A on it), then press the key.");
    ImGui::PopTextWrapPos();
    if (ImGui::BeginTable("sbc_keys", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                         ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0, std::max(ImGui::GetContentRegionAvail().y, ImGui::GetFrameHeightWithSpacing() * 4)))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Button", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupColumn("Key", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableHeadersRow();
        for (int b = 0; b < device::usb::SBC_BUTTON_COUNT; ++b) {
            const char* id = sbc_button_id(b);
            if (!id) continue;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(sbc_button_label(b));
            ImGui::TableSetColumnIndex(1);
            ImGui::PushID(b);
            const std::string script = std::string("sbc:") + id;
            if (binding_button(ui, s.sbc_keys.key[b], false, b, 0, -1, true, script.c_str()))
                ui.act.settings_changed = true;
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
    if (held && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", kProfileOnlineTip);
}

void section_input(UiState& ui) {
    Settings& s = *ui.settings;
    const int page = section_pages("input", {"Ports", "Bindings", "Steel Battalion"});
    if (page == 0) input_ports(ui);
    if (page == 2) input_sbc(ui);
    if (page != 1) return;
    if (begin_rows("preview")) {
        row("Port 1 now", "What controller 1 sends right now: to check the bindings.");
        const device::usb::XboxPadInput& p = ui.pad_preview[0];
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kDim, "buttons %04X  A %d B %d X %d Y %d  LT %d RT %d  L %d,%d  R %d,%d", p.buttons,
                           p.analog[0], p.analog[1], p.analog[2], p.analog[3], p.analog[6], p.analog[7],
                           p.thumb[0], p.thumb[1], p.thumb[2], p.thumb[3]);
        ImGui::PopTextWrapPos();
        row_end();
        ImGui::EndTable();
    }
    // Per-game bindings (profiles.hpp): marked, with the way back to the
    // all-games table; read-only for this game while online.
    ImVec4 note_col = kDim;
    const char* note = profile_note(ui, "bindings", nullptr, note_col);
    const char* reset = g_row_reset;
    const bool held = g_row_disable;
    g_row_reset = nullptr;
    g_row_disable = false;
    if (note) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(note_col, "Bindings: %s", note);
        if (reset) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Use all games##bindings") || scripted("settings:reset=bindings"))
                s_ui_reset_request() = "bindings";
        }
    }
    ImGui::BeginDisabled(held);
    if (ImGui::Button("Reset to defaults")) {
        s.bindings = Bindings::defaults();
        ui.act.settings_changed = true;
    }
    ImGui::SameLine();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kDim, "Click a cell (or press A on it), then press the input.");
    ImGui::PopTextWrapPos();
    if (ImGui::BeginTable("bindings", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                         ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0, std::max(ImGui::GetContentRegionAvail().y, ImGui::GetFrameHeightWithSpacing() * 4)))) {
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
    ImGui::EndDisabled();
    if (held && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("%s", kProfileOnlineTip);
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

void section_hotkeys(UiState& ui) {
    Settings& s = *ui.settings;
    if (ImGui::Button("Reset hotkeys")) {
        s.hotkeys = Hotkeys{};
        ui.act.settings_changed = true;
    }
    ImGui::SameLine();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kDim, "Xermu's shortcuts; they never reach the title.  Click a cell, then press the keys.");
    ImGui::PopTextWrapPos();
    if (ImGui::BeginTable("hotkeys", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY,
                          ImVec2(0, ImGui::GetContentRegionAvail().y))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Primary", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Alternative", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableHeadersRow();
        for (int i = 0; i < kHotkeyCount; ++i) {
            HotkeyBinding& b = s.hotkeys.bindings[size_t(i)];
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::AlignTextToFramePadding();
            ImGui::TextWrapped("%s", kHotkeyInfo[i].label);
            for (int slot = 0; slot < 2; ++slot) {
                ImGui::TableSetColumnIndex(slot + 1);
                ImGui::PushID(i * 2 + slot);
                if (chord_button(ui, b.slot(slot), i, slot, -1)) ui.act.settings_changed = true;
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
}

} // namespace

namespace {

std::string library_patches(UiState& ui, uint32_t title_id);   // the Patches column (below, with the patch windows)
void library_patches_cell(UiState& ui, const TitleEntry& e);   // its cell: the patches in colour, a menu to change them

// What the library's columns need once per frame.
struct LibContext {
    UiState& ui;
    int64_t now;
    std::map<std::string, const PlayRecord*> played;
    systems::xbox::Board board = systems::xbox::Board::Auto;
};

LibContext lib_context(UiState& ui) {
    LibContext c{ui, int64_t(std::time(nullptr)), {}, systems::xbox::Board::Auto};
    for (const PlayRecord& r : ui.settings->played) c.played[r.path] = &r;
    if (!systems::xbox::parse_board(ui.settings->board.c_str(), c.board)) c.board = systems::xbox::Board::Auto;
    return c;
}

// A cell: its text and sort key.
LibKey lib_cell(LibContext& c, LibCol col, const TitleEntry& e) {
    auto it = c.played.find(e.path);
    const PlayRecord* pr = it == c.played.end() ? nullptr : it->second;
    switch (col) {
    case LibCol::Title: return {e.title, 0};
    case LibCol::Region: return {region_text(e.region), 0};
    case LibCol::Patches: return {library_patches(c.ui, e.title_id), 0};
    case LibCol::LastPlayed: return {last_played_text(pr ? pr->last : 0, c.now), pr ? pr->last : 0};
    case LibCol::Id: return {community_id(e.title_id), 0};
    case LibCol::Xdk: return {e.xdk ? std::to_string(e.xdk) : kUnknown, e.xdk};
    case LibCol::Board: {
        if (c.board == systems::xbox::Board::Auto && !e.xdk) return {kUnknown, 0};
        const systems::xbox::BoardChoice b = systems::xbox::resolve_board(c.board, 0, e.xdk, 0);
        return {std::string(systems::xbox::board_profile(b.board).key) + (c.board == systems::xbox::Board::Auto ? " (Auto)" : ""), 0};
    }
    case LibCol::PlayTime: return {play_time_text(pr ? pr->seconds : 0), pr ? int64_t(pr->seconds) : 0};
    case LibCol::Size: return {size_text(e.size), int64_t(e.size)};
    case LibCol::File: {   // the image or archive file; a game folder's name
        const std::string file = path_to_utf8(path_from_utf8(vfs::parse_path(e.path).real_path).filename());
        return {vfs::extension(file) == ".xbe" || vfs::extension(file) == ".XBE" ? e.folder : file, 0};
    }
    }
    return {};
}

// The rows of each section (Recent, Library) sorted by the header's choice.
void sort_sections(std::vector<Row>& rows, LibContext& c) {
    const UiState& ui = c.ui;
    if (ui.lib_sort_col < 0 || (ui.lib_sort_col == int(LibCol::Title) && !ui.lib_sort_desc)) return;   // title order already
    for (size_t a = 0; a < rows.size();) {
        if (!rows[a].entry) { ++a; continue; }
        size_t b = a;
        while (b < rows.size() && rows[b].entry) ++b;
        std::vector<Row> part(rows.begin() + long(a), rows.begin() + long(b));
        sort_lib_rows(part, LibCol(ui.lib_sort_col), ui.lib_sort_desc, [&](const Row& r) { return lib_cell(c, LibCol(ui.lib_sort_col), *r.entry); });
        std::copy(part.begin(), part.end(), rows.begin() + long(a));
        a = b;
    }
}

// The table's columns: the chosen ones in their order, then the others
// (hidden; the header's right-click menu shows them).  The table's id
// follows the choice, so a changed choice declares them afresh.
std::vector<LibCol> lib_columns_declared(const Settings& s) {
    std::vector<LibCol> cols = parse_lib_cols(s.library_columns);
    for (int i = 0; i < kLibColCount; ++i)
        if (std::find(cols.begin(), cols.end(), LibCol(i)) == cols.end()) cols.push_back(LibCol(i));
    return cols;
}

void lib_setup_columns(const UiState& ui, const std::vector<LibCol>& decl, size_t shown) {
    for (size_t i = 0; i < decl.size(); ++i) {
        const LibCol c = decl[i];
        ImGuiTableColumnFlags f = i < shown ? 0 : ImGuiTableColumnFlags_DefaultHide;
        if (c == LibCol::Title) f |= ImGuiTableColumnFlags_NoHide;
        if (int(c) == ui.lib_sort_col) f |= ImGuiTableColumnFlags_DefaultSort | (ui.lib_sort_desc ? ImGuiTableColumnFlags_PreferSortDescending : 0);
        const bool stretch = c == LibCol::Title || c == LibCol::Patches || c == LibCol::File;
        const float w = c == LibCol::Title ? 2.5f : stretch ? 1.0f : px(c == LibCol::Region || c == LibCol::LastPlayed || c == LibCol::Board ? 110.0f : 80.0f);
        ImGui::TableSetupColumn(kLibCols[int(c)].label, f | (stretch ? ImGuiTableColumnFlags_WidthStretch : ImGuiTableColumnFlags_WidthFixed), w,
                                ImGuiID(c));
    }
}

// After the header: the sort picked, and the columns shown and their order
// (saved when changed).
void lib_read_columns(UiState& ui, const std::vector<LibCol>& decl) {
    if (ImGuiTableSortSpecs* sp = ImGui::TableGetSortSpecs(); sp && sp->SpecsDirty) {
        ui.lib_sort_col = sp->SpecsCount ? int(sp->Specs[0].ColumnUserID) : -1;
        ui.lib_sort_desc = sp->SpecsCount && sp->Specs[0].SortDirection == ImGuiSortDirection_Descending;
        sp->SpecsDirty = false;
    }
    const ImGuiTable* t = ImGui::GetCurrentTable();
    std::vector<std::pair<int, LibCol>> shown;
    for (size_t i = 0; i < decl.size(); ++i)
        if (ImGui::TableGetColumnFlags(int(i)) & ImGuiTableColumnFlags_IsEnabled) shown.push_back({t->Columns[int(i)].DisplayOrder, decl[i]});
    std::sort(shown.begin(), shown.end());
    std::vector<LibCol> cols;
    for (const auto& [order, c] : shown) cols.push_back(c);
    // The scripted test: "library:sort=<id>[ desc]" as a header click,
    // "library:column=<id>" as the header menu's toggle.
    for (size_t i = 0; i < decl.size(); ++i) {
        const std::string sort = "library:sort=" + std::string(kLibCols[int(decl[i])].id);
        if (scripted(sort)) ImGui::TableSetColumnSortDirection(int(i), ImGuiSortDirection_Ascending, false);
        if (scripted(sort + " desc")) ImGui::TableSetColumnSortDirection(int(i), ImGuiSortDirection_Descending, false);
        if (decl[i] != LibCol::Title && scripted("library:column=" + std::string(kLibCols[int(decl[i])].id))) {
            auto at = std::find(cols.begin(), cols.end(), decl[i]);
            if (at == cols.end()) cols.push_back(decl[i]);
            else cols.erase(at);
        }
    }
    const std::string now = format_lib_cols(cols);
    if (now != ui.settings->library_columns) {
        ui.settings->library_columns = now;
        ui.act.settings_changed = true;
    }
}

// A row's cells after the title.
void lib_draw_cells(LibContext& c, const std::vector<LibCol>& decl, const TitleEntry& e) {
    for (size_t i = 0; i < decl.size(); ++i) {
        if (decl[i] == LibCol::Title || !ImGui::TableSetColumnIndex(int(i))) continue;
        if (decl[i] == LibCol::Patches) { library_patches_cell(c.ui, e); continue; }
        const LibKey k = lib_cell(c, decl[i], e);
        ImGui::TextUnformatted(k.text.c_str());
        if (decl[i] == LibCol::Id && e.title_id && ImGui::IsItemHovered()) ImGui::SetTooltip("%08X", e.title_id);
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
    LibContext lib = lib_context(ui);
    sort_sections(rows, lib);
    ui.lib_first.clear();   // the Library section's first title (the scripted test)
    ui.lib_first_patches.clear();
    for (size_t i = 0; i + 1 < rows.size(); ++i)
        if (!rows[i].entry && std::string_view(rows[i].header) == "Library" && rows[i + 1].entry) ui.lib_first = rows[i + 1].entry->path;
    std::vector<int> selectable;
    for (size_t i = 0; i < rows.size(); ++i)
        if (rows[i].entry) selectable.push_back(int(i));
    const int nsel = int(selectable.size());
    if (nsel) ui.selected = std::clamp(ui.selected, 0, nsel - 1);
    else ui.selected = 0;
    if (enter && nsel) launch(ui, *rows[size_t(selectable[size_t(ui.selected)])].entry);

    const float footer = ImGui::GetFrameHeightWithSpacing() * (ui.extra_boots.empty() ? 1.0f : 2.0f) + 4;
    const std::vector<LibCol> decl = lib_columns_declared(s);
    const size_t shown_cols = parse_lib_cols(s.library_columns).size();
    const int title_col = int(std::find(decl.begin(), decl.end(), LibCol::Title) - decl.begin());
    const std::string table_id = "titles##" + s.library_columns;
    if (ImGui::BeginTable(table_id.c_str(), int(decl.size()),
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp |
                              ImGuiTableFlags_BordersOuterH | ImGuiTableFlags_Sortable | ImGuiTableFlags_SortTristate |
                              ImGuiTableFlags_Hideable | ImGuiTableFlags_Reorderable,
                          ImVec2(0, ImGui::GetContentRegionAvail().y - footer))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        lib_setup_columns(ui, decl, shown_cols);
        ImGui::TableHeadersRow();
        lib_read_columns(ui, decl);
        int sel_index = 0;
        for (size_t i = 0; i < rows.size(); ++i) {
            const Row& r = rows[i];
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(title_col);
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
            // The title's image before its name (a blank of its size while it is read or when it has none).
            const float icon = ImGui::GetTextLineHeight();
            if (ui.icon_texture) {
                if (!title_icon(ui, e, icon)) ImGui::Dummy(ImVec2(icon, icon));
                ImGui::SameLine();
            }
            if (ImGui::Selectable(e.title.c_str(), sel, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap)) {
                ui.selected = sel_index;
                launch(ui, e);
            }
            if (ui.gamepad_mode && ImGui::IsItemFocused() && ui.selected != sel_index) {
                ui.selected = sel_index;
                ImGui::SetScrollHereY();
            }
            if (ImGui::IsItemHovered()) title_tooltip(ui, e);
            if (ImGui::BeginPopupContextItem("title_menu")) {
                if (ImGui::MenuItem("Launch", nullptr, false, e.available)) launch(ui, e);
                if (ImGui::MenuItem("Game patches...")) open_patches(ui, e);
                if (ImGui::MenuItem("Game settings...", nullptr, false, e.title_id != 0)) {
                    ui.act.game_settings = e.title_id;
                    ui.act.game_settings_title = e.title;
                }
                if (ImGui::MenuItem("Report compatibility...")) open_report(ui, e);
                ImGui::EndPopup();
            }
            if (scripted("library:patches=" + e.title)) open_patches(ui, e);
            if (scripted("library:settings=" + e.title) && e.title_id) {
                ui.act.game_settings = e.title_id;
                ui.act.game_settings_title = e.title;
            }
            if (scripted("library:report=" + e.title)) open_report(ui, e);
            if (ImGui::IsItemFocused() && ui.gamepad_mode && !overlay_open && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false))
                open_patches(ui, e);
            if (sel && ImGui::IsWindowAppearing()) ImGui::SetScrollHereY();
            lib_draw_cells(lib, decl, e);
            if (dim) ImGui::PopStyleColor();
            ImGui::PopID();
            if (sel && (ImGui::IsKeyPressed(ImGuiKey_UpArrow) || ImGui::IsKeyPressed(ImGuiKey_DownArrow)))
                ImGui::SetScrollHereY();
            ++sel_index;
        }
        if (rows.empty()) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(title_col);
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
            if (ImGui::SmallButton(ui.extra_boots[i].c_str()) || scripted("library:" + ui.extra_boots[i])) ui.act.extra_boot = int(i);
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

// The running bar's Input menu: record to a file or replay one from the
// next start (frontend/input_tools.hpp), frame advance.  The scripted test
// clicks its items closed or open (bar:<label>).
static void input_menu(UiState& ui) {
    const Hotkeys& h = ui.settings->hotkeys;
    const InputToolsView& v = ui.input_tools;
    const bool open = ImGui::BeginMenu("Input");
    auto item = [&](const char* label, const std::string& keys, bool selected, bool enabled) {
        const bool clicked = scripted(std::string("bar:") + label, enabled);
        return (open && ImGui::MenuItem(label, keys.empty() ? nullptr : keys.c_str(), selected, enabled)) || clicked;
    };
    if (item("Record input to...", "", !v.record_armed.empty(), true)) ui.act.record_to = true;
    if (open) ImGui::SetItemTooltip("Record controller 1 from the next start (Restart) to a file that Replay input... "
                                    "and xermu_capture replay");
    if (!v.record_armed.empty() && item("Don't record at the next start", "", false, true)) ui.act.record_disarm = true;
    if (item("Replay input...", "", !v.replay_armed.empty(), true)) ui.act.replay_pick = true;
    if (open) ImGui::SetItemTooltip("Replay a recording into controller 1 from the next start (Restart)");
    if (!v.replay_armed.empty() && item("Don't replay at the next start", "", false, true)) ui.act.replay_disarm = true;
    if (open) ImGui::Separator();
    // Networked play: no frame advance (as no pause).
    const bool can_advance = !ui.halted && (!ui.networked_play || v.frame_advance);
    if (item("Frame advance", h.shown(HotkeyAction::FrameAdvance), v.frame_advance, can_advance)) ui.act.frame_advance = true;
    if (open && !can_advance && ui.networked_play && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s", kPauseOffTip);
    if (item("Next frame", h.shown(HotkeyAction::NextFrame), false, v.frame_advance && v.frame_waiting))
        ui.act.next_frame = true;
    if (open) {
        if (!v.record_armed.empty() || !v.replay_armed.empty()) {
            ImGui::Separator();
            const std::string& f = v.record_armed.empty() ? v.replay_armed : v.record_armed;
            ImGui::TextColored(kDim, "The next start %s %s", v.record_armed.empty() ? "replays" : "records to",
                               input_tools_file_name(f).c_str());
        }
        ImGui::EndMenu();
    }
}

// The running bar's State menu (frontend/state_slots.hpp): save to and
// load from the hotkeys' slot, and which slot that is.  The scripted test
// clicks bar:Save state, bar:Load state, bar:Slot <N>.
static void state_menu(UiState& ui) {
    const Hotkeys& h = ui.settings->hotkeys;
    const UiState::StateSlotsView& v = ui.state_slots;
    const bool open = ImGui::BeginMenu("State");
    auto item = [&](const std::string& label, const std::string& keys, bool selected, bool enabled) {
        const bool clicked = scripted("bar:" + label, enabled);
        return (open && ImGui::MenuItem(label.c_str(), keys.empty() ? nullptr : keys.c_str(), selected, enabled)) || clicked;
    };
    const std::string n = std::to_string(v.slot);
    if (item("Save state", h.shown(HotkeyAction::SaveState), false, v.usable && !v.busy)) ui.act.state_save = v.slot;
    if (open) ImGui::SetItemTooltip("Save the title to slot %s (a device not saved yet refuses, with the reason)", n.c_str());
    if (item("Load state", h.shown(HotkeyAction::LoadState), false, v.usable && !v.busy)) ui.act.state_load = v.slot;
    if (open) ImGui::SetItemTooltip("Start the title again from slot %s", n.c_str());
    if (open) ImGui::Separator();
    for (int i = 1; i <= int(v.labels.size()); ++i)
        if (item("Slot " + std::to_string(i), "", v.slot == i, true)) ui.act.state_slot = i;
    if (open) {
        ImGui::Separator();
        for (const std::string& l : v.labels) ImGui::TextColored(kDim, "%s", l.c_str());
    }
    // The rolling snapshots (Settings > Emulation), newest first: a click
    // starts the title again into one.  The scripted test: bar:Snapshot <N>.
    bool snaps = false;
    if (open && !v.snapshots.empty()) {
        ImGui::Separator();
        snaps = ImGui::BeginMenu("Snapshots", v.usable && !v.busy);
    }
    for (int i = 0; i < int(v.snapshots.size()); ++i) {
        const bool clicked = scripted("bar:Snapshot " + std::to_string(i + 1), v.usable && !v.busy);
        if ((snaps && ImGui::MenuItem((v.snapshots[size_t(i)] + "##snap" + std::to_string(i)).c_str())) || clicked)
            ui.act.snapshot_load = i + 1;
    }
    if (snaps) {
        ImGui::Separator();
        ImGui::TextColored(kDim, "Loading one starts the title again into it");
        ImGui::EndMenu();
    }
    if (open) ImGui::EndMenu();
}

// The Report dialog for the running title: its library entry, else one
// from its file (already read when it started).
static void open_running_report(UiState& ui) {
    if (ui.library)
        for (const TitleEntry& e : *ui.library)
            if (e.path == ui.running_path) { open_report(ui, e); return; }
    TitleEntry e = ui.running_path.empty() ? TitleEntry{} : make_entry(ui.running_path);
    if (!ui.title.empty()) e.title = ui.title;
    open_report(ui, e);
}

// A title unpacking from its archive before its first start: over the
// library, or over a running title when one was opened during play.
void draw_unpack(UiState& ui) {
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
}

// A disc slow to read converting before its first start: over the library,
// or over a running title when one was opened during play.
void draw_convert(UiState& ui) {
    if (ui.convert.active && !ImGui::IsPopupOpen("Converting")) ImGui::OpenPopup("Converting");
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Converting", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
        if (!ui.convert.active) {
            ImGui::CloseCurrentPopup();
        } else {
            ImGui::Text("Starting %s", ui.convert.title.c_str());
            ImGui::TextColored(kDim, "First start only: converting the disc to %s in the conversion cache;",
                               ui.convert.format.c_str());
            ImGui::TextColored(kDim, "later starts read the converted image at once (Settings > Disc conversion).");
            if (ui.convert.replaces) ImGui::TextColored(kWarn, "Then the running title stops and this one starts.");
            char overlay[96];
            if (!ui.convert.writing)
                snprintf(overlay, sizeof overlay, "finding the disc...");
            else if (ui.convert.total)
                snprintf(overlay, sizeof overlay, "%.0f%%   %.0f / %.0f MB   %.0f MB/s",
                         100.0 * double(ui.convert.done) / double(ui.convert.total), double(ui.convert.done) / 1e6,
                         double(ui.convert.total) / 1e6, ui.convert.mb_per_s);
            else
                snprintf(overlay, sizeof overlay, "starting...");
            const float frac = ui.convert.writing && ui.convert.total ? float(double(ui.convert.done) / double(ui.convert.total)) : 0.0f;
            ImGui::ProgressBar(frac, ImVec2(px(420), 0), overlay);
            if (ImGui::Button("Cancel") || scripted("convert:Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape) ||
                ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight))
                ui.act.cancel_convert = true;
        }
        ImGui::EndPopup();
    }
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
    if (ImGui::MenuItem("Report...") || scripted("bar:Report")) open_running_report(ui);
    ImGui::SetItemTooltip("Report how this title runs to a compatibility service (a preview first)");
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
    input_menu(ui);
    state_menu(ui);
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

// ----- Game patches (frontend/patch_db.hpp, game_patch_rules.hpp) -----

namespace {

namespace pdb = frontend::patches;
namespace xp = xbe::patches;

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
    std::vector<pdb::Candidate> cands;   // verified ones first
    std::vector<std::string>    checks;  // per candidate: "" matches, else why not
    std::vector<int>            check_ok;// 1 applies, 0 does not, -1 not checked
    pdb::TitlePlan plan;
    std::string    summary;
    // The library's Patches column: each title ID's plan (cleared when a choice or the database changes).
    std::map<uint32_t, pdb::TitlePlan> plans;
    bool           plans_online = false;
};

PatchUi& pui() {
    static PatchUi p;
    return p;
}

void patches_reload(PatchUi& p) {
    p.db = pdb::scan();
    p.loaded = true;
    p.plans.clear();
}

xp::TitleChoices& title_choices(PatchUi& p) { return p.db.choices.titles[p.entry.title_id]; }

const pdb::PatchEntry& cand_entry(const PatchUi& p, size_t i) { return p.db.patches[size_t(p.cands[i].index)]; }

void patches_check(PatchUi& p) {
    p.checks.assign(p.cands.size(), "");
    p.check_ok.assign(p.cands.size(), -1);
    if (p.xbe.empty()) return;
    const xp::TitleChoices& t = p.db.choices.title(p.entry.title_id);
    for (size_t i = 0; i < p.cands.size(); ++i) {
        const pdb::PatchEntry& e = cand_entry(p, i);
        pdb::Enabled how;
        how.path = e.rel;
        if (auto r = t.records.find(e.rel); r != t.records.end()) how.sel = r->second;
        const xp::ApplyResult r = pdb::try_patch(p.db, e, p.xbe, p.xbe_name, how);
        p.check_ok[i] = r.applied ? 1 : 0;
        p.checks[i] = r.message;
    }
}

void patches_replan(PatchUi& p, const UiState& ui) {
    p.plan = pdb::plan_title(p.db, p.db.choices, p.cands, p.entry.title_id, ui.network_on, p.check_ok);
    p.summary = pdb::plan_summary(p.db, p.plan);
}

// A choice changed: patches.ini written, the window's checks and plan again.
void patches_commit(PatchUi& p, UiState& ui) {
    if (auto it = p.db.choices.titles.find(p.entry.title_id); it != p.db.choices.titles.end() && it->second.empty())
        p.db.choices.titles.erase(it);
    std::string err;
    if (!pdb::save_choices(p.db, err)) ui.notify("Patches: " + err);
    p.plans.clear();
    if (p.open) {
        patches_check(p);
        patches_replan(p, ui);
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
        snprintf(b, sizeof b, "XBE CRC32 %08X, %zu bytes", xp::crc32(p.xbe.data(), p.xbe.size()), p.xbe.size());
        p.xbe_note = b;
        if (!p.entry.title_id) p.entry.title_id = xp::xbe_title_id(p.xbe);
    } else {
        p.xbe.clear();
        p.xbe_name = "default.xbe";
        p.xbe_note = err + ": the patches are checked when the title starts.";
    }
    p.cands = pdb::for_title(p.db, p.entry.title_id, p.entry.title, p.xbe.empty() ? nullptr : &p.xbe);
    std::stable_partition(p.cands.begin(), p.cands.end(), [](const pdb::Candidate& c) { return c.how != pdb::Match::Name; });
    patches_check(p);
    patches_replan(p, ui);
}

const char* format_name(xp::Format f) {
    switch (f) {
    case xp::Format::Jmp: return "JMP";
    case xp::Format::Ips: return "IPS";
    case xp::Format::Bps: return "BPS";
    case xp::Format::Etm: return "ETM";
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
    if (e.crc) ImGui::Text("%s CRC32 %08X", e.fmt == xp::Format::Bps ? "Source" : "XBE", *e.crc);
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

// Patches' first page: how each category applies.
void patches_categories(UiState& ui, PatchUi& p) {
    begin_block("Use automatically: that category's patches apply to every game that has one.  Only for games I pick: "
                "they stay off until you turn them on in a game's Game patches window (right-click a title in the "
                "library; gamepad: X), where each game can also differ from these settings.");
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kDim, "Use automatically applies only patches that check the game's XBE (JMP, BPS); an IPS patch "
                             "applies only to the games you pick it for.  Online play keeps Widescreen and HD resolution "
                             "only: the others are %s.", xp::kOnlineOff);
    ImGui::PopTextWrapPos();
    row_end();
    if (!begin_rows("pcat")) return;
    for (int c = 0; c < xp::kCategoryCount; ++c) {
        const xp::CategoryInfo& ci = xp::kCategories[c];
        const int n = int(std::count_if(p.db.patches.begin(), p.db.patches.end(), [&](const pdb::PatchEntry& e) { return int(e.cat) == c; }));
        char note[64];
        snprintf(note, sizeof note, "%d patch%s", n, n == 1 ? "" : "es");
        const bool blocked = ui.network_on && !ci.online_ok;
        row(ci.label, ci.can_auto ? "Use automatically: every game that has one of these patches gets it.  Only for games I pick: "
                                    "off until you turn it on for a game."
                                  : "Never applied automatically: turn these on per game.",
            blocked ? xp::kOnlineOff : note, blocked ? kWarn : kDim);
        ImGui::PushID(c);
        xp::Mode& m = p.db.choices.mode[size_t(c)];
        const xp::Mode was = m;
        ImGui::BeginDisabled(!ci.can_auto);
        const std::string sid = std::string("patches:") + ci.id + "=";
        if (ImGui::RadioButton("Use automatically", ci.can_auto && m == xp::Mode::Auto) ||
            scripted(sid + "Use automatically", ci.can_auto))
            m = xp::Mode::Auto;
        ImGui::SameLine();
        if (ImGui::RadioButton("Only for games I pick", !ci.can_auto || m == xp::Mode::Pick) || scripted(sid + "Only for games I pick", ci.can_auto))
            m = xp::Mode::Pick;
        ImGui::EndDisabled();
        if (m != was) patches_commit(p, ui);
        ImGui::PopID();
        row_end();
    }
    ImGui::EndTable();
    // What each category holds (as categorize() sorts the patches).
    static const char* const kHolds[] = {
        "16:9, widescreen, anamorphic and aspect ratio patches.",
        "480p, 720p, 1080i and progressive output patches.",
        "60 FPS and other frame rate patches.",
        "Fixes for a game's bugs and glitches.",
        "Translated text and language patches.",
        "Cheats and trainers.",
        "Everything else: field of view, save and hard disk, file name and texture patches, and patches of unknown kind.",
    };
    static_assert(std::size(kHolds) == size_t(xp::kCategoryCount));
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0.0f);
    for (int c = 0; c < xp::kCategoryCount; ++c) {
        const xp::CategoryInfo& ci = xp::kCategories[c];
        ImGui::TextUnformatted(ci.label);
        ImGui::SameLine(px(150));
        ImGui::TextColored(kDim, "%s%s  %s", kHolds[c], ci.can_auto ? "" : "  Never automatic.",
                           ci.online_ok ? "Allowed online." : "Off in online play.");
    }
    ImGui::PopTextWrapPos();
}

// Patches' second page: where patches come from (fetch, import).
void patches_sources(UiState& ui, PatchUi& p) {
    begin_block("Community patches (widescreen, 720p, 480p, frame rate, fixes) applied to a title's XBE as it "
                "starts, never to the file, and trainers run before the game.  They are their authors' work and come without a license: Xermu ships "
                "none; fetch or import them for your own use.");
    {
        ImGui::TextUnformatted("Folder:");
        ImGui::SameLine();
        const std::string shown = middle_ellipsis(p.db.dir, ImGui::GetContentRegionAvail().x);
        ImGui::TextUnformatted(shown.c_str());
        if (shown != p.db.dir) ImGui::SetItemTooltip("%s", p.db.dir.c_str());
    }
    if (ImGui::BeginTable("psrc", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("License", ImGuiTableColumnFlags_WidthStretch, 0.8f);
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("##act", ImGuiTableColumnFlags_WidthFixed, buttons_width({"Update", "Remove"}));
        ImGui::TableHeadersRow();
        std::vector<std::string> shown;
        auto row = [&](const std::string& id, const std::string& name, const std::string& license, const std::string& note,
                       const std::string& url, const pdb::KnownSource* known) {
            const pdb::SourceState* st = nullptr;
            for (const pdb::SourceState& s : p.db.sources) if (s.id == id) st = &s;
            ImGui::PushID(id.c_str());
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextWrapped("%s", name.c_str());
            if (ImGui::IsItemHovered() && (!url.empty() || !note.empty())) {
                ImGui::BeginTooltip();
                ImGui::PushTextWrapPos(px(480));
                if (!url.empty()) ImGui::TextUnformatted(url.c_str());
                if (!note.empty()) ImGui::TextColored(kDim, "%s", note.c_str());
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::TextWrapped("%s", license.c_str());
            ImGui::TableSetColumnIndex(2);
            const bool fetching = p.fetcher.running() && p.fetcher.source_id() == id;
            if (fetching) ImGui::TextColored(kAccent, "fetching...");
            else if (st) ImGui::TextWrapped("%d patches%s%s", st->patches, st->commit.empty() ? "" : ", ", st->commit.substr(0, 10).c_str());
            else ImGui::TextColored(kDim, "not fetched");
            ImGui::TableSetColumnIndex(3);
            if (known) {
                ImGui::BeginDisabled(p.fetcher.running());
                if (ImGui::Button(st ? "Update" : "Fetch") || scripted("patches:fetch=" + id, !p.fetcher.running())) {
                    p.fetcher.start(p.db.dir, *known);
                    p.status = std::string("Fetching ") + known->name + (*known->archive ? " over HTTPS..." : " with git...");
                }
                ImGui::EndDisabled();
                ImGui::SetItemTooltip(*known->archive ? "Downloads its files over HTTPS (curl) into the patch folder"
                                                      : "Downloads it with git (a shallow clone) into the patch folder");
            }
            if (st) {
                if (known) ImGui::SameLine();
                ImGui::BeginDisabled(fetching);
                if (ImGui::Button("Remove")) {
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
    ImGui::SetItemTooltip("A .zip / .7z you downloaded (e.g. a repository's \"Download ZIP\"): its .jmp, .ips, .bps and .etm files are copied");
    ImGui::SameLine();
    if (ImGui::Button("Import folder...") || scripted("patches:import folder")) ui.act.import_patch_folder = true;
    ImGui::SameLine();
    if (ImGui::Button("Rescan##patches")) ui.patches_db_dirty = true;
    row_end();
    if (!p.status.empty()) ImGui::TextColored(kDim, "%s", p.status.c_str());

}

void section_patches(UiState& ui) {
    if (Settings& s = *ui.settings; begin_rows("updates")) {
    row(ui, "title_updates", "Title updates", "Block: a title cannot install an update it downloads, and an update already on the "
                             "hard disk is not run (nothing is deleted); the disc version runs.  Online services may "
                             "refuse sign-in to titles that need an update.  Allow: as a console.  Applies when a "
                             "title starts.");
        ImGui::BeginDisabled(ui.title_updates_env);
        if (ImGui::RadioButton("Block", !s.title_updates_allow)) { s.title_updates_allow = false; ui.act.settings_changed = true; }
        ImGui::SameLine();
        if (ImGui::RadioButton("Allow", s.title_updates_allow)) { s.title_updates_allow = true; ui.act.settings_changed = true; }
        ImGui::EndDisabled();
        if (ui.title_updates_env) tag(("set by XERMU_TITLE_UPDATES=" + ui.title_updates_env_value).c_str(), kDim);
        row_end();
        ImGui::EndTable();
    }
    PatchUi& p = pui();
    if (!p.loaded || ui.patches_db_dirty) { patches_reload(p); ui.patches_db_dirty = false; }
    const int page = section_pages("patches", {"Sources", "How they apply"});
    if (page == 0) patches_sources(ui, p);
    if (page == 1) patches_categories(ui, p);
}

// The per-game choice of a category or a patch; the script's click
// "patches:<sid>=settings|on|off" picks too.  True when changed.
bool override_combo(const char* sid, xp::Override& o, bool settings_on) {
    static const char* const ids[] = {"settings", "on", "off"};
    const char* labels[] = {settings_on ? "As in Settings (on)" : "As in Settings (off)", "Always on for this game",
                            "Never for this game"};
    const xp::Override was = o;
    for (int i = 0; i < 3; ++i)
        if (scripted(std::string("patches:") + sid + "=" + ids[i])) o = xp::Override(i);
    ImGui::SetNextItemWidth(px(220));
    if (ImGui::BeginCombo("##ov", labels[int(o)])) {
        for (int i = 0; i < 3; ++i)
            if (ImGui::Selectable(labels[i], int(o) == i)) o = xp::Override(i);
        ImGui::EndCombo();
    }
    return o != was;
}

// What a patch row's state column says.
void patch_state(const PatchUi& p, size_t i) {
    const xp::Decision d = p.plan.decisions[i];
    const char* why = d.why == xp::Why::Online      ? xp::kOnlineOff
                      : d.why == xp::Why::NotPicked  ? "another one is picked"
                      : d.why == xp::Why::Unverified ? "unverified: choose it for this game to use it"
                      : d.why == xp::Why::ThisGame   ? "this game"
                                                     : "from Settings";
    if (p.plan.active[i]) ImGui::TextColored(kAccent, "on (%s)", why);
    else if (d.use != xp::Use::Off && p.check_ok[i] != 0) ImGui::TextColored(kDim, "off (another applies first)");
    else ImGui::TextColored(kDim, "off (%s)", d.use != xp::Use::Off ? "does not fit this XBE" : why);
}

// What the XBE check says of a patch.
void patch_check(const PatchUi& p, size_t i) {
    const char* how = p.cands[i].how == pdb::Match::Name ? " (matched by name)" : "";
    if (p.check_ok[i] == 1 && cand_entry(p, i).fmt == xp::Format::Ips)
        ImGui::TextColored(kWarn, "%s%s", p.checks[i].c_str(), how);
    else if (p.check_ok[i] == 1)
        ImGui::TextColored(kAccent, "applies%s%s", how,
                           p.checks[i].rfind("certificate edited", 0) == 0 ? " (copy with an edited certificate)" : "");
    else if (p.check_ok[i] == 0)
        ImGui::TextColored(kWarn, "does not apply: %s", p.checks[i].c_str());
    else
        ImGui::TextColored(kDim, "checked at start%s", how);
    if (ImGui::IsItemHovered() && !p.checks[i].empty()) ImGui::SetTooltip("%s", p.checks[i].c_str());
}

// A JMP's records (on by default unless marked [-]) under its row.  True when changed.
bool patch_records(xp::TitleChoices& t, const pdb::PatchEntry& e) {
    bool changed = false;
    xp::Selection& sel = t.records[e.rel];
    for (size_t r = 0; r < e.records.size(); ++r) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(1);
        ImGui::PushID(int(r));
        const std::string& name = e.records[r];
        auto has = [&](const std::vector<std::string>& v) { return std::find(v.begin(), v.end(), name) != v.end(); };
        bool on = e.records_default[r] ? !has(sel.disable) : has(sel.enable);
        if (ImGui::Checkbox(name.c_str(), &on)) {
            std::vector<std::string>& v = e.records_default[r] ? sel.disable : sel.enable;
            v.erase(std::remove(v.begin(), v.end(), name), v.end());
            if (e.records_default[r] != on) v.push_back(name);
            changed = true;
        }
        ImGui::PopID();
    }
    if (sel.enable.empty() && sel.disable.empty()) t.records.erase(e.rel);
    return changed;
}

// One category of the window: its per-game choice, then its patches (a
// radio for rivals, else a choice each).  True when a choice changed.
bool patches_category(UiState& ui, PatchUi& p, xp::Category c) {
    const xp::CategoryInfo& ci = xp::info(c);
    std::vector<size_t> rows;
    for (size_t i = 0; i < p.cands.size(); ++i)
        if (cand_entry(p, i).cat == c) rows.push_back(i);
    if (rows.empty()) return false;
    xp::TitleChoices& t = title_choices(p);
    const uint32_t tid = p.entry.title_id;
    const bool blocked = ui.network_on && !ci.online_ok;
    bool changed = false;
    ImGui::PushID(int(c));
    ImGui::SeparatorText(ci.label);
    ImGui::BeginDisabled(blocked || !tid);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("For this game:");
    ImGui::SameLine();
    const bool settings_on = p.db.choices.mode_of(c) == xp::Mode::Auto;
    changed |= override_combo((std::string("cat:") + ci.id).c_str(), t.cat[size_t(c)], settings_on);
    if (blocked) tag(xp::kOnlineOff, kWarn);
    if (ImGui::BeginTable("pc", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("##choice", ImGuiTableColumnFlags_WidthFixed, ci.rivals ? px(28) : px(230));
        ImGui::TableSetupColumn("Patch", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Author", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, px(36));
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("This XBE", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableHeadersRow();
        for (size_t n = 0; n < rows.size(); ++n) {
            const size_t i = rows[n];
            const pdb::PatchEntry& e = cand_entry(p, i);
            ImGui::PushID(int(i));
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const std::string sid = std::string(ci.id) + ":" + std::to_string(n + 1);
            if (ci.rivals) {
                const bool chosen = t.pick[size_t(c)].empty() ? p.plan.active[i] || (n == 0 && std::none_of(rows.begin(), rows.end(), [&](size_t k) { return p.plan.active[k]; }))
                                                              : t.pick[size_t(c)] == e.rel;
                if ((ImGui::RadioButton("##pick", chosen) || scripted("patches:pick:" + sid)) && t.pick[size_t(c)] != e.rel) {
                    t.pick[size_t(c)] = e.rel;
                    changed = true;
                }
            } else {
                xp::Why why;
                const bool cat_on = xp::category_on(p.db.choices, tid, c, &why) &&
                                    (p.plan.rules[i].verified || t.cat[size_t(c)] == xp::Override::On);
                auto it = t.patch.find(e.rel);
                xp::Override o = it == t.patch.end() ? xp::Override::Settings : it->second;
                if (override_combo(("patch:" + sid).c_str(), o, cat_on)) {
                    if (o == xp::Override::Settings) t.patch.erase(e.rel);
                    else t.patch[e.rel] = o;
                    changed = true;
                }
            }
            ImGui::TableSetColumnIndex(1);
            const std::string name = xp::short_label(e) + (e.region.empty() ? "" : "  (" + e.region + ")");
            const bool tree = e.records.size() > 1 && ImGui::TreeNodeEx("##rec", ImGuiTreeNodeFlags_SpanAvailWidth, "%s", name.c_str());
            if (e.records.size() <= 1) ImGui::TextUnformatted(name.c_str());
            if (ImGui::IsItemHovered()) patch_tooltip(p, e);
            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(e.author.c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(format_name(e.fmt));
            ImGui::TableSetColumnIndex(4);
            patch_state(p, i);
            ImGui::TableSetColumnIndex(5);
            patch_check(p, i);
            if (tree) {
                changed |= patch_records(t, e);
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
    ImGui::PopID();
    return changed;
}

} // namespace

namespace {
const pdb::TitlePlan& title_plan(UiState& ui, uint32_t title_id) {
    PatchUi& p = pui();
    if (!p.loaded) patches_reload(p);
    if (p.plans_online != ui.network_on) { p.plans.clear(); p.plans_online = ui.network_on; }
    auto [it, fresh] = p.plans.try_emplace(title_id);
    if (fresh) it->second = pdb::plan_for_id(p.db, title_id, ui.network_on);
    return it->second;
}

const char* const kPatchColours = "Green: from Settings (Use automatically).  Blue: picked for this game.";

// A category's active patch in a plan (-1 none).
int plan_active(const pdb::TitlePlan& plan, int cat) {
    for (size_t i = 0; i < plan.cands.size(); ++i)
        if (plan.active[i] && int(plan.rules[i].cat) == cat) return int(i);
    return -1;
}

// The menu's choices for one category of a title.  True when a choice changed.
bool patches_menu_category(PatchUi& p, const pdb::TitlePlan& plan, uint32_t tid, int cat, bool online) {
    const xp::CategoryInfo& ci = xp::kCategories[cat];
    std::vector<size_t> rows;
    for (size_t i = 0; i < plan.cands.size(); ++i)
        if (int(plan.rules[i].cat) == cat) rows.push_back(i);
    if (rows.empty()) return false;
    xp::TitleChoices& t = p.db.choices.titles[tid];
    const size_t k = size_t(cat);
    const bool blocked = online && !ci.online_ok;
    bool changed = false;
    ImGui::PushID(cat);
    ImGui::SeparatorText(ci.label);
    if (blocked) ImGui::TextColored(kWarn, "%s", xp::kOnlineOff);
    ImGui::BeginDisabled(blocked);
    const std::string sid = std::string("libpatch:") + ci.id + ":";
    auto label = [&](size_t i) {
        const pdb::PatchEntry& e = p.db.patches[size_t(plan.cands[i].index)];
        return xp::short_label(e) + "  (" + e.author + ")##" + e.rel;
    };
    auto tip = [&](size_t i) {
        if (ImGui::IsItemHovered()) patch_tooltip(p, p.db.patches[size_t(plan.cands[i].index)]);
    };
    if (ci.rivals) {
        const int on = plan_active(plan, cat);
        if (ImGui::RadioButton("Off", on < 0) || scripted(sid + "off", !blocked)) {
            t.pick[k].clear();
            t.cat[k] = p.db.choices.mode_of(xp::Category(cat)) == xp::Mode::Auto ? xp::Override::Off : xp::Override::Settings;
            changed = true;
        }
        for (size_t n = 0; n < rows.size(); ++n) {
            const size_t i = rows[n];
            if (ImGui::RadioButton(label(i).c_str(), on == int(i)) || scripted(sid + std::to_string(n + 1), !blocked)) {
                t.pick[k] = plan.rules[i].rel;
                if (!xp::category_on(p.db.choices, tid, xp::Category(cat))) t.cat[k] = xp::Override::On;
                changed = true;
            }
            tip(i);
        }
    } else {
        for (size_t n = 0; n < rows.size(); ++n) {
            const size_t i = rows[n];
            bool on = plan.active[i];
            const bool clicked = ImGui::Checkbox(label(i).c_str(), &on);
            if (!clicked && scripted(sid + std::to_string(n + 1), !blocked)) on = !on;
            if (on != plan.active[i]) {
                // As Settings has it: no choice for this game; else on or off for it.
                const bool settings = xp::category_on(p.db.choices, tid, xp::Category(cat)) && plan.rules[i].verified;
                if (on == settings) t.patch.erase(plan.rules[i].rel);
                else t.patch[plan.rules[i].rel] = on ? xp::Override::On : xp::Override::Off;
                changed = true;
            }
            tip(i);
        }
    }
    ImGui::EndDisabled();
    ImGui::PopID();
    return changed;
}

// The library's Patches cell: the title's patches by category, coloured by
// where each comes from; a click (or the script's "libpatch:<title>") opens
// a menu to switch them per game.  "none available": nothing to choose.
void library_patches_cell(UiState& ui, const TitleEntry& e) {
    PatchUi& p = pui();
    const pdb::TitlePlan& plan = title_plan(ui, e.title_id);
    if (plan.cands.empty()) {
        ImGui::TextColored(kDim, "none available");
        return;
    }
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const float end = at.x + std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const bool open = ImGui::InvisibleButton("##patches", ImVec2(end - at.x, ImGui::GetTextLineHeight()));
    if (open || scripted("libpatch:" + e.title)) ImGui::OpenPopup("patch_menu");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Click to switch this game's patches.  %s", kPatchColours);
    // The text, in colour (drawn over the button).
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 pos = at;
    bool any = false;
    std::string text;
    for (int k = 0; k < xp::kCategoryCount; ++k) {
        const int i = plan_active(plan, k);
        if (i < 0) continue;
        const std::string part = std::string(any ? ", " : "") + xp::kCategories[k].one;
        const ImVec4 col = plan.decisions[size_t(i)].why == xp::Why::ThisGame ? kPicked : kAccent;
        dl->PushClipRect(at, ImVec2(end, at.y + ImGui::GetTextLineHeight()), true);
        dl->AddText(pos, ImGui::GetColorU32(col), part.c_str());
        dl->PopClipRect();
        pos.x += ImGui::CalcTextSize(part.c_str()).x;
        text += part;
        any = true;
    }
    if (!any) dl->AddText(pos, ImGui::GetColorU32(kDim), "off (choose...)");
    if (e.path == ui.lib_first) ui.lib_first_patches = any ? text : "off";
    if (ImGui::BeginPopup("patch_menu")) {
        ImGui::TextUnformatted(e.title.c_str());
        ImGui::TextColored(kDim, "%s", kPatchColours);
        bool changed = false;
        for (int k = 0; k < xp::kCategoryCount; ++k) changed |= patches_menu_category(p, plan, e.title_id, k, ui.network_on);
        ImGui::Separator();
        if (ImGui::Button("Reset to Settings") || scripted("libpatch:reset")) {
            p.db.choices.titles.erase(e.title_id);
            changed = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Game patches...")) { ImGui::CloseCurrentPopup(); open_patches(ui, e); }
        if (scripted("libpatch:close")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        if (changed) patches_commit(p, ui);   // the plan above is rebuilt on the next frame
    }
}

std::string library_patches(UiState& ui, uint32_t title_id) { return pdb::plan_short(title_plan(ui, title_id)); }
} // namespace

void open_patches(UiState& ui, const TitleEntry& e) { patches_open_for(ui, e); }

std::string settings_page_shown() { return page_shown(); }

std::string patches_window_summary() {
    const PatchUi& p = pui();
    return p.open ? p.summary : std::string();
}

void draw_patches(UiState& ui) {
    poll_title_fetch(ui);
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
    ImGui::SetNextWindowSize(ImVec2(std::min(vp->WorkSize.x * 0.9f, px(980)), std::min(vp->WorkSize.y * 0.85f, px(600))), ImGuiCond_Appearing);
    // Focus once X (which opened it) is up: ImGui's own use of that button
    // (window switching) would hand the focus back to the library on release.
    if (p.focus && !ImGui::IsKeyDown(ImGuiKey_GamepadFaceLeft)) { ImGui::SetNextWindowFocus(); p.focus = false; }
    ImGui::SetNextWindowBgAlpha(1.0f);   // over the library: no rows showing through
    char title[192];
    snprintf(title, sizeof title, "Game patches: %s###patches", p.entry.title.c_str());
    if (!ImGui::Begin(title, &p.open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) { ImGui::End(); return; }
    if (p.entry.title_id) ImGui::Text("Title ID %08X", p.entry.title_id);
    else ImGui::TextColored(kWarn, "Title ID unknown: start the title once, then choose its patches");
    ImGui::SameLine();
    ImGui::TextColored(kDim, "  %s", p.xbe_note.c_str());
    ImGui::TextColored(kAccent, "%s", p.summary.c_str());
    if (ui.running && ui.title == p.entry.title) ImGui::TextColored(kWarn, "Changes take effect when the title starts again.");
    if (p.db.patches.empty()) {
        ImGui::TextColored(kWarn, "The patch database is empty: fetch or import a source under Settings > Patches.");
        if (ImGui::Button("Open Settings > Patches")) { ui.show_settings = true; ui.settings_section_pick = int(SettingsSection::Patches); p.open = false; }
    } else if (p.cands.empty()) {
        ImGui::TextColored(kDim, "No patches for this title in the database (%zu patches).", p.db.patches.size());
    }
    bool changed = false;
    if (!p.cands.empty() &&
        ImGui::BeginChild("pcats", ImVec2(0, ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 2),
                          ImGuiChildFlags_NavFlattened)) {
        for (int c = 0; c < xp::kCategoryCount; ++c) changed |= patches_category(ui, p, xp::Category(c));
    }
    if (!p.cands.empty()) ImGui::EndChild();
    if (changed) patches_commit(p, ui);
    ImGui::TextColored(kDim, "Hover a patch for its notes, author, source and license.  Read the notes: many are untested.");
    ImGui::BeginDisabled(!p.entry.title_id || p.db.choices.title(p.entry.title_id).empty());
    if (ImGui::Button("Reset to Settings") || scripted("patches:reset", p.entry.title_id != 0)) {
        p.db.choices.titles.erase(p.entry.title_id);
        patches_commit(p, ui);
    }
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Clears this game's own choices: every category as in Settings > Patches");
    ImGui::SameLine();
    if (ImGui::Button("Close") || scripted("patches:close") ||
        (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::IsAnyItemActive() &&
         (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || (ui.gamepad_mode && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))))
        p.open = false;
    ImGui::End();
    if (!p.open) ui.focus_library = true;
}


namespace {

using SectionDraw = void (*)(UiState&);
constexpr SectionDraw kSectionDraw[] = {
    section_library, section_patches, section_display,        section_audio,   section_input,     section_hotkeys,
    section_console, section_drives,  section_dashboard_bios, section_network, section_interface, section_emulation,
};
static_assert(std::size(kSectionDraw) == kSettingsSectionCount, "one draw function per SettingsSection");

std::string g_help_shown = kFooterHint;   // the footer's text last frame (its height)

// The section shown: a pick (the scripted test's "settings:tab=<name>",
// Open Settings > Patches, --settings-tab), else Ctrl+PageUp / PageDown or
// a controller's shoulder buttons step through them.
void settings_section_choose(UiState& ui) {
    for (int i = 0; i < kSettingsSectionCount; ++i)
        if (scripted(std::string("settings:tab=") + kSettingsSections[i].name)) ui.settings_section_pick = i;
    if (ui.settings_section_pick < 0 && !ui.rebind.active && !ImGui::IsAnyItemActive() &&
        ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
        int step = 0;
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_PageUp) || ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) step = -1;
        if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_PageDown) || ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) step = 1;
        if (step) ui.settings_section_pick = (ui.settings_section + step + kSettingsSectionCount) % kSettingsSectionCount;
    }
    if (ui.settings_section_pick >= 0 && ui.settings_section_pick < kSettingsSectionCount)
        ui.settings_section = ui.settings_section_pick;
    ui.settings_section_pick = -1;
    ui.settings_section = std::clamp(ui.settings_section, 0, kSettingsSectionCount - 1);
}

// The section list: the chosen one highlighted and marked with a bar (not
// by colour alone).
void settings_section_list(UiState& ui) {
    const ImGuiStyle& st = ImGui::GetStyle();
    float w = 0;
    for (const SettingsSectionName& n : kSettingsSections) w = std::max(w, ImGui::CalcTextSize(n.name).x);
    w += st.WindowPadding.x * 2 + px(16);
    ImGui::BeginChild("sections", ImVec2(w, 0), ImGuiChildFlags_NavFlattened);
    const ImGuiContext& g = *GImGui;
    for (int i = 0; i < kSettingsSectionCount; ++i) {
        const SettingsSectionName& n = kSettingsSections[i];
        if (n.group) ImGui::TextColored(kDim, "%s", n.group);   // a heading: not focusable, so nav skips it
        const bool sel = ui.settings_section == i;
        const ImVec2 at = ImGui::GetCursorScreenPos();
        const float h = ImGui::GetTextLineHeight() + ImGui::GetStyle().FramePadding.y * kCompactFrame * 2;
        ImGui::PushID(i);
        if (ImGui::Selectable("##section", sel, 0, ImVec2(0, h))) ui.settings_section = i;
        ImGui::PopID();
        if (g.NavCursorVisible ? ImGui::IsItemFocused() : ImGui::IsItemHovered()) g_help = n.summary;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (sel) dl->AddRectFilled(at, ImVec2(at.x + px(3), at.y + h), ImGui::GetColorU32(ImGuiCol_Text));
        dl->AddText(ImVec2(at.x + px(8), at.y + (h - ImGui::GetFontSize()) * 0.5f), ImGui::GetColorU32(ImGuiCol_Text), n.name);
    }
    ImGui::EndChild();
}

// The chosen section (its own scroll) over the footer: what the setting
// pointed at or focused does, else how to get that.
// `text` cut to `lines` lines at `width`, ending in "..."; true when cut.
bool fit_lines(std::string& text, float width, int lines) {
    const float max_h = ImGui::GetTextLineHeight() * float(lines) + 0.5f;
    auto height = [&](const std::string& t) { return ImGui::CalcTextSize(t.c_str(), nullptr, false, width).y; };
    if (height(text) <= max_h) return false;
    size_t lo = 0, hi = text.size();
    while (lo < hi) {
        const size_t mid = (lo + hi + 1) / 2;
        if (height(text.substr(0, mid) + "...") <= max_h) lo = mid;
        else hi = mid - 1;
    }
    while (lo > 0 && (uint8_t(text[lo]) & 0xC0) == 0x80) --lo;   // a character's first byte
    text = text.substr(0, lo) + "...";
    return true;
}

// The chosen section (its own scroll, only when it cannot fit) over the
// footer: what the setting pointed at or focused does, else how to get
// that.  The footer takes kFooterLines; a longer text is cut there with
// the whole on hover, except while the keyboard / controller focus shows
// it (no hover then): the footer grows to the whole text.
void settings_section_body(UiState& ui) {
    const ImGuiStyle& st = ImGui::GetStyle();
    ImGui::BeginGroup();
    const float width = ImGui::GetContentRegionAvail().x;
    const float text_h = GImGui->NavCursorVisible
                             ? ImGui::CalcTextSize(g_help_shown.c_str(), nullptr, false, width).y
                             : 0.0f;
    const float footer_h = std::max(text_h, ImGui::GetTextLineHeight() * kFooterLines) + st.ItemSpacing.y * 2 +
                           st.SeparatorTextBorderSize;
    g_section = ui.settings_section;
    g_label_need = 0;
    ImGui::BeginChild(kSettingsSections[g_section].name, ImVec2(0, -footer_h), ImGuiChildFlags_NavFlattened);
    // Compact rows: a section fits the panel without scrolling.
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(st.CellPadding.x, st.CellPadding.y * 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(st.FramePadding.x, st.FramePadding.y * kCompactFrame));
    kSectionDraw[g_section](ui);
    if (g_restart_marks) ImGui::TextColored(kDim, "%s", kRestartLegend);
    ImGui::PopStyleVar(2);
    ImGui::EndChild();
    g_label_w[g_section] = g_label_need;
    ImGui::Separator();
    // The mouse moving down onto a cut text keeps it (to hover it).
    const ImVec2 at = ImGui::GetCursorScreenPos();
    if (!g_help.empty() || !ImGui::IsMouseHoveringRect(at, ImVec2(at.x + width, at.y + footer_h)))
        g_help_shown = g_help.empty() ? kFooterHint : g_help;
    std::string text = g_help_shown;
    const bool cut = !GImGui->NavCursorVisible && fit_lines(text, width, kFooterLines);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(g_help_shown == kFooterHint ? kDim : st.Colors[ImGuiCol_Text], "%s", text.c_str());
    ImGui::PopTextWrapPos();
    if (cut && ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(width);
        ImGui::TextUnformatted(g_help_shown.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    ImGui::EndGroup();
}


// The sections as a dropdown above the section (a narrow panel: the
// settings keep the width), with the groups' headings.
void settings_section_combo(UiState& ui) {
    const SettingsSectionName& cur = kSettingsSections[ui.settings_section];
    ImGui::SetNextItemWidth(control_width());
    if (ImGui::BeginCombo("##sections", cur.name)) {
        for (int i = 0; i < kSettingsSectionCount; ++i) {
            if (kSettingsSections[i].group) ImGui::SeparatorText(kSettingsSections[i].group);
            if (ImGui::Selectable(kSettingsSections[i].name, i == ui.settings_section)) ui.settings_section = i;
        }
        ImGui::EndCombo();
    }
    if (GImGui->NavCursorVisible ? ImGui::IsItemFocused() : ImGui::IsItemHovered()) g_help = cur.summary;
}

// Per-game settings (profiles.hpp): while a title runs or was chosen with
// Game settings..., whether the window changes its own settings or those
// of all games.
void profile_switch(UiState& ui) {
    const UiState::ProfileView& p = ui.profile;
    if (!p.title_id) return;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Settings for");
    ImGui::SameLine();
    if (ImGui::RadioButton("All games", !p.this_game) || scripted("settings:all games")) ui.act.profile_mode = 1;
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Changes apply to every game, except where a game has its own value (marked).");
    ImGui::SameLine();
    const std::string label = "This game: " + (p.title.empty() ? std::string("the title") : p.title);
    if (ImGui::RadioButton(label.c_str(), p.this_game) || scripted("settings:this game")) ui.act.profile_mode = 2;
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Changes apply to this game only, in a file of its own; \"Use all games\" drops one.  "
                          "Settings marked \"all games\" have no per-game value.");
    if (p.online && (p.this_game || !p.own.empty() || !p.shipped.empty()))
        ImGui::TextColored(kWarn, "The network is on: of this game's own settings only presentation and volume apply.");
    ImGui::Separator();
}

void settings_sections(UiState& ui) {
    settings_section_choose(ui);
    g_help.clear();
    g_restart_marks = false;
    if (ImGui::GetContentRegionAvail().x < px(kListMinPanel)) {
        settings_section_combo(ui);
    } else {
        settings_section_list(ui);
        ImGui::SameLine();
    }
    settings_section_body(ui);
}

} // namespace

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
    s_ui_reset_request().clear();
    profile_switch(ui);
    // Restart settings changed since the title started: what, and a restart
    // (which asks first).
    if (ui.running && ui.started_with) {
        const std::vector<std::string> pending =
            pending_restart_settings(*ui.started_with, ui.restart_with ? *ui.restart_with
                                                       : ui.effective  ? *ui.effective : *ui.settings);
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
    settings_sections(ui);
    // B (the gamepad's cancel) or Escape closes it (the title bar's X is out
    // of nav's reach); what was behind it shows again: the library if it was
    // up, else the title.
    if (!ui.rebind.active && !ui.confirm_restart && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
        !ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup) &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || (ui.gamepad_mode && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))))
        ui.show_settings = false;
    ImGui::End();
    if (!s_ui_reset_request().empty()) {
        ui.act.profile_reset = s_ui_reset_request();
        ui.act.settings_changed = true;
    }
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
    float below = 0;   // the badges' height so far (top left)
    if (ui.networked_play) {
        if (begin_corner("##netplay", 0)) {
            ImGui::TextColored(kAccent, "Network play");
            ImGui::TextColored(kDim, "No pause; fairness settings locked");
            below += ImGui::GetWindowHeight() + 4;
        }
        ImGui::End();
        ui.netplay_badge_shown = true;
    }
    // Recording, replaying, frame advance (frontend/input_tools.hpp): over
    // the title, as the bar hides while playing.
    if (const std::string st = input_tools_status(ui.input_tools, ui.settings->hotkeys.shown(HotkeyAction::NextFrame));
        !st.empty()) {
        if (begin_corner("##inputtools", 0, below)) ImGui::TextColored(kWarn, "%s", st.c_str());
        ImGui::End();
    }
    if (ui.settings->show_overlay) {
        if (begin_corner("##overlay", 1)) {
            ImGui::Text("%.0f FPS", ui.host_fps);
            if (ui.emu_speed > 0) ImGui::Text("%.0f%% speed", ui.emu_speed * 100.0f);
            // What runs: a stall shows as all of it going quiet.
            ImGui::Text("CPU %.0f%%  GPU %.0f%%  APU %.0f%%", ui.cpu_load * 100.0f, ui.gpu_load * 100.0f, ui.apu_load * 100.0f);
            ImGui::Text("DVD %.1f  HDD %.1f / %.1f MB/s", ui.dvd_mbs, ui.hdd_read_mbs, ui.hdd_write_mbs);
            // The network: NAT, the bridge up or down, the link, the MAC.
            const NetStatusView& n = ui.net_status;
            const bool bad = n.mode != NetStatusView::Mode::Off && (!n.up || !n.link_up);
            ImGui::TextColored(bad ? kWarn : ImGui::GetStyleColorVec4(ImGuiCol_Text), "%s", format_net_brief(n).c_str());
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

// ---------------------------------------------------------------------------
// Report compatibility (compat_report.hpp): rating, notes, a target, and a
// preview of exactly what is sent; nothing is sent before the button.
// ---------------------------------------------------------------------------
namespace {
namespace rep = frontend::report;

struct ReportUi {
    bool open = false, focus = false;
    TitleEntry entry;
    int  rating = rep::kPlayable, target = 0;
    char notes[2048] = {};
    bool screenshot = false;
    std::string base;   // the EmuReady API (XERMU_REPORT_EMUREADY_URL: a local mock server)
    // EmuReady's lookups: the searches, the hits, the picks.
    char game_q[128] = {}, cpu_q[128] = {}, gpu_q[128] = {};
    struct Found {
        std::vector<rep::Item> games, cpus, gpus, scales;
        std::string emulator_id, system_id, error;
        bool emulator_looked = false;
    } found;
    int game = 0, cpu = 0, gpu = 0;
    std::shared_ptr<Found> pending;
    bool sending = false;
    fetch::Task task;
    std::string status;
};

ReportUi& rui() {
    static ReportUi r;
    return r;
}

rep::CompatReport report_of(const UiState& ui, const ReportUi& r) {
    rep::CompatReport c = ui.report_base;
    const TitleEntry& e = r.entry;
    c.title = e.title;
    if (e.title_id) { char b[16]; snprintf(b, sizeof b, "%08X", e.title_id); c.title_id = b; }
    if (e.region) c.region = region_text(e.region);
    if (e.xdk) c.xdk = std::to_string(e.xdk);
    c.disc = rep::disc_kind(e.path);
    const bool running = ui.running && !e.path.empty() && e.path == ui.running_path;
    const Settings& s = running && ui.started_with ? *ui.started_with : *ui.settings;
    c.kernel = running && !ui.running_kernel.empty() ? ui.running_kernel : "HLE";
    c.renderer = "Vulkan, push buffer parser " + s.pusher;
    c.render_scale = s.render_scale;
    c.rating = r.rating;
    c.notes = r.notes;
    if (r.screenshot) c.screenshot = ui.last_screenshot;
    return c;
}

rep::EmuReadyIds report_ids(const ReportUi& r) {
    rep::EmuReadyIds ids;
    const ReportUi::Found& f = r.found;
    ids.emulator_id = f.emulator_id;
    if (r.game < int(f.games.size())) ids.game_id = f.games[size_t(r.game)].id;
    if (r.cpu < int(f.cpus.size())) ids.cpu_id = f.cpus[size_t(r.cpu)].id;
    if (r.gpu < int(f.gpus.size())) ids.gpu_id = f.gpus[size_t(r.gpu)].id;
    ids.performance_id = rep::emuready_performance_id(f.scales, r.rating);
    return ids;
}

// What is missing before EmuReady can take the report ("" nothing).
std::string emuready_missing(const Settings& s, const ReportUi& r, const rep::EmuReadyIds& ids) {
    if (s.emuready_token.empty()) return "a sign-in token";
    if (!r.found.emulator_looked) return "the lookups (Look up on EmuReady)";
    if (ids.emulator_id.empty()) return "Xermu on EmuReady's emulator list (not listed yet)";
    if (ids.game_id.empty()) return "the game (no match: change the search)";
    if (ids.cpu_id.empty()) return "the CPU (no match: change the search)";
    if (!ids.performance_id) return "the performance scale";
    return {};
}

void copy_field(char* dst, size_t n, const std::string& v) { snprintf(dst, n, "%s", v.c_str()); }

// The lookups on a thread: emulator and system once, scales, games, CPUs, GPUs.
void report_lookup(const UiState& ui, ReportUi& r) {
    auto out = std::make_shared<ReportUi::Found>(r.found);
    r.pending = out;
    r.sending = false;
    const std::string base = r.base, dir = ui.report_dir, game = r.game_q, cpu = r.cpu_q, gpu = r.gpu_q;
    const std::vector<std::string> headers =
        rep::emuready_headers(ui.report_base.xermu_version, "", ui.settings->emuready_api_key, false, false);
    r.task.start("lookup", [=](std::string& msg) {
        auto get = [&](const std::string& proc, const std::string& input, const std::string& list, std::vector<rep::Item>& items) {
            const fetch::HttpResponse h = fetch::http_request({rep::lookup_url(base, proc, input), "", headers}, dir);
            if (h.status == 200 && rep::parse_items(h.body, list, items)) return true;
            msg = proc + ": " + (h.status ? "HTTP " + std::to_string(h.status) : h.error);
            return false;
        };
        std::vector<rep::Item> items;
        auto lower = [](std::string t) { for (char& c : t) c = char(std::tolower((unsigned char)c)); return t; };
        if (!out->emulator_looked) {
            if (!get("emulators.get", "{\"search\":\"Xermu\",\"limit\":10}", "", items)) return false;
            for (const rep::Item& it : items) if (lower(it.name) == "xermu") out->emulator_id = it.id;
            if (!get("general.systems", "", "", items)) return false;
            for (const rep::Item& it : items) if (it.name == "Microsoft Xbox") out->system_id = it.id;
            out->emulator_looked = true;
        }
        if (!get("general.performanceScales", "", "", out->scales)) return false;
        std::string in = "{\"search\":" + rep::json_quote(game) + ",\"limit\":20";
        if (!out->system_id.empty()) in += ",\"systemId\":" + rep::json_quote(out->system_id);
        if (!get("games.get", in + "}", "games", out->games)) return false;
        if (!get("pcListings.cpus", "{\"search\":" + rep::json_quote(cpu) + ",\"limit\":20}", "cpus", out->cpus)) return false;
        if (gpu[0] && !get("pcListings.gpus", "{\"search\":" + rep::json_quote(gpu) + ",\"limit\":20}", "gpus", out->gpus)) return false;
        msg = std::to_string(out->games.size()) + " games, " + std::to_string(out->cpus.size()) + " CPUs, " +
              std::to_string(out->gpus.size()) + " GPUs found" + (out->emulator_id.empty() ? "; Xermu is not listed on EmuReady" : "");
        return true;
    });
    r.status = "Looking up on EmuReady...";
}

void report_send(const UiState& ui, ReportUi& r, std::string body) {
    r.pending.reset();
    r.sending = true;
    const std::string url = r.base + "/pcListings.create", dir = ui.report_dir;
    const std::vector<std::string> headers = rep::emuready_headers(
        ui.report_base.xermu_version, ui.settings->emuready_token, ui.settings->emuready_api_key, true, false);
    r.task.start("send", [=](std::string& msg) {
        const fetch::HttpResponse h = fetch::http_request({url, body, headers}, dir);
        std::string id;
        const bool ok = h.status == 200 && rep::parse_created(h.body, id);
        if (!ok && id.empty()) rep::parse_created(h.body, id);
        msg = ok ? "Sent: report " + id + " (EmuReady reviews it before it shows)"
                 : (h.status ? "HTTP " + std::to_string(h.status) + ": " + id : h.error);
        return ok;
    });
    r.status = "Sending to EmuReady...";
}

// A combo of lookup hits.
void report_pick(const char* label, const std::vector<rep::Item>& items, int& pick) {
    pick = std::clamp(pick, 0, std::max(0, int(items.size()) - 1));
    auto name = [&](size_t i) { return items[i].group.empty() ? items[i].name : items[i].group + " " + items[i].name; };
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo(label, items.empty() ? "(none found)" : name(size_t(pick)).c_str())) {
        for (size_t i = 0; i < items.size(); ++i)
            if (ImGui::Selectable((name(i) + "##" + items[i].id).c_str(), int(i) == pick)) pick = int(i);
        ImGui::EndCombo();
    }
}
} // namespace

void open_report(UiState& ui, const TitleEntry& e) {
    ReportUi& r = rui();
    const bool same = r.entry.path == e.path && !e.path.empty();
    r.entry = e;
    r.open = r.focus = true;
    const char* env = std::getenv("XERMU_REPORT_EMUREADY_URL");
    r.base = env && *env ? env : rep::kTargets[0].url;
    if (same) return;   // the notes and picks stay for the same title
    r.notes[0] = 0;
    r.screenshot = false;
    r.game = r.cpu = r.gpu = 0;
    r.found.games.clear();
    r.status.clear();
    copy_field(r.game_q, sizeof r.game_q, e.title);
    copy_field(r.cpu_q, sizeof r.cpu_q, rep::model_search(ui.report_base.cpu));
    copy_field(r.gpu_q, sizeof r.gpu_q, rep::model_search(ui.report_base.gpu));
}

void draw_report(UiState& ui) {
    ReportUi& r = rui();
    bool ok = false;
    std::string msg;
    if (r.task.take_result(ok, msg)) {
        if (ok && r.pending) { r.found = std::move(*r.pending); r.game = r.cpu = r.gpu = 0; }
        r.pending.reset();
        r.status = msg;
        if (r.sending) ui.notify(ok ? "Compatibility report sent" : "Compatibility report not sent: " + msg);
        r.sending = false;
    }
    if (!r.open) return;
    Settings& s = *ui.settings;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(vp->WorkSize.x * 0.9f, px(900)), std::min(vp->WorkSize.y * 0.9f, px(640))), ImGuiCond_Appearing);
    if (r.focus) { ImGui::SetNextWindowFocus(); r.focus = false; }
    ImGui::SetNextWindowBgAlpha(1.0f);
    char title[192];
    snprintf(title, sizeof title, "Report compatibility: %s###report", r.entry.title.c_str());
    if (!ImGui::Begin(title, &r.open, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) { ImGui::End(); return; }
    const rep::Target& t = rep::kTargets[std::clamp(r.target, 0, rep::kTargetCount - 1)];
    const bool api = t.kind == rep::TargetKind::EmuReady;
    ImGui::TextColored(kDim, "Nothing is sent until you press the button below the preview.  No telemetry.");

    ImGui::SetNextItemWidth(px(260));
    if (ImGui::BeginCombo("Send to", t.name)) {
        for (int i = 0; i < rep::kTargetCount; ++i)
            if (ImGui::Selectable(rep::kTargets[i].name, i == r.target)) r.target = i;
        ImGui::EndCombo();
    }
    ImGui::TextUnformatted("Rating:");
    for (int i = 0; i < rep::kRatings; ++i) {
        ImGui::SameLine();
        if (ImGui::RadioButton(rep::kXermuLevels[i], r.rating == i) || scripted(std::string("report:rating=") + rep::kXermuLevels[i]))
            r.rating = i;
        ImGui::SetItemTooltip("%s", rep::kRatingMeaning[i]);
    }
    ImGui::InputTextMultiline("Notes", r.notes, sizeof r.notes, ImVec2(-px(60), ImGui::GetTextLineHeight() * 3.5f));
    if (!ui.last_screenshot.empty()) {
        ImGui::Checkbox("Mention the last screenshot", &r.screenshot);
        ImGui::SetItemTooltip("%s\nAttach it on the service's page yourself; its path is not sent.", ui.last_screenshot.c_str());
    }

    if (api) {
        ImGui::SeparatorText("EmuReady");
        char token[2048], key[256];
        copy_field(token, sizeof token, s.emuready_token);
        copy_field(key, sizeof key, s.emuready_api_key);
        ImGui::SetNextItemWidth(px(320));
        if (ImGui::InputTextWithHint("Sign-in token", "paste your EmuReady token", token, sizeof token, ImGuiInputTextFlags_Password)) {
            s.emuready_token = token;
            ui.act.settings_changed = true;
        }
        ImGui::SetItemTooltip("Your EmuReady session token (a Clerk JWT), sent as Authorization: Bearer with the report only.\n"
                              "Sign in at emuready.com; the token is kept in Xermu's settings file, never logged.\n"
                              "Session tokens expire after a short time: paste a fresh one before sending.");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(px(200));
        if (ImGui::InputTextWithHint("API key", "optional", key, sizeof key, ImGuiInputTextFlags_Password)) {
            s.emuready_api_key = key;
            ui.act.settings_changed = true;
        }
        ImGui::SetItemTooltip("An API key EmuReady issued (x-api-key); optional, it does not sign you in.");
        if (ImGui::BeginTable("lookups", 3, ImGuiTableFlags_SizingStretchProp)) {
            auto row = [&](const char* name, char* q, size_t n, const std::vector<rep::Item>& items, int& pick) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(name);
                ImGui::TableNextColumn();
                ImGui::SetNextItemWidth(-FLT_MIN);
                ImGui::InputText((std::string("##q") + name).c_str(), q, n);
                ImGui::TableNextColumn();
                report_pick((std::string("##pick") + name).c_str(), items, pick);
            };
            row("Game", r.game_q, sizeof r.game_q, r.found.games, r.game);
            row("CPU", r.cpu_q, sizeof r.cpu_q, r.found.cpus, r.cpu);
            row("GPU", r.gpu_q, sizeof r.gpu_q, r.found.gpus, r.gpu);
            ImGui::EndTable();
        }
        ImGui::BeginDisabled(r.task.running());
        if (ImGui::Button("Look up on EmuReady") || scripted("report:lookup", !r.task.running())) report_lookup(ui, r);
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Asks EmuReady's public lists for the IDs a report needs: Xermu, the Xbox system, the\n"
                              "performance scale, and the game, CPU and GPU matching the searches above.\n"
                              "Sends only these searches (and the API key, if given); no token.");
        if (r.found.emulator_looked && r.found.emulator_id.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(kWarn, "Xermu is not on EmuReady's emulator list yet.");
        }
    }

    // The preview: exactly what goes out.
    const rep::CompatReport c = report_of(ui, r);
    std::string preview, body, missing;
    if (api) {
        const rep::EmuReadyIds ids = report_ids(r);
        body = rep::emuready_create_body(c, ids);
        missing = emuready_missing(s, r, ids);
        preview = "POST " + r.base + "/pcListings.create\n";
        for (const std::string& h : rep::emuready_headers(c.xermu_version, s.emuready_token, s.emuready_api_key, true, true))
            preview += h + "\n";
        preview += "\n" + body;
    } else {
        preview = rep::report_text(c, t.levels[c.rating], true);
    }
    ImGui::SeparatorText(api ? "Preview: the request sent" : *t.url ? "Preview: copied, then the page opens" : "Preview: copied");
    const float button_h = ImGui::GetFrameHeightWithSpacing() * 2;
    if (ImGui::BeginChild("preview", ImVec2(0, std::max(ImGui::GetTextLineHeight() * 4, ImGui::GetContentRegionAvail().y - button_h)),
                          ImGuiChildFlags_Borders)) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(preview.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();

    if (api) {
        ImGui::BeginDisabled(!missing.empty() || r.task.running());
        if (ImGui::Button("Send to EmuReady") || scripted("report:send", missing.empty() && !r.task.running()))
            report_send(ui, r, body);
        ImGui::EndDisabled();
        if (!missing.empty()) { ImGui::SameLine(); ImGui::TextColored(kDim, "Needs %s.", missing.c_str()); }
    } else {
        const std::string label = *t.url ? std::string("Copy and open ") + t.name : std::string("Copy");
        if (ImGui::Button(label.c_str()) || scripted("report:copy")) {
            ImGui::SetClipboardText(preview.c_str());
            bool opened = !*t.url;
            if (*t.url && ImGui::GetPlatformIO().Platform_OpenInShellFn)
                opened = ImGui::GetPlatformIO().Platform_OpenInShellFn(ImGui::GetCurrentContext(), t.url);
            r.status = opened ? (*t.url ? "Copied; paste it into the page that opened" : "Copied to the clipboard")
                              : std::string("Copied; open ") + t.url + " and paste it there";
        }
        if (*t.url) ImGui::SetItemTooltip("Copies the preview to the clipboard and opens %s in your browser", t.url);
    }
    ImGui::SameLine();
    if (ImGui::Button("Close") || scripted("report:close") ||
        (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::IsAnyItemActive() &&
         ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        r.open = false;
    if (!r.status.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(r.task.running() ? kDim : kAccent, "%s", r.status.c_str());
    }
    ImGui::End();
}

} // namespace frontend
