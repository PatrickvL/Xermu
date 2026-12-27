// title_db.cpp — title names from community metadata (title_db.hpp).
#include "frontend/title_db.hpp"
#include "frontend/paths.hpp"
#include "systems/microsoft/xbox/hle/game_patch_rules.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <set>

namespace fs = std::filesystem;
using namespace frontend::fetch;

namespace frontend::titles {

namespace {

constexpr const char* kXdbRepo = "xemu-project/xdb";
constexpr const char* kGameDbData = "https://github.com/niemasd/GameDB-XBOX/releases/latest/download/XBOX.data.json";

bool hex_id(const std::string& s, uint32_t& id) {
    if (s.size() != 8 || !std::all_of(s.begin(), s.end(), [](char c) { return std::isxdigit((unsigned char)c); })) return false;
    id = uint32_t(std::strtoul(s.c_str(), nullptr, 16));
    return id != 0;
}

bool code_char(char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }

// A publisher code and number ("MS", "004") as a title ID.
bool code_id(std::string_view code, std::string_view number, uint32_t& id) {
    if (code.size() != 2 || !code_char(code[0]) || !code_char(code[1]) || number.empty() || number.size() > 5 ||
        !std::all_of(number.begin(), number.end(), [](char c) { return c >= '0' && c <= '9'; }))
        return false;
    const unsigned long n = std::strtoul(std::string(number).c_str(), nullptr, 10);
    if (n > 0xFFFF) return false;
    id = uint32_t(uint8_t(code[0])) << 24 | uint32_t(uint8_t(code[1])) << 16 | uint32_t(n);
    return true;
}

void fill(Info& to, const Info& from) {
    if (to.name.empty()) to.name = from.name;
    if (to.region.empty()) to.region = from.region;
    if (to.released.empty()) to.released = from.released;
    if (to.editions.empty()) to.editions = from.editions;
}

struct Release { std::string title_id, region, edition; };

// The editions of a title ID's releases by region, in the order listed;
// each edition named once ("Original, Classics" lists two).
std::string editions_of(const std::vector<Release>& rels, uint32_t id) {
    std::vector<std::pair<std::string, std::vector<std::string>>> by_region;
    for (const Release& r : rels) {
        uint32_t rid = 0;
        if (!hex_id(r.title_id, rid) || rid != id || r.region.empty()) continue;
        auto it = std::find_if(by_region.begin(), by_region.end(), [&](const auto& g) { return g.first == r.region; });
        if (it == by_region.end()) it = by_region.insert(by_region.end(), {r.region, {}});
        for (size_t b = 0; b < r.edition.size();) {
            size_t e = r.edition.find(',', b);
            if (e == std::string::npos) e = r.edition.size();
            std::string one = r.edition.substr(b, e - b);
            while (!one.empty() && one.front() == ' ') one.erase(0, 1);
            while (!one.empty() && one.back() == ' ') one.pop_back();
            if (!one.empty() && std::find(it->second.begin(), it->second.end(), one) == it->second.end()) it->second.push_back(one);
            b = e + 1;
        }
    }
    std::string s;
    for (const auto& [region, eds] : by_region) {
        s += (s.empty() ? "" : "; ") + region + (eds.empty() ? "" : ":");
        for (size_t i = 0; i < eds.size(); ++i) s += (i ? ", " : " ") + eds[i];
    }
    return s;
}

std::string one_line(std::string s) {
    for (char& c : s)
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    return s;
}

bool write_file(const fs::path& p, const std::string& data) {
    const fs::path tmp = p.string() + ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f || !(f << data)) return false;
    }
    std::error_code ec;
    fs::rename(tmp, p, ec);
    return !ec;
}

// git's hash of a file's contents (what a tree lists).
std::string blob_sha(const std::string& data) {
    return sha1_hex("blob " + std::to_string(data.size()) + std::string(1, '\0') + data);
}

// One curl download into `out`; false with `msg`.
bool curl_get(const std::string& url, const fs::path& out, const fs::path& log, std::string& msg,
              std::vector<std::string> extra = {}) {
    std::vector<std::string> args = curl_https();
    args.insert(args.end(), {"--compressed", "--max-time", "300", "-o", path_to_utf8(out)});
    args.insert(args.end(), extra.begin(), extra.end());
    args.push_back(url);
    const int rc = run_process(args, log);
    if (rc == 0) return true;
    msg = rc < 0 ? "curl is not installed." : "download failed (curl exit " + std::to_string(rc) + "); see " + path_to_utf8(log);
    return false;
}

struct TreeFile { std::string path, sha, local; };

// xdb's info.json files from a GitHub tree listing; false when it is not
// one or is cut short.
bool xdb_tree(std::string_view json, std::vector<TreeFile>& out) {
    Json j{json};
    std::string v;
    bool truncated = false;
    const bool ok = j.object([&](const std::string& k) {
        if (k != "tree") {
            v.clear();
            if (!j.value(&v)) return false;
            if (k == "truncated") truncated = v == "true";
            return true;
        }
        return j.array([&] {
            TreeFile f;
            if (!j.object([&](const std::string& fk) {
                    v.clear();
                    if (!j.value(&v)) return false;
                    if (fk == "path") f.path = v;
                    else if (fk == "sha") f.sha = v;
                    return true;
                }))
                return false;
            // titles/<code>/<number>/info.json
            const std::string_view p = f.path;
            uint32_t id = 0;
            if (p.size() == 23 && p.substr(0, 7) == "titles/" && p.substr(9, 1) == "/" && p.substr(13) == "/info.json" &&
                code_id(p.substr(7, 2), p.substr(10, 3), id) && f.sha.size() == 40) {
                f.local = f.path.substr(7, 2) + "-" + f.path.substr(10, 3) + ".json";
                out.push_back(std::move(f));
            }
            return true;
        });
    });
    return ok && !truncated && !out.empty();
}

std::string short_commit(const std::string& c) { return c.substr(0, 12); }

// xdb into `dir`: its titles' info.json files not held yet, then xdb.tsv.
bool fetch_xdb(const fs::path& dir, const fs::path& tmp, const fs::path& log, std::string& commit, int& titles,
               std::string& msg) {
    const fs::path head = tmp / "head", tree = tmp / "tree.json", cfg = tmp / "files.curl", raw = dir / "xdb";
    const std::string api = std::string("https://api.github.com/repos/") + kXdbRepo;
    if (!curl_get(api + "/commits/main", head, log, msg, {"-H", "Accept: application/vnd.github.sha"})) return false;
    std::string text;
    read_bytes(head, text);
    commit = text.substr(0, 40);
    if (commit.size() != 40 || !std::all_of(commit.begin(), commit.end(), [](char c) { return std::isxdigit((unsigned char)c); })) {
        msg = "the repository's head is not a commit";
        return false;
    }
    auto kv = xbe::patches::read_kv(path_to_utf8(dir / "xdb.source"));
    std::error_code ec;
    if (kv["commit"] == commit && fs::exists(dir / "xdb.tsv", ec)) {
        titles = std::atoi(kv["titles"].c_str());
        msg = "up to date at " + short_commit(commit);
        return true;
    }
    std::vector<TreeFile> files;
    if (!curl_get(api + "/git/trees/" + commit + "?recursive=1", tree, log, msg)) return false;
    if (!read_bytes(tree, text) || !xdb_tree(text, files)) {
        msg = "cannot read the repository's file list";
        return false;
    }
    // Those not held (or changed) into tmp, all in one curl.
    fs::create_directories(raw, ec);
    std::string list;
    std::vector<const TreeFile*> want;
    for (const TreeFile& f : files) {
        std::string data;
        if (read_bytes(raw / f.local, data) && blob_sha(data) == f.sha) continue;
        list += "url = \"https://raw.githubusercontent.com/" + std::string(kXdbRepo) + "/" + commit + "/" + f.path +
                "\"\noutput = " + curl_quoted(path_to_utf8(tmp / f.local)) + "\n";
        want.push_back(&f);
    }
    int failed = 0;
    if (!want.empty()) {
        std::ofstream(cfg, std::ios::binary | std::ios::trunc) << list;
        std::vector<std::string> args = curl_https();
        args.insert(args.end(), {"--no-progress-meter", "--parallel", "--parallel-max", "8", "-K", path_to_utf8(cfg)});
        run_process(args, log);   // a failed file shows below
        for (const TreeFile* f : want) {
            std::string data;
            if (read_bytes(tmp / f->local, data) && blob_sha(data) == f->sha) fs::rename(tmp / f->local, raw / f->local, ec);
            else ++failed;
        }
    }
    // Files the repository no longer has go; then the table of all held.
    std::set<std::string> listed;
    for (const TreeFile& f : files) listed.insert(f.local);
    for (auto it = fs::directory_iterator(raw, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
        if (!listed.count(path_to_utf8(it->path().filename()))) fs::remove(it->path(), ec);
    Map m;
    for (const TreeFile& f : files)
        if (std::string data; read_bytes(raw / f.local, data)) add_xdb_title(data, m);
    if (m.empty() || !write_file(dir / "xdb.tsv", to_tsv(m))) {
        msg = "no titles read";
        return false;
    }
    titles = int(m.size());
    msg = std::to_string(titles) + " title IDs at " + short_commit(commit);
    if (failed) {
        msg += "; " + std::to_string(failed) + " files failed (Update fetches them again; see " + path_to_utf8(log) + ")";
        commit.clear();   // not complete: the next Update is not "up to date"
    }
    return true;
}

// GameDB's data file into gamedb.tsv.
bool fetch_gamedb(const fs::path& dir, const fs::path& tmp, const fs::path& log, int& titles, std::string& msg) {
    const fs::path data = tmp / "XBOX.data.json";
    if (!curl_get(kGameDbData, data, log, msg)) return false;
    std::string text;
    Map m;
    if (!read_bytes(data, text) || !add_gamedb(text, m) || !write_file(dir / "gamedb.tsv", to_tsv(m))) {
        msg = "cannot read the data file";
        return false;
    }
    titles = int(m.size());
    msg = std::to_string(titles) + " serials";
    return true;
}

} // namespace

const std::vector<KnownSource>& known_sources() {
    static const std::vector<KnownSource> list = {
        {"xdb", "xdb (xemu project)", "https://github.com/xemu-project/xdb", "none stated",
         "Original titles' names, title IDs and their releases' regions and editions, by the xemu project and its "
         "contributors.  No license: for your own use, do not redistribute."},
        {"gamedb", "GameDB-XBOX (Niema Moshiri)", "https://github.com/niemasd/GameDB-XBOX", "GPL-3.0",
         "Serials with each game's title, region, languages and release date."},
    };
    return list;
}

bool add_xdb_title(std::string_view json, Map& out) {
    Json j{json};
    std::string name, tid, v;
    std::vector<Release> rels;
    const bool ok = j.object([&](const std::string& k) {
        if (k == "releases")
            return j.array([&] {
                Release r;
                if (!j.object([&](const std::string& rk) {
                        v.clear();
                        if (!j.value(&v)) return false;
                        if (rk == "title_id") r.title_id = v;
                        else if (rk == "region") r.region = v;
                        else if (rk == "edition") r.edition = v;
                        return true;
                    }))
                    return false;
                rels.push_back(std::move(r));
                return true;
            });
        v.clear();
        if (!j.value(&v)) return false;
        if (k == "name") name = v;
        else if (k == "title_id") tid = v;
        return true;
    });
    uint32_t id = 0;
    if (!ok || name.empty() || !hex_id(tid, id)) return false;
    std::vector<uint32_t> ids = {id};
    for (const Release& r : rels)
        if (uint32_t rid = 0; hex_id(r.title_id, rid) && std::find(ids.begin(), ids.end(), rid) == ids.end()) ids.push_back(rid);
    for (uint32_t i : ids) fill(out[i], {name, "", "", editions_of(rels, i)});
    return true;
}

int add_gamedb(std::string_view json, Map& out) {
    Json j{json};
    Map got;
    std::string v;
    const bool ok = j.object([&](const std::string& serial) {
        Info in;
        if (!j.object([&](const std::string& k) {
                v.clear();
                if (!j.value(&v)) return false;
                if (k == "title") in.name = v;
                else if (k == "region") in.region = v;
                else if (k == "release_date") in.released = v;
                return true;
            }))
            return false;
        const size_t dash = serial.find('-');
        uint32_t id = 0;
        if (dash != std::string::npos && !in.name.empty() && code_id(std::string_view(serial).substr(0, dash), std::string_view(serial).substr(dash + 1), id))
            fill(got[id], in);
        return true;
    });
    if (!ok) return 0;
    for (const auto& [id, in] : got) fill(out[id], in);
    return int(got.size());
}

std::string to_tsv(const Map& m) {
    std::vector<uint32_t> ids;
    for (const auto& kv : m) ids.push_back(kv.first);
    std::sort(ids.begin(), ids.end());
    std::string s;
    for (uint32_t id : ids) {
        const Info& in = m.at(id);
        char hex[12];
        snprintf(hex, sizeof hex, "%08x", unsigned(id));
        s += std::string(hex) + '\t' + one_line(in.name) + '\t' + one_line(in.region) + '\t' + one_line(in.released) + '\t' +
             one_line(in.editions) + '\n';
    }
    return s;
}

void add_tsv(std::string_view tsv, Map& out) {
    while (!tsv.empty()) {
        const size_t nl = tsv.find('\n');
        std::string_view line = tsv.substr(0, nl);
        tsv = nl == std::string_view::npos ? std::string_view() : tsv.substr(nl + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);   // a file with CRLF ends
        std::string f[5];
        for (int i = 0; i < 5 && !line.empty(); ++i) {
            const size_t t = line.find('\t');
            f[i] = std::string(line.substr(0, t));
            line = t == std::string_view::npos ? std::string_view() : line.substr(t + 1);
        }
        uint32_t id = 0;
        if (hex_id(f[0], id) && !f[1].empty()) fill(out[id], {f[1], f[2], f[3], f[4]});
    }
}

std::string default_dir() {
    return path_to_utf8(path_from_utf8(xbe::patches::default_patch_dir()).parent_path() / "titledb");
}

Database load(const std::string& dir) {
    Database db;
    db.dir = dir;
    const fs::path root = path_from_utf8(dir);
    for (const KnownSource& k : known_sources()) {   // xdb's names first
        std::string tsv;
        if (!read_bytes(root / (std::string(k.id) + ".tsv"), tsv)) continue;
        add_tsv(tsv, db.titles);
        auto kv = xbe::patches::read_kv(path_to_utf8(root / (std::string(k.id) + ".source")));
        db.sources.push_back({k.id, kv["commit"], kv["fetched"], std::atoi(kv["titles"].c_str())});
    }
    return db;
}

bool remove_source(const std::string& dir, const std::string& id) {
    const auto& ks = known_sources();
    if (std::none_of(ks.begin(), ks.end(), [&](const KnownSource& k) { return id == k.id; })) return false;
    const fs::path root = path_from_utf8(dir);
    std::error_code ec;
    for (const char* ext : {".tsv", ".source", ".log"}) fs::remove(root / (id + ext), ec);
    force_remove_all(root / id);
    return true;
}

bool name_title(const Database& db, TitleEntry& e) {
    const Info* in = db.find(e.title_id);
    if (!in || e.title == in->name) return false;
    e.title = in->name;
    return true;
}

void name_titles(const Database& db, std::vector<TitleEntry>& entries) {
    bool renamed = false;
    for (TitleEntry& e : entries) renamed |= name_title(db, e);
    if (renamed) std::stable_sort(entries.begin(), entries.end(), title_less);
}

bool Fetcher::start(const std::string& dir, const KnownSource& src) {
    const std::string id = src.id, name = src.name, url = src.url, license = src.license;
    return Task::start(id, [dir, id, name, url, license](std::string& message) {
        const fs::path root = path_from_utf8(dir), tmp = root / (id + ".fetching"), log = root / (id + ".log");
        std::error_code ec;
        force_remove_all(tmp);
        fs::create_directories(tmp, ec);
        std::string commit, got;
        int titles = 0;
        const bool ok = id == "xdb" ? fetch_xdb(root, tmp, log, commit, titles, got) : fetch_gamedb(root, tmp, log, titles, got);
        force_remove_all(tmp);
        message = name + ": " + got;
        if (!ok) return false;
        write_kv(root / (id + ".source"), {{"name", name}, {"url", url}, {"license", license}, {"commit", commit},
                                           {"fetched", now_iso()}, {"titles", std::to_string(titles)}});
        if (got.find("failed") == std::string::npos) fs::remove(log, ec);
        return true;
    });
}

} // namespace frontend::titles
