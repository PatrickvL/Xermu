#pragma once
// UTF-8 strings <-> std::filesystem::path (paths are kept as UTF-8 text in
// the settings; on Windows path::string() would use the ANSI code page).
#include <filesystem>
#include <string>

namespace frontend {

inline std::filesystem::path path_from_utf8(const std::string& s) {
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}

inline std::string path_to_utf8(const std::filesystem::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

} // namespace frontend
