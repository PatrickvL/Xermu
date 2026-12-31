// vfs/cci_cache.cpp — the CCI cache (cci_cache.hpp).
#include "vfs/cci_cache.hpp"
#include "vfs/archive.hpp"
#include "vfs/file.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <vector>

namespace fs = std::filesystem;

namespace vfs {

namespace {

// Left free on the cache's disk whatever its limit (as the disc cache leaves).
constexpr uint64_t KEEP_FREE = 2ull << 30;
constexpr size_t TITLE_MAX = 80;   // bytes of the title in a name

std::mutex g_m;
std::string g_dir;
uint64_t g_limit = 0;
std::string g_kept;   // cci_cache_keep's

std::string default_dir() {
    if (const char* e = std::getenv("XERMU_CCI_CACHE"); e && *e) return e;
#if defined(_WIN32)
    if (const char* e = std::getenv("LOCALAPPDATA"); e && *e) return std::string(e) + "\\xermu\\cci";
#elif defined(__APPLE__)
    if (const char* e = std::getenv("HOME"); e && *e) return std::string(e) + "/Library/Application Support/xermu/cci";
#else
    if (const char* e = std::getenv("XDG_DATA_HOME"); e && *e) return std::string(e) + "/xermu/cci";
    if (const char* e = std::getenv("HOME"); e && *e) return std::string(e) + "/.local/share/xermu/cci";
#endif
    return "xermu_cci";
}

bool ends_with(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// "<title> [<16 hex>].cci" (.cso, .iso)
bool is_cache_file(const std::string& s) {
    constexpr size_t tail = 1 + 16 + 1 + 4;   // "[" hex "]" ".cci"
    if (s.size() < tail + 2 || !(ends_with(s, "].cci") || ends_with(s, "].cso") || ends_with(s, "].iso"))) return false;
    const size_t open = s.size() - tail;
    if (s[open] != '[' || s[open - 1] != ' ') return false;
    for (size_t i = open + 1; i < open + 17; ++i)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
    return true;
}

// Guarded by g_m.
const std::string& dir_locked() {
    if (g_dir.empty()) g_dir = default_dir();
    return g_dir;
}
uint64_t limit_locked() {
    if (!g_limit) {
        g_limit = 64ull << 30;
        if (const char* e = std::getenv("XERMU_CCI_CACHE_LIMIT_GB"); e && *e) {
            const unsigned long long gb = std::strtoull(e, nullptr, 10);
            if (gb) g_limit = gb << 30;
        }
    }
    return g_limit;
}

// Whether `p` is `keep` or the image cci_cache_keep names.  Guarded by g_m.
bool kept_locked(const fs::path& p, const std::string& keep) {
    std::error_code ec;
    for (const std::string* k : {&keep, static_cast<const std::string*>(&g_kept)})
        if (!k->empty() && fs::equivalent(p, u8path(*k), ec)) return true;
    return false;
}

// A temporary file of a crashed run (a running one writes on: its time moves).
bool stale_temporary(const fs::path& p) {
    std::error_code ec;
    const fs::file_time_type t = fs::last_write_time(p, ec);
    return !ec && fs::file_time_type::clock::now() - t > std::chrono::hours(24);
}

uint64_t disk_room(const fs::path& dir) {
    std::error_code ec;
    const fs::space_info s = fs::space(dir, ec);
    return ec || s.available < KEEP_FREE ? 0 : s.available - KEEP_FREE;
}

} // namespace

void set_cci_cache_dir(const std::string& dir) {
    std::lock_guard<std::mutex> lock(g_m);
    g_dir = dir;
}

std::string cci_cache_dir() {
    std::lock_guard<std::mutex> lock(g_m);
    return dir_locked();
}

void set_cci_cache_limit(uint64_t bytes) {
    std::lock_guard<std::mutex> lock(g_m);
    g_limit = bytes;
}

uint64_t cci_cache_limit() {
    std::lock_guard<std::mutex> lock(g_m);
    return limit_locked();
}

const char* cache_format_name(CacheFormat f) {
    switch (f) {
    case CacheFormat::Off: return "off";
    case CacheFormat::Cci: return "cci";
    case CacheFormat::Cso: return "cso";
    case CacheFormat::Xiso: return "xiso";
    }
    return "cci";
}

bool cache_format_from_name(const std::string& s, CacheFormat& out) {
    for (CacheFormat f : {CacheFormat::Off, CacheFormat::Cci, CacheFormat::Cso, CacheFormat::Xiso})
        if (detail::iequals(s, cache_format_name(f))) { out = f; return true; }
    return false;
}

const char* cache_format_extension(CacheFormat f) {
    return f == CacheFormat::Cso ? ".cso" : f == CacheFormat::Xiso ? ".iso" : ".cci";
}

std::string cci_cache_path(const std::string& ident, const std::string& title_in, CacheFormat format) {
    std::string title;
    for (unsigned char c : title_in) {
        const bool bad = c < 0x20 || c == 0x7F || std::strchr("<>:\"/\\|?*", c) != nullptr;
        title += bad ? '_' : char(c);
    }
    if (title.size() > TITLE_MAX) {   // cut at a character's start (UTF-8)
        size_t n = TITLE_MAX;
        while (n > 0 && (static_cast<unsigned char>(title[n]) & 0xC0) == 0x80) --n;
        title.resize(n);
    }
    while (!title.empty() && (title.back() == ' ' || title.back() == '.')) title.pop_back();
    while (!title.empty() && title.front() == ' ') title.erase(0, 1);
    if (title.empty()) title = "disc";
    char hash[17];
    // The format is part of the key (and of the name).
    std::snprintf(hash, sizeof hash, "%016llx",
                  (unsigned long long)detail::fnv1a64(ident + '#' + cache_format_name(format)));
    return u8str(u8path(cci_cache_dir()) / u8path(title + " [" + hash + "]" + cache_format_extension(format)));
}

bool is_cci_cache_name(const std::string& name, bool* temporary) {
    if (temporary) *temporary = false;
    if (is_cache_file(name)) return true;
    // "<cache file>.<pid>.tmp"
    if (!ends_with(name, ".tmp")) return false;
    const std::string stem = name.substr(0, name.size() - 4);
    const size_t dot = stem.rfind('.');
    if (dot == std::string::npos || dot + 1 == stem.size()) return false;
    for (size_t i = dot + 1; i < stem.size(); ++i)
        if (stem[i] < '0' || stem[i] > '9') return false;
    if (!is_cache_file(stem.substr(0, dot))) return false;
    if (temporary) *temporary = true;
    return true;
}

bool cci_cache_use(const std::string& path) {
    std::FILE* f = detail::fopen_utf8(path, "rb");
    if (!f) return false;
    // (A cache file is renamed to its name only when complete; its header
    // says it is the format its name says.)
    uint8_t h[4] = {};
    const bool got = std::fread(h, 1, 4, f) == 4;
    std::fclose(f);
    const bool ok = got && (ends_with(path, ".cci") ? std::memcmp(h, "CCIM", 4) == 0
                            : ends_with(path, ".cso") ? std::memcmp(h, "CISO", 4) == 0
                                                      : ends_with(path, ".iso"));
    if (!ok) return false;
    std::error_code ec;
    fs::last_write_time(u8path(path), fs::file_time_type::clock::now(), ec);
    return true;
}

bool cci_cache_make_room(uint64_t need, std::string& err, const std::string& keep) {
    std::lock_guard<std::mutex> lock(g_m);
    const fs::path dir = u8path(dir_locked());
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (!fs::is_directory(dir, ec)) { err = "no CCI cache folder (" + u8str(dir) + ")"; return false; }
    struct Item { fs::file_time_type t; uint64_t size; fs::path p; };
    std::vector<Item> files;
    uint64_t total = 0;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (!it->is_regular_file(e2)) continue;
        bool temporary = false;
        if (!is_cci_cache_name(u8str(it->path().filename()), &temporary)) continue;
        const uint64_t n = it->file_size(e2);
        if (e2) continue;
        const fs::file_time_type t = fs::last_write_time(it->path(), e2);
        if (temporary) {
            if (stale_temporary(it->path()) && fs::remove(it->path(), e2)) continue;
            total += n;
            continue;
        }
        total += n;
        if (kept_locked(it->path(), keep)) continue;
        files.push_back({t, n, it->path()});
    }
    std::sort(files.begin(), files.end(), [](const Item& a, const Item& b) { return a.t < b.t; });
    // Removing a file gives its bytes back to the disk as well.
    const uint64_t limit = std::min(limit_locked(), total + disk_room(dir));
    uint64_t removable = 0;
    for (const Item& i : files) removable += i.size;
    auto no_room = [&](uint64_t held) {
        err = "the CCI cache has room for " + std::to_string((limit > held ? limit - held : 0) >> 20) +
              " MiB, the image needs up to " + std::to_string(need >> 20) + " MiB (free disk space; XERMU_CCI_CACHE_LIMIT_GB)";
        return false;
    };
    const uint64_t fixed = total - std::min(total, removable);   // what stays whatever goes
    if (fixed + need > limit) return no_room(fixed);             // nothing is removed in vain
    for (const Item& i : files) {
        if (total + need <= limit) break;
        std::error_code e2;
        if (fs::remove(i.p, e2)) total -= std::min(total, i.size);   // (in use: it stays)
    }
    return total + need <= limit || no_room(total);
}

uint64_t cci_cache_usage() {
    const fs::path dir = u8path(cci_cache_dir());
    uint64_t total = 0;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (it->is_regular_file(e2) && is_cci_cache_name(u8str(it->path().filename()))) total += it->file_size(e2);
    }
    return total;
}

void cci_cache_keep(const std::string& path) {
    std::lock_guard<std::mutex> lock(g_m);
    g_kept = path;
}

uint64_t cci_cache_clear(uint64_t* kept) {
    if (kept) *kept = 0;
    std::lock_guard<std::mutex> lock(g_m);
    const fs::path dir = u8path(dir_locked());
    std::vector<fs::path> files;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        bool temporary = false;
        if (!it->is_regular_file(e2) || !is_cci_cache_name(u8str(it->path().filename()), &temporary)) continue;
        if (temporary) {
            if (!stale_temporary(it->path())) continue;
        } else if (kept_locked(it->path(), std::string())) {
            if (kept) *kept += it->file_size(e2);
            continue;
        }
        files.push_back(it->path());
    }
    uint64_t freed = 0;
    for (const fs::path& p : files) {
        std::error_code e2;
        const uint64_t n = fs::file_size(p, e2);
        if (fs::remove(p, e2)) freed += n;   // (one in use stays)
    }
    return freed;
}

} // namespace vfs
