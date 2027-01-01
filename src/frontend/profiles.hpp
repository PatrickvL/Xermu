#pragma once
// ---------------------------------------------------------------------------
// profiles.hpp — per-game settings: overlays on the settings, keyed by the
// title ID in the XBE certificate.
//
// Three layers, later ones win:
//
//   global    xermu.ini (settings.hpp): every setting.
//   shipped   <Xermu's data>/profiles/<titleid>.ini, read-only: the seam
//             for a shipped database of known-good settings (the roadmap's
//             "Overrides database").  Xermu ships none yet.
//   user      <settings folder>/profiles/<titleid>.ini: what the user set
//             for this game in Settings > This game.
//
// A profile file has xermu.ini's format ([section], key = value) and holds
// only the keys that differ; a key a profile may not hold (the table
// below) is ignored when it is read.  The layers apply when the title
// starts and are gone when it stops.
//
// Online fairness (online_session.hpp, settings_class.hpp): while the
// network is on or networked play is active, only the presentation keys
// (display, host volume) of a profile apply; everything else comes from
// the global settings, and the fairness-locked settings stay at their fair
// values on top (make_fair) as always.  So a profile can never turn on a
// speed-up, or change the console or the controls, in a networked game.
//
// SDL-free (test_frontend).
// ---------------------------------------------------------------------------

#include "frontend/settings.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace frontend {

// The settings as their file's keys: "section/key" -> value (a repeated
// key, such as [library] dir, has its values joined by '\n').  Exactly what
// settings_to_text() writes, so settings_from_keys(setting_keys(s)) == s.
using SettingKeys = std::map<std::string, std::string>;
SettingKeys setting_keys(const Settings& s);
Settings settings_from_keys(const SettingKeys& k);

// Which file keys a profile may hold: the setting they belong to
// (settings_class.hpp's id) and whether they are presentation only.
struct ProfileField {
    const char* section;
    const char* key;          // "" = every key of the section
    const char* setting;      // settings_class.hpp id
    bool        presentation; // host-side only: applies during networked play too
};
// nullptr: not per-game (the key stays global).
const ProfileField* profile_field(std::string_view section, std::string_view key);
const ProfileField* profile_field(std::string_view section_key);   // "section/key"
// A settings_class.hpp id that a profile may hold (any of its keys).
bool setting_profilable(std::string_view setting_id);
// A per-game setting that applies during networked play too (presentation).
bool setting_presentation(std::string_view setting_id);

// A profile layer: the per-game keys it sets ("section/key" -> value).
struct ProfileLayer {
    SettingKeys keys;
    // Lines of its file this build does not apply (a key a profile may not
    // hold, one from a newer Xermu, a rejected value): written back as they
    // were, so saving never loses a hand edit.
    struct Kept { std::string section, key, line; };
    std::vector<Kept> kept;
    bool empty() const { return keys.empty(); }
    bool has_setting(std::string_view setting_id) const;
    // Drops every key of the setting; true if one was there.
    bool remove_setting(std::string_view setting_id);
};

// Reads a profile file's text: keys a profile may not hold, and values the
// settings file would reject, are not applied (`ignored` counts them; the
// layer keeps their lines for profile_to_text).
ProfileLayer profile_from_text(std::string_view text, int* ignored = nullptr);
// The file: a comment naming the title, then the keys by section.
std::string profile_to_text(const ProfileLayer& p, uint32_t title_id, const std::string& title);
bool profile_load(const std::string& path, ProfileLayer& p);   // false: no file (p empty)
// Writes the file, or removes it when the layer is empty (no keys, no kept lines).
bool profile_save(const std::string& path, const ProfileLayer& p, uint32_t title_id, const std::string& title);

// <dir>/profiles/<titleid>.ini (title ID as 8 lower-case hex digits).
std::string profile_path(const std::string& dir, uint32_t title_id);

// Networked play for the profiles: the network is on (configured for the
// next start, or a machine with it connected: online_safe_allows() says
// no) or the frontend's networked-play predicate (netplay.hpp) holds.
bool profile_online(bool networked_play, bool network_configured);

// The keys of `want` that differ from `base`, of those a profile may hold.
ProfileLayer profile_diff(const Settings& base, const Settings& want);

// The layers of one title and the settings they give.
struct ProfileStack {
    SettingKeys  global;            // xermu.ini
    ProfileLayer shipped, user;     // this title's (empty: none)
    uint32_t     title_id = 0;      // 0: no title, the global settings alone
    std::string  title;

    // global < shipped < user; online: only the presentation keys of the
    // layers (the fairness-locked settings are the caller's: make_fair).
    SettingKeys compose(bool online) const;
    SettingKeys base() const;        // global < shipped: what "reset to all games" goes back to
    // The setting's per-game value comes from the user's (2), the shipped
    // (1) or no layer (0).
    int layer_of(std::string_view setting_id) const;

    // Routes what changed in `now` since `before` (both whole settings as
    // the frontend last had them): a per-game key goes to the user layer
    // when `this_game` (dropped from it again when it equals base()), every
    // other change to the global settings.  True if the user layer changed.
    bool route(const SettingKeys& before, const SettingKeys& now, bool this_game);
    // "Use the all-games value" for a setting, or for each of a row's
    // comma-separated ids ("audio_volume,audio_muted").  True if one had a value.
    bool reset(std::string_view setting_ids);
};

// A cable swap for the running machine when the console's AV pack (the
// one Restart builds: what is in effect, or while a relaunched title runs
// the session's) goes from `before` to `now`: only for the user's own
// change (an edit, "Use all games"), and only while the machine has the
// old value (`machine`).  A recomposition (the network on or off, a
// relaunch into a title with its own AV pack) never swaps, nor does an
// edit of a relaunched title's own AV pack (Restart's stays): the console
// keeps its cable, and the value waits for a start.
inline bool av_pack_swap(bool user_change, const std::string& before, const std::string& now,
                         const std::string& machine) {
    return user_change && before != now && before == machine;
}

} // namespace frontend
