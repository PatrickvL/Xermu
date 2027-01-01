// vfs.cpp — path routing and nesting (see vfs.hpp).  The path syntax and
// helpers follow cermu's src/core/vfs/vfs.cpp; archive I/O is archive.cpp.
#include "vfs/vfs.hpp"
#include "vfs/archive.hpp"
#include "vfs/format_registry.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>

namespace fs = std::filesystem;

namespace vfs {

namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return out;
}

bool ends_with_ci(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && detail::iequals(s.substr(s.size() - suffix.size()), suffix);
}

// "a!/b!/c" -> {"a", "b", "c"}
std::vector<std::string> split(std::string_view path) {
    std::vector<std::string> out;
    size_t p = 0;
    for (;;) {
        const size_t d = path.find(ARCHIVE_DELIMITER, p);
        if (d == std::string_view::npos) { out.emplace_back(path.substr(p)); return out; }
        out.emplace_back(path.substr(p, d - p));
        p = d + ARCHIVE_DELIMITER.size();
    }
}

std::mutex g_cfg_m;
std::string g_cache_dir;
uint64_t g_cache_limit = 0;

std::string default_cache_dir() {
    if (const char* e = std::getenv("XERMU_VFS_CACHE"); e && *e) return e;
#if defined(_WIN32)
    if (const char* e = std::getenv("LOCALAPPDATA"); e && *e) return std::string(e) + "\\Xermu\\cache\\vfs";
#elif defined(__APPLE__)
    if (const char* e = std::getenv("HOME"); e && *e) return std::string(e) + "/Library/Caches/Xermu/vfs";
#else
    if (const char* e = std::getenv("XDG_CACHE_HOME"); e && *e) return std::string(e) + "/xermu/vfs";
    if (const char* e = std::getenv("HOME"); e && *e) return std::string(e) + "/.cache/xermu/vfs";
#endif
    std::error_code ec;
    return u8str(fs::temp_directory_path(ec) / "xermu-vfs");
}

// The archive a path's file opens as, and the path inside it: walks the
// "!/" components (each file before a "!/" is an archive).
struct Resolved {
    std::shared_ptr<detail::Archive> archive;   // null: the path is on the host
    std::string inner;                          // path inside `archive`
    std::string host;                           // the host path (archive == null)
};

bool resolve(const std::string& path, Access access, Resolved& out, std::string& err) {
    const std::vector<std::string> segs = split(path);
    out = {};
    if (segs.size() == 1) { out.host = segs[0]; return true; }
    FilePtr f = HostFile::open(segs[0]);
    if (!f) { err = "cannot open " + segs[0]; return false; }
    std::string ident = detail::host_identity(segs[0]);
    std::string name = filename(segs[0]);
    for (size_t i = 1; i < segs.size(); ++i) {
        auto a = detail::Archive::get(f, ident, name, access, err);
        if (!a) { err = name + ": " + err; return false; }
        if (i + 1 == segs.size()) { out.archive = a; out.inner = detail::normalize_member(segs[i]); return true; }
        const detail::Member* m = a->find(segs[i]);
        if (!m) { err = segs[i] + ": not in " + name; return false; }
        f = a->open_member(*m, err);
        if (!f) { err = segs[i] + ": " + err; return false; }
        ident += std::string(ARCHIVE_DELIMITER) + m->name;
        name = filename(m->name);
    }
    return true;
}

} // namespace

// ===========================================================================
// Paths
// ===========================================================================

bool is_archive_path(std::string_view path) { return path.find(ARCHIVE_DELIMITER) != std::string_view::npos; }

PathParts parse_path(std::string_view path) {
    PathParts r;
    const size_t d = path.find(ARCHIVE_DELIMITER);
    if (d == std::string_view::npos) { r.real_path = std::string(path); return r; }
    r.real_path = std::string(path.substr(0, d));
    r.archive_path = std::string(path.substr(d + ARCHIVE_DELIMITER.size()));
    return r;
}

std::string filename(std::string_view path) {
    const size_t d = path.rfind(ARCHIVE_DELIMITER);
    std::string_view leaf = d == std::string_view::npos ? path : path.substr(d + ARCHIVE_DELIMITER.size());
    while (!leaf.empty() && (leaf.back() == '/' || leaf.back() == '\\')) leaf.remove_suffix(1);
    const size_t sep = leaf.find_last_of("/\\");
    return std::string(sep == std::string_view::npos ? leaf : leaf.substr(sep + 1));
}

std::string extension(std::string_view path) {
    const std::string name = filename(path);
    for (const std::string& c : FormatRegistry::instance().compound_extensions())   // ".tar.gz" and the like: one extension
        if (ends_with_ci(name, c) && name.size() > c.size()) return c;
    const size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0) return {};
    return lower(name.substr(dot));
}

const std::vector<std::string>& archive_extensions() {
    static const std::vector<std::string> exts = FormatRegistry::instance().get_all_extensions(FORMAT_CAP_CONTAINER);
    return exts;
}

bool is_archive_extension(std::string_view ext) { return extension_has(ext, FORMAT_CAP_CONTAINER); }
bool is_image_extension(std::string_view ext) { return extension_has(ext, FORMAT_CAP_VOLUME); }

bool is_disc_path(std::string_view path) {
    if (is_archive_path(path)) return true;
    const std::string e = extension(path);
    return is_image_extension(e) || is_archive_extension(e);
}

bool is_slow_to_read(std::string_view path) {
    return is_archive_path(path) || extension_has(extension(path), FORMAT_CAP_SLOW_READ);
}

std::vector<std::string> dialog_extensions(std::initializer_list<uint32_t> caps) {
    std::vector<std::string> out;
    for (uint32_t c : caps)
        for (const std::string& e : FormatRegistry::instance().get_all_extensions(c))
            if (e.find('.', 1) == std::string::npos) out.push_back(e.substr(1));
    return out;
}

std::string dialog_pattern(const std::vector<std::string>& exts) {
    std::string out;
    for (const std::string& e : exts) out += (out.empty() ? "" : ";") + e;
    return out;
}

std::string join_path(const std::string& base, const std::string& entry) {
    if (base.empty()) return entry;
    if (entry.empty()) return base;
    if (is_archive_path(base)) {
        if (base.size() >= ARCHIVE_DELIMITER.size() &&
            base.compare(base.size() - ARCHIVE_DELIMITER.size(), ARCHIVE_DELIMITER.size(), ARCHIVE_DELIMITER) == 0)
            return base + entry;
        return base + '/' + entry;
    }
    if (is_archive_extension(extension(base))) {
        std::error_code ec;
        if (!fs::is_directory(u8path(base), ec)) return base + std::string(ARCHIVE_DELIMITER) + entry;
    }
    std::string r = base;
    if (r.back() != '/' && r.back() != '\\') r += '/';
    return r + entry;
}

std::string parent_path(std::string_view path_in) {
    std::string p(path_in);
    const size_t d = p.rfind(ARCHIVE_DELIMITER);
    if (d != std::string::npos) {
        std::string inside = p.substr(d + ARCHIVE_DELIMITER.size());
        while (!inside.empty() && inside.back() == '/') inside.pop_back();
        const size_t sep = inside.find_last_of('/');
        if (sep != std::string::npos) return p.substr(0, d + ARCHIVE_DELIMITER.size()) + inside.substr(0, sep);
        return p.substr(0, d);
    }
    while (p.size() > 1 && (p.back() == '/' || p.back() == '\\')) p.pop_back();
    const size_t sep = p.find_last_of("/\\");
    if (sep == std::string::npos) return {};
    if (sep == 0) return "/";
    return p.substr(0, sep);
}

std::string host_directory(std::string_view path) {
    const std::string real = parse_path(path).real_path;
    const std::string dir = parent_path(real);
    return dir.empty() ? std::string(".") : dir;
}

// ===========================================================================
// Files and listings
// ===========================================================================

FilePtr open(const std::string& path, std::string& err, Access access) {
    Resolved r;
    if (!resolve(path, access, r, err)) return nullptr;
    if (!r.archive) {
        std::error_code ec;
        if (fs::is_directory(u8path(r.host), ec)) { err = r.host + " is a folder"; return nullptr; }
        auto f = HostFile::open(r.host);
        if (!f) err = "cannot open " + r.host;
        return f;
    }
    if (r.inner.empty()) { err = "no member named"; return nullptr; }
    const detail::Member* m = r.archive->find(r.inner);
    if (!m) { err = r.inner + ": not in " + r.archive->name_; return nullptr; }
    FilePtr f = r.archive->open_member(*m, err);
    if (!f) err = r.inner + ": " + err;
    return f;
}

std::vector<Entry> list(const std::string& path_in) {
    std::vector<Entry> out;
    std::string path = path_in;
    // An archive named without "!/" lists its root.
    if (!is_archive_path(path) && is_archive_extension(extension(path))) {
        std::error_code ec;
        if (fs::is_regular_file(u8path(path), ec)) path += std::string(ARCHIVE_DELIMITER);
    }
    Resolved r;
    std::string err;
    if (!resolve(path, Access::Random, r, err)) return out;
    auto type_of = [](const std::string& name, bool dir) {
        return dir ? EntryType::Directory : is_archive_extension(extension(name)) ? EntryType::Archive : EntryType::File;
    };
    if (!r.archive) {
        std::error_code ec;
        for (fs::directory_iterator it(u8path(r.host), fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            Entry e;
            e.name = u8str(it->path().filename());
            const bool dir = it->is_directory(e2);
            e.full_path = u8str(it->path());
            e.type = type_of(e.name, dir);
            e.size = dir ? 0 : (uint64_t)it->file_size(e2);
            out.push_back(std::move(e));
        }
    } else {
        // A member that is itself an archive lists that archive's root.
        const detail::Member* m = r.inner.empty() ? nullptr : r.archive->find(r.inner);
        if (m && !m->dir) return list(path + std::string(ARCHIVE_DELIMITER));
        if (!r.inner.empty() && !m) return out;
        std::string base = path;
        if (base.back() != '/') base += '/';
        const size_t strip = m ? m->name.size() + 1 : 0;
        for (const detail::Member* c : r.archive->children(r.inner)) {
            Entry e;
            e.name = c->name.substr(strip);
            e.full_path = base + e.name;
            e.type = type_of(e.name, c->dir);
            e.size = c->dir || c->size == detail::UNKNOWN_SIZE ? 0 : c->size;
            out.push_back(std::move(e));
        }
    }
    std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.name < b.name; });
    return out;
}

bool is_directory(const std::string& path, Access access) {
    if (!is_archive_path(path)) {
        std::error_code ec;
        return fs::is_directory(u8path(path), ec);
    }
    Resolved r;
    std::string err;
    if (!resolve(path, access, r, err) || !r.archive) return false;
    if (r.inner.empty()) return true;
    const detail::Member* m = r.archive->find(r.inner);
    return m && m->dir;
}

std::shared_ptr<const void> hold_archive(const std::string& path_in, Access access) {
    const std::string path = is_archive_path(path_in) ? path_in : path_in + std::string(ARCHIVE_DELIMITER);
    Resolved r;
    std::string err;
    if (!resolve(path, access, r, err)) return nullptr;
    return r.archive;
}

bool exists(const std::string& path) {
    if (!is_archive_path(path)) {
        std::error_code ec;
        return fs::exists(u8path(path), ec);
    }
    Resolved r;
    std::string err;
    if (!resolve(path, Access::Random, r, err) || !r.archive) return false;
    return r.inner.empty() || r.archive->find(r.inner);
}

std::vector<TreeEntry> archive_tree(const std::string& dir_in, std::string& err, Access access) {
    std::vector<TreeEntry> out;
    std::string dir = dir_in;
    if (!is_archive_path(dir)) dir += std::string(ARCHIVE_DELIMITER);
    Resolved r;
    if (!resolve(dir, access, r, err)) return out;
    if (!r.archive) { err = "not inside an archive"; return out; }
    std::string prefix;
    if (!r.inner.empty()) {
        const detail::Member* m = r.archive->find(r.inner);
        if (!m || !m->dir) { err = r.inner + ": not a folder"; return out; }
        prefix = m->name + '/';
    }
    for (const detail::Member& m : r.archive->members()) {
        if (m.name.size() <= prefix.size() || m.name.compare(0, prefix.size(), prefix) != 0) continue;
        TreeEntry t;
        t.rel = m.name.substr(prefix.size());
        t.dir = m.dir;
        t.size = m.dir ? 0 : m.size;
        out.push_back(std::move(t));
    }
    return out;
}

bool stream_tree(const std::string& dir_in, const std::function<bool(size_t entry, const void* p, size_t n)>& sink,
                 std::string& err) {
    std::string dir = dir_in;
    if (!is_archive_path(dir)) dir += std::string(ARCHIVE_DELIMITER);
    Resolved r;
    if (!resolve(dir, Access::Scan, r, err)) return false;
    if (!r.archive) { err = "not inside an archive"; return false; }
    std::string prefix;
    if (!r.inner.empty()) {
        const detail::Member* m = r.archive->find(r.inner);
        if (!m || !m->dir) { err = r.inner + ": not a folder"; return false; }
        prefix = m->name + '/';
    }
    // archive_tree's index of each member below the folder.
    std::map<int, size_t> entry_of;
    size_t i = 0;
    for (const detail::Member& m : r.archive->members()) {
        if (m.name.size() <= prefix.size() || m.name.compare(0, prefix.size(), prefix) != 0) continue;
        if (!m.dir && m.index >= 0) entry_of[m.index] = i;
        ++i;
    }
    return r.archive->stream([&](const detail::Member& m) { return entry_of.count(m.index) != 0; },
                             [&](const detail::Member& m, const void* p, size_t n) { return sink(entry_of[m.index], p, n); },
                             err);
}

bool is_decoded(const std::string& path) {
    Resolved r;
    std::string err;
    if (!is_archive_path(path) || !resolve(path, Access::Scan, r, err) || !r.archive || r.inner.empty()) return false;
    const detail::Member* m = r.archive->find(r.inner);
    return m && !m->dir && m->index >= 0 && !r.archive->cached(*m).empty();
}

uint64_t decode_distance(const std::string& path) {
    if (!is_archive_path(path)) return 0;
    Resolved r;
    std::string err;
    if (!resolve(path, Access::Scan, r, err) || !r.archive || r.inner.empty()) return 0;
    const detail::Member* m = r.archive->find(r.inner);
    if (!m || m->dir || m->index < 0 || extension_has(extension(r.archive->name_), FORMAT_CAP_INDEPENDENT_MEMBERS) ||
        !r.archive->cached(*m).empty())
        return 0;
    uint64_t before = 0;
    for (const detail::Member& o : r.archive->members())
        if (!o.dir && o.index >= 0 && o.index < m->index && o.size != detail::UNKNOWN_SIZE) before += o.size;
    return before;
}

// An archive file stands for its first title (find_launch_files); any
// other path for itself.
static std::string title_in(const std::string& path) {
    if (!is_archive_extension(extension(path))) return path;
    const std::vector<std::string> m = find_launch_files(path, 4, Access::Scan);
    return m.empty() ? path : m[0];
}

bool unpack(const std::string& title, UnpackStatus& status, std::string& err) {
    ReadCancel read_cancel(&status.cancel);   // (the listing and the check too)
    const std::string path = title_in(title);
    if (read_cancelled()) { err = "cancelled"; return false; }   // (title_in's listing: no title found)
    if (!is_archive_path(path)) return true;
    Resolved r;
    if (!resolve(path, Access::Random, r, err)) {
        if (read_cancelled()) err = "cancelled";
        return false;
    }
    if (!r.archive) return true;
    {
        std::lock_guard<std::mutex> lock(status.m);
        status.ident = r.archive->ident();
    }
    // The members: every file below a folder (or the root), else the one.
    std::vector<const detail::Member*> members;
    const detail::Member* self = r.inner.empty() ? nullptr : r.archive->find(r.inner);
    if (self && !self->dir) {
        members.push_back(self);
    } else {
        if (status.check && !status.check(path, err)) return false;   // (the listing held: r)
        const std::string prefix = self ? self->name + '/' : std::string();
        for (const detail::Member& m : r.archive->members())   // (a path listed twice: its first copy, find's)
            if (!m.dir && m.index >= 0 && !m.repeat && m.name.compare(0, prefix.size(), prefix) == 0) members.push_back(&m);
    }
    if (members.empty()) { err = "nothing to unpack in " + path; return false; }
    // All of them stay in the cache while the title runs: they must fit.
    uint64_t need = 0;
    for (const detail::Member* m : members)
        if (m->size != detail::UNKNOWN_SIZE) need += m->size;
    if (const uint64_t room = detail::cache_capacity(); need > room) {
        err = "the disc cache has room for " + std::to_string(room >> 20) + " MiB, the title needs " +
              std::to_string(need >> 20) + " MiB (free disk space; XERMU_VFS_CACHE_LIMIT_GB)";
        return false;
    }
    // Open them all (the decoder then serves them in one pass, in archive
    // order), then wait for those up to the boot file, one by one, so that
    // a cancel is seen between them.
    std::sort(members.begin(), members.end(), [](auto* a, auto* b) { return a->index < b->index; });
    const std::string boot = self && !self->dir ? self->name : (self ? self->name + '/' : std::string()) + filename(launch_file(path));
    size_t last = members.size() - 1;   // no launch file: all of them
    for (size_t i = 0; i < members.size(); ++i)
        if (detail::iequals(members[i]->name, boot)) { last = i; break; }
    std::vector<FilePtr> open;
    for (const detail::Member* m : members) {
        FilePtr f = r.archive->open_member(*m, err);
        if (!f) return false;
        open.push_back(std::move(f));
    }
    const size_t budget = detail::unpack_open_budget();
    size_t opened = 0;
    for (size_t i = 0; i <= last; ++i) {
        if (status.cancel.load()) { err = "cancelled"; return false; }
        std::string e;
        if (!r.archive->wait_decoded(*members[i], e)) {
            err = read_cancelled() ? std::string("cancelled") : "cannot unpack " + path + ": " + e;
            return false;
        }
        // Its read handle opened now, and kept while held: an open file
        // cannot be removed (on Windows) by another Xermu on the same cache
        // folder, and an open that fails fails the unpack, not the game.
        // Within the open file limit (less a margin): past it a member
        // stays held and opens on its first read.  (An empty one has none.)
        uint8_t b;
        if (opened >= budget || open[i]->size() == 0) continue;
        ++opened;
        if (!open[i]->read_exact(0, &b, 1)) {
            err = read_cancelled() ? std::string("cancelled") : "cannot unpack " + path + ": cannot read " + members[i]->name;
            return false;
        }
    }
    std::lock_guard<std::mutex> lock(status.m);
    status.keep = std::move(open);
    return true;
}

bool needs_unpack(const std::string& title) {
    const std::string path = title_in(title);
    if (!is_archive_path(path)) return false;
    if (is_image_extension(extension(path))) return true;   // a disc image: read anywhere
    return decode_distance(launch_file(path)) > (32ull << 20);
}

bool decode_progress(const std::string& ident, uint64_t& done, uint64_t& total) {
    return detail::decode_progress_of(ident, done, total);
}

// ===========================================================================
// Cache settings, identity
// ===========================================================================

void set_cache_dir(const std::string& dir) {
    std::lock_guard<std::mutex> lock(g_cfg_m);
    g_cache_dir = dir;
}

std::string cache_dir() {
    std::lock_guard<std::mutex> lock(g_cfg_m);
    if (g_cache_dir.empty()) g_cache_dir = default_cache_dir();
    return g_cache_dir;
}

void set_cache_limit(uint64_t bytes) {
    std::lock_guard<std::mutex> lock(g_cfg_m);
    g_cache_limit = bytes;
}

uint64_t cache_limit() {
    std::lock_guard<std::mutex> lock(g_cfg_m);
    if (!g_cache_limit) {
        g_cache_limit = 64ull << 30;
        if (const char* e = std::getenv("XERMU_VFS_CACHE_LIMIT_GB"); e && *e) {
            const unsigned long long gb = std::strtoull(e, nullptr, 10);
            if (gb) g_cache_limit = gb << 30;
        }
    }
    return g_cache_limit;
}

std::string identity(const std::string& path) {
    const std::vector<std::string> segs = split(path);
    std::string id = detail::host_identity(segs[0]);
    for (size_t i = 1; i < segs.size(); ++i) id += std::string(ARCHIVE_DELIMITER) + detail::normalize_member(segs[i]);
    return id;
}

} // namespace vfs
