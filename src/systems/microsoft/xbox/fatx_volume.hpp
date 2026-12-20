#pragma once
// fatx_volume.hpp — adds files and folders to a FATX volume on a disk
// (vfs::BlockDisk: a disk image's partition, in memory or a qcow2 file):
// the superblock's cluster size, a FAT16 table under 65525 clusters (else
// FAT32) after the 4 KiB superblock, padded to 4 KiB, then the clusters,
// the root folder at cluster 1.  64-byte directory entries: name length
// (0x00 / 0xFF end the folder, 0xE5 a deleted entry), attributes, 42 name
// bytes, first cluster, size, zero timestamps.  New data takes contiguous
// clusters after the last used one (a fresh or lightly used volume).  The
// FAT is held in memory; each change writes data first, then the FAT, then
// the directory entry.
#include "vfs/file.hpp"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace systems::inline microsoft::xbox {

class FatxVolume {
public:
    static constexpr uint32_t ROOT = 1;
    static constexpr uint8_t ATTR_DIRECTORY = 0x10, ATTR_ARCHIVE = 0x20;
    static constexpr size_t MAX_NAME = 42;
    struct Entry {
        uint8_t attr = 0;
        uint32_t first = 0, size = 0;
    };

    // The volume of `bytes` at `base` on `disk`; false when it holds no
    // FATX superblock.
    bool open(vfs::BlockDisk& disk, uint64_t base, uint64_t bytes) {
        uint32_t sb[3];
        if (bytes < 0x2000 || !disk.read_exact(base, sb, sizeof sb)) return false;
        const uint32_t spc = sb[2];
        if (sb[0] != 0x58544146u || !spc || (spc & (spc - 1)) || spc > 1024) return false;
        disk_ = &disk;
        base_ = base;
        cluster_ = spc * 512;
        clusters_ = uint32_t((bytes - 0x1000) / cluster_);
        fat32_ = clusters_ >= 65525;
        const uint64_t fat_bytes = (uint64_t(clusters_) * (fat32_ ? 4 : 2) + 0xFFF) & ~0xFFFull;
        data_ = 0x1000 + fat_bytes;
        if (data_ + uint64_t(clusters_) * cluster_ > bytes) clusters_ = uint32_t((bytes - data_) / cluster_);
        fat_.resize(size_t(clusters_ + 1) * (fat32_ ? 4 : 2));
        if (!disk.read_exact(base + 0x1000, fat_.data(), fat_.size())) return false;
        buf_.resize(cluster_);
        next_ = 2;
        for (uint32_t c = clusters_; c >= 2; --c)
            if (fat(c)) { next_ = c + 1; break; }
        return true;
    }
    uint32_t cluster_size() const { return cluster_; }

    // The entry named `name` (case-insensitive) in the folder at `dir`:
    // false when there is none.
    bool find(uint32_t dir, const std::string& name, Entry* out = nullptr) {
        for (uint32_t c = dir; valid(c); c = fat(c)) {
            if (!load(c)) return false;
            for (uint32_t i = 0; i < cluster_; i += 64) {
                const uint8_t* e = &buf_[i];
                if (e[0] == 0x00 || e[0] == 0xFF) return false;
                if (e[0] == 0xE5 || e[0] != name.size()) continue;
                bool same = true;
                for (size_t k = 0; k < name.size() && same; ++k) same = lower(char(e[2 + k])) == lower(name[k]);
                if (!same) continue;
                if (out) {
                    out->attr = e[1];
                    memcpy(&out->first, e + 44, 4);
                    memcpy(&out->size, e + 48, 4);
                }
                return true;
            }
        }
        return false;
    }
    // The disk offset of cluster `c`.
    uint64_t cluster_offset(uint32_t c) const { return base_ + data_ + uint64_t(c - 1) * cluster_; }

    // The folder `name` in `dir`, made when missing; 0 when it cannot be.
    uint32_t make_dir(uint32_t dir, const std::string& name) {
        if (Entry e; find(dir, name, &e)) return (e.attr & ATTR_DIRECTORY) ? e.first : 0;
        const uint32_t c = alloc(1);
        return c && empty_dir(c) && write_fat() && add_entry(dir, name, ATTR_DIRECTORY, c, 0) ? c : 0;
    }

    // A file of `size` bytes in `dir`, filled by `read(dst, offset, len)`
    // (false on a read error) and written to its clusters.  False when it
    // exists, does not fit or cannot be read or written.
    template <typename Read>
    bool add_file(uint32_t dir, const std::string& name, uint64_t size, Read&& read) {
        if (size > 0xFFFFFFFFu || find(dir, name)) return false;
        const uint32_t count = uint32_t((size + cluster_ - 1) / cluster_);
        const uint32_t first = count ? alloc(count) : 0;
        if (count && !first) return false;
        constexpr uint64_t STEP = 1u << 20;
        std::vector<uint8_t> chunk(size_t(size < STEP ? size : STEP));
        for (uint64_t off = 0; off < size; off += STEP) {
            const size_t n = size_t(size - off < STEP ? size - off : STEP);
            if (!read(chunk.data(), off, n) || !disk_->write(cluster_offset(first) + off, chunk.data(), n)) return false;
        }
        return write_fat() && add_entry(dir, name, ATTR_ARCHIVE, first, uint32_t(size));
    }

private:
    vfs::BlockDisk* disk_ = nullptr;
    uint64_t base_ = 0, data_ = 0;
    uint32_t cluster_ = 0, clusters_ = 0, next_ = 2;
    bool fat32_ = false;
    std::vector<uint8_t> fat_, buf_;   // the FAT; one cluster
    size_t fat_lo_ = SIZE_MAX, fat_hi_ = 0;   // the FAT bytes changed since write_fat

    static char lower(char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; }
    bool valid(uint32_t c) const { return c >= 1 && c <= clusters_; }
    bool load(uint32_t c) { return disk_->read_exact(cluster_offset(c), buf_.data(), cluster_); }
    bool empty_dir(uint32_t c) {
        memset(buf_.data(), 0xFF, cluster_);
        return disk_->write(cluster_offset(c), buf_.data(), cluster_);
    }
    uint32_t fat(uint32_t c) const {
        if (fat32_) { uint32_t v; memcpy(&v, &fat_[size_t(c) * 4], 4); return v; }
        uint16_t v; memcpy(&v, &fat_[size_t(c) * 2], 2);
        return v >= 0xFFF0 ? 0xFFFFFFFFu : v;
    }
    void set_fat(uint32_t c, uint32_t v) {
        const size_t w = fat32_ ? 4 : 2, at = size_t(c) * w;
        if (fat32_) memcpy(&fat_[at], &v, 4);
        else { const uint16_t h = uint16_t(v); memcpy(&fat_[at], &h, 2); }
        fat_lo_ = at < fat_lo_ ? at : fat_lo_;
        fat_hi_ = at + w > fat_hi_ ? at + w : fat_hi_;
    }
    bool write_fat() {
        if (fat_lo_ >= fat_hi_) return true;
        const bool ok = disk_->write(base_ + 0x1000 + fat_lo_, &fat_[fat_lo_], fat_hi_ - fat_lo_);
        fat_lo_ = SIZE_MAX;
        fat_hi_ = 0;
        return ok;
    }
    // `count` contiguous clusters chained, the first returned; 0 when full.
    uint32_t alloc(uint32_t count) {
        if (uint64_t(next_) + count > uint64_t(clusters_) + 1) return 0;
        const uint32_t first = next_;
        for (uint32_t i = 0; i < count; ++i) set_fat(first + i, i + 1 < count ? first + i + 1 : 0xFFFFFFFFu);
        next_ += count;
        return first;
    }
    bool add_entry(uint32_t dir, const std::string& name, uint8_t attr, uint32_t first, uint32_t size) {
        if (name.empty() || name.size() > MAX_NAME) return false;
        uint32_t last = dir, c = dir, at = cluster_;
        for (; valid(c) && at == cluster_; c = at == cluster_ ? fat(c) : c) {
            last = c;
            if (!load(c)) return false;
            for (at = 0; at < cluster_ && buf_[at] != 0x00 && buf_[at] != 0xFF && buf_[at] != 0xE5; at += 64) {}
        }
        if (at == cluster_) {   // the folder is full: one more cluster
            if (!(c = alloc(1)) || !empty_dir(c)) return false;
            set_fat(last, c);
            if (!write_fat()) return false;
            at = 0;
        }
        // An entry in place of the end mark: the next slot ends the folder.
        uint8_t* e = &buf_[at];
        if (e[0] != 0xE5 && at + 64 < cluster_) e[64] = 0xFF;
        memset(e, 0, 64);
        e[0] = uint8_t(name.size());
        e[1] = attr;
        memset(e + 2, 0xFF, MAX_NAME);
        memcpy(e + 2, name.data(), name.size());
        memcpy(e + 44, &first, 4);
        memcpy(e + 48, &size, 4);
        return disk_->write(cluster_offset(c) + at, e, at + 64 < cluster_ ? 128 : 64);
    }
};

// A fresh FATX volume of `bytes` at `off`: the superblock (16 KiB
// clusters, the root directory at cluster 1), a FAT (16-bit entries under
// 65525 clusters, else 32-bit; padded to 4 KiB) with the media entry and
// the root's chain end, and an empty root directory, written to a zeroed
// disk (only these bytes).
inline bool fatx_format(vfs::BlockDisk& disk, uint64_t off, uint64_t bytes, uint32_t volume_id) {
    constexpr uint32_t CLUSTER = 16384, HEADER = 0x1000;
    const uint32_t superblock[4] = {0x58544146u /* 'FATX' */, volume_id, CLUSTER / 512, 1};
    const uint64_t clusters = (bytes - HEADER) / CLUSTER;
    const bool fat32 = clusters >= 65525;
    const uint64_t fat_bytes = (clusters * (fat32 ? 4 : 2) + 0xFFF) & ~0xFFFull;
    const uint32_t fat32_head[2] = {0xFFFFFFF8u, 0xFFFFFFFFu};
    const uint16_t fat16_head[2] = {0xFFF8, 0xFFFF};
    const std::vector<uint8_t> root(CLUSTER, 0xFF);
    return disk.write(off, superblock, sizeof superblock) &&
           (fat32 ? disk.write(off + HEADER, fat32_head, sizeof fat32_head)
                  : disk.write(off + HEADER, fat16_head, sizeof fat16_head)) &&
           disk.write(off + HEADER + fat_bytes, root.data(), root.size());
}

} // namespace systems::xbox
