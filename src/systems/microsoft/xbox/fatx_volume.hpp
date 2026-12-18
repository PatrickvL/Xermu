#pragma once
// fatx_volume.hpp — adds files and folders to a FATX volume held in memory
// (a disk image's partition, mapped or generated): the superblock's cluster
// size, a FAT16 table under 65525 clusters (else FAT32) after the 4 KiB
// superblock, padded to 4 KiB, then the clusters, the root folder at
// cluster 1.  64-byte directory entries: name length (0x00 / 0xFF end the
// folder, 0xE5 a deleted entry), attributes, 42 name bytes, first cluster,
// size, zero timestamps.  New data takes contiguous clusters after the last
// used one (a fresh or lightly used volume).
#include <cstdint>
#include <cstring>
#include <string>

namespace systems::inline microsoft::xbox {

class FatxVolume {
public:
    static constexpr uint32_t ROOT = 1;
    static constexpr uint8_t ATTR_DIRECTORY = 0x10, ATTR_ARCHIVE = 0x20;
    static constexpr size_t MAX_NAME = 42;

    // False when `part` holds no FATX superblock.
    bool open(uint8_t* part, uint64_t bytes) {
        uint32_t magic, spc;
        if (!part || bytes < 0x2000) return false;
        memcpy(&magic, part, 4);
        memcpy(&spc, part + 8, 4);
        if (magic != 0x58544146u || !spc || (spc & (spc - 1)) || spc > 1024) return false;
        p_ = part;
        cluster_ = spc * 512;
        clusters_ = uint32_t((bytes - 0x1000) / cluster_);
        fat32_ = clusters_ >= 65525;
        const uint64_t fat_bytes = (uint64_t(clusters_) * (fat32_ ? 4 : 2) + 0xFFF) & ~0xFFFull;
        data_ = 0x1000 + fat_bytes;
        if (data_ + uint64_t(clusters_) * cluster_ > bytes) clusters_ = uint32_t((bytes - data_) / cluster_);
        next_ = 2;
        for (uint32_t c = clusters_; c >= 2; --c)
            if (fat(c)) { next_ = c + 1; break; }
        return true;
    }
    uint32_t cluster_size() const { return cluster_; }

    // The entry named `name` (case-insensitive) in the folder at `dir`;
    // null when there is none.
    uint8_t* find(uint32_t dir, const std::string& name) {
        for (uint32_t c = dir; valid(c); c = fat(c)) {
            uint8_t* e = cluster(c);
            for (uint32_t i = 0; i < cluster_; i += 64, e += 64) {
                if (e[0] == 0x00 || e[0] == 0xFF) return nullptr;
                if (e[0] == 0xE5 || e[0] != name.size()) continue;
                bool same = true;
                for (size_t k = 0; k < name.size() && same; ++k) same = lower(char(e[2 + k])) == lower(name[k]);
                if (same) return e;
            }
        }
        return nullptr;
    }
    static uint32_t first_cluster(const uint8_t* e) { uint32_t v; memcpy(&v, e + 44, 4); return v; }

    // The folder `name` in `dir`, made when missing; 0 when it cannot be.
    uint32_t make_dir(uint32_t dir, const std::string& name) {
        if (uint8_t* e = find(dir, name)) return (e[1] & ATTR_DIRECTORY) ? first_cluster(e) : 0;
        const uint32_t c = alloc(1);
        if (!c) return 0;
        memset(cluster(c), 0xFF, cluster_);
        return add_entry(dir, name, ATTR_DIRECTORY, c, 0) ? c : 0;
    }

    // A file of `size` bytes in `dir`, filled by `read(dst, offset, len)`
    // (false on a read error) straight into its clusters.  False when it
    // exists, does not fit or cannot be read.
    template <typename Read>
    bool add_file(uint32_t dir, const std::string& name, uint64_t size, Read&& read) {
        if (size > 0xFFFFFFFFu || find(dir, name)) return false;
        const uint32_t count = uint32_t((size + cluster_ - 1) / cluster_);
        const uint32_t first = count ? alloc(count) : 0;
        if (count && !first) return false;
        constexpr uint64_t STEP = 1u << 20;
        for (uint64_t off = 0; off < size; off += STEP) {
            const size_t n = size_t(size - off < STEP ? size - off : STEP);
            if (!read(cluster(first) + off, off, n)) return false;
        }
        return add_entry(dir, name, ATTR_ARCHIVE, first, uint32_t(size));
    }

private:
    uint8_t* p_ = nullptr;
    uint32_t cluster_ = 0, clusters_ = 0, next_ = 2;
    bool fat32_ = false;
    uint64_t data_ = 0;

    static char lower(char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; }
    uint8_t* cluster(uint32_t c) { return p_ + data_ + uint64_t(c - 1) * cluster_; }
    bool valid(uint32_t c) const { return c >= 1 && c <= clusters_; }
    uint32_t fat(uint32_t c) const {
        if (fat32_) { uint32_t v; memcpy(&v, p_ + 0x1000 + uint64_t(c) * 4, 4); return v; }
        uint16_t v; memcpy(&v, p_ + 0x1000 + uint64_t(c) * 2, 2);
        return v >= 0xFFF0 ? 0xFFFFFFFFu : v;
    }
    void set_fat(uint32_t c, uint32_t v) {
        if (fat32_) memcpy(p_ + 0x1000 + uint64_t(c) * 4, &v, 4);
        else { const uint16_t w = uint16_t(v); memcpy(p_ + 0x1000 + uint64_t(c) * 2, &w, 2); }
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
        uint32_t last = dir;
        uint8_t* e = nullptr;
        for (uint32_t c = dir; valid(c) && !e; c = fat(c)) {
            last = c;
            for (uint32_t i = 0; i < cluster_ && !e; i += 64)
                if (uint8_t* s = cluster(c) + i; s[0] == 0x00 || s[0] == 0xFF || s[0] == 0xE5) e = s;
        }
        if (!e) {   // the folder is full: one more cluster
            const uint32_t c = alloc(1);
            if (!c) return false;
            memset(cluster(c), 0xFF, cluster_);
            set_fat(last, c);
            e = cluster(c);
        }
        // An entry in place of the end mark: the next slot ends the folder.
        const uint64_t at = uint64_t(e - p_ - data_) % cluster_;
        if (e[0] != 0xE5 && at + 64 < cluster_) e[64] = 0xFF;
        memset(e, 0, 64);
        e[0] = uint8_t(name.size());
        e[1] = attr;
        memset(e + 2, 0xFF, MAX_NAME);
        memcpy(e + 2, name.data(), name.size());
        memcpy(e + 44, &first, 4);
        memcpy(e + 48, &size, 4);
        return true;
    }
};

} // namespace systems::xbox
