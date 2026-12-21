// patch_db.cpp — the user's game patch database (patch_db.hpp).
#include "frontend/patch_db.hpp"
#include "frontend/paths.hpp"
#include "systems/microsoft/xbox/sha1.hpp"
#include "vfs/file.hpp"
#include "vfs/vfs.hpp"
#include "systems/microsoft/xbox/hle/xiso.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace fs = std::filesystem;
using namespace xbe::patches;

namespace frontend::patches {

const std::vector<KnownSource>& known_sources() {
    static const std::vector<KnownSource> list = {
        {"xbox-magic-patches-by-jay", "Xbox Magic Patches (JayXbox Patch Hub)",
         "https://github.com/JayYardley/Xbox-Magic-Patches-by-Jay",
         "https://github.com/JayYardley/Xbox-Magic-Patches-by-Jay.git", "none stated",
         "Patches by many authors, each credited in its file name and author= line; collected and converted to .JMP "
         "by JayYardley. No license: for your own use, do not redistribute.",
         "", ""},
        {"icup321-xbox-graphical-patches", "icup321's Xbox Graphical Patches",
         "https://github.com/icup321/XboxGraphicalPatches", "https://github.com/icup321/XboxGraphicalPatches.git",
         "none stated", "16:9, 480p and 60 FPS patches as IPS / BPS by icup321. No license: for your own use, do not redistribute.",
         "icup321", ""},
        {"etm-trainers", "ETM trainers (Internet Archive)", "https://archive.org/details/ETMTrainers", "", "none stated",
         "About 3,000 .etm trainers (Cheats & trainers) by scene groups (Team Evox-T, Team Xored, and others), each credited in "
         "the trainer.  Trainers are x86 code that runs in the emulated console before the game.  No license: for your own use, "
         "do not redistribute.",
         "", "ETMTrainers"},
    };
    return list;
}

namespace {

bool read_bytes(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream s;
    s << f.rdbuf();
    out = s.str();
    return true;
}

bool write_kv(const fs::path& p, const std::vector<std::pair<std::string, std::string>>& kv) {
    std::ofstream f(p, std::ios::trunc);
    if (!f) return false;
    for (const auto& [k, v] : kv) {
        std::string one = v;
        std::replace(one.begin(), one.end(), '\n', ' ');
        f << k << '=' << one << '\n';
    }
    return bool(f);
}

std::string now_iso() {
    const std::time_t t = std::time(nullptr);
    char b[32];
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return b;
}

// The commit a clone is at, from .git (no git process needed).
std::string git_head(const fs::path& repo) {
    std::string head;
    if (!read_bytes(repo / ".git" / "HEAD", head)) return {};
    while (!head.empty() && std::isspace((unsigned char)head.back())) head.pop_back();
    if (head.rfind("ref: ", 0) != 0) return head;
    const std::string ref = head.substr(5);
    std::string sha;
    if (read_bytes(repo / ".git" / fs::path(ref), sha)) {
        while (!sha.empty() && std::isspace((unsigned char)sha.back())) sha.pop_back();
        return sha;
    }
    std::ifstream packed(repo / ".git" / "packed-refs");
    std::string line;
    while (std::getline(packed, line))
        if (line.size() > 41 && line.compare(41, std::string::npos, ref) == 0) return line.substr(0, 40);
    return {};
}

// Removes a tree, read-only files too (git's pack files on Windows).
void force_remove_all(const fs::path& p) {
    std::error_code ec;
    if (!fs::exists(p, ec)) return;
#ifdef _WIN32
    for (auto it = fs::recursive_directory_iterator(p, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        fs::permissions(it->path(), fs::perms::owner_write, fs::perm_options::add, ec);
#endif
    fs::remove_all(p, ec);
}

std::vector<std::string> words(const std::string& s) {
    static const std::set<std::string> stop = {"the", "a", "an", "of", "and", "s"};
    std::vector<std::string> out;
    std::string w;
    auto flush = [&] {
        if (!w.empty() && !stop.count(w)) out.push_back(w);
        w.clear();
    };
    for (char c : s) {
        if (std::isalnum((unsigned char)c)) w += char(std::tolower((unsigned char)c));
        else if (c != '\'') flush();
    }
    flush();
    return out;
}

bool has_digit(const std::string& w) {
    return std::any_of(w.begin(), w.end(), [](char c) { return std::isdigit((unsigned char)c); });
}

int run_process(const std::vector<std::string>& args, const fs::path& log) {
#ifdef _WIN32
    std::wstring cmd;
    for (const std::string& a : args) {
        std::wstring w = path_from_utf8(a).wstring();
        if (!cmd.empty()) cmd += L' ';
        cmd += L'"';
        for (wchar_t c : w) { if (c == L'"') cmd += L'\\'; cmd += c; }
        cmd += L'"';
    }
    SetEnvironmentVariableW(L"GIT_TERMINAL_PROMPT", L"0");
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out = CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    if (out != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = out;
        si.hStdInput = nullptr;
    }
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    const BOOL ok = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (!ok) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return int(code);
#else
    std::vector<char*> argv;
    for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    std::vector<std::string> env_s;
    for (char** e = environ; e && *e; ++e)
        if (std::strncmp(*e, "GIT_TERMINAL_PROMPT=", 20) != 0) env_s.emplace_back(*e);
    env_s.emplace_back("GIT_TERMINAL_PROMPT=0");
    std::vector<char*> envp;
    for (std::string& e : env_s) envp.push_back(e.data());
    envp.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    pid_t pid = 0;
    const int rc = posix_spawnp(&pid, args[0].c_str(), &fa, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) return -1;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status)) return 1;
    const int code = WEXITSTATUS(status);
    return code == 127 ? -1 : code;   // 127: the shell's "not found" (posix_spawnp reports it so on glibc)
#endif
}

int count_patches(const fs::path& d) {
    int n = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(d, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->path().filename() == ".git") { it.disable_recursion_pending(); continue; }
        if (it->is_regular_file(ec) && format_from_name(it->path().filename().string()) != Format::Unknown) ++n;
    }
    return n;
}

} // namespace

bool names_match(const std::string& a, const std::string& b) {
    std::vector<std::string> wa = words(a), wb = words(b);
    if (wa.empty() || wb.empty()) return false;
    if (wa.size() > wb.size()) std::swap(wa, wb);
    const std::set<std::string> longer(wb.begin(), wb.end()), shorter(wa.begin(), wa.end());
    for (const std::string& w : wa)
        if (!longer.count(w)) return false;
    // "Halo" names neither "Halo 2" nor "Tak" "Tak 2": a number only the
    // longer name has is another game of the series.
    for (const std::string& w : wb)
        if (has_digit(w) && !shorter.count(w)) return false;
    return true;
}

Database scan(const std::string& dir) {
    Database db;
    db.dir = dir;
    const fs::path root = path_from_utf8(dir), src_root = root / "sources";
    std::error_code ec;
    std::map<std::string, size_t> index_of;
    for (auto it = fs::directory_iterator(src_root, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        const fs::path p = it->path();
        std::string id;
        if (it->is_directory(ec)) {
            id = path_to_utf8(p.filename());
            if (id.size() > 9 && id.compare(id.size() - 9, 9, ".fetching") == 0) continue;   // an interrupted fetch
        } else if (p.extension() == ".source") {
            id = path_to_utf8(p.stem());
        } else {
            continue;
        }
        if (index_of.count(id)) continue;
        SourceState s;
        s.id = id;
        auto kv = read_kv(path_to_utf8(src_root / path_from_utf8(id + ".source")));
        s.name = kv.count("name") ? kv["name"] : id;
        s.url = kv["url"];
        s.license = kv.count("license") ? kv["license"] : "unknown";
        s.license_note = kv["license_note"];
        s.commit = kv["commit"];
        s.fetched = kv["fetched"];
        s.origin = kv.count("origin") ? kv["origin"] : "added by hand";
        index_of[id] = db.sources.size();
        db.sources.push_back(std::move(s));
    }
    std::sort(db.sources.begin(), db.sources.end(), [](const SourceState& a, const SourceState& b) { return a.id < b.id; });
    db.patches = scan_patches(dir);
    for (const PatchEntry& e : db.patches)
        for (SourceState& s : db.sources)
            if (s.id == e.source) ++s.patches;
    db.choices = load_choices(dir, db.patches);
    return db;
}

std::vector<Candidate> for_title(const Database& db, uint32_t title_id, const std::string& title,
                                 const std::vector<uint8_t>* xbe) {
    std::vector<Candidate> out;
    std::vector<std::string> names = {title};
    for (const PatchEntry& p : db.patches)
        if (p.fmt == Format::Jmp && p.made_for(title_id) && std::find(names.begin(), names.end(), p.game) == names.end())
            names.push_back(p.game);
    auto named = [&](const std::string& g) {
        return std::any_of(names.begin(), names.end(), [&](const std::string& n) { return names_match(n, g); });
    };
    std::optional<uint32_t> crc;
    if (xbe && !xbe->empty()) crc = crc32(xbe->data(), xbe->size());
    for (size_t i = 0; i < db.patches.size(); ++i) {
        const PatchEntry& p = db.patches[i];
        if (p.fmt == Format::Jmp || p.fmt == Format::Etm) {
            if (p.made_for(title_id)) out.push_back({int(i), Match::TitleId});
        } else if (p.fmt == Format::Bps && crc && p.crc && p.source_size == xbe->size() &&
                   (*crc == *p.crc || original_cert_fields(*xbe, *crc, *p.crc))) {
            out.push_back({int(i), Match::Crc});
        } else if (named(p.game)) {
            out.push_back({int(i), Match::Name});
        }
    }
    return out;
}

ApplyResult try_patch(const Database& db, const PatchEntry& p, const std::vector<uint8_t>& xbe,
                      const std::string& xbe_name, const Enabled& how) {
    ApplyResult r;
    std::string data;
    if (!read_bytes(path_from_utf8(db.dir) / path_from_utf8(p.rel), data)) { r.message = "cannot read the patch file"; return r; }
    if (p.fmt == Format::Etm) {
        Trainer t;
        r.applied = parse_trainer(reinterpret_cast<const uint8_t*>(data.data()), data.size(), t, r.message) &&
                    t.made_for(xbe_title_id(xbe));
        if (r.applied) r.message = "a trainer for this title: it checks the release itself when it runs";
        else if (r.message.empty()) r.message = "a trainer for other titles";
        return r;
    }
    std::vector<uint8_t> copy = xbe;
    if (p.fmt == Format::Jmp) {
        JmpFile f;
        std::string err;
        if (!parse_jmp(data, f, err)) { r.message = err; return r; }
        return apply(copy, xbe_name, f, how.sel);
    }
    const std::vector<uint8_t> bytes(data.begin(), data.end());
    if (p.fmt == Format::Bps) return apply_bps(copy, bytes);
    r = apply_ips(copy, bytes);
    if (r.applied)
        r.message = copy.size() > xbe.size() ? "unverified, and it writes past the end of this XBE: likely made for another release"
                                             : "unverified: an IPS patch carries no check of the release it was made for";
    return r;
}

bool read_title_xbe(const std::string& path, std::vector<uint8_t>& out, std::string& err) {
    out.clear();
    if (vfs::is_archive_path(path) || vfs::is_archive_extension(vfs::extension(path))) {
        err = "a title in an archive is checked when it starts";
        return false;
    }
    const std::string ext = lower(vfs::extension(path));
    if (ext == ".xbe") {
        auto f = vfs::HostFile::open(path);
        if (!f || f->size() > (256u << 20)) { err = "cannot read the XBE"; return false; }
        out.resize(size_t(f->size()));
        if (!f->read_exact(0, out.data(), out.size())) { out.clear(); err = "cannot read the XBE"; return false; }
        return true;
    }
    xbe::XisoImage iso;
    xbe::XisoImage::Entry e;
    if (!iso.open(path, err, vfs::Access::Scan)) return false;
    if (!iso.lookup("default.xbe", e) || e.dir || !e.size) { err = "no default.xbe in the image"; return false; }
    out.resize(e.size);
    if (iso.read(e, 0, out.data(), e.size) != e.size) { out.clear(); err = "cannot read default.xbe from the image"; return false; }
    return true;
}

bool save_choices(const Database& db, std::string& err) { return xbe::patches::save_choices(db.dir, db.choices, err); }

TitlePlan plan_title(const Database& db, const Choices& ch, std::vector<Candidate> cands, uint32_t title_id, bool online,
                     const std::vector<int>& fits) {
    TitlePlan p;
    std::vector<size_t> order(cands.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_partition(order.begin(), order.end(), [&](size_t i) { return cands[i].how != Match::Name; });
    std::vector<int> fit;
    for (size_t i : order) {
        const PatchEntry& e = db.patches[size_t(cands[i].index)];
        p.cands.push_back(cands[i]);
        p.rules.push_back({e.rel, e.cat, cands[i].how != Match::Name});
        fit.push_back(i < fits.size() ? fits[i] : -1);
    }
    p.decisions = resolve(p.rules, ch, title_id, online);
    p.active.assign(p.cands.size(), false);
    std::vector<bool> group_done(kCategoryCount, false);
    for (size_t i = 0; i < p.cands.size(); ++i) {
        const Use u = p.decisions[i].use;
        if (u == Use::Off || fit[i] == 0) continue;
        if (u == Use::FirstFit) {
            if (group_done[size_t(p.rules[i].cat)]) continue;
            group_done[size_t(p.rules[i].cat)] = true;
        }
        p.active[i] = true;
    }
    return p;
}

std::string plan_summary(const Database& db, const TitlePlan& plan) {
    std::vector<SummaryItem> on;
    std::vector<Category> off;
    for (int k = 0; k < kCategoryCount; ++k)   // in category order
        for (size_t i = 0; i < plan.cands.size(); ++i) {
            const Category c = plan.rules[i].cat;
            if (int(c) != k) continue;
            if (plan.decisions[i].why == Why::Online && std::find(off.begin(), off.end(), c) == off.end()) off.push_back(c);
            if (plan.active[i]) on.push_back({short_label(db.patches[size_t(plan.cands[i].index)]), plan.decisions[i].why});
        }
    return summary(on, off);
}

TitlePlan plan_for_id(const Database& db, uint32_t title_id, bool online) {
    std::vector<Candidate> cands;
    if (!title_id) return {};
    const TitleChoices& t = db.choices.title(title_id);
    for (size_t i = 0; i < db.patches.size(); ++i) {
        const PatchEntry& e = db.patches[i];
        if (e.made_for(title_id)) cands.push_back({int(i), Match::TitleId});
        else if (t.names(e.rel)) cands.push_back({int(i), Match::Name});
    }
    return plan_title(db, db.choices, std::move(cands), title_id, online);
}

std::string plan_short(const TitlePlan& plan) {
    std::string out;
    for (int k = 0; k < kCategoryCount; ++k)
        for (size_t i = 0; i < plan.cands.size(); ++i)
            if (plan.active[i] && int(plan.rules[i].cat) == k) {
                out += (out.empty() ? "" : ", ") + std::string(kCategories[k].one);
                break;
            }
    return out;
}

int import_path(const std::string& dir, const std::string& path, std::string& err) {
    auto wanted = [](const std::string& rel) {
        const std::string name = lower(vfs::filename(rel)), ext = lower(vfs::extension(rel));
        return format_from_name(name) != Format::Unknown || ext == ".txt" || ext == ".md" || name == "license" || name == "readme";
    };
    std::string base = vfs::filename(path);
    while (!base.empty() && (base.back() == '/' || base.back() == '!')) base.pop_back();
    if (const size_t dot = base.rfind('.'); dot != std::string::npos && dot > 0 && vfs::is_archive_extension(base.substr(dot)))
        base = base.substr(0, dot);
    std::string id = "import-";
    for (char c : base) id += std::isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' ? c : '-';
    const fs::path src_root = path_from_utf8(dir) / "sources", dest = src_root / path_from_utf8(id);
    const fs::path tmp = src_root / path_from_utf8(id + ".fetching");
    force_remove_all(tmp);
    std::error_code ec;
    fs::create_directories(tmp, ec);
    if (ec) { err = "cannot create " + path_to_utf8(tmp); return -1; }
    int patches = 0, files = 0;
    auto put = [&](const std::string& rel, const std::vector<uint8_t>& bytes) {
        if (rel.find("..") != std::string::npos) return;   // stays inside the source
        const fs::path out = tmp / path_from_utf8(rel);
        fs::create_directories(out.parent_path(), ec);
        std::ofstream f(out, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        if (f) { ++files; if (format_from_name(rel) != Format::Unknown) ++patches; }
    };
    const fs::path host = path_from_utf8(path);
    if (!vfs::is_archive_path(path) && fs::is_directory(host, ec)) {
        for (auto it = fs::recursive_directory_iterator(host, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it->path().filename() == ".git") { it.disable_recursion_pending(); continue; }
            std::string rel = path_to_utf8(fs::relative(it->path(), host, ec));
            std::replace(rel.begin(), rel.end(), '\\', '/');
            if (!it->is_regular_file(ec) || !wanted(rel) || it->file_size(ec) > (16u << 20)) continue;
            std::string data;
            if (read_bytes(it->path(), data)) put(rel, std::vector<uint8_t>(data.begin(), data.end()));
        }
    } else {
        std::vector<vfs::TreeEntry> tree = vfs::archive_tree(path, err, vfs::Access::Scan);
        if (tree.empty() && !err.empty()) { force_remove_all(tmp); return -1; }
        for (const vfs::TreeEntry& t : tree) {
            if (t.dir || !wanted(t.rel) || t.size > (16u << 20)) continue;
            std::string e2;
            vfs::FilePtr f = vfs::open(vfs::join_path(path, t.rel), e2, vfs::Access::Scan);
            if (!f) continue;
            std::vector<uint8_t> bytes(size_t(f->size()));
            if (f->read_exact(0, bytes.data(), bytes.size())) put(t.rel, bytes);
        }
    }
    if (!patches) {
        force_remove_all(tmp);
        err = "no .jmp, .ips, .bps or .etm files in " + path;
        return -1;
    }
    force_remove_all(dest);
    fs::rename(tmp, dest, ec);
    if (ec) { err = "cannot move the import into place: " + ec.message(); return -1; }
    write_kv(src_root / path_from_utf8(id + ".source"),
             {{"name", base + " (imported)"}, {"url", path}, {"license", "unknown"},
              {"license_note", "Imported by you from " + path + ". Check its authors' terms before sharing it."},
              {"commit", ""}, {"fetched", now_iso()}, {"origin", "import"}});
    (void)files;
    return patches;
}

bool remove_source(const std::string& dir, const std::string& id, std::string& err) {
    if (id.empty() || id.find('/') != std::string::npos || id.find('\\') != std::string::npos || id == "." || id == "..") {
        err = "bad source id";
        return false;
    }
    const fs::path src_root = path_from_utf8(dir) / "sources";
    force_remove_all(src_root / path_from_utf8(id));
    std::error_code ec;
    fs::remove(src_root / path_from_utf8(id + ".source"), ec);
    fs::remove(src_root / path_from_utf8(id + ".log"), ec);
    return true;
}

namespace {

// A minimal JSON reader: enough for archive.org's metadata (strings,
// skipped values), bounded in depth.
struct Json {
    std::string_view s;
    size_t i = 0;
    void ws() { while (i < s.size() && std::isspace((unsigned char)s[i])) ++i; }
    bool lit(char c) {
        ws();
        if (i >= s.size() || s[i] != c) return false;
        ++i;
        return true;
    }
    static void utf8(std::string& o, uint32_t cp) {
        if (cp < 0x80) { o += char(cp); return; }
        if (cp < 0x800) { o += char(0xC0 | cp >> 6); }
        else {
            if (cp < 0x10000) { o += char(0xE0 | cp >> 12); }
            else { o += char(0xF0 | cp >> 18); o += char(0x80 | (cp >> 12 & 0x3F)); }
            o += char(0x80 | (cp >> 6 & 0x3F));
        }
        o += char(0x80 | (cp & 0x3F));
    }
    bool hex4(uint32_t& v) {
        if (i + 4 > s.size()) return false;
        v = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = s[i++];
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            v = v << 4 | uint32_t(d);
        }
        return true;
    }
    bool str(std::string& out) {
        out.clear();
        if (!lit('"')) return false;
        while (i < s.size()) {
            const char c = s[i++];
            if (c == '"') return true;
            if (c != '\\') { out += c; continue; }
            if (i >= s.size()) return false;
            const char e = s[i++];
            uint32_t cp = 0, lo = 0;
            switch (e) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'u':
                if (!hex4(cp)) return false;
                if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                    i += 2;
                    if (!hex4(lo) || lo < 0xDC00 || lo >= 0xE000) return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                utf8(out, cp);
                break;
            default: out += e; break;
            }
        }
        return false;
    }
    // Any value; `text` gets a string's contents or a literal's text.
    bool value(std::string* text = nullptr, int depth = 0) {
        ws();
        if (depth > 32 || i >= s.size()) return false;
        std::string t;
        if (s[i] == '"') {
            if (!str(t)) return false;
            if (text) *text = std::move(t);
            return true;
        }
        if (s[i] == '{' || s[i] == '[') {
            const char close = s[i] == '{' ? '}' : ']';
            const bool object = s[i++] == '{';
            if (lit(close)) return true;
            do {
                if (object && (!str(t) || !lit(':'))) return false;
                if (!value(nullptr, depth + 1)) return false;
            } while (lit(','));
            return lit(close);
        }
        const size_t b = i;
        while (i < s.size() && (std::isalnum((unsigned char)s[i]) || s[i] == '-' || s[i] == '+' || s[i] == '.')) ++i;
        if (text) text->assign(s.substr(b, i - b));
        return i > b;
    }
};

std::string percent_encode(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '.' || c == '_' || c == '~') { o += char(c); continue; }
        char b[4];
        snprintf(b, sizeof b, "%%%02X", c);
        o += b;
    }
    return o;
}

// A path in a curl config line: quoted, '\' and '"' escaped.
std::string curl_quoted(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '\\' || c == '"') o += '\\';
        o += c;
    }
    return o + "\"";
}

std::string sha1_hex(const std::string& data) {
    sha1_detail::SHA1_CTX ctx;
    sha1_detail::sha1_init(&ctx);
    sha1_detail::sha1_update(&ctx, reinterpret_cast<const uint8_t*>(data.data()), data.size());
    uint8_t d[20];
    sha1_detail::sha1_final(&ctx, d);
    std::string o;
    char b[3];
    for (uint8_t v : d) { snprintf(b, sizeof b, "%02x", v); o += b; }
    return o;
}

const char* const kCurlHttps[] = {"curl", "-sS", "-f", "-L", "--proto", "=https", "--proto-redir", "=https", "--retry", "2"};

// An archive.org item's patch files into `tmp`, each checked against the
// item's SHA-1.  The number kept; -1 with `msg` when nothing could be.
int fetch_archive_item(const std::string& item, const fs::path& tmp, const fs::path& log, std::string& msg) {
    const fs::path meta = tmp / ".metadata.json", list = tmp / ".files.curl";
    std::vector<std::string> args(std::begin(kCurlHttps), std::end(kCurlHttps));
    args.insert(args.end(), {"--max-time", "120", "-o", path_to_utf8(meta), "https://archive.org/metadata/" + item});
    const int rc = run_process(args, log);
    std::string json;
    if (rc != 0 || !read_bytes(meta, json)) {
        msg = rc < 0 ? "curl is not installed." : "cannot read the item's file list (curl exit " + std::to_string(rc) + "); see " + path_to_utf8(log);
        return -1;
    }
    ArchiveItem ai = archive_item(json);
    // From the server holding the item when the metadata names a plausible
    // one: archive.org/download/ redirects there, and answers far slower.
    auto plain = [](const std::string& s, const char* extra) {
        return !s.empty() && std::all_of(s.begin(), s.end(), [&](char c) { return std::isalnum((unsigned char)c) || std::strchr(extra, c); });
    };
    const std::string base = plain(ai.server, ".-") && ai.server.size() > 12 && ai.server.compare(ai.server.size() - 12, 12, ".archive.org") == 0 && ai.dir[0] == '/' &&
                                     plain(ai.dir, "/._-") && ai.dir.find("..") == std::string::npos
                                 ? "https://" + ai.server + ai.dir + "/"
                                 : "https://archive.org/download/" + item + "/";
    std::vector<std::pair<ArchiveFile, fs::path>> want;
    std::set<std::string> taken;   // case-insensitive file systems
    std::string cfg;
    for (ArchiveFile& f : ai.files) {
        std::string local = safe_file_name(f.name);
        if (local.empty() || f.name.find('/') != std::string::npos || format_from_name(local) == Format::Unknown ||
            f.size > (1u << 20) || f.sha1.size() != 40)
            continue;
        while (!taken.insert(lower(local)).second) local.insert(local.rfind('.'), "~");
        const fs::path out = tmp / path_from_utf8(local);
        cfg += "url = \"" + base + percent_encode(f.name) + "\"\noutput = " +
               curl_quoted(path_to_utf8(out)) + "\n";
        want.push_back({std::move(f), out});
    }
    if (want.empty()) { msg = "the item lists no patch files"; return -1; }
    {
        std::ofstream c(list, std::ios::binary | std::ios::trunc);
        c << cfg;
    }
    args.assign(std::begin(kCurlHttps), std::end(kCurlHttps));
    args.insert(args.end(), {"--no-progress-meter", "--parallel", "--parallel-max", "8", "-K", path_to_utf8(list)});
    run_process(args, log);   // a failed file shows below
    int kept = 0;
    std::error_code ec;
    for (const auto& [f, out] : want) {
        std::string data;
        if (read_bytes(out, data) && data.size() == f.size && sha1_hex(data) == lower(f.sha1)) ++kept;
        else fs::remove(out, ec);
    }
    fs::remove(meta, ec);
    fs::remove(list, ec);
    msg = std::to_string(kept) + " files";
    if (kept < int(want.size())) msg += ", " + std::to_string(int(want.size()) - kept) + " failed (see " + path_to_utf8(log) + ")";
    if (!kept) return -1;
    if (kept == int(want.size())) fs::remove(log, ec);
    return kept;
}

// A repository's shallow clone into `tmp`, at `commit`; false with `msg`.
bool fetch_git(const std::string& git, const std::string& url, const fs::path& tmp, const fs::path& log, std::string& commit,
               std::string& msg) {
    const int rc = run_process({"git", "clone", "--depth", "1", "--quiet", git, path_to_utf8(tmp)}, log);
    if (rc == 0) {
        commit = git_head(tmp);
        msg = std::to_string(count_patches(tmp)) + " patches at " + commit.substr(0, 12);
        return true;
    }
    msg = rc < 0 ? "git is not installed. Download the ZIP from " + url + " and use Import archive."
                 : "git clone failed (exit " + std::to_string(rc) + "); see " + path_to_utf8(log);
    return false;
}

} // namespace

ArchiveItem archive_item(std::string_view metadata_json) {
    Json j{metadata_json};
    ArchiveItem item;
    std::vector<ArchiveFile>& out = item.files;
    if (!j.lit('{') || j.lit('}')) return item;
    std::string key, v;
    do {
        if (!j.str(key) || !j.lit(':')) return {};
        if (key != "files") {
            if (!j.value(&v)) return {};
            if (key == "server") item.server = v;
            else if (key == "dir") item.dir = v;
            continue;
        }
        if (!j.lit('[')) return {};
        if (j.lit(']')) continue;
        do {
            ArchiveFile f;
            if (!j.lit('{')) return {};
            if (!j.lit('}')) {
                do {
                    if (!j.str(key) || !j.lit(':') || !j.value(&v)) return {};
                    if (key == "name") f.name = v;
                    else if (key == "sha1") f.sha1 = v;
                    else if (key == "size") f.size = std::strtoull(v.c_str(), nullptr, 10);
                } while (j.lit(','));
                if (!j.lit('}')) return {};
            }
            out.push_back(std::move(f));
        } while (j.lit(','));
        if (!j.lit(']')) return {};
    } while (j.lit(','));
    return item;
}

std::string safe_file_name(const std::string& name) {
    if (name.find_first_of("/\\") != std::string::npos) return {};
    std::string o;
    for (unsigned char c : name)
        o += std::isalnum(c) || (c && std::strchr(" ._-()[]+,'&!#~", c)) ? char(c) : '_';
    while (!o.empty() && (o.back() == '.' || o.back() == ' ')) o.pop_back();
    while (!o.empty() && (o[0] == '.' || o[0] == ' ')) o.erase(0, 1);
    if (o.size() > 120) o.erase(0, o.size() - 120);   // keeps the extension
    // Windows' device names, with any extension.
    const std::string stem = lower(o.substr(0, o.find('.')));
    static const char* const devices[] = {"con", "prn", "aux", "nul"};
    const bool device = std::any_of(std::begin(devices), std::end(devices), [&](const char* d) { return stem == d; }) ||
                        (stem.size() == 4 && (stem.rfind("com", 0) == 0 || stem.rfind("lpt", 0) == 0) && std::isdigit((unsigned char)stem[3]));
    return device ? "_" + o : o;
}

Fetcher::~Fetcher() {
    if (thread_.joinable()) thread_.detach();   // a clone in progress ends with the process
}

bool Fetcher::start(const std::string& dir, const KnownSource& src) {
    if (running()) return false;
    if (thread_.joinable()) thread_.join();
    auto job = std::make_shared<Job>();
    job->id = src.id;
    job_ = job;
    const std::string id = src.id, name = src.name, url = src.url, git = src.git, license = src.license,
                      note = src.license_note, author = src.author, item = src.archive;
    thread_ = std::thread([job, dir, id, name, url, git, license, note, author, item] {
        const fs::path src_root = path_from_utf8(dir) / "sources", dest = src_root / id, tmp = src_root / (id + ".fetching");
        const fs::path log = src_root / (id + ".log");
        std::error_code ec;
        fs::create_directories(src_root, ec);
        force_remove_all(tmp);
        std::string commit, got;
        bool ok;
        if (!item.empty()) {
            fs::create_directories(tmp, ec);
            ok = fetch_archive_item(item, tmp, log, got) >= 0;
        } else {
            ok = fetch_git(git, url, tmp, log, commit, got);
        }
        if (!ok) {
            force_remove_all(tmp);
            job->message = got;
        } else {
            force_remove_all(dest);
            fs::rename(tmp, dest, ec);
            if (ec) {
                job->message = "cannot move the clone into place: " + ec.message();
            } else {
                write_kv(src_root / (id + ".source"),
                         {{"name", name}, {"url", url}, {"license", license}, {"license_note", note}, {"author", author},
                          {"commit", commit}, {"fetched", now_iso()},
                          {"origin", item.empty() ? "git " + git : "https archive.org/download/" + item}});
                job->ok = true;
                job->message = name + ": " + got;
                if (item.empty()) fs::remove(log, ec);
            }
        }
        job->finished.store(true);
    });
    return true;
}

bool Fetcher::take_result(bool& ok, std::string& message) {
    if (!job_ || !job_->finished.load() || job_->taken) return false;
    job_->taken = true;
    ok = job_->ok;
    message = job_->message;
    if (thread_.joinable()) thread_.join();
    return true;
}

} // namespace frontend::patches
