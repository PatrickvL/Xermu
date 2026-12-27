#pragma once
// ---------------------------------------------------------------------------
// library_columns.hpp — the library's columns (ui.cpp): which ones, their
// text, and sorting.  Defaults: Title, Region, Patches, Last played; ID,
// XDK, Board, Play time, Size and File on request (the header's right-click
// menu).  The choice and order are kept in the settings (library_columns).
// What is not known (a title in a solid archive before its first start)
// shows "-".
// ---------------------------------------------------------------------------
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace frontend {

enum class LibCol : uint8_t { Title, Region, Patches, LastPlayed, Id, Xdk, Board, PlayTime, Size, File };
struct LibColInfo { const char* id; const char* label; bool numeric; };
inline constexpr LibColInfo kLibCols[] = {
    {"title", "Title", false},   {"region", "Region", false}, {"patches", "Patches", false},
    {"last", "Last played", true}, {"id", "ID", false},       {"xdk", "XDK", true},
    {"board", "Board", false},   {"time", "Play time", true}, {"size", "Size", true},
    {"file", "File", false},
};
inline constexpr int kLibColCount = int(sizeof kLibCols / sizeof kLibCols[0]);
inline constexpr const char* kDefaultLibCols = "title,region,patches,last";
inline constexpr const char* kUnknown = "-";

// "title,region,..." -> the columns shown, in order (unknown ids skipped,
// Title always first if missing).
inline std::vector<LibCol> parse_lib_cols(std::string_view s) {
    std::vector<LibCol> out;
    while (!s.empty()) {
        const size_t c = s.find(',');
        std::string_view id = s.substr(0, c);
        while (!id.empty() && id.front() == ' ') id.remove_prefix(1);
        while (!id.empty() && id.back() == ' ') id.remove_suffix(1);
        for (int i = 0; i < kLibColCount; ++i)
            if (id == kLibCols[i].id && std::find(out.begin(), out.end(), LibCol(i)) == out.end()) out.push_back(LibCol(i));
        s = c == std::string_view::npos ? std::string_view() : s.substr(c + 1);
    }
    if (std::find(out.begin(), out.end(), LibCol::Title) == out.end()) out.insert(out.begin(), LibCol::Title);
    return out;
}
inline std::string format_lib_cols(const std::vector<LibCol>& cols) {
    std::string s;
    for (LibCol c : cols) s += (s.empty() ? "" : ",") + std::string(kLibCols[int(c)].id);
    return s;
}

// The certificate's game region (XBEIMAGE_GAME_REGION_*: 1 NTSC-U, 2
// NTSC-J, 4 PAL): "NTSC-U", "NTSC-U/PAL", "All"; "-" unknown (0).
inline std::string region_text(uint32_t region) {
    region &= 7;
    if (!region) return kUnknown;
    if (region == 7) return "All";
    std::string s;
    if (region & 1) s += "NTSC-U";
    if (region & 2) s += std::string(s.empty() ? "" : "/") + "NTSC-J";
    if (region & 4) s += std::string(s.empty() ? "" : "/") + "PAL";
    return s;
}

// The community form of a title ID: its publisher code and number
// (4D530004 -> "MS-004"); hex when the code is not two letters or digits.
inline std::string community_id(uint32_t tid) {
    if (!tid) return kUnknown;
    const char a = char(tid >> 24), b = char(tid >> 16);
    auto ok = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    char out[16];
    if (ok(a) && ok(b)) snprintf(out, sizeof out, "%c%c-%03u", a, b, unsigned(tid & 0xFFFF));
    else snprintf(out, sizeof out, "%08X", unsigned(tid));
    return out;
}

// The publisher a title ID's code names ("MS" -> "Microsoft"); empty when
// not known.  Written from the publisher codes on XboxDevWiki's Xbe page
// (xboxdevwiki.net/Xbe, "Title ID"); codes it marks "citation needed" or
// as guesses are left out.  Sorted by code.
inline std::string_view publisher_name(uint32_t tid) {
    struct Pub { char code[3]; const char* name; };
    static constexpr Pub kPubs[] = {
        {"AC", "Acclaim Entertainment"}, {"AH", "ARUSH Entertainment"}, {"AP", "Aquaplus"}, {"AQ", "Aqua System"},
        {"AS", "ASK"}, {"AT", "Atlus"}, {"AV", "Activision"}, {"AY", "Aspyr Media"}, {"BA", "Bandai"},
        {"BL", "Black Box"}, {"BM", "BAM! Entertainment"}, {"BR", "Broccoli"}, {"BS", "Bethesda Softworks"},
        {"BU", "Bunkasha"}, {"BV", "Buena Vista Games"}, {"BW", "BBC Multimedia"}, {"BZ", "Blizzard"},
        {"CC", "Capcom"}, {"CM", "Codemasters"}, {"CT", "CTO"}, {"CV", "Crave Entertainment"},
        {"DC", "DreamCatcher Interactive"}, {"DX", "Davilex"}, {"EA", "Electronic Arts"}, {"EC", "Encore"},
        {"EL", "Enlight Software"}, {"EM", "Empire Interactive"}, {"ES", "Eidos Interactive"},
        {"FI", "Fox Interactive"}, {"FS", "From Software"}, {"GE", "Genki"}, {"GV", "Groove Games"},
        {"HE", "Tru Blu Entertainment"}, {"HP", "Hip Games"}, {"HU", "Hudson Soft"}, {"HW", "Highwaystar"},
        {"IA", "Mad Catz Interactive"}, {"IF", "Idea Factory"}, {"IG", "Infogrames"}, {"IL", "Interlex"},
        {"IM", "Imagine Media"}, {"IO", "Ignition Entertainment"}, {"IP", "Interplay Entertainment"},
        {"JA", "Jaleco"}, {"JW", "JoWooD"}, {"KK", "KiKi"}, {"KN", "Konami"}, {"KO", "Koei"},
        {"KT", "Konami Tokyo"}, {"LA", "LucasArts"}, {"LS", "Black Bean Games"}, {"MD", "Metro3D"},
        {"ME", "Medix"}, {"MI", "Micro\xc3\xaf" "ds"}, {"MJ", "Majesco Entertainment"}, {"MM", "Myelin Media"},
        {"MS", "Microsoft"}, {"MW", "Midway Games"}, {"NK", "NewKidCo"}, {"NL", "NovaLogic"}, {"NM", "Namco"},
        {"OX", "Oxygen Interactive"}, {"PC", "Playlogic Entertainment"}, {"PL", "Phantagram"}, {"RA", "Rage"},
        {"SA", "Sammy"}, {"SC", "SCi Games"}, {"SE", "Sega"}, {"SN", "SNK"}, {"SS", "Simon & Schuster"},
        {"SU", "Success"}, {"SW", "Swing! Deutschland"}, {"TA", "Takara"}, {"TC", "Tecmo"}, {"TD", "3DO"},
        {"TK", "Takuyo"}, {"TM", "TDK Mediactive"}, {"TQ", "THQ"}, {"TS", "Titus Interactive"},
        {"TT", "Take-Two Interactive"}, {"US", "Ubisoft"}, {"VC", "Victor Interactive Software"},
        {"VU", "Vivendi Universal Games"}, {"WE", "Wanadoo Edition"}, {"XI", "XPEC Entertainment, Idea Factory"},
        {"XP", "XPEC Entertainment"}, {"XR", "Panorama"}, {"YB", "YBM Sisa"}, {"ZD", "Zushi Games"},
    };
    const char a = char(tid >> 24), b = char(tid >> 16);
    const Pub* p = std::lower_bound(std::begin(kPubs), std::end(kPubs), 0, [&](const Pub& e, int) {
        return e.code[0] < a || (e.code[0] == a && e.code[1] < b);
    });
    return p != std::end(kPubs) && p->code[0] == a && p->code[1] == b ? p->name : std::string_view();
}

// The local calendar day of a time (days since 1970-01-01).
inline int64_t local_day(int64_t t) {
    const std::time_t tt = std::time_t(t);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    // days_from_civil (H. Hinnant)
    int64_t y = tm.tm_year + 1900;
    const unsigned m = unsigned(tm.tm_mon + 1), d = unsigned(tm.tm_mday);
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = unsigned(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + int64_t(doe) - 719468;
}

// "Today", "Yesterday", "3 days ago", "2 weeks ago", "5 months ago",
// "2 years ago"; "" never played (0).
inline std::string last_played_text(int64_t then, int64_t now) {
    if (!then) return {};
    const int64_t days = std::max<int64_t>(0, local_day(now) - local_day(then));
    auto ago = [](int64_t n, const char* unit) { return std::to_string(n) + " " + unit + (n == 1 ? "" : "s") + " ago"; };
    if (days == 0) return "Today";
    if (days == 1) return "Yesterday";
    if (days < 14) return ago(days, "day");
    if (days < 60) return ago(days / 7, "week");
    if (days < 730) return ago(days / 30, "month");
    return ago(days / 365, "year");
}

// "45 min", "2 h 05 min", "< 1 min"; "" never played.
inline std::string play_time_text(uint64_t seconds) {
    if (!seconds) return {};
    if (seconds < 60) return "< 1 min";
    const uint64_t min = seconds / 60;
    char out[32];
    if (min < 60) snprintf(out, sizeof out, "%u min", unsigned(min));
    else snprintf(out, sizeof out, "%u h %02u min", unsigned(min / 60), unsigned(min % 60));
    return out;
}

// "512 MB", "4.3 GB"; "-" unknown (0).
inline std::string size_text(uint64_t bytes) {
    if (!bytes) return kUnknown;
    char out[32];
    const double mb = double(bytes) / (1024.0 * 1024.0);
    if (mb < 1024.0) snprintf(out, sizeof out, "%.0f MB", mb < 1.0 ? 1.0 : mb);
    else snprintf(out, sizeof out, "%.1f GB", mb / 1024.0);
    return out;
}

// A cell's sort key: a number (numeric columns) or its text; unknown ones
// ("-", "", number 0) sort last either way.
struct LibKey {
    std::string text;
    int64_t number = 0;
};
inline bool lib_key_unknown(const LibKey& k, bool numeric) {
    return numeric ? k.number == 0 : (k.text.empty() || k.text == kUnknown);
}

// Sorts `rows` by column `col` (`key` gives each row's key), ascending or
// not; unknown keys last, ties in their order (title order).
template <class Row, class Key>
void sort_lib_rows(std::vector<Row>& rows, LibCol col, bool descending, Key&& key) {
    const bool numeric = kLibCols[int(col)].numeric;
    std::vector<std::pair<LibKey, Row>> keyed;
    keyed.reserve(rows.size());
    for (const Row& r : rows) keyed.push_back({key(r), r});
    auto lower = [](std::string s) {
        for (char& c : s) c = c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c;
        return s;
    };
    for (auto& [k, r] : keyed) k.text = lower(k.text);
    std::stable_sort(keyed.begin(), keyed.end(), [&](const auto& a, const auto& b) {
        const bool ua = lib_key_unknown(a.first, numeric), ub = lib_key_unknown(b.first, numeric);
        if (ua != ub) return ub;
        if (ua) return false;
        const bool less = numeric ? a.first.number < b.first.number : a.first.text < b.first.text;
        const bool more = numeric ? b.first.number < a.first.number : b.first.text < a.first.text;
        return descending ? more : less;
    });
    for (size_t i = 0; i < rows.size(); ++i) rows[i] = keyed[i].second;
}

} // namespace frontend
