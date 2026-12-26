#pragma once
// ---------------------------------------------------------------------------
// game_patch_rules.hpp — which game patches (game_patches.hpp) a title gets.
//
// Every patch of the patch directory falls in one category (categorize()):
//   Widescreen, HD resolution, Frame rate, Bug fixes, Translations,
//   Cheats & trainers, Other.
// Settings choose per category "Use automatically" (every game that has
// one) or "Only for games I pick"; Cheats & trainers and Other are always
// picked per game.  Per game a category, and a patch of a category whose
// patches can apply together, is "As in Settings", "Always on for this
// game" or "Never for this game".  In a category whose patches are rivals
// (two widescreen patches of one game) one applies: the one picked, else
// the first that applies to the XBE.
//
// A category on (by Settings or for the game) applies only patches that
// check the XBE they were made for (a JMP by its title id and CRC, a BPS by
// its source CRC); an IPS, which checks nothing, applies only when picked
// for the game itself (the rival chosen, or the patch turned on).
// Online play allows only the categories that change the picture alone
// (Widescreen, HD resolution); the rest is off, with that reason.
//
// The choices: patches.ini in the patch directory, the settings file's
// INI format:
//   [categories]
//   widescreen = auto            auto | pick
//   [title 4D530064]
//   widescreen = on              on | off: the category for this game
//   pick widescreen = <patch>    the rival picked
//   on = <patch>                 a patch on / off for this game
//   records = <patch> | -name | +name    its JMP records (enabled.txt syntax)
// <patch>: its path below the patch directory.  An enabled.txt of the
// earlier releases moves in once (each patch "Always on for this game").
// ---------------------------------------------------------------------------
#include "systems/microsoft/xbox/hle/game_patches.hpp"
#include "systems/microsoft/xbox/hle/trainer.hpp"

#include <array>
#include <filesystem>
#include <initializer_list>
#include <map>

namespace xbe::patches {

enum class Category : uint8_t { Widescreen, Hd, FrameRate, BugFixes, Translations, Cheats, Other };
inline constexpr int kCategoryCount = 7;

struct CategoryInfo {
    const char* id;
    const char* label;
    const char* one;        // one patch of it, for a summary
    bool rivals;            // one patch at a time
    bool can_auto;          // "Use automatically" offered
    bool auto_default;
    bool online_ok;         // presentation only: allowed in online play
};
inline constexpr CategoryInfo kCategories[kCategoryCount] = {
    {"widescreen", "Widescreen", "Widescreen", true, true, false, true},
    {"hd", "HD resolution", "HD", true, true, false, true},
    {"framerate", "Frame rate", "Frame rate", true, true, false, false},
    {"bugfixes", "Bug fixes", "Fix", false, true, true, false},
    {"translations", "Translations", "Translation", true, true, false, false},
    {"cheats", "Cheats & trainers", "Cheat", false, false, false, false},
    {"other", "Other", "Other", false, false, false, false},
};
inline const CategoryInfo& info(Category c) { return kCategories[int(c)]; }
inline constexpr const char* kOnlineOff = "off in online play (fair play)";

namespace detail {
inline bool has_any(const std::string& t, std::initializer_list<const char*> words) {
    for (const char* w : words)
        if (t.find(w) != std::string::npos) return true;
    return false;
}
// "apply to <file>" naming a file that is not an XBE (a level file).
inline bool applies_to_other_file(const std::string& t) {
    const size_t at = t.find("apply to ");
    if (at == std::string::npos) return false;
    const size_t end = t.find_first_of(")\"|", at);
    const std::string what = t.substr(at, end == std::string::npos ? std::string::npos : end - at);
    return what.find('.') != std::string::npos && what.find(".xbe") == std::string::npos;
}
} // namespace detail

// A patch's category, from its kind (JMP "{Widescreen}", IPS "(16-9
// Widescreen Patch)"), notes, record names and folder (IPS / BPS sets sort
// by kind), the first match winning:
//   cheat / trainer                                  -> Cheats & trainers
//   fps / frame rate                                 -> Frame rate
//   translat(ion)                                    -> Translations
//   FOV in kind, notes or records (an advantage)     -> Other
//   needs more than the XBE (HDD / FATX file names, downloads, thumbnails,
//   textures, another file to patch)                 -> Other
//   720p / 1080i / 480p / 480i / progressive         -> HD resolution
//   widescreen / 16-9 / 16:9 / 21x9 / anamorphic / aspect -> Widescreen
//   fix                                              -> Bug fixes
//   anything else (LOD, camera, mods)                -> Other
// Kind and folder decide HD and Widescreen, the notes only the others (a
// {Misc} fix whose notes name 720p stays a fix).
inline Category categorize(const std::string& kind, const std::string& notes, const std::string& folder,
                           const std::vector<std::string>& records) {
    using detail::has_any;
    const std::string k = lower(kind + " " + folder), kn = lower(kind + " " + notes);
    std::string rec;
    for (const std::string& r : records) rec += lower(r) + " ";
    if (has_any(kn, {"cheat", "trainer"})) return Category::Cheats;
    if (has_any(kn + " " + lower(folder), {"fps", "frame rate", "framerate"})) return Category::FrameRate;
    if (has_any(kn, {"translat"})) return Category::Translations;
    if (has_any(kn + " " + rec, {"fov", "field of view"})) return Category::Other;
    if (has_any(kn, {"hdd", "fatx", "file name", "filename", "thumbnail", "download", "not to be applied", "texture"}) ||
        detail::applies_to_other_file(kn))
        return Category::Other;
    if (has_any(k, {"720p", "1080i", "480p", "480i", "480 fix", "progressive"})) return Category::Hd;
    if (has_any(k, {"widescreen", "16-9", "16x9", "16:9", "21x9", "21:9", "16:10", "anamorphic", "aspect"}))
        return Category::Widescreen;
    if (has_any(kn, {"fix"})) return Category::BugFixes;
    return Category::Other;
}

// ------------------------------- The patch directory -------------------------

namespace detail {
inline std::filesystem::path u8path(const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); }
inline std::string u8str(const std::filesystem::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}
} // namespace detail

// key=value lines ('#' comments).
inline std::map<std::string, std::string> read_kv(const std::string& path) {
    std::map<std::string, std::string> kv;
    std::string text;
    if (!read_text(path, text)) return kv;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t eq = line.find('=');
        if (eq != std::string::npos && line[0] != '#') kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return kv;
}

inline Format format_from_name(const std::string& file) {
    const std::string n = lower(file);
    const size_t dot = n.rfind('.');
    const std::string ext = dot == std::string::npos ? "" : n.substr(dot);
    return ext == ".jmp" ? Format::Jmp : ext == ".ips" ? Format::Ips : ext == ".bps" ? Format::Bps : ext == ".etm" ? Format::Etm : Format::Unknown;
}

// The game name an IPS / BPS file name gives ("Rayman Arena (16-9
// Widescreen Patch).ips" -> "Rayman Arena") and the kind ("16-9 Widescreen Patch").
inline std::string name_from_file(const std::string& file, std::string* kind = nullptr) {
    const size_t slash = file.find_last_of("/\\");
    std::string stem = file.substr(slash == std::string::npos ? 0 : slash + 1);
    stem = stem.substr(0, stem.rfind('.'));
    const size_t paren = stem.find(" (");
    if (kind) {
        *kind = "";
        if (paren != std::string::npos) {
            const size_t close = stem.find(')', paren);
            *kind = stem.substr(paren + 2, close == std::string::npos ? std::string::npos : close - paren - 2);
        }
    }
    std::string name = paren == std::string::npos ? stem : stem.substr(0, paren);
    while (!name.empty() && std::isspace((unsigned char)name.back())) name.pop_back();
    return name;
}

struct PatchEntry {
    std::string rel;            // path below the patch directory ('/' separated)
    std::string file;           // its file name
    Format      fmt = Format::Unknown;
    Category    cat = Category::Other;
    std::string game, region, author, kind, notes, version;
    uint32_t    title_id = 0;   // JMP: from version=; ETM: its first title; 0 unknown
    std::vector<uint32_t> title_ids;   // ETM: the titles it is for
    std::optional<uint32_t> crc;    // JMP: the XBE's CRC32 it expects; BPS: its source's
    uint64_t    source_size = 0;    // BPS
    std::vector<std::string> records;          // JMP record names
    std::vector<bool>        records_default;  // on by default ([-] off)
    std::string source;         // source id (the folder below sources/)
    // A JMP or a trainer made for this title (which checks the XBE itself).
    bool made_for(uint32_t tid) const {
        return tid && ((fmt == Format::Jmp && title_id == tid) ||
                       (fmt == Format::Etm && std::find(title_ids.begin(), title_ids.end(), tid) != title_ids.end()));
    }
};

// One patch file (`path`, `rel` below the patch directory); false when it
// is none.
inline bool read_entry(const std::filesystem::path& path, const std::string& rel, const std::string& source,
                       const std::string& default_author, PatchEntry& e) {
    e = PatchEntry{};
    e.file = detail::u8str(path.filename());
    e.fmt = format_from_name(e.file);
    e.rel = rel;
    e.source = source;
    std::string data;
    if (e.fmt == Format::Unknown || !read_text(detail::u8str(path), data)) return false;
    const std::string folder = detail::u8str(path.parent_path().filename());
    if (e.fmt == Format::Jmp) {
        JmpFile f;
        std::string err;
        if (!parse_jmp(data, f, err)) return false;
        e.game = f.game_title.empty() ? name_from_file(e.file) : f.game_title;
        e.region = f.region;
        e.author = f.author.empty() ? folder : f.author;
        e.notes = f.notes;
        e.version = f.version;
        e.title_id = f.title_id.value_or(0);
        e.crc = f.crc32;
        const size_t b = e.file.find('{'), c = e.file.find('}');
        if (b != std::string::npos && c != std::string::npos && c > b) e.kind = e.file.substr(b + 1, c - b - 1);
        for (const Record& r : f.records) {
            if (r.edits.empty()) continue;
            e.records.push_back(r.name);
            e.records_default.push_back(!r.default_off);
        }
        e.cat = categorize(e.kind, e.notes, "", e.records);   // a JMP's folder names its author
        return true;
    }
    if (e.fmt == Format::Etm) {
        Trainer t;
        std::string err;
        if (!parse_trainer(reinterpret_cast<const uint8_t*>(data.data()), data.size(), t, err)) return false;
        e.game = e.kind = t.name;
        e.author = t.credits;
        e.title_id = t.title_ids[0];
        e.title_ids = t.title_ids;
        e.records = t.labels;
        e.records_default.assign(t.labels.size(), true);   // the trainer turned on: all its options
        e.cat = Category::Cheats;
        return true;
    }
    e.game = name_from_file(e.file, &e.kind);
    e.author = default_author;
    if (e.fmt == Format::Bps) {
        BpsInfo b;
        if (!bps_info(std::vector<uint8_t>(data.begin(), data.end()), b)) return false;
        e.crc = b.source_crc;
        e.source_size = b.source_size;
    }
    e.cat = categorize(e.kind, e.file, folder, {});   // the file name's other parts ("(Apply to x.lvl)") as notes
    return true;
}

// Every patch below sources/<source>/ of `dir`, sorted by game, then path.
inline std::vector<PatchEntry> scan_patches(const std::string& dir) {
    namespace fs = std::filesystem;
    std::vector<PatchEntry> out;
    const fs::path root = detail::u8path(dir), src_root = root / "sources";
    std::error_code ec;
    for (auto s = fs::directory_iterator(src_root, ec); !ec && s != fs::directory_iterator(); s.increment(ec)) {
        const std::string id = detail::u8str(s->path().filename());
        if (!s->is_directory(ec) || (id.size() > 9 && id.compare(id.size() - 9, 9, ".fetching") == 0)) continue;
        const std::string author = read_kv(detail::u8str(src_root / detail::u8path(id + ".source")))["author"];
        for (auto it = fs::recursive_directory_iterator(s->path(), ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it->path().filename() == ".git") { it.disable_recursion_pending(); continue; }
            if (!it->is_regular_file(ec)) continue;
            std::string rel = detail::u8str(it->path().lexically_relative(root));   // not through a linked folder
            std::replace(rel.begin(), rel.end(), '\\', '/');
            PatchEntry e;
            if (read_entry(it->path(), rel, id, author, e)) out.push_back(std::move(e));
        }
    }
    std::sort(out.begin(), out.end(), [](const PatchEntry& a, const PatchEntry& b) {
        const std::string ga = lower(a.game), gb = lower(b.game);
        return ga != gb ? ga < gb : a.rel < b.rel;
    });
    return out;
}

// --------------------------------- Choices -----------------------------------

enum class Mode : uint8_t { Auto, Pick };
enum class Override : uint8_t { Settings, On, Off };

struct TitleChoices {
    std::array<Override, kCategoryCount> cat{};
    std::array<std::string, kCategoryCount> pick;   // a rival category's patch (rel)
    std::map<std::string, Override> patch;          // patches of the other categories
    std::map<std::string, Selection> records;       // JMP records on / off
    bool empty() const {
        for (size_t i = 0; i < size_t(kCategoryCount); ++i)
            if (cat[i] != Override::Settings || !pick[i].empty()) return false;
        return patch.empty() && records.empty();
    }
    // Whether it turns `rel` on for this game (an IPS bound to it).
    bool names(const std::string& rel) const {
        if (std::find(pick.begin(), pick.end(), rel) != pick.end()) return true;
        auto it = patch.find(rel);
        return it != patch.end() && it->second == Override::On;
    }
};

struct Choices {
    std::array<Mode, kCategoryCount> mode = [] {
        std::array<Mode, kCategoryCount> m{};
        for (size_t i = 0; i < size_t(kCategoryCount); ++i) m[i] = kCategories[i].auto_default ? Mode::Auto : Mode::Pick;
        return m;
    }();
    std::map<uint32_t, TitleChoices> titles;

    Mode mode_of(Category c) const { return info(c).can_auto ? mode[size_t(c)] : Mode::Pick; }
    const TitleChoices& title(uint32_t tid) const {
        static const TitleChoices none;
        auto it = titles.find(tid);
        return it == titles.end() ? none : it->second;
    }
};

inline int category_index(std::string_view id) {
    for (int i = 0; i < kCategoryCount; ++i)
        if (id == kCategories[i].id) return i;
    return -1;
}

inline Choices parse_choices(std::string_view text) {
    Choices ch;
    std::istringstream in{std::string(text)};
    std::string line;
    TitleChoices* t = nullptr;
    bool cats = false;
    while (std::getline(in, line)) {
        std::string_view l = trim(line);
        if (l.empty() || l[0] == '#' || l[0] == ';') continue;
        if (l.front() == '[' && l.back() == ']') {
            const std::string s = lower(std::string(trim(l.substr(1, l.size() - 2))));
            uint32_t tid = 0;
            cats = s == "categories";
            t = s.rfind("title ", 0) == 0 && parse_hex_u32(s.substr(6), tid) ? &ch.titles[tid] : nullptr;
            continue;
        }
        const size_t eq = l.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string key = lower(std::string(trim(l.substr(0, eq))));
        const std::string val(trim(l.substr(eq + 1)));
        const int c = category_index(key);
        if (cats) {
            if (c >= 0 && (val == "auto" || val == "pick")) ch.mode[size_t(c)] = val == "auto" ? Mode::Auto : Mode::Pick;
        } else if (t) {
            const int pc = key.rfind("pick ", 0) == 0 ? category_index(key.substr(5)) : -1;
            if (c >= 0) t->cat[size_t(c)] = val == "on" ? Override::On : val == "off" ? Override::Off : Override::Settings;
            else if (pc >= 0) t->pick[size_t(pc)] = val;
            else if ((key == "on" || key == "off") && !val.empty()) t->patch[val] = key == "on" ? Override::On : Override::Off;
            else if (key == "records")
                for (Enabled& e : parse_enabled(val)) t->records[e.path] = std::move(e.sel);
        }
    }
    for (auto it = ch.titles.begin(); it != ch.titles.end();) it = it->second.empty() ? ch.titles.erase(it) : std::next(it);
    return ch;
}

inline std::string format_choices(const Choices& ch) {
    std::string o = "# Game patch choices (Settings > Patches; per game, the library's Game patches window).\n[categories]\n";
    for (size_t i = 0; i < size_t(kCategoryCount); ++i)
        if (kCategories[i].can_auto) o += std::string(kCategories[i].id) + " = " + (ch.mode[i] == Mode::Auto ? "auto" : "pick") + "\n";
    for (const auto& [tid, t] : ch.titles) {
        if (t.empty()) continue;
        char h[32];
        snprintf(h, sizeof h, "\n[title %08X]\n", tid);
        o += h;
        for (size_t i = 0; i < size_t(kCategoryCount); ++i) {
            if (t.cat[i] != Override::Settings) o += std::string(kCategories[i].id) + (t.cat[i] == Override::On ? " = on\n" : " = off\n");
            if (!t.pick[i].empty()) o += std::string("pick ") + kCategories[i].id + " = " + t.pick[i] + "\n";
        }
        for (const auto& [rel, ov] : t.patch)
            if (ov != Override::Settings) o += (ov == Override::On ? "on = " : "off = ") + rel + "\n";
        for (const auto& [rel, sel] : t.records)
            if (!sel.enable.empty() || !sel.disable.empty()) o += "records = " + format_enabled(Enabled{rel, sel, 0, -1}) + "\n";
    }
    return o;
}

inline std::string choices_path(const std::string& dir) { return dir + "/patches.ini"; }

inline bool save_choices(const std::string& dir, const Choices& ch, std::string& err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(detail::u8path(dir), ec);
    const fs::path p = detail::u8path(choices_path(dir)), tmp = detail::u8path(choices_path(dir) + ".tmp");
    {
        std::ofstream f(tmp, std::ios::trunc | std::ios::binary);
        f << format_choices(ch);
        if (!f) { err = "cannot write " + detail::u8str(tmp); return false; }
    }
    fs::rename(tmp, p, ec);
    if (ec) { err = "cannot replace " + detail::u8str(p) + ": " + ec.message(); return false; }
    return true;
}

// The earlier releases' enabled.txt into `ch`: each patch "Always on for
// this game", its records kept.  False when nothing moved.
inline bool migrate_enabled(const std::vector<Enabled>& list, const std::vector<PatchEntry>& db, Choices& ch) {
    bool any = false;
    for (const Enabled& en : list) {
        auto e = std::find_if(db.begin(), db.end(), [&](const PatchEntry& p) { return p.rel == en.path; });
        if (e == db.end()) continue;
        const uint32_t tid = en.title_id ? en.title_id : e->title_id;
        if (!tid) continue;   // an unbound BPS: no title to keep it for
        TitleChoices& t = ch.titles[tid];
        if (info(e->cat).rivals) {
            t.cat[size_t(e->cat)] = Override::On;
            t.pick[size_t(e->cat)] = e->rel;
        } else {
            t.patch[e->rel] = Override::On;
        }
        if (!en.sel.enable.empty() || !en.sel.disable.empty()) t.records[e->rel] = en.sel;
        any = true;
    }
    return any;
}

// patches.ini of `dir`.  An enabled.txt there moves in first and is
// renamed enabled.txt.migrated.
inline Choices load_choices(const std::string& dir, const std::vector<PatchEntry>& db) {
    std::string text;
    Choices ch = read_text(choices_path(dir), text) ? parse_choices(text) : Choices{};
    const std::string old = dir + "/enabled.txt";
    if (read_text(old, text)) {
        std::string err;
        if (migrate_enabled(parse_enabled(text), db, ch) && !save_choices(dir, ch, err)) return ch;
        std::error_code ec;
        std::filesystem::rename(detail::u8path(old), detail::u8path(old + ".migrated"), ec);
    }
    return ch;
}

// ------------------------------- The decision --------------------------------

// A patch made (or picked) for a title.  `verified`: it checks the XBE (a
// JMP for its title id, a BPS made from it).
struct Candidate {
    std::string rel;
    Category cat = Category::Other;
    bool verified = false;
};

enum class Use : uint8_t {
    Off,
    On,
    FirstFit,   // a rival with none picked: the first of its category that applies
};
enum class Why : uint8_t {
    Settings,    // the category's setting
    ThisGame,    // a choice for this game
    Online,      // off in online play (fair play)
    NotPicked,   // another rival is picked
    Unverified,  // an IPS (no check of the XBE): only when picked
};
struct Decision {
    Use use = Use::Off;
    Why why = Why::Settings;
};

// Whether a category is on for a title, and why.
inline bool category_on(const Choices& ch, uint32_t title_id, Category c, Why* why = nullptr) {
    const Override o = ch.title(title_id).cat[size_t(c)];
    if (why) *why = o == Override::Settings ? Why::Settings : Why::ThisGame;
    return o == Override::On || (o == Override::Settings && ch.mode_of(c) == Mode::Auto);
}

// What each candidate (verified ones first) gets.
inline std::vector<Decision> resolve(const std::vector<Candidate>& cands, const Choices& ch, uint32_t title_id, bool online) {
    const TitleChoices& t = ch.title(title_id);
    std::vector<Decision> out(cands.size());
    for (size_t i = 0; i < cands.size(); ++i) {
        const Candidate& c = cands[i];
        const size_t k = size_t(c.cat);
        Why cat_why;
        const bool cat_on = category_on(ch, title_id, c.cat, &cat_why);
        Decision& d = out[i];
        if (online && !info(c.cat).online_ok) {
            d = {Use::Off, Why::Online};
        } else if (info(c.cat).rivals) {
            const bool picked = !t.pick[k].empty() &&
                                std::any_of(cands.begin(), cands.end(), [&](const Candidate& o) { return o.cat == c.cat && o.rel == t.pick[k]; });
            if (!cat_on) d = {Use::Off, cat_why};
            else if (picked) d = c.rel == t.pick[k] ? Decision{Use::On, Why::ThisGame} : Decision{Use::Off, Why::NotPicked};
            else if (c.verified) d = {Use::FirstFit, cat_why};
            else d = {Use::Off, Why::Unverified};
        } else {
            auto p = t.patch.find(c.rel);
            const Override po = p == t.patch.end() ? Override::Settings : p->second;
            if (po != Override::Settings) d = {po == Override::On ? Use::On : Use::Off, Why::ThisGame};
            else if (!cat_on) d = {Use::Off, cat_why};
            else if (c.verified) d = {Use::On, cat_why};
            else d = {Use::Off, Why::Unverified};
        }
    }
    return out;
}

// One patch in a summary: "Widescreen", "16:9 Widescreen", "720p", "Fix".
inline std::string short_label(const PatchEntry& e) {
    std::string k = e.kind;
    const std::string lk = lower(k);
    if (k.empty() || lk == "misc") return info(e.cat).one;
    if (lk.size() > 6 && lk.compare(lk.size() - 6, 6, " patch") == 0) k.resize(k.size() - 6);
    for (size_t at; (at = k.find("16-9")) != std::string::npos;) k.replace(at, 4, "16:9");
    return k;
}

// The one-line summary of what applies and why:
//   "Patches: Widescreen, Fix (from Settings); 60 FPS (this game)"
// `on`: the patches that apply with their reason (Settings / ThisGame);
// `online_off`: the categories off in online play.
struct SummaryItem { std::string label; Why why; };
inline std::string summary(const std::vector<SummaryItem>& on, const std::vector<Category>& online_off = {}) {
    std::string out = "Patches: ";
    bool first = true;
    for (Why w : {Why::Settings, Why::ThisGame}) {
        std::string part;
        for (const SummaryItem& s : on)
            if (s.why == w) part += (part.empty() ? "" : ", ") + s.label;
        if (part.empty()) continue;
        out += (first ? "" : "; ") + part + (w == Why::Settings ? " (from Settings)" : " (this game)");
        first = false;
    }
    if (first) out += "none";
    std::string off;
    for (Category c : online_off) off += (off.empty() ? "" : ", ") + std::string(info(c).label);
    if (!off.empty()) out += "; " + off + " " + kOnlineOff;
    return out;
}

// ------------------------------- At boot ------------------------------------

// The patch directory and the choices, read once per boot (a disc's XBEs
// share it).
class Planner {
public:
    explicit Planner(std::string dir) : dir_(std::move(dir)), db_(scan_patches(dir_)), ch_(load_choices(dir_, db_)) {}

    const std::string& dir() const { return dir_; }
    const std::vector<PatchEntry>& db() const { return db_; }
    const Choices& choices() const { return ch_; }

    // Whether a patch might be for `title_id` (headers only): a JMP or a
    // trainer for it, any BPS (its CRC decides), or one picked for it.
    bool may_apply(uint32_t title_id) const {
        if (ch_.titles.count(title_id)) return true;
        return std::any_of(db_.begin(), db_.end(), [&](const PatchEntry& e) { return e.made_for(title_id) || e.fmt == Format::Bps; });
    }

    // The candidates for this XBE, verified ones first: JMPs and trainers
    // for its title id, BPSs made from it, and patches picked for it in
    // patches.ini.
    std::vector<Candidate> candidates(const std::vector<uint8_t>& xbe, std::vector<const PatchEntry*>* entries = nullptr) const {
        const uint32_t tid = xbe_title_id(xbe);
        const TitleChoices& t = ch_.title(tid);
        std::optional<uint32_t> crc;
        std::vector<std::pair<Candidate, const PatchEntry*>> list;
        for (const PatchEntry& e : db_) {
            bool verified = e.made_for(tid);
            if (e.fmt == Format::Bps && e.crc && e.source_size == xbe.size()) {
                if (!crc) crc = crc32(xbe.data(), xbe.size());
                verified = *crc == *e.crc || original_cert_fields(xbe, *crc, *e.crc);
            }
            if (verified || t.names(e.rel)) list.push_back({{e.rel, e.cat, verified}, &e});
        }
        std::stable_partition(list.begin(), list.end(), [](const auto& c) { return c.first.verified; });
        std::vector<Candidate> out;
        for (auto& [c, e] : list) {
            out.push_back(c);
            if (entries) entries->push_back(e);
        }
        return out;
    }

    // What applies to this XBE, as the apply list (a rival group is tried
    // in order until one applies): its XBE patches, or with `trainers` its
    // trainers.  `say` gets the patches off online.
    template <class Say>
    std::vector<Enabled> plan(const std::vector<uint8_t>& xbe, bool online, Say&& say, bool trainers = false) const {
        const uint32_t tid = xbe_title_id(xbe);
        std::vector<const PatchEntry*> entries;
        const std::vector<Candidate> cands = candidates(xbe, &entries);
        const std::vector<Decision> d = resolve(cands, ch_, tid, online);
        const TitleChoices& t = ch_.title(tid);
        std::vector<Enabled> out;
        for (size_t i = 0; i < cands.size(); ++i) {
            if ((entries[i]->fmt == Format::Etm) != trainers) continue;
            if (d[i].why == Why::Online) say(("[patch] " + short_label(*entries[i]) + " " + kOnlineOff + ": " + cands[i].rel).c_str());
            if (d[i].use == Use::Off) continue;
            Enabled en;
            en.path = cands[i].rel;
            en.title_id = tid;
            if (auto r = t.records.find(en.path); r != t.records.end()) en.sel = r->second;
            if (d[i].use == Use::FirstFit) en.group = int(cands[i].cat);
            out.push_back(std::move(en));
        }
        return out;
    }

private:
    std::string dir_;
    std::vector<PatchEntry> db_;
    Choices ch_;
};

} // namespace xbe::patches
