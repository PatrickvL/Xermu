// media/disc.cpp — discs from VFS paths, and XDVDFS images built from folders
// (see disc.hpp).
//
// The XDVDFS layout written (xboxdevwiki "XDVDFS", as xiso.hpp reads it):
// 2048-byte sectors; the volume descriptor at sector 32 begins and ends
// (0x7EC) with "MICROSOFT*XBOX*MEDIA", root table sector at 0x14, its size
// at 0x18, a FILETIME at 0x1C.  A directory table is a binary search tree of
// 4-byte aligned entries (u16 left, u16 right in dwords from the table
// start, u32 sector, u32 size, u8 attributes, u8 name length, name), sorted
// by upper-cased name; no entry crosses a sector, unused bytes are 0xFF.
// The entries are stored in that order too (see layout).
#include "systems/microsoft/xbox/media/disc.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>

namespace fs = std::filesystem;

namespace systems::inline microsoft::xbox::media {

using namespace vfs;

namespace {

// The Xbox formats, registered with every program that opens discs.
[[maybe_unused]] const bool g_registered = (register_formats(), true);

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

// A path as XDVDFS compares it: without case.
std::string fold_case(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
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
    size_t entry = SIZE_MAX;             // file: its index in the entries
};

class BuiltImage final : public File {
public:
    // The files' data in path order, or (`sorted` false) in the entries' order.
    BuiltImage(std::vector<BuildEntry> entries, std::function<FilePtr(const std::string&)> open, bool sorted = true)
        : open_(std::move(open)) {
        root_.dir = true;
        std::map<std::string, Node*> dirs{{"", &root_}};
        if (sorted)   // (stable: of a path listed twice, the first stays first)
            std::stable_sort(entries.begin(), entries.end(), [](const BuildEntry& a, const BuildEntry& b) { return a.rel < b.rel; });
        std::set<std::string> files;   // a file listed twice is one: the first (as vfs finds it)
        for (size_t i = 0; i < entries.size(); ++i) {
            const BuildEntry& e = entries[i];
            if (e.rel.empty() || (!e.dir && e.size >= (1ull << 32))) continue;
            Node* parent = ensure_dir(dirs, e.rel.substr(0, (std::min)(e.rel.size(), e.rel.rfind('/') == std::string::npos ? 0 : e.rel.rfind('/'))));
            if (e.dir) { ensure_dir(dirs, e.rel); continue; }
            if (!files.insert(e.rel).second) continue;
            nodes_.push_back(std::make_unique<Node>());
            Node* n = nodes_.back().get();
            n->name = base_name(e.rel);
            n->rel = e.rel;
            n->size = e.size;
            n->entry = i;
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

    XdvdfsPlan plan(size_t entries) const {
        XdvdfsPlan p;
        p.meta = meta_;
        p.size = size_;
        p.start.assign(entries, XdvdfsPlan::NONE);
        for (const Extent& e : files_)
            if (e.node->entry < entries) p.start[e.node->entry] = e.start;
        return p;
    }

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

    // `dirs` by folded path: a folder spelled two ways in the members'
    // paths ("MAPS/a", "maps/b") is one, named as first seen.
    static Node* ensure_dir_impl(std::map<std::string, Node*>& dirs, const std::string& rel,
                                 std::vector<std::unique_ptr<Node>>& nodes) {
        auto it = dirs.find(fold_case(rel));
        if (it != dirs.end()) return it->second;
        const size_t s = rel.rfind('/');
        Node* parent = ensure_dir_impl(dirs, s == std::string::npos ? std::string() : rel.substr(0, s), nodes);
        nodes.push_back(std::make_unique<Node>());
        Node* d = nodes.back().get();
        d->dir = true;
        d->name = base_name(rel);
        d->rel = rel;
        parent->kids.push_back(d);
        dirs[fold_case(rel)] = d;
        return d;
    }
    Node* ensure_dir(std::map<std::string, Node*>& dirs, const std::string& rel) { return ensure_dir_impl(dirs, rel, nodes_); }

    static uint32_t entry_bytes(const Node& n) {
        return (uint32_t)((14 + std::min<size_t>(n.name.size(), 255) + 3) & ~size_t(3));
    }
    // The table holds the entries in name order, none across a sector: a
    // disc lists a directory in table order, so a built image lists sorted.
    // The tree is a chain, each entry the right child of the one before it:
    // the retail kernel's search refuses (DISK_CORRUPT) a child stored before
    // its parent, so with sorted entries no entry can have a left child.
    // Offsets into `pos`; returns the end.
    static uint32_t layout(const Node& d, std::vector<uint32_t>& pos) {
        uint32_t at = 0;
        for (size_t i = 0; i < d.kids.size(); ++i) {
            const uint32_t sz = entry_bytes(*d.kids[i]);
            if (at / SECTOR != (at + sz - 1) / SECTOR) at = (at / SECTOR + 1) * SECTOR;
            pos[i] = at;
            at += sz;
        }
        return at;
    }
    static uint32_t table_bytes(const Node& d) {
        std::vector<uint32_t> pos(d.kids.size());
        const uint32_t end = layout(d, pos);
        return std::max<uint32_t>(1, (end + SECTOR - 1) / SECTOR) * SECTOR;   // an empty folder: one 0xFF sector
    }
    static void write_table(const Node& d, uint8_t* t) {
        std::memset(t, 0xFF, d.table_size);
        std::vector<uint32_t> pos(d.kids.size());
        layout(d, pos);
        for (size_t i = 0; i < d.kids.size(); ++i) {
            const Node& n = *d.kids[i];
            uint8_t* p = t + pos[i];
            const uint16_t left = 0, right = i + 1 < d.kids.size() ? (uint16_t)(pos[i + 1] / 4) : 0;
            std::memcpy(p, &left, 2);
            std::memcpy(p + 2, &right, 2);
            const uint32_t sector = n.sector, size = n.dir ? n.table_size : (uint32_t)n.size;
            std::memcpy(p + 4, &sector, 4);
            std::memcpy(p + 8, &size, 4);
            p[12] = n.dir ? 0x10 : 0x20;     // directory / archive
            const size_t len = std::min<size_t>(n.name.size(), 255);
            p[13] = (uint8_t)len;
            std::memcpy(p + 14, n.name.data(), len);
            std::memset(p + 14 + len, 0xFF, entry_bytes(n) - 14 - len);
        }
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

namespace {

// check_xdvdfs_entries one entry at a time.
class EntryCheck {
public:
    // False with `err` when XDVDFS cannot hold `e` beside the entries before.
    bool add(const BuildEntry& e, std::string& err) {
        if (e.rel.empty()) return true;
        if (!e.dir) {   // a later copy of a file: one file, the first (as vfs finds it), checked already
            auto it = names_.find(fold_case(e.rel));
            if (it != names_.end() && !it->second.second && it->second.first == e.rel) return true;
        }
        for (size_t s = e.rel.find('/'); s != std::string::npos; s = e.rel.find('/', s + 1))
            if (!name(e.rel.substr(0, s), true, err)) return false;
        if (!e.dir && e.size == ~uint64_t(0)) { err = e.rel + ": its size is not in the archive"; return false; }
        if (!e.dir && e.size >= (1ull << 32)) { err = e.rel + ": 4 GiB or more, more than a file on an Xbox disc holds"; return false; }
        return name(e.rel, e.dir, err);
    }

private:
    // Each path and every folder above it, folded: its spelling, a file or
    // not.  A folder spelled two ways is one (BuiltImage merges them); a
    // file listed twice under one path is one (the first, as vfs finds it).
    bool name(const std::string& rel, bool dir, std::string& err) {
        auto [it, fresh] = names_.emplace(fold_case(rel), std::make_pair(rel, dir));
        if (fresh || (dir && it->second.second) || (!dir && !it->second.second && it->second.first == rel)) return true;
        err = rel + (it->second.second != dir ? ": a file and a folder of one name"
                                              : ": its name differs from " + it->second.first +
                                                    "'s only in case (one name on an Xbox disc)");
        return false;
    }
    std::map<std::string, std::pair<std::string, bool>> names_;
};

} // namespace

bool check_xdvdfs_entries(const std::vector<BuildEntry>& entries, std::string& err) {
    EntryCheck c;
    for (const BuildEntry& e : entries)
        if (!c.add(e, err)) return false;
    return true;
}

FilePtr build_xdvdfs(std::vector<BuildEntry> entries, std::function<FilePtr(const std::string& rel)> open_file,
                     std::string& err, std::vector<std::string>* left_out) {
    if (left_out) {
        // Those XDVDFS cannot hold are left out; `err` names the first.
        EntryCheck c;
        std::vector<BuildEntry> kept;
        std::string why;
        for (BuildEntry& e : entries) {
            if (c.add(e, why)) { kept.push_back(std::move(e)); continue; }
            if (err.empty()) err = why;
            left_out->push_back(e.rel);
        }
        entries = std::move(kept);
    } else if (!check_xdvdfs_entries(entries, err)) {
        return nullptr;
    }
    return std::make_shared<BuiltImage>(std::move(entries), std::move(open_file));
}
XdvdfsPlan plan_xdvdfs(std::vector<BuildEntry> entries) {
    const size_t n = entries.size();
    return BuiltImage(std::move(entries), nullptr, /*sorted=*/false).plan(n);
}

FilePtr build_xdvdfs_from_host(const std::string& dir, std::string& err, std::vector<std::string>* left_out) {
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
        if (!e2 && !b.dir) b.size = (uint64_t)it->file_size(e2);
        if (e2) continue;   // what cannot be read (a dangling link): left out
        entries.push_back(std::move(b));
    }
    return build_xdvdfs(std::move(entries), [root](const std::string& rel) -> FilePtr {
        return HostFile::open(u8str(root / u8path(rel)));
    }, err, left_out);
}

FilePtr open_disc_image(const std::string& path, std::string& err) {
    Disc d;
    return open_disc(path, d, err) ? d.image : nullptr;
}

// An XBE directly in the folder `tree` lists (a dashboard's xboxdash.xbe
// with its data beside it): the folder is a game folder.
static bool has_top_level_xbe(const std::vector<TreeEntry>& tree) {
    for (const TreeEntry& t : tree)
        if (!t.dir && t.rel.find('/') == std::string::npos && extension(t.rel) == ".xbe") return true;
    return false;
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
        const std::vector<std::string> m = find_launch_files(path, 4, access);
        if (!m.empty() && m[0] != path) return open_disc(m[0], out, err, access);
        if (m.empty() && !parse_path(path).archive_path.empty() && tree.empty()) {
            err = "nothing in " + path;
            return false;
        }
        if (m.empty() && parse_path(path).archive_path.empty() && !has_top_level_xbe(tree)) {
            err = "no Xbox disc or game folder in " + filename(parse_path(path).real_path);
            return false;
        }
        std::vector<BuildEntry> entries;
        for (TreeEntry& t : tree) entries.push_back({std::move(t.rel), t.dir, t.size});
        const std::string root = path;
        out.image = build_xdvdfs(std::move(entries), [root, access](const std::string& rel) -> FilePtr {
            std::string e;
            return open(join_path(root, rel), e, access);
        }, err);
        if (!out.image) return false;
        out.source = path;
        out.built = out.xdvdfs = true;
        return true;
    }
    // An archive file: the disc in it.
    if (is_archive_extension(extension(path))) {
        const std::vector<std::string> m = find_launch_files(path, 4, access);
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

} // namespace systems::xbox::media
