// disc.cpp — discs from VFS paths, and XDVDFS images built from folders
// (see disc.hpp).
//
// The XDVDFS layout written (xboxdevwiki "XDVDFS", as xiso.hpp reads it):
// 2048-byte sectors; the volume descriptor at sector 32 begins and ends
// (0x7EC) with "MICROSOFT*XBOX*MEDIA", root table sector at 0x14, its size
// at 0x18, a FILETIME at 0x1C.  A directory table is a binary search tree of
// 4-byte aligned entries (u16 left, u16 right in dwords from the table
// start, u32 sector, u32 size, u8 attributes, u8 name length, name), sorted
// by upper-cased name; no entry crosses a sector, unused bytes are 0xFF.
#include "vfs/disc.hpp"
#include "vfs/format_registry.hpp"
#include "vfs/archive.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <map>
#include <mutex>

namespace fs = std::filesystem;

namespace vfs {

namespace {

constexpr uint32_t SECTOR = 2048;
constexpr const char* MAGIC = "MICROSOFT*XBOX*MEDIA";

int cmp_ci(const std::string& a, const std::string& b) {
    const size_t n = (std::min)(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        const int ca = toupper((unsigned char)a[i]), cb = toupper((unsigned char)b[i]);
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    return a.size() == b.size() ? 0 : a.size() < b.size() ? -1 : 1;
}

std::string base_name(const std::string& rel) {
    const size_t s = rel.rfind('/');
    return s == std::string::npos ? rel : rel.substr(s + 1);
}

// ---- The built image ----
struct Node {
    std::string name, rel;
    bool dir = false;
    uint64_t size = 0;
    uint32_t sector = 0;                 // table (directory) or data (file)
    uint32_t table_size = 0;             // directory: its table's bytes (whole sectors)
    std::vector<Node*> kids;             // directory: sorted by upper-cased name
};

class BuiltImage final : public File {
public:
    BuiltImage(std::vector<BuildEntry> entries, std::function<FilePtr(const std::string&)> open)
        : open_(std::move(open)) {
        root_.dir = true;
        std::map<std::string, Node*> dirs{{"", &root_}};
        std::sort(entries.begin(), entries.end(), [](const BuildEntry& a, const BuildEntry& b) { return a.rel < b.rel; });
        for (const BuildEntry& e : entries) {
            if (e.rel.empty() || (!e.dir && e.size >= (1ull << 32))) continue;
            Node* parent = ensure_dir(dirs, e.rel.substr(0, (std::min)(e.rel.size(), e.rel.rfind('/') == std::string::npos ? 0 : e.rel.rfind('/'))));
            if (e.dir) { ensure_dir(dirs, e.rel); continue; }
            nodes_.push_back(std::make_unique<Node>());
            Node* n = nodes_.back().get();
            n->name = base_name(e.rel);
            n->rel = e.rel;
            n->size = e.size;
            parent->kids.push_back(n);
        }
        // Directory tables from sector 33, breadth first, then file data.
        std::vector<Node*> order{&root_};
        for (size_t i = 0; i < order.size(); ++i) {
            Node* d = order[i];
            std::sort(d->kids.begin(), d->kids.end(), [](Node* a, Node* b) { return cmp_ci(a->name, b->name) < 0; });
            d->kids.erase(std::unique(d->kids.begin(), d->kids.end(),
                                      [](Node* a, Node* b) { return cmp_ci(a->name, b->name) == 0; }), d->kids.end());
            for (Node* k : d->kids) if (k->dir) order.push_back(k);
        }
        uint32_t next = 33;
        for (Node* d : order) {
            d->table_size = table_bytes(*d);
            d->sector = next;
            next += d->table_size / SECTOR;
        }
        meta_end_ = uint64_t(next) * SECTOR;
        uint64_t at = meta_end_;
        for (auto& n : nodes_) {
            if (n->dir) continue;
            n->sector = (uint32_t)(at / SECTOR);
            files_.push_back({at, n.get()});
            at += (n->size + SECTOR - 1) / SECTOR * SECTOR;
        }
        size_ = std::max<uint64_t>(at, meta_end_);
        // The metadata sectors.
        meta_.assign(meta_end_, 0);
        uint8_t* vd = meta_.data() + 32 * SECTOR;
        std::memcpy(vd, MAGIC, 20);
        std::memcpy(vd + 0x14, &root_.sector, 4);
        std::memcpy(vd + 0x18, &root_.table_size, 4);
        const uint64_t filetime = 126502560000000000ull;   // 2001-11-15 00:00 UTC
        std::memcpy(vd + 0x1C, &filetime, 8);
        std::memcpy(vd + 0x7EC, MAGIC, 20);
        for (Node* d : order) write_table(*d, meta_.data() + uint64_t(d->sector) * SECTOR);
        handles_.resize(files_.size());
    }

    uint64_t size() const override { return size_; }

    size_t read(uint64_t off, void* buf, size_t len) const override {
        if (off >= size_) return 0;
        len = (size_t)std::min<uint64_t>(len, size_ - off);
        uint8_t* out = static_cast<uint8_t*>(buf);
        size_t done = 0;
        while (done < len) {
            const uint64_t pos = off + done;
            size_t n = len - done;
            if (pos < meta_end_) {
                n = (size_t)std::min<uint64_t>(n, meta_end_ - pos);
                std::memcpy(out + done, meta_.data() + pos, n);
                done += n;
                continue;
            }
            // The file holding `pos` (or the padding after it).
            auto it = std::upper_bound(files_.begin(), files_.end(), pos,
                                       [](uint64_t p, const Extent& e) { return p < e.start; });
            if (it == files_.begin()) { std::memset(out + done, 0, n); done += n; continue; }
            --it;
            const uint64_t in = pos - it->start;
            const uint64_t span = (it->node->size + SECTOR - 1) / SECTOR * SECTOR;
            n = (size_t)std::min<uint64_t>(n, span - in);
            size_t got = 0;
            if (in < it->node->size) {
                const size_t want = (size_t)std::min<uint64_t>(n, it->node->size - in);
                if (FilePtr f = handle((size_t)(it - files_.begin()))) got = f->read(in, out + done, want);
            }
            std::memset(out + done + got, 0, n - got);   // padding, or a short read
            done += n;
        }
        return len;
    }

private:
    struct Extent { uint64_t start; Node* node; };

    static Node* ensure_dir_impl(std::map<std::string, Node*>& dirs, const std::string& rel,
                                 std::vector<std::unique_ptr<Node>>& nodes) {
        auto it = dirs.find(rel);
        if (it != dirs.end()) return it->second;
        const size_t s = rel.rfind('/');
        Node* parent = ensure_dir_impl(dirs, s == std::string::npos ? std::string() : rel.substr(0, s), nodes);
        nodes.push_back(std::make_unique<Node>());
        Node* d = nodes.back().get();
        d->dir = true;
        d->name = base_name(rel);
        d->rel = rel;
        parent->kids.push_back(d);
        dirs[rel] = d;
        return d;
    }
    Node* ensure_dir(std::map<std::string, Node*>& dirs, const std::string& rel) { return ensure_dir_impl(dirs, rel, nodes_); }

    static uint32_t entry_bytes(const Node& n) {
        return (uint32_t)((14 + std::min<size_t>(n.name.size(), 255) + 3) & ~size_t(3));
    }
    // Lay out the tree of kids[lo, hi) from `at`: pre-order, balanced, no
    // entry across a sector.  Returns the end; offsets into `pos`.
    static uint32_t layout(const Node& d, size_t lo, size_t hi, uint32_t at, std::vector<uint32_t>& pos) {
        if (lo >= hi) return at;
        const size_t mid = lo + (hi - lo) / 2;
        const uint32_t sz = entry_bytes(*d.kids[mid]);
        if (at / SECTOR != (at + sz - 1) / SECTOR) at = (at / SECTOR + 1) * SECTOR;
        pos[mid] = at;
        at = layout(d, lo, mid, at + sz, pos);
        return layout(d, mid + 1, hi, at, pos);
    }
    static uint32_t table_bytes(const Node& d) {
        std::vector<uint32_t> pos(d.kids.size());
        const uint32_t end = layout(d, 0, d.kids.size(), 0, pos);
        return std::max<uint32_t>(1, (end + SECTOR - 1) / SECTOR) * SECTOR;   // an empty folder: one 0xFF sector
    }
    static void write_table(const Node& d, uint8_t* t) {
        std::memset(t, 0xFF, d.table_size);
        std::vector<uint32_t> pos(d.kids.size());
        layout(d, 0, d.kids.size(), 0, pos);
        write_subtree(d, 0, d.kids.size(), pos, t);
    }
    // Writes kids[lo, hi); returns the subtree root's offset in dwords (0: none).
    static uint16_t write_subtree(const Node& d, size_t lo, size_t hi, const std::vector<uint32_t>& pos, uint8_t* t) {
        if (lo >= hi) return 0;
        const size_t mid = lo + (hi - lo) / 2;
        const Node& n = *d.kids[mid];
        const uint16_t left = write_subtree(d, lo, mid, pos, t);
        const uint16_t right = write_subtree(d, mid + 1, hi, pos, t);
        uint8_t* p = t + pos[mid];
        std::memcpy(p, &left, 2);
        std::memcpy(p + 2, &right, 2);
        const uint32_t sector = n.sector, size = n.dir ? n.table_size : (uint32_t)n.size;
        std::memcpy(p + 4, &sector, 4);
        std::memcpy(p + 8, &size, 4);
        p[12] = n.dir ? 0x10 : 0x20;     // directory / archive
        const size_t len = std::min<size_t>(n.name.size(), 255);
        p[13] = (uint8_t)len;
        std::memcpy(p + 14, n.name.data(), len);
        const size_t padded = entry_bytes(n);
        std::memset(p + 14 + len, 0xFF, padded - 14 - len);
        return (uint16_t)(pos[mid] / 4);
    }

    FilePtr handle(size_t i) const {
        std::lock_guard<std::mutex> lock(m_);
        if (!handles_[i]) handles_[i] = open_(files_[i].node->rel);
        return handles_[i];
    }

    std::function<FilePtr(const std::string&)> open_;
    Node root_;
    std::vector<std::unique_ptr<Node>> nodes_;
    std::vector<Extent> files_;            // by start
    std::vector<uint8_t> meta_;            // sectors 0 .. the last table
    uint64_t meta_end_ = 0, size_ = 0;
    mutable std::mutex m_;
    mutable std::vector<FilePtr> handles_;
};

bool has_default_xbe(const std::vector<TreeEntry>& tree, const std::string& dir) {
    for (const TreeEntry& t : tree) {
        if (t.dir) continue;
        const std::string want = dir.empty() ? "default.xbe" : dir + "/default.xbe";
        if (detail::iequals(t.rel, want)) return true;
    }
    return false;
}

std::string archive_root(const std::string& archive) {
    if (is_archive_path(archive)) return archive;
    return archive + std::string(ARCHIVE_DELIMITER);
}

std::string inner_join(const std::string& root, const std::string& rel) {
    if (rel.empty()) return root;
    if (root.size() >= 2 && root.compare(root.size() - 2, 2, "!/") == 0) return root + rel;
    return root + '/' + rel;
}

void find_in(const std::string& archive, int depth, Access access, bool loose, std::vector<std::string>& out) {
    std::string err;
    const std::string root = archive_root(archive);
    const std::vector<TreeEntry> tree = archive_tree(root, err, access);
    if (tree.empty()) return;
    if (has_default_xbe(tree, "")) { out.push_back(root); return; }
    // Game folders at the top ("Game/default.xbe", what an "HDD ready"
    // archive holds) that hold everything in the archive: those are its
    // titles, as a kernel would launch them.  Nothing else is opened: a disc
    // image's header, or a nested archive, may lie behind gigabytes of a
    // solid stream.
    {
        std::vector<std::string> top;
        for (const TreeEntry& t : tree) {
            if (t.dir) continue;
            const size_t s = t.rel.find('/');
            if (s != std::string::npos && t.rel.find('/', s + 1) == std::string::npos &&
                detail::iequals(t.rel.substr(s + 1), "default.xbe"))
                top.push_back(t.rel.substr(0, s));
        }
        auto in_top = [&](const std::string& rel) {
            for (const std::string& f : top)
                if (rel.size() > f.size() && rel.compare(0, f.size(), f) == 0 && rel[f.size()] == '/') return true;
            return false;
        };
        const bool all = !top.empty() && std::all_of(tree.begin(), tree.end(), [&](const TreeEntry& t) {
            return in_top(t.rel) || (t.dir && std::find(top.begin(), top.end(), t.rel) != top.end());
        });
        if (all) {
            std::sort(top.begin(), top.end());
            for (const std::string& f : top) out.push_back(inner_join(root, f));
            return;
        }
    }
    // Disc images, XDVDFS ones first.
    std::vector<std::string> xbox, other;
    for (const TreeEntry& t : tree) {
        if (t.dir || !is_image_extension(extension(t.rel)) || is_later_split_part(t.rel)) continue;
        const std::string p = inner_join(root, t.rel);
        FilePtr f = open(p, err, Access::Scan);
        uint64_t base;
        uint8_t head[FormatRegistry::HEAD_BYTES] = {};
        const size_t n = f ? f->read(0, head, sizeof head) : 0;
        const format_descriptor_t* wrapper = f ? FormatRegistry::instance().identify(head, n, f->size(), nullptr) : nullptr;
        const bool xbox_only = wrapper && wrapper->open;     // CCI, CSO: Xbox formats, whatever they hold
        (f && (xbox_only || find_xdvdfs(*f, base)) ? xbox : other).push_back(p);
    }
    std::sort(xbox.begin(), xbox.end());
    std::sort(other.begin(), other.end());
    out.insert(out.end(), xbox.begin(), xbox.end());
    // Game folders: a folder with default.xbe, none inside another one.
    std::vector<std::string> folders;
    for (const TreeEntry& t : tree) {
        if (t.dir || !detail::iequals(base_name(t.rel), "default.xbe")) continue;
        const size_t s = t.rel.rfind('/');
        folders.push_back(s == std::string::npos ? std::string() : t.rel.substr(0, s));
    }
    std::sort(folders.begin(), folders.end(), [](const std::string& a, const std::string& b) {
        const auto da = std::count(a.begin(), a.end(), '/'), db = std::count(b.begin(), b.end(), '/');
        return da != db ? da < db : a < b;
    });
    std::vector<std::string> taken;
    for (const std::string& f : folders) {
        bool nested = false;
        for (const std::string& t : taken) if (f.compare(0, t.size() + 1, t + '/') == 0) nested = true;
        if (nested) continue;
        taken.push_back(f);
        out.push_back(inner_join(root, f));
    }
    if (loose) {
        // XBEs in folders without a default.xbe, outside the game folders.
        std::vector<std::string> xbes;
        for (const TreeEntry& t : tree) {
            if (t.dir || extension(t.rel) != ".xbe" || detail::iequals(base_name(t.rel), "default.xbe")) continue;
            bool inside = false;
            for (const std::string& g : taken)
                if (g.empty() || t.rel.compare(0, g.size() + 1, g + '/') == 0) inside = true;
            if (!inside) xbes.push_back(inner_join(root, t.rel));
        }
        std::sort(xbes.begin(), xbes.end());
        out.insert(out.end(), xbes.begin(), xbes.end());
    }
    out.insert(out.end(), other.begin(), other.end());
    if (depth <= 0) return;
    std::vector<std::string> nested;
    for (const TreeEntry& t : tree)
        if (!t.dir && is_archive_extension(extension(t.rel))) nested.push_back(inner_join(root, t.rel));
    std::sort(nested.begin(), nested.end());
    for (const std::string& n : nested) find_in(n, depth - 1, access, loose, out);
}

} // namespace

const std::vector<DiscLayout>& disc_layouts() {
    // XISO, then the game partition of full dumps (redump and others).
    static const std::vector<DiscLayout> layouts = {
        {"XISO", "Xbox game partition alone", 0},
        {"XGD1 full dump", "Full dump of an XGD1 disc (game partition after the video partition)", 0x18300000ull},
        {"XGD2 full dump", "Full dump of an XGD2 disc", 0x0FD90000ull},
        {"XGD3 full dump", "Full dump of an XGD3 disc", 0x02080000ull},
    };
    return layouts;
}

const DiscLayout* find_layout(const File& f, uint64_t& base) {
    for (const DiscLayout& l : disc_layouts()) {
        if (l.locate) {
            if (l.locate(f, base)) return &l;
            continue;
        }
        // The XDVDFS volume descriptor (sector 32 of the volume), its magic
        // at both ends.
        uint8_t vd[SECTOR];
        if (!f.read_exact(l.xdvdfs_base + 32ull * SECTOR, vd, SECTOR)) continue;
        if (std::memcmp(vd, MAGIC, 20) != 0 || std::memcmp(vd + 0x7EC, MAGIC, 20) != 0) continue;
        base = l.xdvdfs_base;
        return &l;
    }
    return nullptr;
}

bool find_xdvdfs(const File& f, uint64_t& base) { return find_layout(f, base) != nullptr; }

FilePtr build_xdvdfs(std::vector<BuildEntry> entries, std::function<FilePtr(const std::string& rel)> open_file) {
    return std::make_shared<BuiltImage>(std::move(entries), std::move(open_file));
}

FilePtr build_xdvdfs_from_host(const std::string& dir, std::string& err) {
    std::vector<BuildEntry> entries;
    std::error_code ec;
    const fs::path root = u8path(dir);
    if (!fs::is_directory(root, ec)) { err = dir + " is not a folder"; return nullptr; }
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        BuildEntry b;
        b.rel = u8str(fs::relative(it->path(), root, e2));
        for (char& c : b.rel) if (c == '\\') c = '/';
        b.dir = it->is_directory(e2);
        b.size = b.dir ? 0 : (uint64_t)it->file_size(e2);
        entries.push_back(std::move(b));
    }
    return build_xdvdfs(std::move(entries), [root](const std::string& rel) -> FilePtr {
        return HostFile::open(u8str(root / u8path(rel)));
    });
}

std::vector<std::string> find_mountables(const std::string& archive, int max_depth, Access access, bool loose_xbes) {
    std::vector<std::string> out;
    find_in(archive, max_depth, access, loose_xbes, out);
    return out;
}

bool open_disc(const std::string& path, Disc& out, std::string& err, Access access) {
    out = {};
    // A folder: on the host, or in an archive.
    if (!is_archive_path(path)) {
        std::error_code ec;
        if (fs::is_directory(u8path(path), ec)) {
            out.image = build_xdvdfs_from_host(path, err);
            if (!out.image) return false;
            out.source = path;
            out.built = out.xdvdfs = true;
            return true;
        }
    } else if (is_directory(path, access)) {
        // An archive root, or a folder in one: the game folder there, else
        // the first disc inside.
        std::vector<TreeEntry> tree = archive_tree(path, err, access);
        if (tree.empty() && !err.empty()) return false;
        // (A folder with neither is still a disc: the image of that folder.)
        if (!has_default_xbe(tree, "")) {
            const std::vector<std::string> m = find_mountables(path, 4, access);
            if (!m.empty() && m[0] != path && m[0] != archive_root(path)) return open_disc(m[0], out, err, access);
            if (m.empty() && !parse_path(path).archive_path.empty() && tree.empty()) {
                err = "nothing in " + path;
                return false;
            }
            if (m.empty() && parse_path(path).archive_path.empty()) {
                err = "no Xbox disc or game folder in " + filename(parse_path(path).real_path);
                return false;
            }
        }
        std::vector<BuildEntry> entries;
        for (TreeEntry& t : tree) entries.push_back({std::move(t.rel), t.dir, t.size});
        const std::string root = path;
        out.image = build_xdvdfs(std::move(entries), [root, access](const std::string& rel) -> FilePtr {
            std::string e;
            return open(inner_join(root, rel), e, access);
        });
        out.source = path;
        out.built = out.xdvdfs = true;
        return true;
    }
    // An archive file: the disc in it.
    if (is_archive_extension(extension(path))) {
        const std::vector<std::string> m = find_mountables(path, 4, access);
        if (m.empty()) {
            if (exists(path)) { err = "no Xbox disc or game folder in " + filename(path); return false; }
            err = "cannot open " + path;
            return false;
        }
        return open_disc(m[0], out, err, access);
    }
    // A disc image.  A later part of a split image (format_registry.hpp's
    // split_parts) stands for the whole image: open its first part.
    std::string stem, ext;
    int part = 0;
    if (split_part_name(path, stem, part, ext) && part > 1) {
        const std::string first = stem + ".1" + ext;
        if (exists(first)) return open_disc(first, out, err, access);
    }
    out.image = open(path, err, access);
    if (!out.image) return false;
    // An image wrapper (CCI, CSO, ...) reads the plain image it holds.
    const bool split = part == 1;
    FilePtr plain = open_image(out.image, [&](int n) -> FilePtr {
        if (!split) return nullptr;
        const std::string p = stem + "." + std::to_string(n) + ext;
        if (!exists(p)) return nullptr;
        std::string e;
        return open(p, e, access);
    }, err);
    if (!plain) { err = filename(path) + ": " + err; return false; }
    out.image = std::move(plain);
    out.source = path;
    out.layout = find_layout(*out.image, out.xdvdfs_base);
    out.xdvdfs = out.layout != nullptr;
    return true;
}

} // namespace vfs
