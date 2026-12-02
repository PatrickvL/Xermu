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

namespace xbe {

class XisoImage {
public:
    static constexpr uint32_t SECTOR = 2048;
    static constexpr uint8_t ATTR_DIRECTORY = 0x10;

    struct Entry {
        uint32_t sector = 0, size = 0;
        uint8_t  attributes = 0;
        bool     dir = false;
        std::string name;
    };

    XisoImage() = default;
    ~XisoImage() { if (fp_) fclose(fp_); }
    XisoImage(const XisoImage&) = delete;
    XisoImage& operator=(const XisoImage&) = delete;

    // Open `path` and find its XDVDFS volume.  False (with `err`) if the
    // file cannot be read or holds no XDVDFS volume.
    bool open(const std::string& path, std::string& err) {
        if (fp_) { fclose(fp_); fp_ = nullptr; }
        fp_ = fopen(path.c_str(), "rb");
        if (!fp_) { err = "cannot open the file"; return false; }
        // XISO, then the game partition of full dumps (redump and others).
        static const uint64_t bases[] = { 0, 0x18300000ull, 0x0FD90000ull, 0x02080000ull };
        for (uint64_t b : bases) {
            uint8_t vd[SECTOR];
            base_ = b;
            if (!read_raw(32ull * SECTOR, vd, SECTOR)) continue;
            if (memcmp(vd, MAGIC, 20) != 0 || memcmp(vd + 0x7EC, MAGIC, 20) != 0) continue;
            memcpy(&root_.sector, vd + 0x14, 4);
            memcpy(&root_.size, vd + 0x18, 4);
            memcpy(&timestamp_, vd + 0x1C, 8);
            root_.dir = true;
            root_.attributes = ATTR_DIRECTORY;
            path_ = path;
            return true;
        }
        fclose(fp_);
        fp_ = nullptr;
        err = "no XDVDFS volume (not an Xbox disc image)";
        return false;
    }

    // Quick test: does `path` hold an XDVDFS volume?
    static bool is_xiso(const std::string& path) {
        XisoImage x;
        std::string err;
        return x.open(path, err);
    }

    const std::string& path() const { return path_; }
    const Entry& root() const { return root_; }
    uint64_t timestamp() const { return timestamp_; }       // FILETIME
    uint64_t partition_base() const { return base_; }

    // The entry at `rel` ('\' or '/' separated, case-insensitive; "" is the
    // root directory).  False if a component is missing or not a directory.
    bool lookup(const std::string& rel, Entry& out) const {
        Entry cur = root_;
        size_t pos = 0;
        while (pos <= rel.size()) {
            size_t end = rel.find_first_of("\\/", pos);
            if (end == std::string::npos) end = rel.size();
            const std::string comp = rel.substr(pos, end - pos);
            pos = end + 1;
            if (comp.empty() || comp == ".") continue;
            if (!cur.dir) return false;
            if (!find_in(cur, comp, cur)) {
                // Not where the sort order puts it (an image whose tree
                // sorts differently): look through the whole directory.
                const std::vector<Entry> all = list(cur);
                auto it = std::find_if(all.begin(), all.end(), [&](const Entry& e) { return cmp_ci(e.name, comp) == 0; });
                if (it == all.end()) return false;
                cur = *it;
            }
        }
        out = cur;
        return true;
    }

    // A directory's entries, in name order.
    std::vector<Entry> list(const Entry& dir) const {
        std::vector<Entry> out;
        if (!dir.dir || !dir.size) return out;
        std::vector<uint8_t> table;
        if (!read_table(dir, table)) return out;
        walk(table, 0, out, 0);
        return out;
    }

    // Read up to `len` bytes of file `f` at `off`; returns the bytes read.
    size_t read(const Entry& f, uint64_t off, void* buf, size_t len) const {
        if (off >= f.size) return 0;
        len = (size_t)std::min<uint64_t>(len, f.size - off);
        std::lock_guard<std::mutex> lock(m_);
        if (!seek(base_ + uint64_t(f.sector) * SECTOR + off)) return 0;
        return fread(buf, 1, len, fp_);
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

    bool seek(uint64_t pos) const {
#ifdef _WIN32
        return _fseeki64(fp_, (long long)pos, SEEK_SET) == 0;
#else
        return fseeko(fp_, (off_t)pos, SEEK_SET) == 0;
#endif
    }
    bool read_raw(uint64_t off, void* buf, size_t len) const {
        std::lock_guard<std::mutex> lock(m_);
        return seek(base_ + off) && fread(buf, 1, len, fp_) == len;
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
    bool find_in(const Entry& dir, const std::string& name, Entry& out) const {
        std::vector<uint8_t> t;
        if (!dir.size || !read_table(dir, t)) return false;
        size_t off = 0;
        for (int depth = 0; depth < 256; ++depth) {
            Entry e;
            uint16_t l, r;
            if (!entry_at(t, off, e, l, r)) return false;
            const int c = cmp_ci(name, e.name);
            if (c == 0) { out = e; return true; }
            const uint16_t next = c < 0 ? l : r;
            if (!next) return false;
            off = size_t(next) * 4;
        }
        return false;
    }
    static void walk(const std::vector<uint8_t>& t, size_t off, std::vector<Entry>& out, int depth) {
        Entry e;
        uint16_t l, r;
        if (depth > 256 || out.size() > 65536 || !entry_at(t, off, e, l, r)) return;
        if (l) walk(t, size_t(l) * 4, out, depth + 1);
        out.push_back(e);
        if (r) walk(t, size_t(r) * 4, out, depth + 1);
    }

    FILE* fp_ = nullptr;
    mutable std::mutex m_;
    uint64_t base_ = 0;
    uint64_t timestamp_ = 0;
    Entry root_;
    std::string path_;
};

} // namespace xbe
