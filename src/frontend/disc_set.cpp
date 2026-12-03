// disc_set.cpp — see disc_set.hpp.  The naming rules follow cermu's disc-set
// detection (drive_1541.cpp).
#include "frontend/disc_set.hpp"
#include "frontend/paths.hpp"
#include "vfs/vfs.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <regex>
#include <system_error>

namespace frontend {

namespace {

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

int index_of(const std::string& s) {
    if (std::isdigit(static_cast<unsigned char>(s[0]))) {
        int v = 0;
        for (char c : s) {
            if (!std::isdigit(static_cast<unsigned char>(c)) || v > 9999) return 0;
            v = v * 10 + (c - '0');
        }
        return v;
    }
    return std::tolower(static_cast<unsigned char>(s[0])) - 'a' + 1;
}

}  // namespace

namespace {
bool set_name(const std::string& stem, std::string& base, int& index);
}

bool disc_set_name(const std::string& filename, std::string& base, int& index) {
    const size_t dot = filename.find_last_of('.');
    return set_name(dot == std::string::npos || dot == 0 ? filename : filename.substr(0, dot), base, index);
}

namespace {
bool set_name(const std::string& stem, std::string& base, int& index) {
    // "(Disc 1 of 3)", "[Disk 2]", "(Side A)", "(Part 1)", with text after it
    // ("Game (Disc 1) (USA)").
    static const std::regex marked(R"(^(.+?)\s*[\(\[]\s*(disk|disc|side|part)\s+(\d+|[a-d])(?:\s+of\s+\d+)?\s*[\)\]](.*)$)",
                                   std::regex::icase | std::regex::optimize);
    // "Game_1", "Game-2", "Game 3", "Game_a".
    static const std::regex suffixed(R"(^(.+?)[_\- ](\d+|[a-dA-D])$)", std::regex::optimize);
    std::smatch m;
    if (std::regex_match(stem, m, marked)) {
        base = lower(m[1].str() + " " + m[2].str() + m[4].str());
        // "disc" and "disk" name the same set.
        const size_t k = base.rfind(" disk");
        if (k != std::string::npos && k + 5 <= base.size()) base[k + 4] = 'c';
        index = index_of(m[3].str());
        return index > 0;
    }
    if (std::regex_match(stem, m, suffixed)) {
        base = lower(m[1].str());
        index = index_of(m[2].str());
        return index > 0;
    }
    return false;
}

// In an archive: the siblings listed there (vfs::list).
std::vector<std::string> detect_in_archive(const std::string& path_in) {
    std::string path = path_in;
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    const bool folder = vfs::is_directory(path);
    std::string base;
    int index = 0;
    const std::string name = vfs::filename(path);
    if (folder ? !set_name(name, base, index) : !disc_set_name(name, base, index)) return {};
    const std::string ext = vfs::extension(path);
    struct Member { int index; std::string path; };
    std::vector<Member> found;
    for (const vfs::Entry& e : vfs::list(vfs::parent_path(path))) {
        if (e.name.empty() || e.name[0] == '.') continue;
        std::string b;
        int i = 0;
        if (folder) {
            if (e.type != vfs::EntryType::Directory || !vfs::exists(e.full_path + "/default.xbe")) continue;
            if (!set_name(e.name, b, i) || b != base) continue;
        } else {
            if (e.type == vfs::EntryType::Directory || vfs::extension(e.name) != ext) continue;
            if (!disc_set_name(e.name, b, i) || b != base) continue;
        }
        found.push_back({i, e.name == name ? path_in : e.full_path});
    }
    if (found.size() < 2) return {};
    std::stable_sort(found.begin(), found.end(), [](const Member& a, const Member& b) {
        return a.index != b.index ? a.index < b.index : a.path < b.path;
    });
    std::vector<std::string> out;
    for (Member& m : found) out.push_back(std::move(m.path));
    return out;
}
}  // namespace

std::vector<std::string> detect_disc_set(const std::string& path) {
    namespace fs = std::filesystem;
    if (vfs::is_archive_path(path)) return detect_in_archive(path);
    fs::path p = path_from_utf8(path);
    std::error_code ec;
    // An extracted disc: a folder with a default.xbe; its siblings likewise.
    const bool folder = fs::is_directory(p, ec);
    if (folder && !p.has_filename()) p = p.parent_path();   // "Game (Disc 1)/"
    std::string base;
    int index = 0;
    if (folder ? !set_name(path_to_utf8(p.filename()), base, index)
               : !disc_set_name(path_to_utf8(p.filename()), base, index)) return {};
    const std::string ext = lower(path_to_utf8(p.extension()));
    struct Member { int index; std::string path; };
    std::vector<Member> found;
    const fs::path dir = p.has_parent_path() ? p.parent_path() : fs::path(".");
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code fec;
        const std::string name = path_to_utf8(it->path().filename());
        if (name.empty() || name[0] == '.') continue;
        std::string b;
        int i = 0;
        if (folder) {
            if (!it->is_directory(fec) || !fs::is_regular_file(it->path() / "default.xbe", fec)) continue;
            if (!set_name(name, b, i) || b != base) continue;
        } else {
            if (!it->is_regular_file(fec) || lower(path_to_utf8(it->path().extension())) != ext) continue;
            if (!disc_set_name(name, b, i) || b != base) continue;
        }
        // The launched path keeps its own spelling (it names the disc in the drive).
        found.push_back({i, it->path().filename() == p.filename() ? path : path_to_utf8(it->path())});
    }
    if (found.size() < 2) return {};
    std::stable_sort(found.begin(), found.end(), [](const Member& a, const Member& b) {
        return a.index != b.index ? a.index < b.index : a.path < b.path;
    });
    std::vector<std::string> out;
    for (Member& m : found) out.push_back(std::move(m.path));
    if (std::find(out.begin(), out.end(), path) == out.end()) return {};
    return out;
}

void DiscSet::reset(const std::string& path) {
    discs = detect_disc_set(path);
    current = -1;
    for (size_t i = 0; i < discs.size(); ++i)
        if (discs[i] == path) current = int(i);
}

void DiscSet::inserted(const std::string& path) {
    auto it = std::find(discs.begin(), discs.end(), path);
    if (it != discs.end()) { current = int(it - discs.begin()); return; }
    reset(path);
}

std::string DiscSet::next() const {
    if (empty()) return "";
    return discs[size_t((current + 1) % int(discs.size()))];
}

std::string DiscSet::label() const {
    if (empty() || current < 0) return "";
    return "Disc " + std::to_string(current + 1) + " of " + std::to_string(discs.size());
}

} // namespace frontend
