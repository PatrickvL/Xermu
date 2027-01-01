// library.cpp — title library scan and search (see library.hpp).
#include "frontend/library.hpp"
#include "frontend/paths.hpp"
#include "gpu/nv2a_tex_image.hpp"
#include "systems/microsoft/xbox/board_profiles.hpp"
#include "systems/microsoft/xbox/hle/ucs2.hpp"
#include "systems/microsoft/xbox/hle/xiso.hpp"
#include "systems/microsoft/xbox/media/disc.hpp"
#include "vfs/format_registry.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

namespace frontend {

namespace fs = std::filesystem;

namespace {

char lower(char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; }

std::string lowered(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = lower(c);
    return out;
}

bool has_xbe_ext(const fs::path& p) { return lowered(path_to_utf8(p.extension())) == ".xbe"; }
// A disc image (.iso, .xiso, .cci, .cso), except the later parts of a split
// image ("Game.2.iso") beside its part 1, which stands for the whole image.
bool has_xiso_ext(const fs::path& p) {
    const std::string path = path_to_utf8(p), first = vfs::split_first_part(path);
    std::error_code ec;
    return vfs::is_image_extension(vfs::extension(path)) && (first.empty() || !fs::exists(path_from_utf8(first), ec));
}

// Archive results kept between runs (vfs::cache_dir()/library.tsv), keyed
// on the archive's identity (path, size, time): its discs, and each disc's
// entry, so a rescan decodes nothing again.
//   D <identity> <disc path>...      (tab separated)
//   T <identity> <valid> <title id> <title> [<region> <xdk>]
struct ArchiveCache {
    std::map<std::string, std::vector<std::string>> discs;
    std::map<std::string, TitleEntry> titles;
    bool dirty = false;

    static fs::path file() { return path_from_utf8(vfs::cache_dir()) / "library.tsv"; }
    // A cancelled scan may still be in its last archive when the next starts.
    static std::mutex& file_mutex() { static std::mutex m; return m; }
    void load() {
        std::lock_guard<std::mutex> lock(file_mutex());
        std::ifstream f(file(), std::ios::binary);
        std::string line;
        while (std::getline(f, line)) {
            std::vector<std::string> col;
            for (size_t p = 0;;) {
                const size_t t = line.find('\t', p);
                col.push_back(line.substr(p, t == std::string::npos ? std::string::npos : t - p));
                if (t == std::string::npos) break;
                p = t + 1;
            }
            if (col.size() >= 2 && col[0] == "D") discs[col[1]].assign(col.begin() + 2, col.end());
            else if ((col.size() == 5 || col.size() == 7) && col[0] == "T") {
                TitleEntry e;
                e.valid = col[2] == "1";
                e.title_id = (uint32_t)std::strtoul(col[3].c_str(), nullptr, 16);
                e.title = col[4];
                if (col.size() == 7) {
                    e.region = (uint32_t)std::strtoul(col[5].c_str(), nullptr, 16);
                    e.xdk = (uint16_t)std::strtoul(col[6].c_str(), nullptr, 10);
                }
                titles[col[1]] = e;
            }
        }
    }
    void save() {
        if (!dirty) return;
        std::lock_guard<std::mutex> lock(file_mutex());
        std::error_code ec;
        fs::create_directories(file().parent_path(), ec);
        std::ofstream f(file(), std::ios::binary | std::ios::trunc);
        for (const auto& [id, list] : discs) {
            f << "D\t" << id;
            for (const std::string& d : list) f << '\t' << d;
            f << '\n';
        }
        for (const auto& [id, e] : titles) {
            char tid[16];
            snprintf(tid, sizeof tid, "%08x", unsigned(e.title_id));
            f << "T\t" << id << '\t' << (e.valid ? "1" : "0") << '\t' << tid << '\t' << e.title << '\t' << std::hex << e.region
              << std::dec << '\t' << e.xdk << '\n';
        }
        dirty = false;
    }
};
thread_local ArchiveCache* g_archive_cache = nullptr;   // during scan_library (its thread)

bool has_archive_ext(const fs::path& p) { return vfs::is_archive_extension(vfs::extension(path_to_utf8(p.filename()))); }

// The discs in an archive (vfs::find_launch_files, scan mode), from the
// cache when it knows the archive.
std::vector<std::string> archive_discs(const std::string& path) {
    const std::string id = vfs::identity(path);
    if (g_archive_cache) {
        auto it = g_archive_cache->discs.find(id);
        if (it != g_archive_cache->discs.end()) return it->second;
    }
    std::vector<std::string> d = vfs::find_launch_files(path, 4, vfs::Access::Scan, /*listing=*/true);
    if (g_archive_cache) { g_archive_cache->discs[id] = d; g_archive_cache->dirty = true; }
    return d;
}

// Found titles: host paths (normalized); and the archives, whose discs are
// listed afterwards (archive_discs: VFS paths, kept as they are, since a
// path object would turn their "!/" into "!\\" on Windows).
void scan_dir(const fs::path& dir, int depth, int max_depth, std::vector<std::string>& out,
              std::vector<std::string>& archives_out, const ScanProgress* progress,
              std::set<std::string>& walked) {
    if (progress && progress->cancel.load(std::memory_order_relaxed)) return;
    std::error_code ec;
    // Each folder once: a link back up (or two roots that overlap) ends here.
    const fs::path canon = fs::weakly_canonical(dir, ec);
    if (!walked.insert(path_to_utf8(ec ? dir : canon)).second) return;
    ec.clear();
    std::vector<fs::path> xbes, isos, archives, subdirs;
    fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        const fs::directory_entry& e = *it;
        std::error_code ec2;
        const std::string name = path_to_utf8(e.path().filename());
        if (name.empty() || name[0] == '.') continue;
        if (e.is_directory(ec2)) subdirs.push_back(e.path());
        else if (e.is_regular_file(ec2) && has_xbe_ext(e.path())) xbes.push_back(e.path());
        else if (e.is_regular_file(ec2) && has_xiso_ext(e.path()) && xbe::XisoImage::is_xiso(path_to_utf8(e.path())))
            isos.push_back(e.path());
        else if (e.is_regular_file(ec2) && has_archive_ext(e.path()))
            archives.push_back(e.path());
    }
    auto host = [](const fs::path& x) { return path_to_utf8(x.lexically_normal()); };
    for (const fs::path& x : xbes)
        if (lowered(path_to_utf8(x.filename())) == "default.xbe") { out.push_back(host(x)); return; }
    for (const fs::path& x : xbes) out.push_back(host(x));
    for (const fs::path& x : isos) out.push_back(host(x));
    // Archives: each disc or game folder in them (nested archives too), later.
    std::sort(archives.begin(), archives.end());
    for (const fs::path& a : archives) archives_out.push_back(host(a));
    if (depth >= max_depth) return;
    std::sort(subdirs.begin(), subdirs.end());
    for (const fs::path& d : subdirs) scan_dir(d, depth + 1, max_depth, out, archives_out, progress, walked);
}

// The key that finds a title listed twice (the same folder twice, or
// through another path).
std::string dedup_key(const std::string& f) {
    std::error_code ec;
    if (!vfs::is_archive_path(f)) {
        const fs::path canon = fs::weakly_canonical(path_from_utf8(f), ec);
        return ec ? f : path_to_utf8(canon);
    }
    const vfs::PathParts parts = vfs::parse_path(f);
    const fs::path canon = fs::weakly_canonical(path_from_utf8(parts.real_path), ec);
    return ec ? f : path_to_utf8(canon) + std::string(vfs::ARCHIVE_DELIMITER) + parts.archive_path;
}

} // namespace

bool path_available(const std::string& path) {
    std::error_code ec;
    return fs::is_regular_file(path_from_utf8(vfs::parse_path(path).real_path), ec);
}

bool dir_available(const std::string& dir) {
    std::error_code ec;
    return fs::is_directory(path_from_utf8(dir), ec);
}

TitleEntry missing_entry(const std::string& path) {
    TitleEntry e;
    e.path = path;
    e.available = false;
    std::string trimmed = path;
    while (!trimmed.empty() && (trimmed.back() == '/' || trimmed.back() == '\\')) trimmed.pop_back();
    if (!trimmed.empty() && trimmed.back() == '!') trimmed.pop_back();
    const std::string parent = vfs::parent_path(trimmed);
    e.folder = vfs::filename(parent);
    const std::string leaf = vfs::filename(trimmed);
    e.title = lowered(leaf) == "default.xbe" && !e.folder.empty() ? e.folder : leaf;
    return e;
}

namespace {

// A title's XBE for reads: an .xbe on the host or in an archive, or a disc's
// (an XISO, an archive, a disc or game folder in one) default.xbe, or
// `member` of the disc.
struct XbeReader {
    xbe::XisoImage iso;
    xbe::XisoImage::Entry iso_xbe;
    vfs::FilePtr file;
    bool is_iso = false;
    XbeReader(const std::string& xbe_path, vfs::Access access, const std::string& member = "default.xbe") {
        const bool in_archive = vfs::is_archive_path(xbe_path);
        const bool xbe_in_archive = in_archive && vfs::extension(xbe_path) == ".xbe";
        is_iso = !xbe_in_archive && (has_xiso_ext(path_from_utf8(xbe_path)) || in_archive ||
                                     vfs::is_archive_extension(vfs::extension(xbe_path)));
        std::string err;
        if (is_iso) {
            if (!iso.open(xbe_path, err, access) || !iso.lookup(member, iso_xbe) || iso_xbe.dir) iso_xbe = {};
        } else {
            file = xbe_in_archive ? vfs::open(xbe_path, err, access) : vfs::FilePtr(vfs::HostFile::open(xbe_path));
        }
    }
    bool read(uint64_t off, void* buf, size_t len) {
        if (is_iso) return iso_xbe.size && iso.read(iso_xbe, off, buf, len) == len;
        return file && file->read_exact(off, buf, len);
    }
};

// A title path in an archive without its trailing "/" and "!".
std::string trim_archive_path(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    if (!s.empty() && s.back() == '!') s.pop_back();
    return s;
}

// Whether reading a title's XBE costs little: outside archives always; in
// one, from a disc image in it only once decoded into the cache (a start
// does that), else not past 32 MB of a solid archive's data.
bool cheap_read(const std::string& xbe_path) {
    if (!vfs::is_archive_path(xbe_path)) return true;
    constexpr uint64_t MAX_SCAN_DECODE = 32ull << 20;
    const std::string trimmed = trim_archive_path(xbe_path);
    if (has_xiso_ext(path_from_utf8(trimmed)) && vfs::extension(trimmed) != ".xbe") return vfs::is_decoded(trimmed);
    std::string member;   // the XBE a read would reach
    if (vfs::extension(xbe_path) == ".xbe") member = xbe_path;
    else if (xbe_path.size() >= 2 && xbe_path.compare(xbe_path.size() - 2, 2, "!/") == 0) member = xbe_path + "default.xbe";
    else member = trimmed + "/default.xbe";
    return vfs::decode_distance(member) <= MAX_SCAN_DECODE;
}

// make_entry; `learn`: after a start, the headers read whatever the archive
// costs (its default.xbe is in the disc cache by then), never from the cache.
// `image`: the disc image converted from it, read instead of the archive.
TitleEntry read_entry(const std::string& xbe_path, bool learn, const std::string& image = {}) {
    TitleEntry e;
    e.path = xbe_path;
    const bool in_archive = vfs::is_archive_path(xbe_path);
    const fs::path p = path_from_utf8(xbe_path);
    {   // the image or archive file (a game folder's XBE: unknown)
        std::error_code ec;
        const fs::path real = path_from_utf8(vfs::parse_path(xbe_path).real_path);
        if (in_archive || has_xiso_ext(real) || has_archive_ext(real)) e.size = fs::file_size(real, ec);
        if (ec) e.size = 0;
    }
    // The folder the title is in (an archive's name for its root).
    const std::string trimmed = in_archive ? trim_archive_path(xbe_path) : xbe_path;
    const std::string parent = in_archive ? vfs::parent_path(trimmed) : std::string();
    e.folder = in_archive ? vfs::filename(parent) : path_to_utf8(p.parent_path().filename());

    // From an archive: what a scan found before (read again once it is
    // cheap, when that lacked the header: a start decoded its XBE since).
    std::string id;
    if (in_archive || vfs::is_archive_extension(vfs::extension(xbe_path))) {
        id = vfs::identity(xbe_path);
        if (g_archive_cache && !learn) {
            auto it = g_archive_cache->titles.find(id);
            if (it != g_archive_cache->titles.end() && (it->second.title_id || !cheap_read(xbe_path))) {
                TitleEntry c = it->second;
                c.path = e.path;
                c.folder = e.folder;
                c.size = e.size;
                return c;
            }
        }
    }

    // In an archive, the XBE's header only where reading it is cheap: a 7z
    // or rar is usually solid, and 7-Zip stores default.xbe after the game's
    // data, so its certificate would cost decoding gigabytes (the whole
    // game).  Then the folder or archive names the title, and the title ID
    // stays unknown until it is launched.  A disc image in an archive is
    // never read here (its default.xbe may be anywhere in it).
    if (in_archive && !learn) {
        if (!cheap_read(xbe_path)) {
            const bool image = has_xiso_ext(path_from_utf8(trimmed)) && vfs::extension(trimmed) != ".xbe";
            const std::string name = vfs::filename(trimmed);
            const bool strip = vfs::extension(name) == ".xbe" || vfs::is_archive_extension(vfs::extension(name)) || image;
            const size_t dot = name.rfind('.');
            e.title = strip && dot != std::string::npos && dot > 0 ? name.substr(0, dot) : name;
            if (lowered(e.title) == "default" && !e.folder.empty()) e.title = e.folder;
            e.valid = true;   // listed as a game; its header is read at launch
            if (!id.empty() && g_archive_cache) { g_archive_cache->titles[id] = e; g_archive_cache->dirty = true; }
            return e;
        }
    }

    // A disc (an XISO, an archive, a disc or game folder in one) stands for
    // its default.xbe, read from the image; an XBE in an archive is read
    // from there.  Scan mode: nothing is decoded to the cache.
    XbeReader xbe(image.empty() ? xbe_path : image, learn ? vfs::Access::Random : vfs::Access::Scan);
    auto read_at = [&](uint64_t off, void* buf, size_t len) { return xbe.read(off, buf, len); };

    // XBE image header: magic "XBEH" at 0, base address at 0x104,
    // certificate address at 0x118, the kernel library's version entry at
    // 0x168 (in the first page: xbe_kernel_build); certificate: title ID at
    // 8, the UCS-2 title (40 characters) at 0x0C, game region at 0xA0
    // (xbe_loader.hpp).
    uint8_t hdr[0x1000] = {};
    auto rd32 = [](const uint8_t* b) { uint32_t v; memcpy(&v, b, 4); return v; };
    if (read_at(0, hdr, 0x178) && rd32(hdr) == 0x48454258u) {
        e.valid = true;
        const uint32_t base = rd32(hdr + 0x104), cert_va = rd32(hdr + 0x118);
        const uint32_t headers = std::min<uint32_t>(rd32(hdr + 0x108), sizeof hdr);
        if (headers > 0x178 && read_at(0x178, hdr + 0x178, headers - 0x178)) e.xdk = systems::xbox::xbe_kernel_build(hdr, headers);
        uint8_t cert[0xA4] = {};
        if (cert_va > base && read_at(cert_va - base, cert, sizeof cert)) {
            e.title_id = rd32(cert + 8);
            e.region = rd32(cert + 0xA0);
            uint16_t name[40];
            memcpy(name, cert + 0x0C, sizeof name);
            e.title = xbe::ucs2_to_utf8(name, 40);
            while (!e.title.empty() && e.title.back() == ' ') e.title.pop_back();
        }
    }
    if (e.title.empty()) {
        // default.xbe: the folder says more; otherwise the file name.
        std::string name = in_archive ? vfs::filename(trimmed) : path_to_utf8(p.filename());
        const size_t dot = name.rfind('.');
        const std::string stem = dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
        e.title = lowered(stem) == "default" && !e.folder.empty() ? e.folder : stem;
    }
    if (!id.empty() && g_archive_cache) { g_archive_cache->titles[id] = e; g_archive_cache->dirty = true; }
    return e;
}

} // namespace

TitleEntry make_entry(const std::string& xbe_path) { return read_entry(xbe_path, false); }

bool peek_title_id(const std::string& path, const std::string& member, uint32_t& title_id, std::string& title) {
    title_id = 0;
    title.clear();
    const bool disc = !member.empty();
    XbeReader xbe(path, vfs::Access::Random, disc ? member : std::string("default.xbe"));
    if (disc && !xbe.is_iso) return false;
    // XBE header: magic, base address at 0x104, certificate address at
    // 0x118; certificate: title ID at 8, the UCS-2 title at 0x0C.
    uint8_t hdr[0x120] = {};
    auto rd32 = [](const uint8_t* b) { uint32_t v; memcpy(&v, b, 4); return v; };
    if (!xbe.read(0, hdr, sizeof hdr) || rd32(hdr) != 0x48454258u) return false;
    const uint32_t base = rd32(hdr + 0x104), cert_va = rd32(hdr + 0x118);
    uint8_t cert[0x5C] = {};
    if (cert_va <= base || !xbe.read(cert_va - base, cert, sizeof cert)) return false;
    title_id = rd32(cert + 8);
    uint16_t name[40];
    memcpy(name, cert + 0x0C, sizeof name);
    title = xbe::ucs2_to_utf8(name, 40);
    while (!title.empty() && title.back() == ' ') title.pop_back();
    return true;
}

bool decode_xpr_image(const uint8_t* data, size_t size, TitleImage& out) {
    auto rd32 = [&](size_t off) { uint32_t v; memcpy(&v, data + off, 4); return v; };
    if (size < 0x1C) return false;
    const uint32_t magic = rd32(0), header = rd32(8), offset = rd32(0x10), format = rd32(0x18);
    if ((magic != 0x30525058u && magic != 0x31525058u) || header < 0x1C || header > size || offset > size - header) return false;   // "XPR0", "XPR1"
    const size_t at = size_t(header) + offset;
    return systems::xbox::nv2a_texture_rgba(format, data + at, size - at, out.rgba, out.width, out.height);
}

bool read_title_image(const std::string& path, TitleImage& out) {
    if (!cheap_read(path)) return false;
    XbeReader xbe(path, vfs::Access::Scan);
    // XBE header: base address at 0x104, headers' size at 0x108, section
    // count at 0x11C, section headers at 0x120 (0x38 bytes each: raw
    // address at 0x0C, raw size at 0x10, name address at 0x14).
    uint8_t hdr[0x124];
    auto rd32 = [](const uint8_t* b) { uint32_t v; memcpy(&v, b, 4); return v; };
    if (!xbe.read(0, hdr, sizeof hdr) || rd32(hdr) != 0x48454258u) return false;
    const uint32_t base = rd32(hdr + 0x104), headers_size = rd32(hdr + 0x108), count = rd32(hdr + 0x11C), sect = rd32(hdr + 0x120);
    if (headers_size > (1u << 20) || count > 4096 || sect < base || sect - base + uint64_t(count) * 0x38 > headers_size) return false;
    std::vector<uint8_t> headers(headers_size);
    if (!xbe.read(0, headers.data(), headers.size())) return false;
    auto name_at = [&](uint32_t va) -> std::string {
        if (va < base || va - base >= headers_size) return {};
        const char* s = reinterpret_cast<const char*>(headers.data() + (va - base));
        return std::string(s, strnlen(s, headers_size - (va - base)));
    };
    for (const char* want : {"$$XTIMAGE", "$$XSIMAGE"}) {
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* sh = headers.data() + (sect - base) + size_t(i) * 0x38;
            const uint32_t raw = rd32(sh + 0x0C), raw_size = rd32(sh + 0x10);
            if (name_at(rd32(sh + 0x14)) != want || raw_size > (1u << 20)) continue;
            std::vector<uint8_t> data(raw_size);
            if (xbe.read(raw, data.data(), data.size()) && decode_xpr_image(data.data(), data.size(), out)) return true;
        }
    }
    return false;
}

TitleEntry learn_entry(const std::string& path, const std::string& image) {
    ArchiveCache cache;
    cache.load();
    g_archive_cache = &cache;
    TitleEntry e = read_entry(path, true, image);
    cache.save();
    g_archive_cache = nullptr;
    return e;
}

bool title_less(const TitleEntry& a, const TitleEntry& b) {
    const std::string la = lowered(a.title), lb = lowered(b.title);
    if (la != lb) return la < lb;
    return a.path < b.path;
}

std::vector<TitleEntry> scan_library(const std::vector<std::string>& dirs, int max_depth, ScanProgress* progress) {
    ArchiveCache cache;
    cache.load();
    g_archive_cache = &cache;
    struct Done { ArchiveCache& c; ~Done() { c.save(); g_archive_cache = nullptr; } } done{cache};
    auto cancelled = [&] { return progress && progress->cancel.load(std::memory_order_relaxed); };
    auto at = [&](const std::string& item) {
        if (!progress) return;
        std::lock_guard<std::mutex> lock(progress->m);
        progress->current = item;
    };

    // The walk: titles outside archives, and the archives.
    std::vector<std::string> found, archives;
    std::set<std::string> walked;
    for (const std::string& d : dirs) {
        std::error_code ec;
        const fs::path root = path_from_utf8(d);
        if (!fs::is_directory(root, ec)) continue;
        at(d);
        scan_dir(root, 0, max_depth, found, archives, progress, walked);
    }
    if (progress) progress->total = int(found.size() + archives.size());

    std::set<std::string> seen;
    std::vector<TitleEntry> out;
    auto add = [&](const std::string& f) {
        if (!seen.insert(dedup_key(f)).second) return;
        out.push_back(make_entry(f));
        if (progress) ++progress->found;
    };
    // The titles outside archives (an XBE or XISO header each: quick),
    // shown before the archives are opened.
    for (const std::string& f : found) {
        if (cancelled()) break;
        at(f);
        add(f);
        if (progress) ++progress->done;
    }
    if (progress && !cancelled()) {
        std::vector<TitleEntry> sorted = out;
        std::sort(sorted.begin(), sorted.end(), title_less);
        std::lock_guard<std::mutex> lock(progress->m);
        progress->partial = std::move(sorted);
        ++progress->partial_version;
    }
    // Each archive: its discs and their titles.  The cache is written after
    // each, so that a scan stopped (or killed) keeps what it decoded.
    for (const std::string& a : archives) {
        if (cancelled()) break;
        at(a);
        for (const std::string& d : archive_discs(a)) add(d);
        cache.save();
        if (progress) ++progress->done;
    }
    std::sort(out.begin(), out.end(), title_less);
    return out;
}

// ---- LibraryScan ----

LibraryScan::~LibraryScan() {
    cancel();
    if (thread_.joinable()) {
        if (job_ && job_->finished.load()) thread_.join();
        else thread_.detach();   // still in an archive: it ends with the process
    }
}

void LibraryScan::start(std::vector<std::string> dirs) {
    cancel();
    if (thread_.joinable()) {
        if (job_->finished.load()) thread_.join();
        else thread_.detach();   // ends at its next item, its result unused
    }
    job_ = std::make_shared<Job>();
    thread_ = std::thread([job = job_, dirs = std::move(dirs)] {
        job->result = scan_library(dirs, kScanAnyDepth, &job->progress);
        job->finished.store(true, std::memory_order_release);
    });
}

void LibraryScan::cancel() {
    if (job_) job_->progress.cancel = true;
}

bool LibraryScan::take_result(std::vector<TitleEntry>& out, bool& cancelled) {
    if (!job_ || job_->taken || !job_->finished.load(std::memory_order_acquire)) return false;
    if (thread_.joinable()) thread_.join();
    job_->taken = true;
    cancelled = job_->progress.cancel.load();
    out = std::move(job_->result);
    return true;
}

bool LibraryScan::take_partial(std::vector<TitleEntry>& out, uint32_t& version) {
    if (!job_) return false;
    const uint32_t v = job_->progress.partial_version.load();
    if (v == version) return false;
    std::lock_guard<std::mutex> lock(job_->progress.m);
    out = job_->progress.partial;
    version = v;
    return true;
}

bool LibraryScan::wait(int ms) {
    for (int t = 0; job_ && !job_->finished.load() && t < ms; t += 10)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return !job_ || job_->finished.load();
}

bool title_matches(const TitleEntry& e, std::string_view query) {
    char id[16];
    snprintf(id, sizeof id, "%08x", unsigned(e.title_id));
    const std::string hay = lowered(e.title) + '\n' + lowered(e.path) + '\n' + id;
    size_t p = 0;
    while (p < query.size()) {
        while (p < query.size() && (query[p] == ' ' || query[p] == '\t')) ++p;
        size_t q = p;
        while (q < query.size() && query[q] != ' ' && query[q] != '\t') ++q;
        if (q > p && hay.find(lowered(query.substr(p, q - p))) == std::string::npos) return false;
        p = q;
    }
    return true;
}

std::vector<int> filter_titles(const std::vector<TitleEntry>& entries, std::string_view query) {
    std::vector<int> out;
    for (size_t i = 0; i < entries.size(); ++i)
        if (title_matches(entries[i], query)) out.push_back(int(i));
    return out;
}

} // namespace frontend
