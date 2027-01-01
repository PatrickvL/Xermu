#pragma once
// ---------------------------------------------------------------------------
// xiso.hpp — read-only access to an XDVDFS disc image (XISO) on the host,
// for the HLE file system (D: = \Device\CdRom0 served from the image) and
// the frontend (a title's XBE and certificate from an image).
//
// On-disc format (public, xboxdevwiki "XDVDFS"): 2048-byte sectors; the
// volume descriptor at sector 32 of the XDVDFS partition begins and ends
// (at 0x7EC) with "MICROSOFT*XBOX*MEDIA" and holds the root directory's
// sector (0x14) and size (0x18) and the volume's FILETIME (0x1C).  A
// directory is a binary search tree of 4-byte aligned entries:
//   u16 left, u16 right (subtree offsets in dwords from the table start, 0 = none),
//   u32 first sector, u32 size, u8 attributes, u8 name length, name
// sorted by upper-cased name; an entry never crosses a sector and unused
// bytes are 0xFF.  The partition starts at byte 0 of an XISO, later in a
// full disc dump (after the video partition).
//
// The image is a vfs::File: a host file, a member of an archive (nested to
// any depth, "a.7z!/b.iso"), or an image built from a game folder on the
// host or in an archive (media/disc.hpp).
// ---------------------------------------------------------------------------
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "systems/microsoft/xbox/media/disc.hpp"

namespace xbe {

class XisoImage {
public:
    static constexpr uint32_t SECTOR = 2048;
    static constexpr uint8_t ATTR_DIRECTORY = 0x10;

    struct Entry {
        uint32_t sector = 0, size = 0;
        uint8_t  attributes = 0;
        uint64_t at = 0;    // where its directory entry is, in bytes from the partition start
        bool     dir = false;
        std::string name;
    };

    XisoImage() = default;
    XisoImage(const XisoImage&) = delete;
    XisoImage& operator=(const XisoImage&) = delete;

    // Open the disc `path` names (systems::xbox::media::open_disc: an image, an archive, a
    // game folder) and find its XDVDFS volume.  False (with `err`) if it
    // cannot be read or holds no XDVDFS volume.
    bool open(const std::string& path, std::string& err, vfs::Access access = vfs::Access::Random) {
        systems::xbox::media::Disc d;
        if (!systems::xbox::media::open_disc(path, d, err, access)) return false;
        const bool ok = open(d.image, path, err);
        if (ok) source_ = d.source;
        return ok;
    }
    // The XDVDFS volume in `image` (named `path`).
    bool open(vfs::FilePtr image, const std::string& path, std::string& err) {
        file_.reset();
        source_ = path;
        uint64_t b = 0;
        if (!image || !systems::xbox::media::find_xdvdfs(*image, b)) {
            err = "no XDVDFS volume (not an Xbox disc image)";
            return false;
        }
        uint8_t vd[SECTOR];
        if (!image->read_exact(b + 32ull * SECTOR, vd, SECTOR)) { err = "cannot read the volume descriptor"; return false; }
        file_ = std::move(image);
        base_ = b;
        memcpy(&root_.sector, vd + 0x14, 4);
        memcpy(&root_.size, vd + 0x18, 4);
        memcpy(&timestamp_, vd + 0x1C, 8);
        root_.dir = true;
        root_.attributes = ATTR_DIRECTORY;
        path_ = path;
        return true;
    }

    // Quick test: does `path` hold an XDVDFS volume?  (Archives and
    // folders are read in scan mode: nothing decoded to the cache.)
    static bool is_xiso(const std::string& path) {
        XisoImage x;
        std::string err;
        return x.open(path, err, vfs::Access::Scan);
    }

    // The image (for the DVD drive), and the image file or folder chosen.
    const vfs::FilePtr& file() const { return file_; }
    const std::string& source() const { return source_; }

    const std::string& path() const { return path_; }
    const Entry& root() const { return root_; }
    uint64_t timestamp() const { return timestamp_; }       // FILETIME
    uint64_t partition_base() const { return base_; }

    // The entry at `rel` ('\' or '/' separated, case-insensitive; "" is the
    // root directory).  False if a component is missing or not a directory.
    // `visited` (if given) gets the sectors of the directory entries the
    // search reads, in order (all of a table's sectors when a name is not
    // where the sort order puts it), also when the search fails.
    bool lookup(const std::string& rel, Entry& out, std::vector<uint32_t>* visited = nullptr) const {
        Entry cur = root_;
        size_t pos = 0;
        while (pos <= rel.size()) {
            size_t end = rel.find_first_of("\\/", pos);
            if (end == std::string::npos) end = rel.size();
            const std::string comp = rel.substr(pos, end - pos);
            pos = end + 1;
            if (comp.empty() || comp == ".") continue;
            if (!cur.dir) return false;
            if (!find_in(cur, comp, cur, visited)) {
                // Not where the sort order puts it (an image whose tree
                // sorts differently, or stores a child before its parent):
                // look through the whole directory.
                if (visited)
                    for (uint32_t i = 0; i < (cur.size + SECTOR - 1) / SECTOR; ++i) visited->push_back(cur.sector + i);
                const std::vector<Entry> all = list(cur);
                auto it = std::find_if(all.begin(), all.end(), [&](const Entry& e) { return cmp_ci(e.name, comp) == 0; });
                if (it == all.end()) return false;
                cur = *it;
            }
        }
        out = cur;
        return true;
    }

    // A directory's entries in the order they are stored in its table, not
    // the tree's name order: the retail kernel enumerates a directory so
    // (NtQueryDirectoryFile on a disc whose table holds its entries out of
    // name order returns them in table order).  Padding ends a sector.
    std::vector<Entry> list(const Entry& dir) const {
        std::vector<Entry> out;
        if (!dir.dir || !dir.size) return out;
        std::vector<uint8_t> table;
        if (!read_table(dir, table)) return out;
        for (size_t off = 0; off < table.size() && out.size() < 65536; ) {
            Entry e;
            uint16_t l, r;
            if (!entry_at(table, off, e, l, r)) { off = (off / SECTOR + 1) * SECTOR; continue; }
            e.at = uint64_t(dir.sector) * SECTOR + off;
            out.push_back(e);
            off += (14 + e.name.size() + 3) & ~size_t(3);
        }
        return out;
    }

    // Read up to `len` bytes of file `f` at `off`; returns the bytes read.
    size_t read(const Entry& f, uint64_t off, void* buf, size_t len) const {
        if (off >= f.size) return 0;
        len = (size_t)std::min<uint64_t>(len, f.size - off);
        if (!file_) return 0;
        return file_->read(base_ + uint64_t(f.sector) * SECTOR + off, buf, len);
    }

private:
    static constexpr const char* MAGIC = "MICROSOFT*XBOX*MEDIA";

    static int cmp_ci(const std::string& a, const std::string& b) {
        const size_t n = std::min(a.size(), b.size());
        for (size_t i = 0; i < n; ++i) {
            const int ca = toupper((unsigned char)a[i]), cb = toupper((unsigned char)b[i]);
            if (ca != cb) return ca < cb ? -1 : 1;
        }
        return a.size() == b.size() ? 0 : a.size() < b.size() ? -1 : 1;
    }

    bool read_raw(uint64_t off, void* buf, size_t len) const {
        return file_ && file_->read_exact(base_ + off, buf, len);
    }
    bool read_table(const Entry& dir, std::vector<uint8_t>& table) const {
        if (dir.size > (64u << 20)) return false;            // no real directory is that large
        table.resize(dir.size);
        return read_raw(uint64_t(dir.sector) * SECTOR, table.data(), table.size());
    }
    // The entry at byte `off` of a table; false past its end or on padding.
    static bool entry_at(const std::vector<uint8_t>& t, size_t off, Entry& e, uint16_t& left, uint16_t& right) {
        if (off + 14 > t.size()) return false;
        const uint8_t* p = t.data() + off;
        memcpy(&left, p, 2);
        memcpy(&right, p + 2, 2);
        if (left == 0xFFFF && right == 0xFFFF) return false;
        memcpy(&e.sector, p + 4, 4);
        memcpy(&e.size, p + 8, 4);
        e.attributes = p[12];
        const size_t len = p[13];
        if (!len || off + 14 + len > t.size()) return false;
        e.name.assign(reinterpret_cast<const char*>(p + 14), len);
        e.dir = (e.attributes & ATTR_DIRECTORY) != 0;
        return true;
    }
    bool find_in(const Entry& dir, const std::string& name, Entry& out, std::vector<uint32_t>* visited = nullptr) const {
        std::vector<uint8_t> t;
        if (!dir.size || !read_table(dir, t)) return false;
        // A child stored before its parent ends the walk (the retail kernel
        // refuses it with DISK_CORRUPT), which also bounds it.
        for (size_t off = 0;;) {
            Entry e;
            uint16_t l, r;
            if (visited && off < t.size()) visited->push_back(dir.sector + uint32_t(off / SECTOR));
            if (!entry_at(t, off, e, l, r)) return false;
            const int c = cmp_ci(name, e.name);
            if (c == 0) { out = e; out.at = uint64_t(dir.sector) * SECTOR + off; return true; }
            const uint16_t next = c < 0 ? l : r;
            if (size_t(next) * 4 <= off) return false;
            off = size_t(next) * 4;
        }
    }
    vfs::FilePtr file_;
    std::string source_;
    uint64_t base_ = 0;
    uint64_t timestamp_ = 0;
    Entry root_;
    std::string path_;
};

// Save states: an entry an open file holds (HleFs::Handle::img).
template<class Ar> void state(Ar& ar, XisoImage::Entry& e) { ar(e.sector, e.size, e.attributes, e.at, e.dir, e.name); }

} // namespace xbe
