// media/dashboard.cpp — dashboards in the user's sources and their versions
// (dashboard.hpp).
#include "systems/microsoft/xbox/media/dashboard.hpp"
#include "systems/microsoft/xbox/fatx_volume.hpp"
#include "systems/microsoft/xbox/hdd_layout.hpp"
#include "vfs/qcow2_image.hpp"
#include "vfs/vfs.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>

namespace systems::inline microsoft::xbox::media {

namespace {

uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

bool iequal(const std::string& a, const char* b) {
    const size_t n = strlen(b);
    if (a.size() != n) return false;
    for (size_t i = 0; i < n; ++i)
        if ((a[i] | 0x20) != (b[i] | 0x20)) return false;
    return true;
}

// The last component of an archive member's '/'-separated path.
std::string leaf(const std::string& rel) {
    const size_t s = rel.find_last_of('/');
    return s == std::string::npos ? rel : rel.substr(s + 1);
}

// A version pushed as sprintf arguments right before a push of the format
// string at `i` (w[i] == 0x68): push qfe, push build (imm8 or imm32),
// push minor, push major, all immediates.
struct Candidate { uint32_t fmt_va; uint16_t major, minor, build, qfe; };
bool version_pushes(const uint8_t* w, size_t i, Candidate& c) {
    if (i < 8 || w[i - 2] != 0x6A || w[i - 4] != 0x6A) return false;
    c.major = w[i - 1];
    c.minor = w[i - 3];
    uint32_t build;
    size_t qfe_at;
    if (i >= 11 && w[i - 9] == 0x68) { build = rd32(w + i - 8); qfe_at = i - 11; }
    else if (w[i - 6] == 0x6A) { build = w[i - 5]; qfe_at = i - 8; }
    else return false;
    if (w[qfe_at] != 0x6A || build > 0xFFFF || c.major > 9) return false;
    c.build = uint16_t(build);
    c.qfe = w[qfe_at + 1];
    c.fmt_va = rd32(w + i + 1);
    return true;
}

// Scans `f` in chunks for the UTF-16 format string's file offset and the
// version pushes before every push of an immediate.
void scan_code(const vfs::File& f, uint64_t& fmt_off, std::vector<Candidate>& cands) {
    static const char16_t kFmt[] = u"%d.%02d.%d.%02d";
    constexpr size_t FMT_BYTES = sizeof kFmt - 2, CHUNK = 1u << 16, AHEAD = 32, BACK = 16;
    std::vector<uint8_t> w;
    uint64_t w_off = 0;
    size_t done = 0;
    for (uint64_t off = 0;;) {
        const size_t old = w.size();
        w.resize(old + CHUNK);
        const size_t n = f.read(off, w.data() + old, CHUNK);
        w.resize(old + n);
        off += n;
        const bool end = n == 0;
        const size_t limit = end ? w.size() : w.size() > AHEAD ? w.size() - AHEAD : 0;
        for (size_t i = done; i < limit; ++i) {
            if (fmt_off == UINT64_MAX && i + FMT_BYTES <= w.size() && memcmp(&w[i], kFmt, FMT_BYTES) == 0)
                fmt_off = w_off + i;
            Candidate c;
            if (w[i] == 0x68 && i + 5 <= w.size() && version_pushes(w.data(), i, c)) cands.push_back(c);
        }
        if (end) break;
        const size_t keep_from = limit > BACK ? limit - BACK : 0;
        w.erase(w.begin(), w.begin() + ptrdiff_t(keep_from));
        w_off += keep_from;
        done = limit - keep_from;
    }
}

// ---- Dashboards on a hard disk image (qcow2 or raw, also in an archive) ----
// The system partition (C:) of an image is read through FATX, streamed;
// its files are named "<image>#C:/<path>".
constexpr const char* IMAGE_C = "#C:/";

bool disk_image_name(const std::string& path) {
    const std::string e = vfs::extension(path);
    return e == ".qcow2" || e == ".img";
}

// A FATX volume in a disk image, read only.
struct FatxImage {
    vfs::FilePtr disk;
    uint64_t base = 0, data = 0;
    uint32_t cluster = 0, clusters = 0;
    bool fat32 = false;
    struct Node { uint32_t first = 0, size = 0; bool dir = false; };
    std::map<std::string, Node> nodes;   // by '/'-separated path, lower case

    bool open(const std::string& image, std::string& err) {
        disk = vfs::open(image, err);
        uint8_t head[512] = {};
        if (!disk || !disk->read_exact(0, head, sizeof head)) return false;
        if (memcmp(head, "QFI\xfb", 4) == 0) {
            disk = vfs::open_qcow2(disk, nullptr, err);
            if (!disk || !disk->read_exact(0, head, sizeof head)) return false;
        }
        const HddPartition g = disk_partition(head, disk->size(), 2);
        uint32_t sb[3] = {};
        if (!g.length || !disk->read_exact(g.start, sb, sizeof sb) || sb[0] != 0x58544146u || !sb[2] || sb[2] > 1024) {
            err = image + ": no FATX system partition";
            return false;
        }
        base = g.start;
        cluster = sb[2] * 512;
        clusters = uint32_t((g.length - 0x1000) / cluster);
        fat32 = clusters >= 65525;
        data = 0x1000 + ((uint64_t(clusters) * (fat32 ? 4 : 2) + 0xFFF) & ~0xFFFull);
        list(1, "", 0);
        return true;
    }
    uint32_t next(uint32_t c) const {
        uint32_t v = 0;
        if (!disk->read_exact(base + 0x1000 + uint64_t(c) * (fat32 ? 4 : 2), &v, fat32 ? 4 : 2)) return 0;
        return fat32 ? (v >= 0xFFFFFFF0u ? 0 : v) : (v >= 0xFFF0 ? 0 : v);
    }
    uint64_t offset(uint32_t c) const { return base + data + uint64_t(c - 1) * cluster; }
    void list(uint32_t dir, const std::string& prefix, int depth) {
        std::vector<uint8_t> buf(cluster);
        for (uint32_t c = dir, n = 0; c >= 1 && c <= clusters && n < clusters; c = next(c), ++n) {
            if (!disk->read_exact(offset(c), buf.data(), cluster)) return;
            for (uint32_t i = 0; i < cluster; i += 64) {
                const uint8_t* e = &buf[i];
                if (e[0] == 0x00 || e[0] == 0xFF) return;
                if (e[0] == 0xE5 || e[0] > 42) continue;
                std::string name(reinterpret_cast<const char*>(e + 2), e[0]);
                Node nd;
                memcpy(&nd.first, e + 44, 4);
                memcpy(&nd.size, e + 48, 4);
                nd.dir = e[1] & 0x10;
                const std::string path = prefix + name;
                nodes[path] = nd;
                if (nd.dir && depth < 16) list(nd.first, path + "/", depth + 1);
            }
        }
    }
};

// A file in a FatxImage: its cluster chain, read as one file.
class FatxFile : public vfs::File {
public:
    FatxFile(std::shared_ptr<const FatxImage> v, const FatxImage::Node& n) : v_(std::move(v)), size_(n.size) {
        for (uint32_t c = n.first; c >= 1 && c <= v_->clusters && chain_.size() * v_->cluster < size_; c = v_->next(c))
            chain_.push_back(c);
    }
    uint64_t size() const override { return size_; }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        size_t done = 0;
        while (done < len && off < size_) {
            const uint64_t k = off / v_->cluster, in = off % v_->cluster;
            if (k >= chain_.size()) break;
            const size_t n = size_t(std::min<uint64_t>({len - done, v_->cluster - in, size_ - off}));
            const size_t got = v_->disk->read(v_->offset(chain_[k]) + in, static_cast<uint8_t*>(buf) + done, n);
            done += got;
            off += got;
            if (got < n) break;
        }
        return done;
    }
private:
    std::shared_ptr<const FatxImage> v_;
    uint64_t size_;
    std::vector<uint32_t> chain_;
};

// The image's volume, opened once per image (scans and installs reuse it).
std::shared_ptr<const FatxImage> image_volume(const std::string& image, std::string& err) {
    static std::mutex m;
    static std::map<std::string, std::shared_ptr<const FatxImage>> open;
    std::lock_guard<std::mutex> lock(m);
    if (auto it = open.find(image); it != open.end()) return it->second;
    auto v = std::make_shared<FatxImage>();
    if (!v->open(image, err)) return nullptr;
    return open[image] = v;
}

// Any file a dashboard source names: in an image's C:, or through the VFS.
vfs::FilePtr open_file(const std::string& path, std::string& err) {
    const size_t at = path.find(IMAGE_C);
    if (at == std::string::npos) return vfs::open(path, err);
    const auto v = image_volume(path.substr(0, at), err);
    if (!v) return nullptr;
    const auto it = v->nodes.find(path.substr(at + strlen(IMAGE_C)));
    if (it == v->nodes.end() || it->second.dir) { err = path + ": not there"; return nullptr; }
    return std::make_shared<FatxFile>(v, it->second);
}

// A member's path: its folder in an archive (an archive's root ends in
// "!/", also an archive inside another) or on the host, and its relative path.
std::string member_path(const std::string& folder, const std::string& rel) {
    return folder.ends_with(vfs::ARCHIVE_DELIMITER) || folder.ends_with(IMAGE_C) ? folder + rel : vfs::join_path(folder, rel);
}

void add_found(std::vector<FoundDashboard>& out, const std::string& xbe, size_t source) {
    for (const FoundDashboard& d : out)
        if (d.xbe == xbe) return;
    std::string err;
    const vfs::FilePtr f = open_file(xbe, err);
    FoundDashboard d;
    if (!f || !dashboard_version(*f, d.version)) return;
    d.xbe = xbe;
    d.source = source;
    out.push_back(std::move(d));
}

// The xboxdash.xbe in the root of a disk image's system partition.
void scan_image(std::vector<FoundDashboard>& out, const std::string& image, size_t source) {
    std::string err;
    const auto v = image_volume(image, err);
    if (!v) return;
    for (const auto& [path, n] : v->nodes)
        if (!n.dir && iequal(path, DASHBOARD_XBE)) add_found(out, image + IMAGE_C + path, source);
}

// The xboxdash.xbe files in the archive folder `dir` (nested archives not opened).
void scan_archive(std::vector<FoundDashboard>& out, std::string dir, size_t source) {
    const std::string delim(vfs::ARCHIVE_DELIMITER);
    if (dir.size() >= delim.size() && dir.compare(dir.size() - delim.size(), delim.size(), delim) == 0)
        dir.resize(dir.size() - delim.size());
    std::string err;
    // An archive (also one inside another) by its root.
    const std::string root = vfs::is_archive_extension(vfs::extension(dir)) ? dir + delim : dir;
    for (const vfs::TreeEntry& t : vfs::archive_tree(root, err))
        if (!t.dir && iequal(leaf(t.rel), DASHBOARD_XBE)) add_found(out, member_path(root, t.rel), source);
        else if (!t.dir && disk_image_name(t.rel)) scan_image(out, member_path(root, t.rel), source);
}

// Files a dashboard folder may hold that it does not run with: program
// databases and disassembler databases.
bool runtime_file(const std::string& rel) {
    static const char* const skip[] = {".pdb", ".idb", ".i64", ".id0", ".id1", ".id2", ".nam", ".til"};
    const std::string ext = vfs::extension(rel);
    for (const char* e : skip)
        if (ext == e) return false;
    return true;
}

// The dashboard's folder and its tree ('/'-separated, folders included),
// runtime files only, the XBE last.
bool dashboard_tree(const std::string& xbe, std::string& folder, std::vector<vfs::TreeEntry>& tree, std::string& err) {
    namespace fs = std::filesystem;
    folder = vfs::parent_path(xbe);
    tree.clear();
    if (const size_t at = xbe.find(IMAGE_C); at != std::string::npos) {   // the image's C:
        folder = xbe.substr(0, at + strlen(IMAGE_C));
        const auto v = image_volume(xbe.substr(0, at), err);
        if (v)
            for (const auto& [path, n] : v->nodes) tree.push_back({path, n.dir, n.size});
    } else if (vfs::is_archive_path(xbe)) {
        if (vfs::is_archive_extension(vfs::extension(folder))) folder += vfs::ARCHIVE_DELIMITER;   // an archive's root
        tree = vfs::archive_tree(folder, err);
    } else {
        std::error_code ec;
        const fs::path root = vfs::u8path(folder);
        for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            vfs::TreeEntry t;
            const std::u8string rel = it->path().lexically_relative(root).generic_u8string();
            t.rel.assign(rel.begin(), rel.end());
            t.dir = it->is_directory(ec);
            t.size = t.dir ? 0 : uint64_t(it->file_size(ec));
            tree.push_back(std::move(t));
        }
    }
    const std::string name = xbe.find(IMAGE_C) != std::string::npos ? xbe.substr(xbe.find(IMAGE_C) + strlen(IMAGE_C)) : vfs::filename(xbe);
    std::erase_if(tree, [](const vfs::TreeEntry& t) { return !t.dir && !runtime_file(t.rel); });
    std::stable_partition(tree.begin(), tree.end(), [&](const vfs::TreeEntry& t) { return t.rel != name; });
    if (tree.empty() || tree.back().rel != name) {
        if (err.empty()) err = xbe + ": no dashboard there";
        return false;
    }
    return true;
}

} // namespace

bool install_dashboard(const std::string& xbe, uint8_t* part, uint64_t bytes, std::string& err) {
    std::string folder;
    std::vector<vfs::TreeEntry> tree;
    FatxVolume v;
    if (!v.open(part, bytes)) { err = "the system partition is not formatted"; return false; }
    if (!dashboard_tree(xbe, folder, tree, err)) return false;
    std::map<std::string, uint32_t> dirs{{"", FatxVolume::ROOT}};
    // The folder of `rel` (made with its parents); 0 when it cannot be.
    auto dir_of = [&](const std::string& rel, bool self) {
        const size_t end = self ? rel.size() : rel.find_last_of('/') == std::string::npos ? 0 : rel.find_last_of('/');
        uint32_t c = FatxVolume::ROOT;
        for (size_t at = 0; at < end && c;) {
            size_t slash = rel.find('/', at);
            if (slash == std::string::npos || slash > end) slash = end;
            const std::string path = rel.substr(0, slash);
            auto it = dirs.find(path);
            c = it != dirs.end() ? it->second : (dirs[path] = v.make_dir(c, rel.substr(at, slash - at)));
            at = slash + 1;
        }
        return c;
    };
    for (const vfs::TreeEntry& t : tree) {
        const uint32_t dir = dir_of(t.rel, t.dir);
        if (!dir) { err = t.rel + ": cannot make its folder"; return false; }
        if (t.dir) continue;
        const std::string name = leaf(t.rel);
        if (v.find(dir, name)) continue;
        const vfs::FilePtr src = open_file(member_path(folder, t.rel), err);
        if (!src) return false;
        if (!v.add_file(dir, name, src->size(), [&](uint8_t* dst, uint64_t off, size_t n) { return src->read_exact(off, dst, n); })) {
            err = t.rel + ": does not fit or cannot be read";
            return false;
        }
    }
    return true;
}

bool install_dashboard(const std::string& xbe, const std::string& dir, std::string& err) {
    std::string folder;
    std::vector<vfs::TreeEntry> tree;
    if (!dashboard_tree(xbe, folder, tree, err)) return false;
    std::error_code ec;
    std::vector<char> buf(1u << 20);
    for (const vfs::TreeEntry& t : tree) {
        const std::filesystem::path dst = vfs::u8path(dir) / vfs::u8path(t.rel);
        if (t.dir) { std::filesystem::create_directories(dst, ec); continue; }
        if (std::filesystem::exists(dst, ec) && std::filesystem::file_size(dst, ec) == t.size) continue;
        std::filesystem::create_directories(dst.parent_path(), ec);
        const vfs::FilePtr src = open_file(member_path(folder, t.rel), err);
        if (!src) return false;
        FILE* out = vfs::detail::fopen_utf8(vfs::u8str(dst), "wb");
        if (!out) { err = vfs::u8str(dst) + ": cannot be written"; return false; }
        bool ok = true;
        size_t n = 0;
        for (uint64_t off = 0; ok && (n = src->read(off, buf.data(), buf.size())) != 0; off += n) ok = fwrite(buf.data(), 1, n, out) == n;
        ok = fclose(out) == 0 && ok;
        if (!ok) { err = vfs::u8str(dst) + ": write failed"; return false; }
    }
    return true;
}

namespace {

// The log line of a provide_dashboard: none to pick, or the installed one.
template <typename Install>
std::string provide(const std::vector<std::string>& sources, const std::string& choice, uint32_t title_id,
                    Install&& install) {
    if (sources.empty())
        return "[dashboard] none on the system partition; Settings > System > Dashboards (or --dashboard) adds one";
    const std::vector<FoundDashboard> found = find_dashboards(sources);
    const int i = pick_dashboard(found, choice, title_id);
    if (i < 0) return "[dashboard] none on the system partition, and none found in the dashboard sources";
    const FoundDashboard& d = found[size_t(i)];
    std::string err;
    if (!install(d.xbe, err)) return "[dashboard] cannot install " + d.xbe + ": " + err;
    return "[dashboard] installed version " + dashboard_label(d.version) + " from " + d.xbe;
}

} // namespace

std::string provide_dashboard(const std::vector<std::string>& sources, const std::string& choice, uint32_t title_id,
                              uint8_t* disk, uint64_t size) {
    const HddPartition g = disk ? disk_partition(disk, size, 2) : HddPartition{0, 0};
    FatxVolume v;
    if (!g.length || !v.open(disk + g.start, g.length)) return "";
    if (v.find(FatxVolume::ROOT, DASHBOARD_XBE)) return "";
    return provide(sources, choice, title_id, [&](const std::string& xbe, std::string& err) {
        return install_dashboard(xbe, disk + g.start, g.length, err);
    });
}

std::string provide_dashboard(const std::vector<std::string>& sources, const std::string& choice, uint32_t title_id,
                              const std::string& dir) {
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(vfs::u8path(dir), ec))
        if (iequal(vfs::u8str(e.path().filename()), DASHBOARD_XBE)) return "";
    return provide(sources, choice, title_id, [&](const std::string& xbe, std::string& err) {
        return install_dashboard(xbe, dir, err);
    });
}

bool dashboard_version(const vfs::File& f, DashboardVersion& out) {
    uint8_t h[0x170];
    if (!f.read_exact(0, h, sizeof h) || memcmp(h, "XBEH", 4) != 0) return false;
    const uint32_t base = rd32(h + 0x104), cert = rd32(h + 0x118), nsec = rd32(h + 0x11C), secs = rd32(h + 0x120);
    const uint32_t krnl_lib = rd32(h + 0x168);
    out = DashboardVersion{};
    uint8_t c[0xB0];
    if (cert > base && f.read_exact(cert - base, c, sizeof c)) {
        out.title_id = rd32(c + 0x08);
        out.cert_version = rd32(c + 0xAC);
    }
    uint8_t lib[16];
    if (krnl_lib > base && f.read_exact(krnl_lib - base, lib, sizeof lib)) out.xdk_build = uint16_t(lib[12] | lib[13] << 8);
    uint64_t fmt_off = UINT64_MAX;
    std::vector<Candidate> cands;
    scan_code(f, fmt_off, cands);
    if (fmt_off == UINT64_MAX || nsec > 256 || secs <= base) return true;
    std::vector<uint8_t> s(size_t(nsec) * 56);
    if (!f.read_exact(secs - base, s.data(), s.size())) return true;
    for (uint32_t i = 0; i < nsec; ++i) {
        const uint8_t* e = &s[size_t(i) * 56];
        const uint32_t va = rd32(e + 4), raw = rd32(e + 12), raw_size = rd32(e + 16);
        if (fmt_off < raw || fmt_off >= uint64_t(raw) + raw_size) continue;
        const uint32_t fmt_va = va + uint32_t(fmt_off - raw);
        for (const Candidate& k : cands)
            if (k.fmt_va == fmt_va) {
                out.major = k.major;
                out.minor = k.minor;
                out.build = k.build;
                out.qfe = k.qfe;
                return true;
            }
    }
    return true;
}

std::vector<FoundDashboard> find_dashboards(const std::vector<std::string>& sources) {
    namespace fs = std::filesystem;
    std::vector<FoundDashboard> out;
    for (size_t s = 0; s < sources.size(); ++s) {
        const std::string& src = sources[s];
        if (src.empty()) continue;
        if (iequal(vfs::filename(src), DASHBOARD_XBE)) { add_found(out, src, s); continue; }
        if (disk_image_name(src)) { scan_image(out, src, s); continue; }
        if (vfs::is_archive_path(src) || vfs::is_archive_extension(vfs::extension(src))) {
            scan_archive(out, src, s);
            continue;
        }
        std::error_code ec;
        std::vector<std::string> hits, archives;
        for (fs::recursive_directory_iterator it(vfs::u8path(src), fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            if (it.depth() >= 3) it.disable_recursion_pending();
            if (!it->is_regular_file(ec)) continue;
            const std::string p = vfs::u8str(it->path());
            if (iequal(vfs::filename(p), DASHBOARD_XBE)) hits.push_back(p);
            else if (vfs::is_archive_extension(vfs::extension(p)) || disk_image_name(p)) archives.push_back(p);
        }
        std::sort(hits.begin(), hits.end());
        std::sort(archives.begin(), archives.end());
        for (const std::string& p : hits) add_found(out, p, s);
        for (const std::string& a : archives) disk_image_name(a) ? scan_image(out, a, s) : scan_archive(out, a, s);
    }
    return out;
}

int pick_dashboard(const std::vector<FoundDashboard>& found, const std::string& choice, uint32_t /*title_id*/) {
    int best = -1;
    for (size_t i = 0; i < found.size(); ++i) {
        if (!choice.empty() && found[i].xbe == choice) return int(i);
        if (best < 0 || found[i].version.number() > found[size_t(best)].version.number()) best = int(i);
    }
    return best;
}

std::string dashboard_label(const DashboardVersion& v) {
    if (v.build) return std::to_string(v.build);
    if (v.xdk_build) return "XDK " + std::to_string(v.xdk_build);
    return "unknown";
}

} // namespace systems::xbox::media
