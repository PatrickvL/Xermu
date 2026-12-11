#pragma once
// ---------------------------------------------------------------------------
// game_patches.hpp — community game patches (widescreen, 720p, 480p, misc)
// applied to a title's XBE as it is loaded, without changing the file on
// disk.
//
// Format: Jay's Magic Patch (.JMP), the text format of the JayXbox Patch Hub
// (github.com/JayYardley/Xbox-Magic-Patches-by-Jay), which collects the
// patches of many authors (the Wide-screen Fan Discord, icup321, Esppiral,
// ...) and credits each one in the file name and its author= line:
//
//   #Jay's Magic Patcher (www.jayxbox.com)      seven header lines
//   system=Xbox
//   game-title=Halo 2
//   region=Global
//   version=4D530064 (MS-100) {302E6C4F}        title id, {CRC32 of the XBE}
//   author=grimdoomer
//   notes=...
//   #Default.xbe - 16:9                          a record: its comment line,
//   0x3c12c:9090518B4E2C528B56046A00             then offset:bytes lines,
//   #Global - Search and replace                 or find / replace line pairs,
//   AABBCCDD
//   DDCCBBAA
//   #Appended code cave                          or APPEND:bytes
//   APPEND:CC
//
// A comment naming "<file>.xbe - " applies only to that XBE ("Global - "
// and unnamed records to any); "[-]" in it turns the record off by default.
//
// The format keeps no original bytes, so a patch is applied only to the XBE
// it was made for: the certificate's title id must match the version= line
// when that names one, the file's CRC32 must match when it gives one, and a
// patch that fails anywhere (an offset past the end, a search that finds
// nothing) is not applied at all.  A hard-disk or region-free copy, whose
// certificate's allowed media and region were rewritten, still matches when
// the rest of the file does (original_cert_fields).  Patches change guest code: they are off
// while online (online_session.hpp) and nothing is applied unless the user
// enables it.
//
// None of the sources states a license: Xermu ships no patch data.  The
// user's own copy lives in the patch directory (tools/patches/patch_db.py
// fetches it, with each file's source, commit and author in index.json).
// ---------------------------------------------------------------------------
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace xbe::patches {

struct Record {
    enum class Kind : uint8_t { Offset, Replace, Append };
    struct Edit {
        Kind kind = Kind::Offset;
        uint32_t offset = 0;
        std::vector<uint8_t> find;   // Replace
        std::vector<uint8_t> data;
    };
    std::string name;        // the comment line without '#'
    std::string target_xbe;  // lower case file name; empty = any XBE
    bool default_off = false;
    std::vector<Edit> edits;
};

struct JmpFile {
    std::string game_title, region, version, author, notes;
    std::optional<uint32_t> title_id;   // from version=
    std::optional<uint32_t> crc32;      // from version= {........}
    std::vector<Record> records;
};

inline std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower((unsigned char)c));
    return s;
}

inline std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace((unsigned char)s.front())) s.remove_prefix(1);
    while (!s.empty() && std::isspace((unsigned char)s.back())) s.remove_suffix(1);
    return s;
}

inline bool parse_hex_bytes(std::string_view s, std::vector<uint8_t>& out) {
    out.clear();
    std::string h;
    for (char c : s) if (!std::isspace((unsigned char)c)) h += c;
    if (h.empty() || (h.size() & 1)) return false;
    for (size_t i = 0; i < h.size(); i += 2) {
        if (!std::isxdigit((unsigned char)h[i]) || !std::isxdigit((unsigned char)h[i + 1])) return false;
        out.push_back(uint8_t(std::strtoul(h.substr(i, 2).c_str(), nullptr, 16)));
    }
    return true;
}

inline bool parse_hex_u32(std::string_view s, uint32_t& v) {
    s = trim(s);
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s.remove_prefix(2);
    if (s.empty() || s.size() > 8) return false;
    for (char c : s) if (!std::isxdigit((unsigned char)c)) return false;
    v = uint32_t(std::strtoul(std::string(s).c_str(), nullptr, 16));
    return true;
}

// Parses a .JMP text.  False with `err` set when it is not one.
inline bool parse_jmp(std::string_view text, JmpFile& f, std::string& err) {
    f = JmpFile{};
    std::vector<std::string_view> lines;
    for (size_t p = 0; p <= text.size();) {
        size_t e = text.find('\n', p);
        if (e == std::string_view::npos) e = text.size();
        std::string_view l = trim(text.substr(p, e - p));
        if (!l.empty()) lines.push_back(l);
        p = e + 1;
    }
    if (lines.empty() || lines[0].find("Magic Patch") == std::string_view::npos) {
        err = "not a .JMP file (no \"#Jay's Magic Patcher\" line)";
        return false;
    }
    size_t i = 1;
    for (; i < lines.size() && lines[i][0] != '#'; ++i) {
        const size_t eq = lines[i].find('=');
        if (eq == std::string_view::npos) continue;
        const std::string key = lower(std::string(trim(lines[i].substr(0, eq))));
        const std::string val(trim(lines[i].substr(eq + 1)));
        if (key == "game-title") f.game_title = val;
        else if (key == "region") f.region = val;
        else if (key == "author") f.author = val;
        else if (key == "notes") f.notes = val;
        else if (key == "version") f.version = val;
    }
    if (!f.version.empty()) {
        uint32_t v;
        const std::string first = f.version.substr(0, f.version.find_first_of(" ({"));
        if (first.size() == 8 && parse_hex_u32(first, v)) f.title_id = v;
        const size_t b = f.version.find('{'), e = f.version.find('}');
        if (b != std::string::npos && e != std::string::npos && e > b && parse_hex_u32(f.version.substr(b + 1, e - b - 1), v))
            f.crc32 = v;
    }
    Record* cur = nullptr;
    std::vector<uint8_t> pending_find;
    bool have_find = false;
    for (; i < lines.size(); ++i) {
        std::string_view l = lines[i];
        if (l[0] == '#') {
            if (have_find) { err = "a search line without its replacement before \"" + std::string(l) + "\""; return false; }
            Record r;
            r.name = std::string(trim(l.substr(1)));
            r.default_off = r.name.find("[-]") != std::string::npos;
            const std::string ln = lower(r.name);
            const size_t dash = ln.find(" - ");
            if (dash != std::string::npos && dash >= 4 && ln.compare(dash - 4, 4, ".xbe") == 0)
                r.target_xbe = std::string(trim(ln.substr(0, dash)));
            f.records.push_back(std::move(r));
            cur = &f.records.back();
            continue;
        }
        if (!cur) { err = "data before the first record comment: \"" + std::string(l) + "\""; return false; }
        Record::Edit ed;
        const size_t colon = l.find(':');
        if (colon != std::string_view::npos) {
            const std::string key(trim(l.substr(0, colon)));
            if (lower(key) == "append") {
                ed.kind = Record::Kind::Append;
            } else {
                ed.kind = Record::Kind::Offset;
                if (!parse_hex_u32(key, ed.offset)) { err = "bad offset in \"" + std::string(l) + "\""; return false; }
            }
            if (!parse_hex_bytes(l.substr(colon + 1), ed.data)) { err = "bad bytes in \"" + std::string(l) + "\""; return false; }
            cur->edits.push_back(std::move(ed));
            continue;
        }
        std::vector<uint8_t> bytes;
        if (!parse_hex_bytes(l, bytes)) { err = "bad line \"" + std::string(l) + "\""; return false; }
        if (!have_find) { pending_find = std::move(bytes); have_find = true; continue; }
        ed.kind = Record::Kind::Replace;
        ed.find = std::move(pending_find);
        ed.data = std::move(bytes);
        have_find = false;
        cur->edits.push_back(std::move(ed));
    }
    if (have_find) { err = "a search line without its replacement at the end"; return false; }
    return true;
}

inline uint32_t crc32(const uint8_t* p, size_t n) {
    static const auto table = [] {
        std::vector<uint32_t> t(256);
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// The title id in an XBE's certificate (0 if the file is too short).
inline uint32_t xbe_title_id(const std::vector<uint8_t>& xbe) {
    if (xbe.size() < 0x11C || std::memcmp(xbe.data(), "XBEH", 4) != 0) return 0;
    uint32_t base, cert_va, tid;
    std::memcpy(&base, xbe.data() + 0x104, 4);
    std::memcpy(&cert_va, xbe.data() + 0x118, 4);
    const uint64_t off = uint64_t(cert_va) - base + 8;
    if (cert_va < base || off + 4 > xbe.size()) return 0;
    std::memcpy(&tid, xbe.data() + off, 4);
    return tid;
}

// --- Copies whose certificate was edited --------------------------------
//
// Copies prepared to run from a hard disk or in any region rewrite
// two certificate fields, allowed media (+0x9C) and game region (+0xA0),
// which changes the file's CRC32 while its code and data stay as released.
// The CRC32 is linear: for files of one length, crc(A) ^ crc(B) is the
// zero-initialised CRC of A ^ B, here 8 bytes followed by `tail` zero bytes.
// So the original values can be searched without hashing the file again.

namespace detail {
inline uint32_t gf2_times(const uint32_t* mat, uint32_t vec) {
    uint32_t sum = 0;
    for (int i = 0; vec; vec >>= 1, ++i) if (vec & 1) sum ^= mat[i];
    return sum;
}
inline void gf2_square(uint32_t* sq, const uint32_t* mat) {
    for (int n = 0; n < 32; ++n) sq[n] = gf2_times(mat, mat[n]);
}
// The CRC register after `len` more zero bytes (zero initial value, no final
// XOR), as zlib's crc32_combine computes it.
inline uint32_t crc_zero_extend(uint32_t crc, uint64_t len) {
    uint32_t even[32], odd[32];
    odd[0] = 0xEDB88320u;
    for (int n = 1; n < 32; ++n) odd[n] = 1u << (n - 1);
    gf2_square(even, odd);   // two zero bits
    gf2_square(odd, even);   // four
    while (len) {
        gf2_square(even, odd);
        if (len & 1) crc = gf2_times(even, crc);
        if (!(len >>= 1)) break;
        gf2_square(odd, even);
        if (len & 1) crc = gf2_times(odd, crc);
        len >>= 1;
    }
    return crc;
}
inline uint32_t crc_raw8(const uint8_t* p) {   // zero init, no final XOR
    uint32_t c = 0;
    for (int i = 0; i < 8; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return c;
}
} // namespace detail

struct CertFields { uint32_t allowed_media, game_region; };

// When `xbe` (with CRC32 `crc`) equals a file with CRC32 `target` except for
// the certificate's allowed media and game region, those original values.
inline std::optional<CertFields> original_cert_fields(const std::vector<uint8_t>& xbe, uint32_t crc, uint32_t target) {
    if (xbe.size() < 0x11C || std::memcmp(xbe.data(), "XBEH", 4) != 0) return std::nullopt;
    uint32_t base, cert_va;
    std::memcpy(&base, xbe.data() + 0x104, 4);
    std::memcpy(&cert_va, xbe.data() + 0x118, 4);
    if (cert_va < base) return std::nullopt;
    const uint64_t pos = uint64_t(cert_va) - base + 0x9C;
    if (pos + 8 > xbe.size()) return std::nullopt;
    uint8_t cur[8];
    std::memcpy(cur, xbe.data() + pos, 8);
    const uint64_t tail = xbe.size() - pos - 8;
    // The operator for `tail` zero bytes, once: its images of the 32 unit vectors.
    uint32_t op[32];
    for (int i = 0; i < 32; ++i) op[i] = detail::crc_zero_extend(1u << i, tail);
    const uint32_t want = crc ^ target;
    // Media: XBEIMAGE_MEDIA_TYPE_* (low 9 bits) with or without the
    // non-secure hard disk / mode bits; region: the three regions and the
    // manufacturing bit.
    static const uint32_t media_hi[] = {0, 0x40000000u, 0x80000000u, 0xC0000000u, 0x00800000u, 0x40800000u};
    for (uint32_t region = 0; region < 16; ++region) {
        const uint32_t rg = (region & 7) | ((region & 8) ? 0x80000000u : 0);
        for (uint32_t hi : media_hi)
            for (uint32_t lo = 0; lo < 0x200; ++lo) {
                const uint32_t media = hi | lo;
                uint8_t cand[8], d[8];
                std::memcpy(cand, &media, 4);
                std::memcpy(cand + 4, &rg, 4);
                for (int i = 0; i < 8; ++i) d[i] = uint8_t(cur[i] ^ cand[i]);
                if (detail::gf2_times(op, detail::crc_raw8(d)) == want) return CertFields{media, rg};
            }
    }
    return std::nullopt;
}

// Which records of a file to apply: those on by default for this XBE, then
// `enable` and `disable` (names, or parts of names, case ignored).
struct Selection {
    std::vector<std::string> enable, disable;
};

inline bool name_matches(const std::string& name, const std::vector<std::string>& list) {
    const std::string n = lower(name);
    return std::any_of(list.begin(), list.end(), [&](const std::string& s) { return !s.empty() && n.find(lower(s)) != std::string::npos; });
}

struct ApplyResult {
    bool applied = false;
    int records = 0;    // records applied
    std::string message;
};

// Applies `f` to `xbe` (the whole file, named `xbe_name`), all or nothing.
// `original_crc`: the CRC32 of the file before other patches (default: now).
inline ApplyResult apply(std::vector<uint8_t>& xbe, const std::string& xbe_name, const JmpFile& f, const Selection& sel = {},
                         std::optional<uint32_t> original_crc = std::nullopt) {
    ApplyResult r;
    const uint32_t tid = xbe_title_id(xbe);
    if (f.title_id && *f.title_id && *f.title_id != tid) {
        char m[160];
        snprintf(m, sizeof m, "made for title %08X, this XBE is %08X", *f.title_id, tid);
        r.message = m;
        return r;
    }
    const uint32_t crc = f.crc32 ? original_crc.value_or(crc32(xbe.data(), xbe.size())) : 0;
    if (f.crc32 && crc != *f.crc32) {
        char m[200];
        if (auto o = original_cert_fields(xbe, crc, *f.crc32)) {
            snprintf(m, sizeof m, "certificate edited (allowed media %08X, region %X as released), the rest as the patch expects",
                     o->allowed_media, o->game_region);
            r.message = m;   // a note; the patch applies
        } else {
            snprintf(m, sizeof m, "made for an XBE with CRC32 %08X, this one is %08X", *f.crc32, crc);
            r.message = m;
            return r;
        }
    }
    const std::string name = lower(xbe_name);
    std::vector<uint8_t> out = xbe;
    for (const Record& rec : f.records) {
        if (!rec.target_xbe.empty() && rec.target_xbe != name) continue;
        const bool on = name_matches(rec.name, sel.enable) || (!rec.default_off && !name_matches(rec.name, sel.disable));
        if (!on || rec.edits.empty()) continue;
        for (const Record::Edit& e : rec.edits) {
            switch (e.kind) {
            case Record::Kind::Offset:
                if (uint64_t(e.offset) + e.data.size() > out.size()) {
                    r.message = "\"" + rec.name + "\" writes past the end of the XBE";
                    return r;
                }
                std::memcpy(out.data() + e.offset, e.data.data(), e.data.size());
                break;
            case Record::Kind::Replace: {
                auto it = std::search(out.begin(), out.end(), e.find.begin(), e.find.end());
                if (it == out.end() || e.find.size() != e.data.size()) {
                    r.message = "\"" + rec.name + "\" does not find its bytes in this XBE";
                    return r;
                }
                std::copy(e.data.begin(), e.data.end(), it);
                break;
            }
            case Record::Kind::Append:
                out.insert(out.end(), e.data.begin(), e.data.end());
                break;
            }
        }
        ++r.records;
    }
    if (!r.records) { r.message = "no record of it applies to " + xbe_name; return r; }
    xbe.swap(out);
    r.applied = true;
    return r;
}

// ------------------------------- Configuration ------------------------------

// The patch directory: $XERMU_PATCH_DIR, else <user data>/xermu/patches.
inline std::string default_patch_dir() {
    if (const char* e = getenv("XERMU_PATCH_DIR"); e && *e) return e;
#ifdef _WIN32
    if (const char* e = getenv("LOCALAPPDATA"); e && *e) return std::string(e) + "\\xermu\\patches";
#elif defined(__APPLE__)
    if (const char* e = getenv("HOME"); e && *e) return std::string(e) + "/Library/Application Support/xermu/patches";
#else
    if (const char* e = getenv("XDG_DATA_HOME"); e && *e) return std::string(e) + "/xermu/patches";
    if (const char* e = getenv("HOME"); e && *e) return std::string(e) + "/.local/share/xermu/patches";
#endif
    return "xermu_patches";
}

struct Enabled {
    std::string path;    // .JMP file, relative to the patch directory or absolute
    Selection sel;
};

// enabled.txt: one patch per line, a path and then "| +name" / "| -name" to
// turn records on or off ('#' starts a comment line):
//   sources/xbox-magic-patches-by-jay/Esppiral/Turok Evolution {Widescreen} (All Regions) [Esppiral].JMP
//   sources/.../Halo 2 {720p} (GLOBAL) [x].JMP | -Limit RAM
inline std::vector<Enabled> parse_enabled(std::string_view text) {
    std::vector<Enabled> out;
    std::istringstream in{std::string(text)};
    std::string line;
    while (std::getline(in, line)) {
        std::string_view l = trim(line);
        if (l.empty() || l[0] == '#') continue;
        Enabled e;
        size_t bar = l.find('|');
        e.path = std::string(trim(l.substr(0, bar)));
        while (bar != std::string_view::npos) {
            const size_t next = l.find('|', bar + 1);
            std::string_view opt = trim(l.substr(bar + 1, next == std::string_view::npos ? std::string_view::npos : next - bar - 1));
            if (opt.size() > 1 && opt[0] == '+') e.sel.enable.emplace_back(trim(opt.substr(1)));
            else if (opt.size() > 1 && opt[0] == '-') e.sel.disable.emplace_back(trim(opt.substr(1)));
            bar = next;
        }
        if (!e.path.empty()) out.push_back(std::move(e));
    }
    return out;
}

inline bool read_text(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream s;
    s << f.rdbuf();
    out = s.str();
    return true;
}

// Applies the enabled patches (enabled.txt in `dir`, then $XERMU_PATCHES:
// paths separated by ';') that were made for this XBE.  Patches for other
// titles are skipped quietly; `say` gets one line per patch tried.
template <class Say>
inline int apply_enabled(std::vector<uint8_t>& xbe, const std::string& xbe_name, const std::string& dir, Say&& say) {
    std::vector<Enabled> list;
    std::string text;
    if (read_text(dir + "/enabled.txt", text)) list = parse_enabled(text);
    if (const char* e = getenv("XERMU_PATCHES"); e && *e) {
        std::string s(e);
        for (char& c : s) if (c == ';') c = '\n';
        for (Enabled& x : parse_enabled(s)) list.push_back(std::move(x));
    }
    int applied = 0;
    const uint32_t tid = xbe_title_id(xbe);
    std::optional<uint32_t> original_crc;
    for (const Enabled& en : list) {
        const bool absolute = !en.path.empty() && (en.path[0] == '/' || (en.path.size() > 1 && en.path[1] == ':'));
        const std::string path = absolute ? en.path : dir + "/" + en.path;
        JmpFile f;
        std::string err;
        if (!read_text(path, text)) { say(("[patch] cannot read " + path).c_str()); continue; }
        if (!parse_jmp(text, f, err)) { say(("[patch] " + path + ": " + err).c_str()); continue; }
        if (f.title_id && *f.title_id && *f.title_id != tid) continue;   // another title's
        if (f.crc32 && !original_crc) original_crc = crc32(xbe.data(), xbe.size());
        const ApplyResult r = apply(xbe, xbe_name, f, en.sel, original_crc);
        const std::string label = f.game_title + " (" + (f.author.empty() ? "author unknown" : f.author) + ")";
        if (r.applied) {
            ++applied;
            say(("[patch] applied " + label + ": " + std::to_string(r.records) + " record(s) from " + en.path +
                 (r.message.empty() ? "" : " (" + r.message + ")")).c_str());
        } else {
            say(("[patch] not applied " + label + ": " + r.message).c_str());
        }
    }
    return applied;
}

} // namespace xbe::patches
