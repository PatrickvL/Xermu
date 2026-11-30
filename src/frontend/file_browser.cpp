// file_browser.cpp — see file_browser.hpp.
#include "frontend/file_browser.hpp"
#include "frontend/paths.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>

namespace frontend {

namespace {
std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
}  // namespace

std::vector<BrowserEntry> list_dir(const std::string& dir, const std::vector<std::string>& exts,
                                   bool folders_only) {
    namespace fs = std::filesystem;
    std::vector<BrowserEntry> out;
    std::error_code ec;
    fs::directory_iterator it(path_from_utf8(dir), fs::directory_options::skip_permission_denied, ec);
    if (ec) return out;
    for (const fs::directory_entry& e : it) {
        const std::string name = path_to_utf8(e.path().filename());
        if (name.empty() || name[0] == '.') continue;
        std::error_code ec2;
        const bool is_dir = e.is_directory(ec2);   // follows symbolic links
        if (!is_dir) {
            if (folders_only || !e.is_regular_file(ec2)) continue;
            if (!exts.empty()) {
                std::string ext = lower(path_to_utf8(e.path().extension()));
                if (!ext.empty()) ext.erase(0, 1);
                if (std::find(exts.begin(), exts.end(), ext) == exts.end()) continue;
            }
        }
        out.push_back({name, path_to_utf8(e.path()), is_dir});
    }
    std::sort(out.begin(), out.end(), [](const BrowserEntry& a, const BrowserEntry& b) {
        if (a.dir != b.dir) return a.dir;
        const std::string la = lower(a.name), lb = lower(b.name);
        return la != lb ? la < lb : a.name < b.name;
    });
    return out;
}

std::string parent_dir(const std::string& dir) {
    namespace fs = std::filesystem;
    fs::path p = path_from_utf8(dir);
    while (p.has_relative_path() && p.filename().empty()) p = p.parent_path();   // trailing separator
    if (!p.has_relative_path()) return "";
    return path_to_utf8(p.parent_path());
}

std::vector<std::pair<std::string, std::string>> browser_places(const std::string& home) {
    namespace fs = std::filesystem;
    std::vector<std::pair<std::string, std::string>> out;
    std::error_code ec;
    if (!home.empty() && fs::is_directory(path_from_utf8(home), ec)) out.emplace_back("Home", home);
#if defined(__linux__)
    if (fs::is_directory("/run/media", ec)) out.emplace_back("Removable media", "/run/media");
    out.emplace_back("Root", "/");
#endif
    return out;
}

} // namespace frontend
