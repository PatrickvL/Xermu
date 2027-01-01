// archive.cpp — archive members through libarchive (see archive.hpp,
// vfs.hpp).  The reader setup, entry-name cleanup and case-insensitive
// lookup follow cermu's src/core/os/os_archive.cpp.  Members here are
// streamed instead of read whole into memory, and archives are read
// through vfs::File, so an archive inside another one is read where it is.
#include "vfs/archive.hpp"
#include "vfs/format_registry.hpp"

#include <archive.h>
#include <archive_entry.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#include <process.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>   // SetThreadPriority
#define xermu_getpid _getpid
#else
#include <climits>
#include <sys/resource.h>
#include <unistd.h>
#define xermu_getpid getpid
#endif

namespace fs = std::filesystem;

namespace vfs::detail {

// ===========================================================================
// Helpers
// ===========================================================================

uint64_t fnv1a64(std::string_view s, uint64_t h) {
    for (unsigned char c : s) { h ^= c; h *= 0x100000001b3ull; }
    return h;
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char x = (unsigned char)a[i], y = (unsigned char)b[i];
        if (x >= 'A' && x <= 'Z') x = (unsigned char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (unsigned char)(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

std::string normalize_member(std::string_view name) {
    std::string out(name);
    for (char& c : out) if (c == '\\') c = '/';
    for (;;) {
        if (out.compare(0, 2, "./") == 0) out.erase(0, 2);
        else if (!out.empty() && out[0] == '/') out.erase(0, 1);
        else break;
    }
    while (!out.empty() && out.back() == '/') out.pop_back();
    if (out == ".") out.clear();
    return out;
}

std::string host_identity(const std::string& host_path) {
    std::error_code ec;
    const fs::path p = vfs::u8path(host_path);
    fs::path abs = fs::absolute(p, ec);
    if (ec) abs = p;
    const uint64_t size = fs::file_size(p, ec);
    const auto mtime = fs::last_write_time(p, ec);
    return u8str(abs) + '|' + std::to_string(ec ? 0 : size) + '|' +
           std::to_string(ec ? 0 : (long long)mtime.time_since_epoch().count());
}

namespace {

// ---- libarchive over a vfs::File ----
struct Client {
    FilePtr file;
    const std::atomic<bool>* abort = nullptr;   // the reader's owner stops it (Extractor)
    uint64_t pos = 0;
    std::vector<uint8_t> buf = std::vector<uint8_t>(1u << 16);
};

la_ssize_t cb_read(struct archive* a, void* data, const void** out) {
    if (vfs::read_cancelled() || (static_cast<Client*>(data)->abort && static_cast<Client*>(data)->abort->load())) {
        archive_set_error(a, ECANCELED, "cancelled");
        return -1;
    }
    Client& c = *static_cast<Client*>(data);
    const size_t n = c.file->read(c.pos, c.buf.data(), c.buf.size());
    c.pos += n;
    *out = c.buf.data();
    return (la_ssize_t)n;
}
la_int64_t cb_skip(struct archive*, void* data, la_int64_t request) {
    Client& c = *static_cast<Client*>(data);
    const uint64_t size = c.file->size();
    const uint64_t n = c.pos >= size ? 0 : std::min<uint64_t>((uint64_t)request, size - c.pos);
    c.pos += n;
    return (la_int64_t)n;
}
la_int64_t cb_seek(struct archive*, void* data, la_int64_t offset, int whence) {
    Client& c = *static_cast<Client*>(data);
    const int64_t size = (int64_t)c.file->size();
    int64_t to = whence == SEEK_SET ? offset : whence == SEEK_CUR ? (int64_t)c.pos + offset : size + offset;
    if (to < 0) return ARCHIVE_FATAL;
    c.pos = (uint64_t)to;
    return to;
}
int cb_close(struct archive*, void*) { return ARCHIVE_OK; }

// Lone compressed streams (FORMAT_CAP_RAW_STREAM: gzip, xz, lzma, by
// the name's last extension, so "a.tar.gz" too): libarchive's raw format,
// member named after the file without the compression extension.
bool raw_stream_name(const std::string& name, std::string& member) {
    const size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0) return false;
    if (!extension_has(std::string_view(name).substr(dot), FORMAT_CAP_RAW_STREAM)) return false;
    member = name.substr(0, dot);
    return true;
}

// How a reader takes a file: its formats, or a lone stream too (the raw
// format, which bids last), or a lone stream only.
enum class RawMode { None, Also, Only };

// RAII reader (cermu's ArchiveReader), opened on a vfs::File.
struct Reader {
    struct archive* a = nullptr;
    std::unique_ptr<Client> client;

    Reader() = default;
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;
    ~Reader() { close(); }
    void close() {
        if (a) archive_read_free(a);
        a = nullptr;
        client.reset();
    }
    // `abort`: once set, reads of the archive fail (its owner stops it).
    bool open(const FilePtr& file, RawMode raw, std::string& err, const std::atomic<bool>* abort = nullptr) {
        close();
        a = archive_read_new();
        if (!a) { err = "out of memory"; return false; }
        archive_read_support_filter_all(a);
        if (raw != RawMode::Only) archive_read_support_format_all(a);
        if (raw != RawMode::None) archive_read_support_format_raw(a);
        client = std::make_unique<Client>();
        client->file = file;
        client->abort = abort;
        archive_read_set_read_callback(a, cb_read);
        archive_read_set_skip_callback(a, cb_skip);
        archive_read_set_seek_callback(a, cb_seek);
        archive_read_set_close_callback(a, cb_close);
        archive_read_set_callback_data(a, client.get());
        if (archive_read_open1(a) != ARCHIVE_OK) {
            const char* e = archive_error_string(a);
            err = e ? e : "not an archive";
            close();
            return false;
        }
        return true;
    }
    std::string error() const {
        const char* e = a ? archive_error_string(a) : nullptr;
        return e ? e : "archive read error";
    }
    // Advance to entry `index` (0-based); false at the end or on an error.
    bool seek_entry(int index, std::string& err) {
        struct archive_entry* e = nullptr;
        for (int i = 0; i <= index; ++i) {
            const int r = archive_read_next_header(a, &e);
            if (r == ARCHIVE_EOF) { err = "member not found"; return false; }
            if (r < ARCHIVE_WARN) { err = error(); return false; }
        }
        return true;
    }
};

RawMode raw_mode(const Archive& a) { return a.raw_only_ ? RawMode::Only : a.raw_ ? RawMode::Also : RawMode::None; }

// A disc image's leading zero sectors (an XISO's 32, an ISO 9660 or UDF
// image's 16) read as a tar's end: libarchive takes a lone compressed
// stream that starts so for an empty tar.  Its decoded start
// tells them apart: a volume the format registry identifies from its
// header, one a launch rule's probe takes (the Xbox XDVDFS volume at sector
// 32), or an ISO 9660 / UDF volume descriptor at sector 16.
constexpr size_t VOLUME_HEAD = 33 * 2048;

bool holds_volume(const FilePtr& file) {
    Reader r;
    std::string err;
    struct archive_entry* e = nullptr;
    if (!r.open(file, RawMode::Only, err) || archive_read_next_header(r.a, &e) != ARCHIVE_OK) return false;
    std::vector<uint8_t> head(VOLUME_HEAD);
    size_t got = 0;
    while (got < head.size()) {
        const la_ssize_t n = archive_read_data(r.a, head.data() + got, head.size() - got);
        if (n <= 0) break;
        got += size_t(n);
    }
    head.resize(got);
    const FormatRegistry& reg = FormatRegistry::instance();
    const format_descriptor_t* f =
        reg.identify(head.data(), (std::min)(got, FormatRegistry::HEAD_BYTES), got, nullptr);
    if (f && (f->capabilities & FORMAT_CAP_VOLUME)) return true;
    const MemFile mf(head.data(), got);
    for (const launch_rule_t& rule : reg.launch_rules())
        if (rule.probe && (rule.capabilities & FORMAT_CAP_VOLUME) && rule.probe(mf)) return true;
    constexpr size_t VD = 16 * 2048 + 1;   // after the descriptor's type byte
    return got >= VD + 5 && (std::memcmp(&head[VD], "CD001", 5) == 0 || std::memcmp(&head[VD], "BEA01", 5) == 0);
}

// ===========================================================================
// The decoded-member cache (Access::Random)
// ===========================================================================

std::mutex g_cache_m;
std::set<std::string> g_in_use;        // keys of members this process holds

// How far each archive's decoder (Extractor) is: bytes of the archive file
// read, of its size, by archive identity (vfs::decode_progress).
std::mutex g_progress_m;
std::map<std::string, std::pair<uint64_t, uint64_t>> g_progress;
void note_progress(const std::string& ident, uint64_t done, uint64_t total) {
    std::lock_guard<std::mutex> lock(g_progress_m);
    g_progress[ident] = {done, total};
}

// vfs::set_log's sink.
std::mutex g_log_m;
std::function<void(const std::string&)> g_log;
void warn(const std::string& line) {
    std::function<void(const std::string&)> f;
    {
        std::lock_guard<std::mutex> lock(g_log_m);
        f = g_log;
    }
    if (f) f(line);
}

// A decoded member keeps its read handle for as long as it is held, and an
// unpack holds every file of a game (thousands): the process's limit on
// open files is raised once to what it may be (the C runtime's 512
// streams on Windows, a soft RLIMIT_NOFILE of 1024 or 256 elsewhere).
void raise_open_file_limit() {
    static std::once_flag once;
    std::call_once(once, [] {
#ifdef _WIN32
        // Only up, never lower.  (An msvcrt-based C runtime, MinGW's or
        // zig's, takes at most 2048.)
        const int had = _getmaxstdio();
        int got = had;
        for (const int n : {8192, 4096, 2048})
            if (n > had && _setmaxstdio(n) != -1) { got = n; break; }
        if (got < 8192) warn("[vfs] the open file limit is " + std::to_string(got) + " (8192 refused)");
#else
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) != 0 || rl.rlim_cur >= rl.rlim_max) return;
        // At most 8192, not the hard limit (often unlimited): descriptors of
        // 1024 and above break select() / FD_SET, which libraries still use,
        // so the limit is raised only as far as an unpack needs.
        rlim_t want = rl.rlim_max == RLIM_INFINITY || rl.rlim_max > rlim_t(8192) ? rlim_t(8192) : rl.rlim_max;
#ifdef __APPLE__
        if (want > rlim_t(OPEN_MAX)) want = rlim_t(OPEN_MAX);   // (setrlimit refuses more)
#endif
        if (want <= rl.rlim_cur) return;
        rl.rlim_cur = want;
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
            warn(std::string("[vfs] cannot raise the open file limit: ") + std::strerror(errno));
#endif
    });
}

// Read handles opened for decoded members (tests).
std::atomic<uint64_t> g_read_opens{0};

// unpack_open_budget's test override (0: none).
std::atomic<size_t> g_budget_override{0};

// vfs::set_wait_abort's test.
std::mutex g_abort_m;
std::function<bool()> g_wait_abort;
bool wait_aborted() {
    if (vfs::read_cancelled()) return true;
    std::function<bool()> f;
    {
        std::lock_guard<std::mutex> lock(g_abort_m);
        f = g_wait_abort;
    }
    return f && f();
}

void touch(const fs::path& p) {
    std::error_code ec;
    fs::last_write_time(p, fs::file_time_type::clock::now(), ec);
}

// The cache folder's bytes as of its last scan, plus the members started
// since (guarded by g_cache_m).
std::string g_used_dir;
uint64_t g_used = 0;

// The cache leaves this much of its disk free whatever its limit: a full
// disk breaks the decode and everything else on that disk.
constexpr uint64_t KEEP_FREE = 2ull << 30;

// Bytes the cache may still add on its disk (statfs: cheap).
uint64_t disk_room(const fs::path& dir) {
    std::error_code ec;
    const fs::space_info s = fs::space(dir, ec);
    return ec || s.available < KEEP_FREE ? 0 : s.available - KEEP_FREE;
}

// Make room for `need` more bytes: while the running total fits under the
// limit and the disk has room, just count them; else scan the folder and
// remove least recently used members (not in use) until they fit, old
// partial files of crashed runs too.  "In use" is this process's
// (g_in_use): another Xermu on the same cache folder may remove a member
// held here whose read handle is not open yet (it opens on the first read),
// which then reads short: an unpack opens its members at once only within
// its open file budget (unpack_open_budget), the rest on their first
// read.  (Not solved: one cache folder per instance.)  (A scan per member made a solid
// archive of thousands of small files decode ~10x slower.)
void evict(const fs::path& dir, uint64_t need) {
    std::lock_guard<std::mutex> lock(g_cache_m);
    const uint64_t room = disk_room(dir);
    const std::string dir_s = u8str(dir);
    if (dir_s == g_used_dir && g_used + need <= vfs::cache_limit() && need <= room) { g_used += need; return; }
    std::error_code ec;
    struct Item { fs::file_time_type t; uint64_t size; fs::path bin, ok; };
    std::vector<Item> done;
    uint64_t total = 0;
    const auto now = fs::file_time_type::clock::now();
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path p = it->path();
        const std::string fn = u8str(p.filename());
        const std::string key = fn.substr(0, fn.find('.'));
        const std::string ext = u8str(p.extension());
        std::error_code e2;
        if (ext == ".part") {
            const uint64_t n = fs::file_size(p, e2);
            if (!g_in_use.count(key) && now - fs::last_write_time(p, e2) > std::chrono::hours(24)) fs::remove(p, e2);
            else total += n;
        } else if (ext == ".ok") {
            const fs::path bin = dir / (key + ".bin");
            const uint64_t n = fs::file_size(bin, e2);
            if (e2) { fs::remove(p, e2); continue; }
            total += n;
            if (!g_in_use.count(key)) done.push_back({fs::last_write_time(p, e2), n, bin, p});
        }
    }
    std::sort(done.begin(), done.end(), [](const Item& a, const Item& b) { return a.t < b.t; });
    // Removing a member gives its bytes back to the disk as well.
    const uint64_t limit = (std::min)(vfs::cache_limit(), total + room);
    for (const Item& i : done) {
        if (total + need <= limit) break;
        fs::remove(i.ok, ec);
        fs::remove(i.bin, ec);
        total -= (std::min)(total, i.size);
    }
    g_used_dir = dir_s;
    g_used = total + need;
}

// A member's file names in the cache: <key>.bin, <key>.ok.
std::string member_key(const std::string& ident, const Member& m) {
    char key[17];
    snprintf(key, sizeof key, "%016llx", (unsigned long long)fnv1a64(ident + "!/" + m.name + '#' + std::to_string(m.size)));
    return key;
}

// The size of a member decoded in the cache before (its .ok file holds it,
// its .bin has it); UNKNOWN_SIZE when it is not there whole.
uint64_t decoded_size(const fs::path& dir, const std::string& key, const Member& m) {
    std::FILE* f = detail::fopen_utf8(u8str(dir / (key + ".ok")), "rb");
    if (!f) return UNKNOWN_SIZE;
    unsigned long long n = 0;
    const bool got = std::fscanf(f, "%llu", &n) == 1;
    std::fclose(f);
    std::error_code ec;
    if (!got || (m.size != UNKNOWN_SIZE && n != m.size) || fs::file_size(dir / (key + ".bin"), ec) != n || ec) return UNKNOWN_SIZE;
    return n;
}

// A member decoded in passing, not asked for, fits in the cache: under its
// limit, and leaving twice the free-disk floor (the rest is for members asked for).
bool prefetch_fits(uint64_t size) {
    const uint64_t room = disk_room(vfs::u8path(vfs::cache_dir()));
    std::lock_guard<std::mutex> lock(g_cache_m);
    return g_used + size <= vfs::cache_limit() && size <= room && room - size >= KEEP_FREE;
}

} // namespace

uint64_t cache_capacity() {
    const fs::path dir = vfs::u8path(vfs::cache_dir());
    std::error_code ec;
    fs::create_directories(dir, ec);
    uint64_t held = 0;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        const uint64_t n = it->is_regular_file(e2) ? uint64_t(it->file_size(e2)) : 0;
        if (!e2) held += n;
    }
    return (std::min)(vfs::cache_limit(), held + disk_room(dir));
}

bool decode_progress_of(const std::string& ident, uint64_t& done, uint64_t& total) {
    std::lock_guard<std::mutex> lock(g_progress_m);
    auto it = g_progress.find(ident);
    if (it == g_progress.end()) return false;
    done = it->second.first;
    total = it->second.second;
    return true;
}

// One member's decoded bytes in the cache.
struct Slot {
    std::string key;
    fs::path bin, ok, part;
    uint64_t size = 0;                 // UNKNOWN_SIZE until decoded, for lone streams
    // Guarded by the extractor's mutex:
    uint64_t done = 0;                 // bytes decoded and flushed
    bool complete = false, failed = false;
    // Only the first HEAD_BYTES are kept (decoded in passing, the whole
    // does not fit the cache); a read past them clears it, which asks for
    // the whole member.
    bool head = false;
    bool pending() const { return !complete && !failed && !head; }
    std::string err;
    // The read handle.
    std::mutex io;
    std::FILE* rd = nullptr;
    fs::path rd_path;
    bool rd_failed = false;            // (its open failed: said once)

    ~Slot() {
        if (rd) std::fclose(rd);
        std::error_code ec;
        if (!complete) fs::remove(part, ec);   // a kept head
        std::lock_guard<std::mutex> lock(g_cache_m);
        g_in_use.erase(key);
    }
};

// One background thread per archive decodes the members asked for into the
// cache, in archive order (one pass serves them all, as solid archives
// need).  Members in the folders of the members asked for are decoded too
// when passed, those of 64 MiB or less always, larger ones when they fit in
// the cache (prefetch_fits), else their first MiB, so a game folder's files
// come from a single pass (a larger one read out of order, or the header of
// one that does not fit, no longer starts the pass over), and the rest of a
// large archive is left alone.
class Extractor {
public:
    explicit Extractor(Archive& a) : a_(a) {}
    ~Extractor() {
        {
            std::lock_guard<std::mutex> lock(m_);
            stop_ = true;
        }
        // Its reads fail too: a skip over solid members (libarchive's own
        // loop) ends at its next read, not at the next member.
        abort_ = true;
        cv_.notify_all();
        if (th_.joinable()) th_.join();
    }

    std::shared_ptr<Slot> slot(const Member& m, std::string& err) {
        std::unique_lock<std::mutex> lock(m_);
        auto it = slots_.find(m.index);
        if (it != slots_.end()) {
            if (it->second->failed) { err = it->second->err; return nullptr; }
            return it->second;
        }
        auto s = make_slot(m, err);
        if (!s) return nullptr;
        slots_[m.index] = s;
        const size_t slash = m.name.rfind('/');
        folders_.insert(slash == std::string::npos ? std::string() : m.name.substr(0, slash + 1));
        if (!s->complete) {
            if (!th_.joinable()) th_ = std::thread([this] { run(); });
            cv_.notify_all();
        }
        return s;
    }

    // Wait until `end` bytes of `s` are decoded (or it ends); the bytes
    // available from 0.
    // (Or until vfs::set_wait_abort's test gives up.)
    uint64_t wait(Slot& s, uint64_t end) {
        std::unique_lock<std::mutex> lock(m_);
        while (!(stop_ || s.complete || s.failed || s.done >= end) && !wait_aborted()) {
            if (s.head) {   // past the kept head: the whole member is wanted
                s.head = false;
                evict(vfs::u8path(vfs::cache_dir()), s.size - s.done);
                cv_.notify_all();
            }
            cv_.wait_for(lock, std::chrono::milliseconds(50));
        }
        return s.complete ? s.size : s.done;
    }
    uint64_t wait_size(Slot& s) { return wait(s, ~0ull); }
    // Wait until `s` is decoded whole: false with `err` when it failed or
    // the wait gave up (a cancel).
    bool wait_whole(Slot& s, std::string& err) {
        wait(s, ~0ull);
        std::lock_guard<std::mutex> lock(m_);
        if (s.complete) return true;
        err = s.failed ? s.err : vfs::read_cancelled() ? std::string("cancelled") : std::string("stopped");
        return false;
    }

private:
    static constexpr uint64_t PREFETCH_MAX = 64ull << 20;
    // Of a larger member that does not fit, its head is kept (always, as
    // the small ones): a title often reads a file's header long before its
    // body, or never the body.
    static constexpr uint64_t HEAD_BYTES = 1ull << 20;

    // Guarded by m_.
    std::shared_ptr<Slot> make_slot(const Member& m, std::string& err, bool head = false) {
        const fs::path dir = vfs::u8path(vfs::cache_dir());
        std::error_code ec;
        fs::create_directories(dir, ec);
        if (!fs::is_directory(dir, ec)) { err = "no cache folder (" + u8str(dir) + ")"; return nullptr; }
        auto s = std::make_shared<Slot>();
        s->key = member_key(a_.ident_, m);
        s->bin = dir / (s->key + ".bin");
        s->ok = dir / (s->key + ".ok");
        s->part = dir / (s->key + '.' + std::to_string((long long)xermu_getpid()) + ".part");
        s->size = m.size;
        {
            std::lock_guard<std::mutex> lock(g_cache_m);
            g_in_use.insert(s->key);
        }
        // A member decoded before: its size is in the .ok file.
        if (const uint64_t n = decoded_size(dir, s->key, m); n != UNKNOWN_SIZE) {
            s->size = s->done = n;
            s->complete = true;
            s->rd_path = s->bin;
            touch(s->ok);
            return s;
        }
        s->head = head;
        evict(dir, head ? HEAD_BYTES : m.size == UNKNOWN_SIZE ? 0 : m.size);
        s->rd_path = s->part;
        return s;
    }

    void run() {
        // Background work: the emulator's threads come first (a read that
        // waits for its bytes blocks its thread, which then leaves the CPU).
#ifdef _WIN32
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
        for (;;) {
            std::set<int> wanted;
            {
                std::unique_lock<std::mutex> lock(m_);
                cv_.wait(lock, [&] {
                    if (stop_) return true;
                    for (auto& [i, s] : slots_) if (s->pending()) return true;
                    return false;
                });
                if (stop_) return;
                for (auto& [i, s] : slots_) if (s->pending()) wanted.insert(i);
            }
            Reader r;
            std::string err;
            if (!r.open(a_.file_, raw_mode(a_), err, &abort_)) { fail_wanted(wanted, err); continue; }
            note_progress(a_.ident_, 0, a_.file_->size());   // a pass starts at the archive's start
            struct archive_entry* e = nullptr;
            int idx = 0;
            int hr;
            bool restart = false;
            while ((hr = archive_read_next_header(r.a, &e)) >= ARCHIVE_WARN && hr != ARCHIVE_EOF) {
                if (stopping()) return;
                note_progress(a_.ident_, uint64_t(archive_filter_bytes(r.a, -1)), a_.file_->size());
                std::shared_ptr<Slot> s;
                {
                    std::unique_lock<std::mutex> lock(m_);
                    // A member asked for behind this pass: the next pass
                    // starts now, not after the rest of the archive.
                    for (auto& [i, b] : slots_) {
                        if (i >= idx) break;
                        if (b->pending()) { restart = true; break; }
                    }
                    if (restart) break;
                    auto it = slots_.find(idx);
                    if (it != slots_.end()) {
                        if (it->second->pending()) s = it->second;
                    } else if (idx < (int)a_.members_.size()) {
                        const Member& m = member_at(idx);
                        const bool whole = m.size <= PREFETCH_MAX || prefetch_fits(m.size);
                        if (m.index == idx && !m.dir && !m.encrypted && !m.repeat && in_folders(m.name) &&
                            (whole || m.size != UNKNOWN_SIZE)) {
                            std::string e2;
                            s = make_slot(m, e2, !whole);
                            if (s) { slots_[idx] = s; if (s->complete) s.reset(); }
                        }
                    }
                }
                if (s && !extract(r, *s)) return;   // stopped
                wanted.erase(idx);
                ++idx;
            }
            if (restart) continue;
            // Asked for but not met in this pass: missing, or a read error.
            fail_wanted(wanted, hr == ARCHIVE_EOF ? std::string("member not found") : r.error());
        }
    }

    // Guarded by m_: `name` is in (or below) a folder of a member asked for.
    bool in_folders(const std::string& name) const {
        for (const std::string& f : folders_)
            if (name.size() > f.size() && name.compare(0, f.size(), f) == 0) return true;
        return false;
    }
    const Member& member_at(int idx) const {
        // Members are stored in entry order, implied directories after them.
        return a_.members_[(size_t)idx];
    }
    bool stopping() {
        std::lock_guard<std::mutex> lock(m_);
        return stop_;
    }
    void fail_wanted(const std::set<int>& wanted, const std::string& err) {
        std::lock_guard<std::mutex> lock(m_);
        for (int i : wanted) {
            auto it = slots_.find(i);
            if (it != slots_.end() && !it->second->complete) { it->second->failed = true; it->second->err = err; }
        }
        cv_.notify_all();
    }

    // Decode the current entry into `s` (only its head while s.head).
    // False if stopped.
    bool extract(Reader& r, Slot& s) {
        std::error_code ec;
        bool kept;
        {
            std::lock_guard<std::mutex> lock(m_);
            kept = s.done != 0;
        }
        // Over a kept head: rewritten in place with the same bytes, so its
        // readers never see it shorter.
        std::FILE* w = detail::fopen_utf8(u8str(s.part), kept ? "r+b" : "wb");
        if (!w) {
            std::lock_guard<std::mutex> lock(m_);
            s.failed = true;
            s.err = "cannot write the cache file " + u8str(s.part);
            cv_.notify_all();
            return true;
        }
        uint64_t written = 0, flushed = 0, at = 0;
        bool ok = true, capped = false;
        std::string err;
        for (;;) {
            const void* blk;
            size_t len;
            la_int64_t off;
            const int rc = archive_read_data_block(r.a, &blk, &len, &off);
            if (rc == ARCHIVE_EOF) break;
            if (rc < ARCHIVE_WARN) { ok = false; err = r.error(); break; }
            if ((uint64_t)off != at && !detail::fseek64(w, (uint64_t)off)) { ok = false; err = "cache write failed"; break; }
            if (len && std::fwrite(blk, 1, len, w) != len) { ok = false; err = "cache write failed (disk full?)"; break; }
            at = (uint64_t)off + len;
            written = (std::max)(written, at);
            if (written - flushed >= (1u << 20)) {
                std::fflush(w);
                flushed = written;
                note_progress(a_.ident_, uint64_t(archive_filter_bytes(r.a, -1)), a_.file_->size());
                std::lock_guard<std::mutex> lock(m_);
                if (stop_) { ok = false; break; }
                s.done = (std::max)(s.done, flushed);
                cv_.notify_all();
                if (s.head && flushed >= HEAD_BYTES) { capped = true; break; }
            }
        }
        std::fflush(w);
        std::fclose(w);
        if (stopping()) { fs::remove(s.part, ec); return false; }
        if (capped) return true;   // the head stays in s.part
        if (!ok || (s.size != UNKNOWN_SIZE && written != s.size)) {
            fs::remove(s.part, ec);
            std::lock_guard<std::mutex> lock(m_);
            s.failed = true;
            s.err = ok ? std::string("member size mismatch") : err;
            cv_.notify_all();
            return true;
        }
        // Done: becomes <key>.bin with its size in <key>.ok.  The read
        // handle is reopened on the new name (Windows can't rename an open file).
        {
            std::lock_guard<std::mutex> io(s.io);
            if (s.rd) { std::fclose(s.rd); s.rd = nullptr; }
            fs::remove(s.bin, ec);
            fs::rename(s.part, s.bin, ec);
            s.rd_path = ec ? s.part : s.bin;
            if (!ec) {
                if (std::FILE* f = detail::fopen_utf8(u8str(s.ok), "wb")) {
                    char line[32];
                    const int n = std::snprintf(line, sizeof line, "%llu\n", (unsigned long long)written);
                    std::fwrite(line, 1, (size_t)n, f);
                    std::fclose(f);
                }
            }
        }
        std::lock_guard<std::mutex> lock(m_);
        s.size = s.done = written;
        s.complete = true;
        cv_.notify_all();
        return true;
    }

    Archive& a_;
    std::mutex m_;
    std::condition_variable cv_;
    std::thread th_;
    bool stop_ = false;
    std::atomic<bool> abort_{false};   // set with stop_, read by the reader (cb_read)
    std::map<int, std::shared_ptr<Slot>> slots_;
    std::set<std::string> folders_;    // of the members asked for ("dir/", "" = the root)
};

namespace {

// A member decoded into the cache (Access::Random).
class CachedMember final : public File {
public:
    CachedMember(std::shared_ptr<Archive> a, std::shared_ptr<Slot> s, uint64_t size)
        : a_(std::move(a)), s_(std::move(s)), size_(size) {}
    uint64_t size() const override {
        if (size_ != UNKNOWN_SIZE) return size_;
        return a_->extractor_->wait_size(*s_);
    }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        uint64_t end = off + len;
        if (size_ != UNKNOWN_SIZE) end = (std::min)(end, size_);
        if (end <= off) return 0;
        const uint64_t avail = a_->extractor_->wait(*s_, end);
        if (avail <= off) return 0;
        len = (size_t)((std::min)(end, avail) - off);
        std::lock_guard<std::mutex> io(s_->io);
        if (!s_->rd) {   // opened on the first read, kept while the member is held
            s_->rd = detail::fopen_utf8(u8str(s_->rd_path), "rb");
            if (!s_->rd) {   // a read error (short), said once
                const int e = errno;
                if (!s_->rd_failed) warn("[vfs] cannot open " + u8str(s_->rd_path) + ": " + std::strerror(e));
                s_->rd_failed = true;
                return 0;
            }
            g_read_opens.fetch_add(1);
        }
        if (!detail::fseek64(s_->rd, off)) return 0;
        return std::fread(buf, 1, len, s_->rd);
    }

private:
    std::shared_ptr<Archive> a_;
    std::shared_ptr<Slot> s_;
    uint64_t size_;    // the member's (UNKNOWN_SIZE: a lone stream's, known once decoded)
};

// A member decoded forward on demand into a few 64 KiB chunks in memory
// (Access::Scan); a read behind them starts the decoding over.
class ScanMember final : public File {
public:
    ScanMember(std::shared_ptr<Archive> a, const Member& m) : a_(std::move(a)), m_(m), size_(m.size) {}
    uint64_t size() const override { return size_; }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        std::lock_guard<std::mutex> lock(mu_);
        size_t got = 0;
        while (got < len) {
            const uint64_t pos = off + got;
            if (pos >= size_) break;
            const uint64_t c = pos / CHUNK;
            const std::vector<uint8_t>* chunk = get(c);
            if (!chunk) break;
            const size_t in = (size_t)(pos - c * CHUNK);
            if (in >= chunk->size()) break;
            const size_t n = (std::min)(len - got, chunk->size() - in);
            std::memcpy(static_cast<uint8_t*>(buf) + got, chunk->data() + in, n);
            got += n;
        }
        return got;
    }

private:
    static constexpr uint64_t CHUNK = 64u << 10;
    static constexpr size_t MAX_CHUNKS = 64;

    const std::vector<uint8_t>* cached(uint64_t c) const {
        auto it = chunks_.find(c);
        if (it == chunks_.end()) return nullptr;
        lru_.splice(lru_.begin(), lru_, it->second.second);
        return &it->second.first;
    }
    void insert(uint64_t c, std::vector<uint8_t> data) const {
        if (chunks_.count(c)) return;
        lru_.push_front(c);
        chunks_.emplace(c, std::make_pair(std::move(data), lru_.begin()));
        while (chunks_.size() > MAX_CHUNKS) { chunks_.erase(lru_.back()); lru_.pop_back(); }
    }
    const std::vector<uint8_t>* get(uint64_t c) const {
        if (const auto* h = cached(c)) return h;
        if (failed_) return nullptr;
        if (!r_.a || cur_idx_ > c) {          // not started, or behind: start over
            std::string err;
            if (!r_.open(a_->file_, raw_mode(*a_), err) || !r_.seek_entry(m_.index, err)) { failed_ = true; r_.close(); return nullptr; }
            cur_idx_ = 0;
            cur_.clear();
            eof_ = false;
        }
        while (!eof_ && cur_idx_ <= c) pump();
        return cached(c);
    }
    // Decode one block into the chunks.
    void pump() const {
        const void* blk;
        size_t len;
        la_int64_t off;
        const int rc = archive_read_data_block(r_.a, &blk, &len, &off);
        if (rc == ARCHIVE_EOF || rc < ARCHIVE_WARN) {
            const uint64_t end = cur_idx_ * CHUNK + cur_.size();
            if (!cur_.empty()) insert(cur_idx_, std::move(cur_));
            if (rc == ARCHIVE_EOF && (size_ == UNKNOWN_SIZE || end < size_)) size_ = end;
            cur_.clear();
            ++cur_idx_;
            eof_ = true;
            r_.close();
            return;
        }
        const uint8_t* p = static_cast<const uint8_t*>(blk);
        uint64_t at = cur_idx_ * CHUNK + cur_.size();
        // A sparse hole reads as zeros.
        while ((uint64_t)off > at) {
            const size_t n = (size_t)std::min<uint64_t>((uint64_t)off - at, CHUNK - cur_.size());
            cur_.resize(cur_.size() + n, 0);
            at += n;
            flush_full();
        }
        while (len) {
            const size_t n = std::min<size_t>(len, CHUNK - cur_.size());
            cur_.insert(cur_.end(), p, p + n);
            p += n;
            len -= n;
            flush_full();
        }
    }
    void flush_full() const {
        if (cur_.size() == CHUNK) {
            insert(cur_idx_, std::move(cur_));
            cur_.clear();
            cur_.reserve(CHUNK);
            ++cur_idx_;
        }
    }

    std::shared_ptr<Archive> a_;
    Member m_;
    mutable uint64_t size_;
    mutable std::mutex mu_;
    mutable Reader r_;
    mutable uint64_t cur_idx_ = 0;          // the chunk being filled
    mutable std::vector<uint8_t> cur_;
    mutable bool eof_ = false, failed_ = false;
    mutable std::list<uint64_t> lru_;
    mutable std::unordered_map<uint64_t, std::pair<std::vector<uint8_t>, std::list<uint64_t>::iterator>> chunks_;
};

std::mutex g_archives_m;
std::map<std::string, std::weak_ptr<Archive>> g_archives;

} // namespace

// ===========================================================================
// Archive
// ===========================================================================

Archive::~Archive() = default;

std::shared_ptr<Archive> Archive::get(FilePtr file, const std::string& ident, const std::string& name,
                                      Access access, std::string& err) {
    const std::string key = ident + (access == Access::Scan ? "#scan" : "#random");
    {
        std::lock_guard<std::mutex> lock(g_archives_m);
        auto it = g_archives.find(key);
        if (it != g_archives.end())
            if (auto a = it->second.lock()) return a;
    }
    auto a = std::make_shared<Archive>();
    a->file_ = std::move(file);
    a->ident_ = ident;
    a->name_ = name;
    a->access_ = access;
    std::string raw_member;
    a->raw_ = raw_stream_name(name, raw_member);

    Reader r;
    if (!r.open(a->file_, raw_mode(*a), err)) return nullptr;
    struct archive_entry* e = nullptr;
    int hr;
    std::set<std::string> names;
    bool raw_fmt = false;
    // (ARCHIVE_EOF is above ARCHIVE_WARN: the end is no header.)
    while ((hr = archive_read_next_header(r.a, &e)) >= ARCHIVE_WARN && hr != ARCHIVE_EOF) {
        if (a->members_.empty()) {
            // The format is known once the first header is read.
            raw_fmt = a->raw_ && archive_format(r.a) == ARCHIVE_FORMAT_RAW;
            if (raw_fmt && archive_filter_count(r.a) <= 1) {
                err = "not an archive";     // raw format, but nothing compressed it
                return nullptr;
            }
        }
        Member m;
        const char* pn = archive_entry_pathname_utf8(e);
        if (!pn) pn = archive_entry_pathname(e);
        const std::string raw_name = pn ? pn : "";
        m.name = raw_fmt ? raw_member : normalize_member(raw_name);
        m.dir = archive_entry_filetype(e) == AE_IFDIR || (!raw_name.empty() && raw_name.back() == '/');
        m.size = (!m.dir && archive_entry_size_is_set(e)) ? (uint64_t)archive_entry_size(e) : (m.dir ? 0 : UNKNOWN_SIZE);
        m.encrypted = archive_entry_is_encrypted(e) != 0;
        m.index = (int)a->members_.size();
        m.repeat = !names.insert(m.name).second;
        a->members_.push_back(std::move(m));
        // A lone stream is one member (reaching the end would decode the
        // whole stream).
        if (raw_fmt) { hr = ARCHIVE_EOF; break; }
    }
    // No entries, in a compressed stream named as a lone one, whose decoded
    // start holds a volume: the stream is that image (its leading zero
    // sectors are no empty tar).  A real .tar.xz of no files starts with no
    // volume and stays none.
    if (a->members_.empty() && a->raw_ && !vfs::read_cancelled() && archive_filter_count(r.a) > 1 &&
        archive_format(r.a) != ARCHIVE_FORMAT_EMPTY && holds_volume(a->file_)) {
        a->raw_only_ = true;
        Member m;
        m.name = raw_member;
        m.size = UNKNOWN_SIZE;
        m.index = 0;
        a->members_.push_back(std::move(m));
        hr = ARCHIVE_EOF;
    }
    // No entries at all: not an archive (an empty .7z, a 0-byte file),
    // except a lone compressed stream that decodes to nothing (libarchive's
    // "empty" format behind a filter): its one member is empty.
    if (hr == ARCHIVE_EOF && a->members_.empty()) {
        if (!(a->raw_ && archive_format(r.a) == ARCHIVE_FORMAT_EMPTY && archive_filter_count(r.a) > 1)) {
            err = "not an archive";
            return nullptr;
        }
        Member m;
        m.name = raw_member;
        m.index = 0;
        a->members_.push_back(std::move(m));
    }
    // A listing a cancel cut short is not the archive's.  (Other errors
    // keep what was listed: libarchive ends some readable formats, a PC
    // ISO's, with one.)
    if (hr != ARCHIVE_EOF && (a->members_.empty() || vfs::read_cancelled())) {
        err = vfs::read_cancelled() ? std::string("cancelled") : r.error();
        return nullptr;
    }
    // Folders the archive implies but does not list.
    std::vector<Member> implied;
    for (const Member& m : a->members_) {
        for (size_t p = m.name.find('/'); p != std::string::npos; p = m.name.find('/', p + 1)) {
            const std::string d = m.name.substr(0, p);
            if (names.insert(d).second) { Member dm; dm.name = d; dm.dir = true; implied.push_back(dm); }
        }
    }
    a->members_.insert(a->members_.end(), implied.begin(), implied.end());
    if (access == Access::Random) a->extractor_ = std::make_unique<Extractor>(*a);

    std::lock_guard<std::mutex> lock(g_archives_m);
    for (auto it = g_archives.begin(); it != g_archives.end();)
        it = it->second.expired() ? g_archives.erase(it) : std::next(it);
    g_archives[key] = a;
    return a;
}

const Member* Archive::find(std::string_view rel_in) const {
    const std::string rel = normalize_member(rel_in);
    if (rel.empty()) return nullptr;
    const Member* ci = nullptr;
    for (const Member& m : members_) {
        if (m.name == rel) return &m;
        if (!ci && iequals(m.name, rel)) ci = &m;
    }
    return ci;
}

std::vector<const Member*> Archive::children(std::string_view dir_in) const {
    std::string dir = normalize_member(dir_in);
    if (!dir.empty()) {
        const Member* d = find(dir);
        if (!d || !d->dir) return {};
        dir = d->name + '/';      // its spelling in the archive
    }
    std::vector<const Member*> out;
    std::set<std::string> seen;
    for (const Member& m : members_) {
        if (m.name.size() <= dir.size() || m.name.compare(0, dir.size(), dir) != 0) continue;
        if (m.name.find('/', dir.size()) != std::string::npos) continue;
        if (seen.insert(m.name).second) out.push_back(&m);
    }
    return out;
}

std::string Archive::cached(const Member& m) const {
    const fs::path dir = vfs::u8path(vfs::cache_dir());
    const std::string key = member_key(ident_, m);
    return decoded_size(dir, key, m) == UNKNOWN_SIZE ? std::string() : u8str(dir / (key + ".bin"));
}

bool Archive::stream(const std::function<bool(const Member&)>& want,
                     const std::function<bool(const Member&, const void*, size_t)>& data, std::string& err) {
    Reader r;
    if (!r.open(file_, raw_mode(*this), err)) return false;
    struct archive_entry* e = nullptr;
    int hr;
    size_t idx = 0;
    for (; (hr = archive_read_next_header(r.a, &e)) >= ARCHIVE_WARN && hr != ARCHIVE_EOF; ++idx) {
        if (idx >= members_.size()) break;
        const Member& m = members_[idx];   // (members are in entry order, implied folders after them)
        if (m.dir || m.encrypted || !want(m)) continue;
        uint64_t at = 0;
        for (;;) {
            const void* blk;
            size_t len;
            la_int64_t off;
            const int rc = archive_read_data_block(r.a, &blk, &len, &off);
            if (rc == ARCHIVE_EOF) break;
            if (rc < ARCHIVE_WARN) { err = m.name + ": " + r.error(); return false; }
            if (uint64_t(off) < at) { err = m.name + ": data out of order"; return false; }
            if (uint64_t(off) > at && !data(m, nullptr, size_t(uint64_t(off) - at))) return false;
            if (len && !data(m, blk, len)) return false;
            at = uint64_t(off) + len;
        }
        if (!data(m, nullptr, 0)) return false;
    }
    if (hr < ARCHIVE_WARN && hr != ARCHIVE_EOF) { err = r.error(); return false; }
    // Listed empty members the entries never reached (an empty lone
    // stream's, which has no header): each is delivered, as its end.
    for (const Member& m : members_)
        if (m.index >= int(idx) && !m.dir && !m.encrypted && m.size == 0 && want(m) && !data(m, nullptr, 0)) return false;
    return true;
}

namespace {
std::atomic<uint64_t> g_member_opens{0};
}

uint64_t member_opens() { return g_member_opens.load(); }
uint64_t read_handle_opens() { return g_read_opens.load(); }

// Known limits: a member past the budget opens on its first read and
// stays open, so a title with more files than the process may open can
// still fail a read at run time; a held member without an open handle is
// not kept from another Xermu's eviction on the same cache folder
// (evict()); and the budget assumes no other held unpack is using handles.
size_t unpack_open_budget() {
    if (const size_t o = g_budget_override.load()) return o == SIZE_MAX ? 0 : o;
    raise_open_file_limit();
#ifdef _WIN32
    const size_t limit = size_t(_getmaxstdio());
#else
    struct rlimit rl;
    const size_t limit = getrlimit(RLIMIT_NOFILE, &rl) != 0 ? 1024
                         : rl.rlim_cur == RLIM_INFINITY ? 8192 : size_t(rl.rlim_cur);
#endif
    constexpr size_t MARGIN = 256;   // for everything else the process opens
    return limit > MARGIN ? limit - MARGIN : 0;
}

void set_unpack_open_budget(size_t n) { g_budget_override = n == 0 ? SIZE_MAX : n == SIZE_MAX ? 0 : n; }

bool Archive::wait_decoded(const Member& m, std::string& err) {
    if (access_ != Access::Random || m.dir || m.size == 0) return true;
    auto s = extractor_->slot(m, err);
    return s && extractor_->wait_whole(*s, err);
}

FilePtr Archive::open_member(const Member& m, std::string& err) {
    g_member_opens.fetch_add(1);
    if (access_ == Access::Random) raise_open_file_limit();
    if (m.dir) { err = "a folder"; return nullptr; }
    if (m.encrypted) { err = "encrypted (not supported)"; return nullptr; }
    if (m.index < 0) { err = "member not found"; return nullptr; }
    if (m.size == 0) return std::make_shared<MemFile>(std::vector<uint8_t>{});
    if (access_ == Access::Scan) {   // a member decoded before reads from the cache
        if (const std::string bin = cached(m); !bin.empty())
            if (FilePtr f = HostFile::open(bin)) return f;
        return std::make_shared<ScanMember>(shared_from_this(), m);
    }
    auto s = extractor_->slot(m, err);
    if (!s) return nullptr;
    return std::make_shared<CachedMember>(shared_from_this(), std::move(s), m.size);
}

void log_warning(const std::string& line) { warn(line); }

} // namespace vfs::detail

// ===========================================================================
// The formats read through libarchive (format_registry.hpp): this build's
// libarchive with zlib and liblzma (no bzip2, zstd or lz4).
// ===========================================================================

namespace vfs {

void set_log(std::function<void(const std::string& line)> warning) {
    std::lock_guard<std::mutex> lock(detail::g_log_m);
    detail::g_log = std::move(warning);
}

void set_wait_abort(std::function<bool()> abort) {
    std::lock_guard<std::mutex> lock(detail::g_abort_m);
    detail::g_wait_abort = std::move(abort);
}

namespace {
thread_local const std::atomic<bool>* t_read_cancel = nullptr;
}

ReadCancel::ReadCancel(const std::atomic<bool>* cancel) : prev_(t_read_cancel) {
    if (cancel) t_read_cancel = cancel;
}
ReadCancel::~ReadCancel() { t_read_cancel = prev_; }

bool read_cancelled() { return t_read_cancel && t_read_cancel->load(std::memory_order_relaxed); }

// The formats libarchive reads for the VFS (format_registry.hpp).
void register_archive_formats(FormatRegistry& r) {
    static const char* const zip[] = {".zip", nullptr}, *const sz[] = {".7z", nullptr}, *const rar[] = {".rar", nullptr},
        *const tar[] = {".tar", ".tgz", ".tar.gz", ".txz", ".tar.xz", ".tar.lzma", nullptr}, *const gz[] = {".gz", nullptr},
        *const xz[] = {".xz", nullptr}, *const lzma[] = {".lzma", nullptr}, *const cab[] = {".cab", nullptr};
    constexpr uint32_t A = FORMAT_CAP_CONTAINER | FORMAT_CAP_SLOW_READ, RAW = A | FORMAT_CAP_RAW_STREAM;
    static const format_descriptor_t all[] = {
        {"ZIP", "ZIP archive", zip, A | FORMAT_CAP_INDEPENDENT_MEMBERS},
        {"7Z", "7-Zip archive", sz, A},
        {"RAR", "RAR archive", rar, A},
        {"TAR", "tar archive, also compressed", tar, A},
        {"GZIP", "gzip stream", gz, RAW},
        {"XZ", "xz stream", xz, RAW},
        {"LZMA", "lzma stream", lzma, RAW},
        {"CAB", "Cabinet archive", cab, A},
    };
    for (const format_descriptor_t& f : all) r.register_format(&f);
}

} // namespace vfs
