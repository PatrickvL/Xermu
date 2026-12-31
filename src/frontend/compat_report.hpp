#pragma once
// ---------------------------------------------------------------------------
// compat_report.hpp — a compatibility report on a title (service-neutral),
// and the targets it goes to: services with an API (EmuReady), or any
// service's web page, the report copied to paste there
// (doc/design/compat-reports.md).  Nothing here sends on its own: the
// dialog (ui.cpp) sends after the user's click, under a preview.
// ---------------------------------------------------------------------------

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace frontend::report {

// Xermu's rating scale, best first.
enum Rating { kPerfect, kPlayable, kInGame, kIntroMenu, kLoads, kNothing, kRatings };
// What each level means (the dialog's tooltips); the labels are kXermuLevels.
inline constexpr const char* kRatingMeaning[kRatings] = {
    "Runs as on the console, no known issues.",
    "Can be finished, with minor issues.",
    "Reaches gameplay, but crashes, glitches or speed stop a playthrough.",
    "Shows the intro or menus, goes no further.",
    "Starts, but nothing of the game appears.",
    "Does not start.",
};

struct CompatReport {
    // The title
    std::string title, title_id, region, xdk, disc;
    // Xermu and its settings
    std::string xermu_version, kernel, renderer;
    int render_scale = 1;
    // The host
    std::string os, os_version, cpu, gpu, driver;
    int ram_mb = 0;
    // The user's
    int rating = kPlayable;
    std::string notes;
    std::string screenshot;   // a local file the user attaches themselves ("" none); never sent as a path
};

// The report as label / value rows (the preview, the copied text).
std::vector<std::pair<std::string, std::string>> report_fields(const CompatReport& r);
// The report as text: Markdown or plain, with the target's rating label.
std::string report_text(const CompatReport& r, const char* rating_label, bool markdown);

// What a title's file is: "XBE folder", "XISO", "CCI", "CSO", in an "archive".
std::string disc_kind(const std::string& path);

// ---- Targets ----
enum class TargetKind { Browser, EmuReady };
struct Target {
    const char* name;
    TargetKind  kind;
    const char* url;              // Browser: the page opened ("" none); EmuReady: the API base
    const char* const* levels;    // the service's label for each Rating
};
inline constexpr const char* kSixLevels[kRatings] = {"Perfect", "Playable", "Ingame", "Intro", "Loadable", "Nothing"};
inline constexpr const char* kXermuLevels[kRatings] = {"Perfect", "Playable", "In-game", "Intro / menu", "Loads", "Nothing"};
inline constexpr Target kTargets[] = {
    {"EmuReady", TargetKind::EmuReady, "https://www.emuready.com/api/mobile/trpc", kSixLevels},
    {"EmuReady (web form)", TargetKind::Browser, "https://www.emuready.com/pc-listings/new", kSixLevels},
    {"EmuRank (web form)", TargetKind::Browser, "https://emurank.com/en/reports/add", kSixLevels},
    {"Clipboard only", TargetKind::Browser, "", kXermuLevels},
};
inline constexpr int kTargetCount = int(sizeof kTargets / sizeof kTargets[0]);

// ---- EmuReady ----
// A lookup's hit: id, its name (title, label, model) and its group (the
// brand, the system); rank for the performance scales.
struct Item { std::string id, name, group; int rank = 0; };
struct EmuReadyIds {
    std::string game_id, emulator_id, cpu_id, gpu_id;
    int performance_id = 0;   // 0 unknown
};
// The OS for "os": WINDOWS, LINUX, MACOS, FREEBSD or OTHER.
const char* emuready_os(const std::string& os);
// The notes EmuReady gets: the user's, then the rest of the report.
std::string emuready_notes(const CompatReport& r);
// pcListings.create's body: {"json":{...}}.
std::string emuready_create_body(const CompatReport& r, const EmuReadyIds& ids);
// The performance scale entry for a rating (by the target's label), 0 none.
int emuready_performance_id(const std::vector<Item>& scales, int rating);
// The hits of a lookup's response: `list` the member under result.data.json
// that holds them ("" the array itself: emulators, systems, scales).
// False on an unreadable response.
bool parse_items(const std::string& body, const std::string& list, std::vector<Item>& out);
// What a tRPC response says: create's new report ID, else the error message.
bool parse_created(const std::string& body, std::string& id_or_error);
// A GET lookup's URL: the procedure and its input (searches only, no token).
std::string lookup_url(const std::string& base, const std::string& procedure, const std::string& input_json);
// A search term for a CPU / GPU name: its model ("i7-1185G7", "RTX 3060"),
// marks and clock removed.
std::string model_search(const std::string& name);
// A JSON string literal.
std::string json_quote(const std::string& s);

// The request headers (the token as "<hidden>" when `shown`).
std::vector<std::string> emuready_headers(const std::string& version, const std::string& token,
                                          const std::string& api_key, bool post, bool shown);

// ---- The host ----
std::string host_os_version();   // the kernel's release / Windows build ("" unknown)
std::string host_cpu_name();     // the CPU's brand string ("" unknown)

} // namespace frontend::report
