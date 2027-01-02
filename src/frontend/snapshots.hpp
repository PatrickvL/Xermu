#pragma once
// ---------------------------------------------------------------------------
// snapshots.hpp — rolling save-state snapshots for debugging
// (doc/design/save-states.md, "Rolling snapshots"): a state every T guest
// seconds, the newest N kept, older ones deleted; and the rules for the
// state files a tool names (xermu_capture's GDB monitor commands, the
// frontend's control pipe).  The file itself is the core's
// (systems/microsoft/xbox/save_state.hpp).  Shared by xermu_capture and
// the frontend; SDL-free (test_frontend).
//
//   <folder>/guest_<guest ms, 10 digits>.xsav
//
// The frontend's folder is <user data dir>/states/<title id>/auto
// (state_slots.hpp), xermu_capture's <--out>/snapshots; --snapshot-dir
// names another.  "Newest" is the most recently written: after a load
// into an earlier time the new run's snapshots are kept over the older
// run's later ones.  A snapshot written at a guest time an older file has
// replaces it.
// ---------------------------------------------------------------------------

#include "frontend/paths.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace frontend {

inline constexpr int kSnapshotKeepDefault = 8;
inline constexpr int kSnapshotKeepMax = 64;
// A snapshot is not written when the disk would have less than this free
// after it: the rolling snapshots stop, with a notice, instead.
inline constexpr uint64_t kSnapshotMinFree = 1ull << 30;

inline std::string snapshot_name(uint64_t guest_ms) {
    char n[48];
    std::snprintf(n, sizeof n, "guest_%010llu.xsav", static_cast<unsigned long long>(guest_ms));
    return n;
}

// A snapshot's guest time from its file name; false for any other file.
inline bool snapshot_guest_ms(const std::string& name, uint64_t& ms) {
    if (name.size() != 6 + 10 + 5 || name.compare(0, 6, "guest_") != 0 || name.compare(16, 5, ".xsav") != 0) return false;
    uint64_t v = 0;
    for (size_t i = 6; i < 16; ++i) {
        if (name[i] < '0' || name[i] > '9') return false;
        v = v * 10 + uint64_t(name[i] - '0');
    }
    ms = v;
    return true;
}

// The rolling snapshots' folder for a title's states folder (state_slot_dir).
inline std::string snapshot_auto_dir(const std::string& state_dir) {
    return state_dir.empty() ? std::string() : path_to_utf8(path_from_utf8(state_dir) / "auto");
}

struct SnapshotFile {
    std::string name, path;
    uint64_t guest_ms = 0;
    uint64_t bytes = 0;
    std::time_t written = 0;            // wall time (Unix seconds)
    std::filesystem::file_time_type::rep order = 0;   // the file's time, raw: which was written last
};

// The snapshots in `dir`, by guest time (other files are left out).
inline std::vector<SnapshotFile> list_snapshots(const std::string& dir) {
    namespace fs = std::filesystem;
    std::vector<SnapshotFile> out;
    if (dir.empty()) return out;
    std::error_code ec;
    for (const fs::directory_entry& e : fs::directory_iterator(path_from_utf8(dir), ec)) {
        std::error_code fe;
        if (!e.is_regular_file(fe)) continue;
        SnapshotFile f;
        f.name = path_to_utf8(e.path().filename());
        if (!snapshot_guest_ms(f.name, f.guest_ms)) continue;
        f.path = path_to_utf8(e.path());
        f.bytes = e.file_size(fe);
        const fs::file_time_type ft = e.last_write_time(fe);
        f.order = ft.time_since_epoch().count();
        const auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            ft - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
        f.written = std::chrono::system_clock::to_time_t(sys);
        out.push_back(std::move(f));
    }
    std::sort(out.begin(), out.end(), [](const SnapshotFile& a, const SnapshotFile& b) { return a.guest_ms < b.guest_ms; });
    return out;
}

inline uint64_t snapshots_bytes(const std::vector<SnapshotFile>& v) {
    uint64_t n = 0;
    for (const SnapshotFile& f : v) n += f.bytes;
    return n;
}

// Keeps the `keep` most recently written snapshots in `dir` and deletes
// the others; returns the names deleted.
inline std::vector<std::string> prune_snapshots(const std::string& dir, int keep) {
    std::vector<SnapshotFile> v = list_snapshots(dir);
    std::vector<std::string> gone;
    if (keep < 1 || int(v.size()) <= keep) return gone;
    std::sort(v.begin(), v.end(), [](const SnapshotFile& a, const SnapshotFile& b) {
        return a.order != b.order ? a.order < b.order : a.guest_ms < b.guest_ms;
    });
    for (size_t i = 0; i + size_t(keep) < v.size(); ++i) {
        std::error_code ec;
        if (std::filesystem::remove(path_from_utf8(v[i].path), ec)) gone.push_back(v[i].name);
    }
    return gone;
}

inline std::string snapshot_mb(uint64_t bytes) {
    char b[32];
    std::snprintf(b, sizeof b, "%.1f MB", double(bytes) / double(1 << 20));
    return b;
}

// The menu's line: "12.345 s (2027-01-01 14:05:07)": guest time, then
// when it was written (local time).
inline std::string snapshot_label(const SnapshotFile& f) {
    char when[32] = "";
    if (const std::tm* tm = std::localtime(&f.written)) std::strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", tm);
    char b[96];
    std::snprintf(b, sizeof b, "%llu.%03llu s (%s)", static_cast<unsigned long long>(f.guest_ms / 1000),
                  static_cast<unsigned long long>(f.guest_ms % 1000), when);
    return b;
}

// Their use, for the setting: "3 of 8, 45.0 MB (about 120.0 MB at 8)";
// "none yet (8 kept)" before the first.
inline std::string snapshot_use_text(int keep, const std::vector<SnapshotFile>& v) {
    if (v.empty()) return "none yet (" + std::to_string(keep) + " kept)";
    const uint64_t total = snapshots_bytes(v);
    std::string s = std::to_string(v.size()) + " of " + std::to_string(keep) + ", " + snapshot_mb(total);
    if (int(v.size()) != keep) s += " (about " + snapshot_mb(total / v.size() * uint64_t(keep)) + " at " + std::to_string(keep) + ")";
    return s;
}

// When the next snapshot is due: every `every_ms` of guest time, at the
// multiples of it (from a load's time on, the next multiple).
struct SnapshotClock {
    uint64_t every_ms = 0;   // 0: off
    uint64_t next_ms = 0;
    void start(uint64_t every, uint64_t now_ms) {
        every_ms = every;
        next_ms = every ? (now_ms / every + 1) * every : 0;
    }
    bool due(uint64_t now_ms) const { return every_ms && now_ms >= next_ms; }
    void taken(uint64_t now_ms) { start(every_ms, now_ms); }
};

// `p` is `root` or inside it (the paths canonical).  Windows compares names
// without case.
inline bool path_within(const std::filesystem::path& p, const std::filesystem::path& root) {
    auto same = [](const std::filesystem::path& a, const std::filesystem::path& b) {
#ifdef _WIN32
        const std::wstring x = a.native(), y = b.native();
        return x.size() == y.size() &&
               std::equal(x.begin(), x.end(), y.begin(), [](wchar_t c, wchar_t d) { return std::towlower(c) == std::towlower(d); });
#else
        return a == b;
#endif
    };
    auto pi = p.begin();
    for (auto ri = root.begin(); ri != root.end(); ++ri, ++pi) {
        if (ri->empty()) continue;   // (a trailing separator)
        if (pi == p.end() || !same(*pi, *ri)) return false;
    }
    return true;
}

// `p` as the host resolves it: absolute, every symbolic link and junction
// in it followed; the part not there yet (the file to be written) appended
// as named.  A link that leads nowhere is refused: written through, it
// would make its target.  (state_path.cpp; not weakly_canonical, which
// follows no links in libc++ on Windows.)
bool real_path(const std::filesystem::path& p, std::filesystem::path& out, std::string& err);

// Whether the host shows `p` as a link: a symbolic link, a junction or
// another reparse point, or (Windows) a name its folder lists that cannot
// be opened (a link that leads nowhere).  False when `p` is not there.
// A host may not show every link (Wine keeps them as host links).
bool host_shows_link(const std::filesystem::path& p);

// A state file a tool names (xermu_capture's monitor commands, the
// frontend's control pipe): a path ending in .xsav, relative to roots[0],
// or absolute and inside one of `roots`.  Below the root nothing may be a
// link or a junction, even one that leads back inside (a debug channel:
// the plain rule, which does not depend on how far the host resolves
// links); the roots themselves may be (a redirected profile folder): they
// are resolved first.  ".." anywhere is refused.  The result must still
// resolve inside the root.  `out`: the resolved path.
inline bool resolve_state_path(const std::vector<std::string>& roots, const std::string& name, std::string& out,
                               std::string& err) {
    namespace fs = std::filesystem;
    struct Root { fs::path named, real; };
    std::vector<Root> rs;
    for (const std::string& r : roots) {
        if (r.empty()) continue;
        std::error_code ec;
        Root x;
        x.named = fs::absolute(path_from_utf8(r), ec).lexically_normal();
        std::string why;
        if (!ec && real_path(x.named, x.real, why)) rs.push_back(x);
    }
    if (rs.empty()) { err = "no states folder to resolve it in"; return false; }
    if (name.empty()) { err = "no file named"; return false; }
    const fs::path p = path_from_utf8(name);
    for (const fs::path& part : p)
        if (part == "..") { err = "\"..\" is not allowed in a state's path"; return false; }
    if (p.extension() != ".xsav") { err = "a state file's name ends in .xsav"; return false; }
    if (!p.is_absolute() && (p.has_root_name() || p.has_root_directory())) {
        err = "a path is either relative to the states folder or absolute";
        return false;
    }
    // Which root, and the part below it.
    const Root* root = &rs[0];
    fs::path rel;
    if (!p.is_absolute()) {
        rel = p.lexically_normal();
    } else {
        const fs::path a = p.lexically_normal();
        root = nullptr;
        for (const Root& r : rs)
            for (const fs::path* form : {&r.real, &r.named})
                if (!root && path_within(a, *form)) {
                    root = &r;
                    auto ai = a.begin();
                    for (auto fi = form->begin(); fi != form->end(); ++fi)
                        if (!fi->empty()) ++ai;
                    for (; ai != a.end(); ++ai) rel /= *ai;
                }
    }
    if (root) {
        fs::path below;
        for (const fs::path& part : rel) {
            if (part.empty() || part == ".") continue;
            below /= part;
            if (host_shows_link(root->real / below)) {
                err = name + ": " + path_to_utf8(below) + " is a link or junction (none are followed below the states folder)";
                return false;
            }
        }
        fs::path real;
        std::string why;
        if (below.empty()) { err = "no file named"; return false; }
        if (!real_path(root->real / below, real, why)) { err = "cannot resolve " + name + ": " + why; return false; }
        if (path_within(real, root->real) && real != root->real) {
            out = path_to_utf8(real);
            return true;
        }
    }
    err = name + " is outside the states folder" + std::string(rs.size() > 1 ? "s" : "") + " (" +
          path_to_utf8(rs[0].real) + (rs.size() > 1 ? ", " + path_to_utf8(rs[1].real) : std::string()) + ")";
    return false;
}

// Whether `bytes` more leave at least `min_free` free on the disk that
// holds `dir` (or its nearest existing parent); `why` says how much is free
// when not.  A disk whose space cannot be read passes.
inline bool snapshot_room(const std::string& dir, uint64_t bytes, uint64_t min_free, std::string& why) {
    namespace fs = std::filesystem;
    if (!min_free) return true;
    fs::path p = path_from_utf8(dir);
    std::error_code ec;
    while (!p.empty() && !fs::exists(p, ec) && p.has_parent_path() && p.parent_path() != p) p = p.parent_path();
    const fs::space_info s = fs::space(p, ec);
    if (ec) return true;
    if (s.available >= bytes && s.available - bytes >= min_free) return true;
    why = "the disk has " + snapshot_mb(s.available) + " free; a " + snapshot_mb(bytes) + " snapshot would leave less than " +
          snapshot_mb(min_free);
    return false;
}

// Writes a state file aside, then over its name: a failed write keeps what
// was there.  Creates the folder.
inline bool write_state_file(const std::string& path, const std::vector<uint8_t>& bytes, std::string& err) {
    namespace fs = std::filesystem;
    const fs::path p = path_from_utf8(path), tmp = path_from_utf8(path + ".tmp");
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    bool ok;
    {
        std::ofstream f(tmp, std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        ok = f.good();
    }
    if (ok) fs::rename(tmp, p, ec);
    ok = ok && !ec;
    if (!ok) {
        fs::remove(tmp, ec);
        err = "cannot write " + path;
    }
    return ok;
}

// Writes states on a thread of its own, in order, so that the emulation
// thread only makes them.  A job with `keep` prunes its folder to the
// newest `keep` after the write; with `min_free`, it is not written when
// the disk would have less free (snapshot_room).
class SnapshotWriter {
public:
    enum class Result { Written, Failed, NoRoom };
    struct Job {
        std::string path;
        std::vector<uint8_t> bytes;
        int keep = 0;
        uint64_t min_free = 0;
        // On the writer's thread: the outcome, a line for the log, the
        // snapshots deleted.
        std::function<void(Result, const std::string& note, const std::vector<std::string>& removed)> done;
    };
    SnapshotWriter() = default;
    SnapshotWriter(const SnapshotWriter&) = delete;
    SnapshotWriter& operator=(const SnapshotWriter&) = delete;
    ~SnapshotWriter() {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            quit_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
    void post(Job j) {
        std::lock_guard<std::mutex> lock(mtx_);
        jobs_.push_back(std::move(j));
        if (!thread_.joinable()) thread_ = std::thread([this] { run(); });
        cv_.notify_all();
    }
    // Waits until every job posted is done.
    void flush() {
        std::unique_lock<std::mutex> lock(mtx_);
        idle_cv_.wait(lock, [this] { return jobs_.empty() && !busy_; });
    }

private:
    void run() {
        std::unique_lock<std::mutex> lock(mtx_);
        for (;;) {
            cv_.wait(lock, [this] { return quit_ || !jobs_.empty(); });
            if (jobs_.empty()) return;   // (quit, all written)
            Job j = std::move(jobs_.front());
            jobs_.pop_front();
            busy_ = true;
            lock.unlock();
            do_job(j);
            lock.lock();
            busy_ = false;
            if (jobs_.empty()) idle_cv_.notify_all();
        }
    }
    static void do_job(Job& j) {
        std::string why;
        const std::string dir = path_to_utf8(path_from_utf8(j.path).parent_path());
        Result r = Result::Written;
        std::vector<std::string> removed;
        if (!snapshot_room(dir, j.bytes.size(), j.min_free, why)) {
            r = Result::NoRoom;
        } else if (!write_state_file(j.path, j.bytes, why)) {
            r = Result::Failed;
        } else {
            if (j.keep > 0) removed = prune_snapshots(dir, j.keep);
            why = "wrote " + j.path + " (" + snapshot_mb(j.bytes.size()) + ")";
        }
        if (j.done) j.done(r, why, removed);
    }
    std::mutex mtx_;
    std::condition_variable cv_, idle_cv_;
    std::deque<Job> jobs_;
    bool busy_ = false, quit_ = false;
    std::thread thread_;
};

} // namespace frontend
