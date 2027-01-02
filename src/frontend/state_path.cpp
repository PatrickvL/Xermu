// state_path.cpp — a path as the host resolves it (snapshots.hpp,
// real_path): every symbolic link and junction followed, for the rule that
// a state file a tool names stays inside the states folder.
//
// Not std::filesystem::weakly_canonical: libc++ on Windows (the MinGW build)
// implements canonical() with GetFullPathNameW, which follows no links at
// all, so a link in the folder led out unnoticed.  Here the host does it:
// the longest part of the path that exists is opened and its final path
// read (Windows: GetFinalPathNameByHandleW, links and junctions followed
// at every level; elsewhere realpath), and the rest, not there yet, is
// appended.  host_shows_link: what resolve_state_path refuses below the
// states folder.
#include "frontend/snapshots.hpp"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <climits>
#  include <cstdlib>
#endif

namespace frontend {

namespace {

// `p` exists: its final path, every link in it followed.
bool host_final_path(const std::filesystem::path& p, std::filesystem::path& out, std::string& err) {
#ifdef _WIN32
    // (BACKUP_SEMANTICS: a folder opens too; no OPEN_REPARSE_POINT: links
    // and junctions are followed.)
    HANDLE h = CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = "cannot open " + path_to_utf8(p) + " (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    std::wstring buf(MAX_PATH, L'\0');
    DWORD n = GetFinalPathNameByHandleW(h, buf.data(), DWORD(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n >= buf.size()) {
        buf.resize(n + 1);
        n = GetFinalPathNameByHandleW(h, buf.data(), DWORD(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    }
    const DWORD e = GetLastError();
    CloseHandle(h);
    if (n == 0 || n >= buf.size()) {
        err = "cannot resolve " + path_to_utf8(p) + " (error " + std::to_string(e) + ")";
        return false;
    }
    buf.resize(n);
    if (buf.rfind(L"\\\\?\\UNC\\", 0) == 0) buf = L"\\\\" + buf.substr(8);
    else if (buf.rfind(L"\\\\?\\", 0) == 0) buf = buf.substr(4);
    out = std::filesystem::path(buf);
    return true;
#else
    char* r = ::realpath(p.c_str(), nullptr);
    if (!r) { err = "cannot resolve " + path_to_utf8(p); return false; }
    out = std::filesystem::path(r);
    std::free(r);
    return true;
#endif
}

}  // namespace

bool host_shows_link(const std::filesystem::path& p) {
#ifdef _WIN32
    // Two views, as hosts differ in which one shows a link: the entry's
    // attributes, and the folder's listing of it.
    const DWORD a = GetFileAttributesW(p.c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT)) return true;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(p.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;   // not there
    FindClose(h);
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return true;
    // Listed, yet its attributes cannot be read: a link that leads nowhere.
    return a == INVALID_FILE_ATTRIBUTES;
#else
    std::error_code ec;
    return std::filesystem::is_symlink(std::filesystem::symlink_status(p, ec));
#endif
}

bool real_path(const std::filesystem::path& p, std::filesystem::path& out, std::string& err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path abs = fs::absolute(p, ec).lexically_normal();
    if (ec) { err = "cannot resolve " + path_to_utf8(p) + ": " + ec.message(); return false; }
    std::vector<fs::path> parts;
    for (const fs::path& part : abs)
        if (!part.empty() && part != ".") parts.push_back(part);
    if (parts.empty()) { err = "an empty path"; return false; }
    // The longest prefix there is (a link counts, even one that leads
    // nowhere: written through, it would make its target).
    size_t have = parts.size();
    fs::path prefix;
    for (; have > 0; --have) {
        prefix.clear();
        for (size_t i = 0; i < have; ++i) prefix /= parts[i];
        const fs::file_status st = fs::symlink_status(prefix, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            err = "cannot resolve " + path_to_utf8(prefix) + ": " + ec.message();
            return false;
        }
        if (fs::exists(st)) {
            if (fs::is_symlink(st) && !fs::exists(fs::status(prefix, ec))) {
                err = path_to_utf8(prefix) + " is a link that leads nowhere";
                return false;
            }
            break;
        }
    }
    fs::path real;
    if (have == 0) real = parts[0];   // (not even the drive or root: left as named)
    else if (!host_final_path(prefix, real, err)) return false;
    for (size_t i = have ? have : 1; i < parts.size(); ++i) real /= parts[i];
    out = real;
    return true;
}

} // namespace frontend
