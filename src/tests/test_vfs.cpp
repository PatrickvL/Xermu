// ---------------------------------------------------------------------------
// test_vfs.cpp — files inside archives (src/vfs).
//
// Archives are written here with libarchive's writers (zip with deflate, 7z
// with LZMA2 (solid), tar.xz, a lone .xz stream), from generated data.
// Checks:
//   - the path helpers ("!/" between an archive and the path inside it);
//   - members read in both access modes: Random (decoded into the cache in
//     the background, reads anywhere, reused by a later open) and Scan
//     (forward in memory, a read behind starts over), against the data;
//   - a read waiting for a member's decoding gives up when told to;
//   - nesting: a zip in a 7z in a tar.xz, read without extracting by hand;
//   - listings of archive roots, folders (also implied ones) and nested
//     archives;
//   - XDVDFS images built from folders (host and archive), read back by
//     XisoImage (the HLE's reader) and as the ATAPI drive's disc;
//   - open_disc / find_launch_files: the disc image or game folder an archive
//     holds, XDVDFS images first;
//   - the title library: titles in archives named from their certificates,
//     loose XBEs, and the scan cache;
//   - the format registry: the same extension lists, dialog patterns and
//     disc layouts as the hard-coded checks before it;
//   - CCI and CSO images (split ones too), built here to the formats'
//     layouts, with one LZ4 block from lz4's own encoder;
//   - the LZ4 block encoder, through the decoder.
// ---------------------------------------------------------------------------
#include "frontend/disc_set.hpp"
#include "frontend/library.hpp"
#include "vfs/archive.hpp"
#include "vfs/cci_cache.hpp"
#include "vfs/cci_writer.hpp"
#include "vfs/compressed_image.hpp"
#include "systems/microsoft/xbox/media/cci_convert.hpp"
#include "systems/microsoft/xbox/media/disc.hpp"
#include "vfs/format_registry.hpp"
#include "vfs/vfs.hpp"
#include "systems/microsoft/xbox/hle/xiso.hpp"

#include <archive.h>
#include <archive_entry.h>
#include <atomic>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

// Deterministic data that compresses somewhat (not all zeros).
std::vector<uint8_t> data(size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    uint32_t x = seed * 2654435761u + 1;
    for (size_t i = 0; i < n; ++i) {
        if (i % 7 == 0) x = x * 1664525u + 1013904223u;
        v[i] = uint8_t((x >> 24) & 0x3F);
    }
    return v;
}

std::string str(const fs::path& p) { return vfs::u8str(p); }

// ---- CCI / CSO images (vfs/compressed_image.hpp) ----
// A test block: text, a run of one byte, then varied bytes (lz4.block's
// high-compression encoder made kLz4Block1 from block 1).
std::vector<uint8_t> image_block(int seed) {
    char head[32];
    std::snprintf(head, sizeof head, "Xbox disc block %02d: ", seed);
    std::vector<uint8_t> unit(head, head + std::strlen(head));
    for (int i = 0; i < 41; ++i) unit.push_back(uint8_t(seed * 7 + i * 3));
    std::vector<uint8_t> b;
    while (b.size() < 1500) b.insert(b.end(), unit.begin(), unit.end());
    b.resize(1500);
    b.insert(b.end(), 300, uint8_t(seed));
    for (int i = 0; i < 248; ++i) b.push_back(uint8_t(i * i + seed));
    return b;
}
const uint8_t kLz4Block1[] = {
    0xff,0x2e,0x58,0x62,0x6f,0x78,0x20,0x64,0x69,0x73,0x63,0x20,0x62,0x6c,0x6f,0x63,
    0x6b,0x20,0x30,0x31,0x3a,0x20,0x07,0x0a,0x0d,0x10,0x13,0x16,0x19,0x1c,0x1f,0x22,
    0x25,0x28,0x2b,0x2e,0x31,0x34,0x37,0x3a,0x3d,0x40,0x43,0x46,0x49,0x4c,0x4f,0x52,
    0x55,0x58,0x5b,0x5e,0x61,0x64,0x67,0x6a,0x6d,0x70,0x73,0x76,0x79,0x7c,0x7f,0x3d,
    0x00,0xff,0xff,0xff,0xff,0xff,0x91,0x1f,0x01,0x01,0x00,0xff,0x1a,0xff,0x70,0x02,
    0x05,0x0a,0x11,0x1a,0x25,0x32,0x41,0x52,0x65,0x7a,0x91,0xaa,0xc5,0xe2,0x01,0x22,
    0x45,0x6a,0x91,0xba,0xe5,0x12,0x41,0x72,0xa5,0xda,0x11,0x4a,0x85,0xc2,0x01,0x42,
    0x85,0xca,0x11,0x5a,0xa5,0xf2,0x41,0x92,0xe5,0x3a,0x91,0xea,0x45,0xa2,0x01,0x62,
    0xc5,0x2a,0x91,0xfa,0x65,0xd2,0x41,0xb2,0x25,0x9a,0x11,0x8a,0x05,0x82,0x01,0x82,
    0x05,0x8a,0x11,0x9a,0x25,0xb2,0x41,0xd2,0x65,0xfa,0x91,0x2a,0xc5,0x62,0x01,0xa2,
    0x45,0xea,0x91,0x3a,0xe5,0x92,0x41,0xf2,0xa5,0x5a,0x11,0xca,0x85,0x42,0x01,0xc2,
    0x85,0x4a,0x11,0xda,0xa5,0x72,0x41,0x12,0xe5,0xba,0x91,0x6a,0x45,0x22,0x01,0xe2,
    0xc5,0xaa,0x91,0x7a,0x65,0x52,0x41,0x32,0x25,0x1a,0x11,0x0a,0x05,0x02,0x80,0x00,
    0x60,0x50,0xaa,0x91,0x7a,0x65,0x52,
};
// A block as LZ4 literals only (valid LZ4, if larger than the data).
std::vector<uint8_t> lz4_literals(const std::vector<uint8_t>& d) {
    std::vector<uint8_t> o{0xF0};
    size_t n = d.size() - 15;
    for (; n >= 255; n -= 255) o.push_back(255);
    o.push_back(uint8_t(n));
    o.insert(o.end(), d.begin(), d.end());
    return o;
}
// The compressed form of block `seed`: the real encoder's for 1.
std::vector<uint8_t> lz4_of(int seed) {
    if (seed == 1) return std::vector<uint8_t>(kLz4Block1, kLz4Block1 + sizeof kLz4Block1);
    return lz4_literals(image_block(seed));
}
// The LZ4 block format's end rules in an encoded block of `n` bytes: the
// last sequence has literals only, the last five bytes are literals, and
// no match starts within the last twelve.
constexpr size_t kLz4MatchStartLimit = 12, kLz4LastLiterals = 5;
bool lz4_ends_right(const std::vector<uint8_t>& c, size_t n) {
    size_t ip = 0, op = 0;
    auto length = [&](size_t& len) {
        for (uint8_t b = 255; b == 255 && ip < c.size();) len += (b = c[ip++]);
    };
    while (ip < c.size()) {
        const uint8_t token = c[ip++];
        size_t lit = token >> 4;
        if (lit == 15) length(lit);
        ip += lit;
        op += lit;
        if (ip >= c.size()) return ip == c.size() && op == n && (token & 15) == 0;
        ip += 2;
        size_t match = token & 15;
        if (match == 15) length(match);
        if (op + kLz4MatchStartLimit > n) return false;
        op += match + 4;
        if (op + kLz4LastLiterals > n) return false;
    }
    return false;
}
void put32(std::vector<uint8_t>& v, size_t at, uint32_t x) { for (int i = 0; i < 4; ++i) v[at + i] = uint8_t(x >> (8 * i)); }
void put64(std::vector<uint8_t>& v, size_t at, uint64_t x) { put32(v, at, uint32_t(x)); put32(v, at + 4, uint32_t(x >> 32)); }
void align4(std::vector<uint8_t>& v) { while (v.size() % 4) v.push_back(0); }
// A CCI file of blocks `seeds`; `stored[i]` keeps block i uncompressed.
std::vector<uint8_t> make_cci(const std::vector<int>& seeds, const std::vector<bool>& stored) {
    std::vector<uint8_t> f(32, 0);
    std::vector<uint32_t> index;
    for (size_t i = 0; i < seeds.size(); ++i) {
        const uint32_t at = uint32_t(f.size());
        if (stored[i]) {
            const std::vector<uint8_t> b = image_block(seeds[i]);
            f.insert(f.end(), b.begin(), b.end());
            index.push_back(at >> 2);
        } else {
            const std::vector<uint8_t> c = lz4_of(seeds[i]);
            const size_t pad = (4 - (1 + c.size()) % 4) % 4;
            f.push_back(uint8_t(pad));
            f.insert(f.end(), c.begin(), c.end());
            f.insert(f.end(), pad, 0);
            index.push_back((at >> 2) | 0x80000000u);
        }
    }
    index.push_back(uint32_t(f.size()) >> 2);
    const uint64_t index_at = f.size();
    for (uint32_t e : index) { f.resize(f.size() + 4); put32(f, f.size() - 4, e); }
    put32(f, 0, 0x4D494343); put32(f, 4, 32); put64(f, 8, uint64_t(seeds.size()) * 2048);
    put64(f, 0x10, index_at); put32(f, 0x18, 2048); f[0x1C] = 1; f[0x1D] = 2;
    return f;
}
// A CSO image of blocks `seeds` as ciso.py writes it, split before block
// `split_at` (offsets restart in part 2).  Block kinds: 0 plain, 1 LZ4
// frame block, 2 frame block stored (length bit 31).
std::vector<std::vector<uint8_t>> make_cso(const std::vector<int>& seeds, const std::vector<int>& kinds, size_t split_at) {
    const size_t n = seeds.size();
    std::vector<std::vector<uint8_t>> parts(1, std::vector<uint8_t>(24 + (n + 1) * 4, 0));
    std::vector<uint32_t> index;
    for (size_t i = 0; i < n; ++i) {
        if (i == split_at) parts.emplace_back();
        std::vector<uint8_t>& f = parts.back();
        align4(f);
        const uint32_t at = uint32_t(f.size());
        const std::vector<uint8_t> b = image_block(seeds[i]);
        if (kinds[i] == 0) { f.insert(f.end(), b.begin(), b.end()); index.push_back(at >> 2); continue; }
        const std::vector<uint8_t> c = kinds[i] == 1 ? lz4_of(seeds[i]) : b;
        f.resize(f.size() + 4);
        put32(f, f.size() - 4, uint32_t(c.size()) | (kinds[i] == 2 ? 0x80000000u : 0));
        f.insert(f.end(), c.begin(), c.end());
        index.push_back((at >> 2) | 0x80000000u);
    }
    index.push_back(uint32_t(parts.back().size()) >> 2);
    std::vector<uint8_t>& h = parts[0];
    put32(h, 0, 0x4F534943); put32(h, 4, 0x18); put64(h, 8, uint64_t(n) * 2048); put32(h, 0x10, 2048);
    h[0x14] = 2; h[0x15] = 2;
    for (size_t i = 0; i <= n; ++i) put32(h, 24 + i * 4, index[i]);
    return parts;
}
// An uncompressed CHD v5 of `data` (chdman's layout: the 124-byte header,
// then the map, one big-endian u32 per hunk: its offset / hunk size, then
// the hunks).  All-zero hunks get map entry 0, which reads as zeros.
std::vector<uint8_t> make_chd(const std::vector<uint8_t>& data, uint32_t hunk) {
    auto be = [](std::vector<uint8_t>& v, size_t at, uint64_t x, int n) { for (int i = 0; i < n; ++i) v[at + i] = uint8_t(x >> (8 * (n - 1 - i))); };
    const uint32_t hunks = uint32_t((data.size() + hunk - 1) / hunk);
    const uint64_t first = (124 + 4ull * hunks + hunk - 1) / hunk;   // the first hunk's offset / hunk size
    std::vector<uint8_t> v(124 + 4ull * hunks);
    std::memcpy(v.data(), "MComprHD", 8);
    be(v, 8, 124, 4);
    be(v, 12, 5, 4);
    be(v, 32, data.size(), 8);
    be(v, 40, 124, 8);
    be(v, 56, hunk, 4);
    be(v, 60, 2048, 4);
    v.resize(first * hunk);
    for (uint32_t i = 0, stored = 0; i < hunks; ++i) {
        std::vector<uint8_t> h(hunk);
        std::memcpy(h.data(), data.data() + uint64_t(i) * hunk, std::min<size_t>(hunk, data.size() - uint64_t(i) * hunk));
        if (std::all_of(h.begin(), h.end(), [](uint8_t c) { return c == 0; })) continue;
        be(v, 124 + 4ull * i, first + stored++, 4);
        v.insert(v.end(), h.begin(), h.end());
    }
    return v;
}

std::vector<uint8_t> expected_image(const std::vector<int>& seeds) {
    std::vector<uint8_t> v;
    for (int s : seeds) { const std::vector<uint8_t> b = image_block(s); v.insert(v.end(), b.begin(), b.end()); }
    return v;
}
bool reads_back(const vfs::FilePtr& f, const std::vector<uint8_t>& want) {
    if (!f || f->size() != want.size()) return false;
    std::vector<uint8_t> all(want.size());
    if (!f->read_exact(0, all.data(), all.size()) || all != want) return false;
    // Unaligned reads across block boundaries, through the block cache.
    for (uint64_t off : {uint64_t(1), uint64_t(2047), uint64_t(2048 + 100), uint64_t(want.size() - 5)}) {
        uint8_t buf[3000];
        const size_t n = size_t(std::min<uint64_t>(sizeof buf, want.size() - off));
        if (f->read(off, buf, sizeof buf) != n || std::memcmp(buf, want.data() + off, n) != 0) return false;
    }
    return true;
}
// A large image of zeros with an XDVDFS volume descriptor (the magic at
// both ends of sector 32 of the volume) at `base`, held sparsely.
class SparseImage final : public vfs::File {
public:
    SparseImage(uint64_t base, uint64_t size) : vd_(base + 32ull * 2048), size_(size) {}
    uint64_t size() const override { return size_; }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        if (off >= size_) return 0;
        len = size_t(std::min<uint64_t>(len, size_ - off));
        std::memset(buf, 0, len);
        static const char magic[] = "MICROSOFT*XBOX*MEDIA";
        for (uint64_t at : {vd_, vd_ + 0x7EC})
            for (uint64_t i = 0; i < 20; ++i)
                if (at + i >= off && at + i < off + len) static_cast<uint8_t*>(buf)[at + i - off] = uint8_t(magic[i]);
        return len;
    }

private:
    uint64_t vd_, size_;
};
// A full disc dump in a layout with its XDVDFS volume at `base`: filler
// everywhere (zeros before the volume, random bytes in it, as a full
// dump's game partition holds), and the sectors `set` holds over it.
class DumpImage final : public vfs::File {
public:
    DumpImage(uint64_t base, uint64_t volume_sectors) : base_(base), size_(base + volume_sectors * 2048) {}
    std::map<uint64_t, std::vector<uint8_t>> sectors;   // volume sector -> its 2048 bytes
    // Sector `s` of the volume, or zeros when `s` is filler.
    std::vector<uint8_t> volume_sector(uint64_t s) const {
        auto it = sectors.find(s);
        return it != sectors.end() ? it->second : std::vector<uint8_t>(2048, 0);
    }
    uint64_t size() const override { return size_; }
    // Reads: `restarted` once one starts before the end of an earlier one;
    // `stop` is cancelled after `stop_after` bytes read.
    mutable bool restarted = false;
    mutable uint64_t read_bytes = 0, read_end = 0;
    vfs::CciProgress* stop = nullptr;
    uint64_t stop_after = 0;
    size_t read(uint64_t off, void* buf, size_t len) const override {
        if (off < read_end) restarted = true;
        read_end = std::max<uint64_t>(read_end, off + len);
        read_bytes += len;
        if (stop && read_bytes > stop_after) stop->cancel = true;
        if (off >= size_) return 0;
        len = size_t(std::min<uint64_t>(len, size_ - off));
        uint8_t* out = static_cast<uint8_t*>(buf);
        for (size_t i = 0; i < len; ++i) {
            const uint64_t at = off + i;
            if (at < base_) { out[i] = 0; continue; }
            const uint64_t v = at - base_;
            auto it = sectors.find(v / 2048);
            if (it != sectors.end()) { out[i] = it->second[size_t(v % 2048)]; continue; }
            uint64_t h = (v / 8) * 0x9E3779B97F4A7C15ull;   // filler: random-looking, fixed
            h ^= h >> 29;
            h *= 0xBF58476D1CE4E5B9ull;
            h ^= h >> 32;
            out[i] = uint8_t(h >> (8 * (v % 8)));
        }
        return len;
    }

private:
    uint64_t base_, size_;
};

// An XDVDFS directory table: `entries` (name, sector, size, folder), in a
// chain of right children, in name order as given.
std::vector<uint8_t> xdvdfs_table(const std::vector<std::tuple<std::string, uint32_t, uint32_t, bool>>& entries) {
    std::vector<uint8_t> t(2048, 0xFF);
    size_t o = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& [name, sector, size, dir] = entries[i];
        const size_t len = (14 + name.size() + 3) & ~size_t(3);
        const uint16_t right = i + 1 < entries.size() ? uint16_t((o + len) / 4) : 0;
        const uint16_t left = 0;
        std::memcpy(&t[o], &left, 2);
        std::memcpy(&t[o + 2], &right, 2);
        std::memcpy(&t[o + 4], &sector, 4);
        std::memcpy(&t[o + 8], &size, 4);
        t[o + 12] = dir ? 0x10 : 0x20;
        t[o + 13] = uint8_t(name.size());
        std::memcpy(&t[o + 14], name.data(), name.size());
        for (size_t k = 14 + name.size(); k < len; ++k) t[o + k] = 0;
        o += len;
    }
    return t;
}
// A small volume in `img`: root table at `root`, a.bin (3000 bytes) at 60,
// sub/ (its table at `sub`), sub/b.bin (5000 bytes) at 200; the rest filler.
void dump_volume(DumpImage& img, uint32_t root, uint32_t sub) {
    std::vector<uint8_t> vd(2048, 0);
    std::memcpy(vd.data(), "MICROSOFT*XBOX*MEDIA", 20);
    const uint32_t root_size = 2048;
    std::memcpy(&vd[20], &root, 4);
    std::memcpy(&vd[24], &root_size, 4);
    std::memcpy(&vd[0x7EC], "MICROSOFT*XBOX*MEDIA", 20);
    img.sectors[32] = vd;
    img.sectors[root] = xdvdfs_table({{"a.bin", 60, 3000, false}, {"sub", sub, 2048, true}});
    img.sectors[sub] = xdvdfs_table({{"b.bin", 200, 5000, false}});
    const std::vector<uint8_t> a = data(3000, 41), b = data(5000, 42);
    for (uint32_t k = 0; k < 2; ++k) {
        std::vector<uint8_t> sa(2048, 0);
        std::memcpy(sa.data(), a.data() + k * 2048, std::min<size_t>(2048, a.size() - k * 2048));
        img.sectors[60 + k] = sa;
    }
    for (uint32_t k = 0; k < 3; ++k) {
        std::vector<uint8_t> sb(2048, 0);
        std::memcpy(sb.data(), b.data() + k * 2048, std::min<size_t>(2048, b.size() - k * 2048));
        img.sectors[200 + k] = sb;
    }
}

void write_file(const fs::path& p, const std::vector<uint8_t>& v) {
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(v.data()), std::streamsize(v.size()));
}

struct Member { std::string name; std::vector<uint8_t> bytes; bool dir = false; };
// Built with push_back: brace lists of these trip gcc's -Wmaybe-uninitialized.
struct Members {
    std::vector<Member> v;
    Members& add(const std::string& name, const std::vector<uint8_t>& bytes = {}, bool dir = false) {
        Member m;
        m.name = name;
        m.bytes = bytes;
        m.dir = dir;
        v.push_back(std::move(m));
        return *this;
    }
};

enum class Kind { Zip, SevenZip, TarXz, RawXz, RawGz };

bool write_archive(const fs::path& out, Kind kind, const std::vector<Member>& members) {
    struct archive* a = archive_write_new();
    switch (kind) {
    case Kind::Zip: archive_write_set_format_zip(a); break;
    case Kind::SevenZip:
        archive_write_set_format_7zip(a);
        archive_write_set_format_option(a, "7zip", "compression", "lzma2");
        break;
    case Kind::TarXz: archive_write_set_format_pax_restricted(a); archive_write_add_filter_xz(a); break;
    case Kind::RawXz: archive_write_set_format_raw(a); archive_write_add_filter_xz(a); break;
    case Kind::RawGz: archive_write_set_format_raw(a); archive_write_add_filter_gzip(a); break;
    }
    if (archive_write_open_filename(a, str(out).c_str()) != ARCHIVE_OK) {
        std::printf("    write %s: %s\n", str(out).c_str(), archive_error_string(a));
        archive_write_free(a);
        return false;
    }
    for (const Member& m : members) {
        struct archive_entry* e = archive_entry_new();
        archive_entry_set_pathname(e, m.name.c_str());
        archive_entry_set_filetype(e, m.dir ? AE_IFDIR : AE_IFREG);
        archive_entry_set_perm(e, m.dir ? 0755 : 0644);
        archive_entry_set_size(e, m.dir ? 0 : (la_int64_t)m.bytes.size());
        archive_entry_set_mtime(e, 1000000000, 0);
        archive_write_header(a, e);
        if (!m.dir && !m.bytes.empty()) archive_write_data(a, m.bytes.data(), m.bytes.size());
        archive_entry_free(e);
    }
    const bool ok = archive_write_close(a) == ARCHIVE_OK;
    archive_write_free(a);
    return ok;
}

std::vector<uint8_t> slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}
void spit(const fs::path& p, const std::vector<uint8_t>& v) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(v.data()), std::streamsize(v.size()));
}

bool same_at(const vfs::File& f, const std::vector<uint8_t>& want, uint64_t off, size_t len) {
    std::vector<uint8_t> got(len);
    const size_t n = f.read(off, got.data(), len);
    const size_t expect = off >= want.size() ? 0 : std::min<size_t>(len, want.size() - (size_t)off);
    return n == expect && std::memcmp(got.data(), want.data() + off, n) == 0;
}

bool same_all(const vfs::FilePtr& f, const std::vector<uint8_t>& want) {
    if (!f || f->size() != want.size()) return false;
    std::vector<uint8_t> got(want.size());
    return f->read(0, got.data(), got.size()) == got.size() && got == want;
}

// A game folder's files: default.xbe, media.
std::vector<Member> game_folder(const std::string& prefix, uint32_t seed) {
    std::vector<uint8_t> xbe = data(0x3000, seed);
    std::memcpy(xbe.data(), "XBEH", 4);
    return Members()
        .add(prefix + "default.xbe", xbe)
        .add(prefix + "media/", {}, true)
        .add(prefix + "media/Movie.bik", data(300000 + seed, seed + 1))
        .add(prefix + "media/sub/empty.txt")
        .add(prefix + "Readme.TXT", data(123, seed + 2))
        .v;
}

// An XBE header with a certificate: title ID and name (UTF-16LE).
std::vector<uint8_t> titled_xbe(uint32_t title_id, const char* name) {
    std::vector<uint8_t> f(0x1000, 0);
    auto put = [&](uint32_t off, uint32_t v) { std::memcpy(&f[off], &v, 4); };
    std::memcpy(f.data(), "XBEH", 4);
    put(0x104, 0x10000);
    put(0x118, 0x10000 + 0x400);
    put(0x408, title_id);
    for (size_t i = 0; name[i]; ++i) f[0x40C + 2 * i] = uint8_t(name[i]);
    return f;
}

} // namespace

int main() {
    // A directory of this run's own: parallel ctest runs (both thread modes,
    // other worktrees) must not share one, nor its archive cache.
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_test_vfs_" + std::to_string(std::random_device{}()) + "_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "cache");
    vfs::set_cache_dir(str(dir / "cache"));

    std::printf("paths\n");
    {
        const vfs::PathParts p = vfs::parse_path("/a/b.zip!/c/d.iso");
        check(p.real_path == "/a/b.zip" && p.archive_path == "c/d.iso", "parse_path splits at the first \"!/\"");
        check(vfs::filename("/a/b.zip!/c/d.iso") == "d.iso" && vfs::filename("/a/b.7z!/inner.zip!/x") == "x", "filename");
        check(vfs::extension("/a/Game.TAR.GZ") == ".tar.gz" && vfs::extension("a.zip!/b.ISO") == ".iso", "extension");
        check(vfs::parent_path("/a/b.zip!/c/d") == "/a/b.zip!/c" && vfs::parent_path("/a/b.zip!/c") == "/a/b.zip" &&
              vfs::parent_path("/a/b") == "/a", "parent_path");
        check(vfs::join_path("/a/b.zip", "c") == "/a/b.zip!/c" && vfs::join_path("/a/b.zip!/c", "d") == "/a/b.zip!/c/d" &&
              vfs::join_path("/a/b.zip!/", "d") == "/a/b.zip!/d", "join_path");
        check(vfs::host_directory("/a/b.zip!/c/d.iso") == "/a", "host_directory: the archive's folder");
        check(vfs::is_disc_path("x.7z") && vfs::is_disc_path("x.iso") && vfs::is_disc_path("a.zip!/b") &&
              !vfs::is_disc_path("x.xbe"), "is_disc_path");
    }

    // ---- Archives ----
    const std::vector<uint8_t> big = data(5u << 20, 7);       // 5 MiB: decoded in several steps
    const std::vector<uint8_t> small_data = data(1000, 8);
    const std::vector<Member> files = Members().add("big.bin", big).add("Dir/Small.dat", small_data).add("Dir/Deeper/x.txt", data(10, 9)).v;
    const fs::path zip = dir / "t.zip", sz = dir / "t.7z", txz = dir / "t.tar.xz";
    check(write_archive(zip, Kind::Zip, files) && write_archive(sz, Kind::SevenZip, files) &&
          write_archive(txz, Kind::TarXz, files), "archives written");

    for (const fs::path& a : {zip, sz, txz}) {
        std::printf("%s\n", str(a.filename()).c_str());
        const std::string base = str(a);
        std::string err;
        vfs::FilePtr f = vfs::open(base + "!/big.bin", err);
        check(f && f->size() == big.size(), "Random: the member opens with its size");
        // Reads far into the member first (waits for the decoder), then back.
        check(f && same_at(*f, big, big.size() - 5000, 8000) && same_at(*f, big, 12345, 70000) &&
              same_at(*f, big, 0, 4096), "Random: reads anywhere, in any order");
        check(same_all(vfs::open(base + "!/dir/small.DAT", err), small_data), "a member found case-insensitively");
        vfs::FilePtr s = vfs::open(base + "!/big.bin", err, vfs::Access::Scan);
        check(s && same_at(*s, big, 3000000, 5000) && same_at(*s, big, 100, 100) && same_at(*s, big, 4000000, 70000),
              "Scan: forward, then behind (decoded again), then on");
        check(!vfs::open(base + "!/missing", err) && !err.empty(), "a missing member: an error");
        check(!vfs::open(base + "!/Dir", err), "a folder is not a file");

        const std::vector<vfs::Entry> root = vfs::list(base);
        bool has_big = false, has_dir = false;
        for (const vfs::Entry& e : root) {
            if (e.name == "big.bin" && e.type == vfs::EntryType::File && e.size == big.size()) has_big = true;
            if (e.name == "Dir" && e.type == vfs::EntryType::Directory && e.full_path == base + "!/Dir") has_dir = true;
        }
        check(root.size() == 2 && has_big && has_dir, "list: the archive's root");
        const std::vector<vfs::Entry> sub = vfs::list(base + "!/Dir");
        check(sub.size() == 2 && sub[0].name == "Deeper" && sub[0].type == vfs::EntryType::Directory &&
              sub[1].name == "Small.dat", "list: a folder (\"Deeper\" only implied by its file)");
        check(vfs::is_directory(base + "!/Dir/Deeper") && vfs::exists(base + "!/Dir/Deeper/x.txt") &&
              !vfs::exists(base + "!/nope"), "is_directory / exists");
    }

    std::printf("the cache\n");
    {
        std::string err;
        // The members decoded above are in the cache: a new archive object
        // (the old ones are gone) reads them from there.
        size_t oks = 0;
        for (const auto& e : fs::directory_iterator(dir / "cache")) if (e.path().extension() == ".ok") ++oks;
        check(oks >= 3, "decoded members are kept (.bin + .ok)");
        vfs::FilePtr f = vfs::open(str(zip) + "!/big.bin", err);
        check(same_all(f, big), "and read again from it");
        // A member decoded once: a Scan read and decode_distance cost no decode.
        const fs::path two = dir / "two.7z";
        const std::string b = str(two) + "!/b.bin";
        check(write_archive(two, Kind::SevenZip, Members().add("a.bin", data(1u << 20, 3)).add("b.bin", data(5000, 4)).v) &&
              !vfs::is_decoded(b) && vfs::decode_distance(b) == (1u << 20), "not decoded yet: a distance to it");
        check(same_all(vfs::open(b, err), data(5000, 4)) && vfs::is_decoded(b) && vfs::decode_distance(b) == 0 &&
              same_all(vfs::open(b, err, vfs::Access::Scan), data(5000, 4)), "decoded once: read from the cache, Scan too");
    }

    std::printf("nesting\n");
    {
        // inner.zip in mid.7z in outer.tar.xz.
        const fs::path inner = dir / "inner.zip", mid = dir / "mid.7z", outer = dir / "outer.tar.xz";
        const std::vector<uint8_t> payload = data(200000, 11);
        check(write_archive(inner, Kind::Zip, Members().add("deep/payload.bin", payload).v) &&
              write_archive(mid, Kind::SevenZip, Members().add("other.txt", data(50, 12)).add("pack/inner.zip", slurp(inner)).v) &&
              write_archive(outer, Kind::TarXz, Members().add("mid.7z", slurp(mid)).v), "nested archives written");
        const std::string p = str(outer) + "!/mid.7z!/pack/inner.zip!/deep/payload.bin";
        std::string err;
        check(same_all(vfs::open(p, err), payload), "Random: three levels deep");
        check(same_all(vfs::open(p, err, vfs::Access::Scan), payload), "Scan: three levels deep");
        const std::vector<vfs::Entry> l = vfs::list(str(outer) + "!/mid.7z!/pack");
        check(l.size() == 1 && l[0].name == "inner.zip" && l[0].type == vfs::EntryType::Archive, "a nested archive lists as one");
        const std::vector<vfs::Entry> li = vfs::list(str(outer) + "!/mid.7z!/pack/inner.zip");
        check(li.size() == 1 && li[0].name == "deep", "listing it lists the archive's root");
        // A lone compressed stream: its member is named after the file.
        const fs::path xz = dir / "payload.bin.xz";
        check(write_archive(xz, Kind::RawXz, Members().add("payload.bin", payload).v), "a lone .xz stream written");
        check(same_all(vfs::open(str(xz) + "!/payload.bin", err), payload), "a lone .xz stream reads as its member");
    }

    std::printf("a read waiting for decoding gives up (vfs::set_wait_abort)\n");
    {
        // A member behind a large one: decoding it takes a while.
        const std::vector<uint8_t> tail = data(5000, 9);
        const fs::path slow = dir / "slow.7z";
        check(write_archive(slow, Kind::SevenZip, Members().add("big.bin", data(48u << 20, 8)).add("tail.bin", tail).v),
              "a 7z with a 48 MiB member first");
        std::string err;
        vfs::set_wait_abort([] { return true; });
        vfs::FilePtr f = vfs::open(str(slow) + "!/tail.bin", err);
        std::vector<uint8_t> got(tail.size());
        const size_t n = f ? f->read(0, got.data(), got.size()) : 1;
        check(n == 0, "aborted: a short read at once (the member behind 48 MiB is not decoded yet)");
        vfs::set_wait_abort(nullptr);
        check(same_all(f, tail), "without the abort: the data");
    }

    std::printf("an archive let go while its decoder skips a solid stream\n");
    {
        // The member asked for is in another folder than the large one: the
        // decoder skips that (libarchive's own loop) to reach it.
        const std::vector<uint8_t> tail = data(5000, 19);
        const Members m = Members().add("other/big.bin", data(48u << 20, 18)).add("want/tail.bin", tail);
        const fs::path s1 = dir / "skip1.7z", s2 = dir / "skip2.7z";
        check(write_archive(s1, Kind::SevenZip, m.v) && write_archive(s2, Kind::SevenZip, m.v), "two 7z, 48 MiB before the member");
        std::string err;
        using clk = std::chrono::steady_clock;
        auto t0 = clk::now();
        check(same_all(vfs::open(str(s1) + "!/want/tail.bin", err), tail), "the member, behind the skip");
        const double full = std::chrono::duration<double>(clk::now() - t0).count();
        vfs::FilePtr f = vfs::open(str(s2) + "!/want/tail.bin", err);   // its decoder starts the skip
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        t0 = clk::now();
        f.reset();   // the archive goes: its decoder stops
        const double drop = std::chrono::duration<double>(clk::now() - t0).count();
        std::printf("    reading it %.3f s, letting go in the skip %.3f s\n", full, drop);
        check(drop < full / 2 || full < 0.1, "letting go stops the skip at its next read, not after it");
    }

    std::printf("XDVDFS images built from folders\n");
    {
        const fs::path game = dir / "Game";
        for (const Member& m : game_folder("", 1))
            if (m.dir) fs::create_directories(game / m.name); else spit(game / m.name, m.bytes);
        std::string err;
        vfs::FilePtr img = systems::xbox::media::build_xdvdfs_from_host(str(game), err);
        uint64_t base = 1;
        check(img && systems::xbox::media::find_xdvdfs(*img, base) && base == 0, "a host folder: XDVDFS at sector 32");
        xbe::XisoImage iso;
        check(iso.open(img, "built", err), "XisoImage reads it");
        xbe::XisoImage::Entry e;
        const std::vector<Member> want = game_folder("", 1);
        bool all = true;
        for (const Member& m : want) {
            if (m.dir) { all = all && iso.lookup(m.name, e) && e.dir; continue; }
            std::vector<uint8_t> got(m.bytes.size());
            all = all && iso.lookup(m.name, e) && !e.dir && e.size == m.bytes.size() &&
                  iso.read(e, 0, got.data(), got.size()) == got.size() && got == m.bytes;
        }
        check(all, "every file and folder found (case-insensitively too) with its bytes");
        check(iso.lookup("MEDIA/movie.BIK", e) && iso.list(iso.root()).size() == 3, "lookup, listing");
        xbe::XisoImage::Entry sub;
        check(iso.lookup("media/sub", sub) && sub.dir && iso.list(sub).size() == 1, "a nested folder");

        // Many names in one folder: the tree spans several sectors.
        const fs::path wide = dir / "Wide";
        for (int i = 0; i < 300; ++i) spit(wide / ("file_with_a_long_name_" + std::to_string(i) + ".dat"), data(10 + i, i));
        vfs::FilePtr wimg = systems::xbox::media::build_xdvdfs_from_host(str(wide), err);
        xbe::XisoImage w;
        bool found = w.open(wimg, "wide", err) && w.list(w.root()).size() == 300;
        for (int i = 0; found && i < 300; i += 37) {
            std::vector<uint8_t> got(10 + i);
            found = w.lookup("FILE_WITH_A_LONG_NAME_" + std::to_string(i) + ".DAT", e) &&
                    w.read(e, 0, got.data(), got.size()) == got.size() && got == data(10 + i, i);
        }
        check(found, "300 entries over several table sectors: listed, found by the tree, read");
        // The tree is a chain in table order: the k-th entry is found by the
        // tree walk after k entries (no whole-table search).
        const auto listed = w.list(w.root());
        bool by_tree = listed.size() == 300;
        for (size_t k = 0; by_tree && k < listed.size(); ++k) {
            std::vector<uint32_t> v;
            by_tree = w.lookup(listed[k].name, e, &v) && v.size() == k + 1;
        }
        check(by_tree, "300 entries: each found by the tree, a chain in table order");

        // A disc lists a directory in table order: a built image stores its
        // tables in upper-cased name order ("CHA" before "C_A").
        const fs::path order = dir / "Order";
        for (const char* n : {"D.t", "g.t", "a.t", "F.t", "c.t", "e.t", "B.t", "C_a", "Cha"}) spit(order / n, data(1, 0));
        vfs::FilePtr oimg = systems::xbox::media::build_xdvdfs_from_host(str(order), err);
        xbe::XisoImage o;
        std::string names;
        bool tree_ok = o.open(oimg, "order", err);
        size_t k = 0;
        for (const auto& x : o.list(o.root())) {
            std::vector<uint32_t> v;
            tree_ok = tree_ok && o.lookup(x.name, e, &v) && v.size() == ++k;
            names += x.name + " ";
        }
        check(names == "a.t B.t c.t Cha C_a D.t e.t F.t g.t ", "a built folder lists in upper-cased name order");
        check(tree_ok, "and each name is found by the tree, a chain in that order");
    }

    std::printf("discs in archives\n");
    {
        std::string err;
        // An XISO (built from a folder, written out) in a 7z, beside a
        // game folder and a non-Xbox ISO.
        vfs::FilePtr img = systems::xbox::media::build_xdvdfs_from_host(str(dir / "Game"), err);
        std::vector<uint8_t> iso_bytes(img->size());
        img->read(0, iso_bytes.data(), iso_bytes.size());
        std::vector<Member> m = game_folder("Folder Game/", 2);
        Members more;
        more.add("Disc.iso", iso_bytes).add("a_pc_disc.iso", data(40 * 2048, 3));
        m.insert(m.end(), more.v.begin(), more.v.end());
        const fs::path set = dir / "set.7z";
        check(write_archive(set, Kind::SevenZip, m), "a 7z with an XISO, a game folder and a PC ISO");
        const std::vector<std::string> found = vfs::find_launch_files(str(set));
        check(found.size() == 3 && found[0] == str(set) + "!/Disc.iso" && found[1] == str(set) + "!/Folder Game" &&
              found[2] == str(set) + "!/a_pc_disc.iso", "find_launch_files: XDVDFS image, game folder, other image");
        check(vfs::launch_file(str(set) + "!/") == str(set) + "!/default.xbe" &&
              vfs::launch_file(str(set) + "!/Folder Game/") == str(set) + "!/Folder Game/default.xbe" &&
              vfs::launch_file(str(set) + "!/Folder Game/x.XBE") == str(set) + "!/Folder Game/x.XBE" &&
              vfs::launch_file(found[0]) == found[0], "launch_file: a folder's default.xbe, an XBE or image itself");
        systems::xbox::media::Disc d;
        check(systems::xbox::media::open_disc(str(set), d, err) && d.source == found[0] && d.xdvdfs && !d.built, "open_disc: the XISO first");
        xbe::XisoImage x;
        xbe::XisoImage::Entry e;
        check(x.open(str(set), err) && x.lookup("default.xbe", e) && e.size == 0x3000, "XisoImage::open on the archive");
        check(systems::xbox::media::open_disc(str(set) + "!/Folder Game", d, err) && d.built, "a game folder in it: a built image");
        check(x.open(str(set) + "!/Folder Game", err) && x.lookup("media/movie.bik", e) && e.size == 300002,
              "the folder's files through the built image");
        std::vector<uint8_t> got(e.size);
        check(x.read(e, 0, got.data(), got.size()) == got.size() && got == data(300002, 3), "and their bytes");
        check(xbe::XisoImage::is_xiso(str(set)) && !xbe::XisoImage::is_xiso(str(set) + "!/a_pc_disc.iso"),
              "is_xiso (scan mode) on archives");
        // A zip with only a game folder at its root.
        const fs::path root_game = dir / "rootgame.zip";
        check(write_archive(root_game, Kind::Zip, game_folder("", 4)), "a zip holding a game at its root");
        check(vfs::find_launch_files(str(root_game)) == std::vector<std::string>{str(root_game) + "!/"} &&
              systems::xbox::media::open_disc(str(root_game), d, err) && d.built, "the archive itself is the game folder");
        check(!systems::xbox::media::open_disc(str(zip), d, err) && !err.empty(), "an archive without a disc: an error");
    }

    std::printf("an \"HDD ready\" archive: one game folder in a 7z\n");
    {
        // As 7-Zip stores them: the game's data first, default.xbe last.
        std::string err;
        const fs::path hdd = dir / "hdd_ready.7z";
        check(write_archive(hdd, Kind::SevenZip,
                            Members().add("Game Two/maps/a.map", data(200000, 5))
                                     .add("Game Two/maps/b.map", data(300000, 6))
                                     .add("Game Two/default.xbe", titled_xbe(0x41420003, "Game Two")).v),
              "a 7z holding one game folder");
        const std::string folder = str(hdd) + "!/Game Two";
        check(vfs::find_launch_files(str(hdd)) == std::vector<std::string>{folder},
              "find_launch_files: the game folder, nothing else opened");
        check(vfs::decode_distance(folder + "/default.xbe") == 500000,
              "decode_distance: the members before default.xbe in the 7z");
        check(vfs::decode_distance(str(zip) + "!/" + files[1].name) == 0, "decode_distance: 0 in a zip");
        vfs::UnpackStatus st;
        check(vfs::unpack(folder, st, err), "unpack: the folder decoded into the cache");
        uint64_t done = 0, total = 0;
        check(!st.ident.empty() && vfs::decode_progress(st.ident, done, total) && total == fs::file_size(hdd) && done > 0,
              "decode_progress: the archive read, of its size");
        xbe::XisoImage x;
        xbe::XisoImage::Entry e;
        std::vector<uint8_t> got(300000);
        check(x.open(folder, err) && x.lookup("maps/b.map", e) && x.read(e, 0, got.data(), got.size()) == got.size() &&
              got == data(300000, 6), "and its files read from there");
        vfs::UnpackStatus cancelled;
        cancelled.cancel = true;
        check(!vfs::unpack(folder, cancelled, err), "a cancelled unpack returns false");
        check(!vfs::needs_unpack(folder), "needs_unpack: not for a default.xbe 500 kB into the stream");
        vfs::UnpackStatus whole;
        check(vfs::unpack(str(hdd), whole, err) && whole.keep.size() == 3,
              "unpack of the archive file: its game folder, as open_disc boots it");
        const uint64_t limit = vfs::cache_limit();
        vfs::set_cache_limit(100000);
        vfs::UnpackStatus no_room;
        check(!vfs::unpack(folder, no_room, err) && err.find("room") != std::string::npos,
              "an unpack the disc cache has no room for returns false, saying so");
        vfs::set_cache_limit(limit);
    }

    std::printf("a large member decoded in passing\n");
    {
        // One over 64 MiB in the folder of a member asked for is kept too
        // when it fits in the cache: a later read of it starts no new pass.
        std::string err;
        const auto oks = [&] {
            size_t n = 0;
            for (const auto& e : fs::directory_iterator(dir / "cache")) n += e.path().extension() == ".ok";
            return n;
        };
        const std::vector<uint8_t> big(65u << 20, 0x5a);
        const fs::path lg = dir / "large.7z";
        check(write_archive(lg, Kind::SevenZip, Members().add("D/big.bin", big).add("D/z.bin", data(4096, 12)).v),
              "a 7z with a 65 MiB member first");
        const size_t before = oks();
        check(same_all(vfs::open(str(lg) + "!/D/z.bin", err), data(4096, 12)) && oks() == before + 2,
              "the member asked for and the large one passed are both kept");
        check(same_all(vfs::open(str(lg) + "!/D/big.bin", err), big), "and the large one reads from there");

        // One that does not fit: its head is kept, a read there starts no
        // pass; a read past it decodes the whole member.
        const std::vector<uint8_t> big2(65u << 20, 0x6b);
        const fs::path hd = dir / "head.7z";
        check(write_archive(hd, Kind::SevenZip, Members().add("D/big.bin", big2).add("D/z.bin", data(4096, 13)).v),
              "a 7z with a 65 MiB member first, in a cache with no room for it");
        const uint64_t limit = vfs::cache_limit();
        vfs::set_cache_limit(16u << 20);
        const auto heads = [&] {
            size_t n = 0;
            for (const auto& e : fs::directory_iterator(dir / "cache"))
                if (e.path().extension() == ".part" && e.file_size() >= (1u << 20) && e.file_size() < big2.size()) ++n;
            return n;
        };
        vfs::FilePtr z = vfs::open(str(hd) + "!/D/z.bin", err);
        check(same_all(z, data(4096, 13)) && heads() == 1, "the member asked for is kept, of the large one passed its head");
        vfs::FilePtr f = vfs::open(str(hd) + "!/D/big.bin", err);
        std::vector<uint8_t> got(65536), want(65536, 0x6b);
        check(f && f->read(4096, got.data(), got.size()) == got.size() && got == want && heads() == 1,
              "a read in its head is served from the kept head");
        check(same_all(f, big2) && heads() == 0, "a read past the head decodes the whole member");
        f.reset();
        z.reset();
        vfs::set_cache_limit(limit);
    }

    std::printf("the title library\n");
    {
        const fs::path lib = dir / "library";
        fs::create_directories(lib);
        check(write_archive(lib / "games.zip", Kind::Zip,
                            Members().add("Game One/default.xbe", titled_xbe(0x41420001, "Game One"))
                                     .add("Game One/media/a.bin", data(100, 1))
                                     .add("Samples/Fog/Fog.xbe", titled_xbe(0x41420002, "Fog Sample")).v), "a zip with a game and a sample");
        const std::vector<frontend::TitleEntry> t = frontend::scan_library({str(lib)});
        bool game = false, sample = false;
        for (const frontend::TitleEntry& e : t) {
            if (e.path == str(lib / "games.zip") + "!/Game One" && e.title == "Game One" && e.title_id == 0x41420001 && e.valid) game = true;
            if (e.path == str(lib / "games.zip") + "!/Samples/Fog/Fog.xbe" && e.title == "Fog Sample" && e.folder == "Fog") sample = true;
        }
        check(t.size() == 2 && game && sample, "listed: the game folder and the loose XBE, named from their certificates");
        check(fs::exists(dir / "cache" / "library.tsv"), "what the archive held is cached");
        const std::vector<frontend::TitleEntry> again = frontend::scan_library({str(lib)});
        check(again.size() == 2 && again[0].title == t[0].title && again[1].path == t[1].path, "a rescan gives the same from the cache");
    }

    std::printf("disc sets in archives\n");
    {
        const fs::path set = dir / "discs.zip";
        check(write_archive(set, Kind::Zip, Members().add("Game (Disc 2 of 2).iso", data(4096, 1))
                                                     .add("Game (Disc 1 of 2).iso", data(4096, 2))
                                                     .add("Other.iso", data(4096, 3)).v), "a zip with a two-disc set");
        const std::string d1 = str(set) + "!/Game (Disc 1 of 2).iso", d2 = str(set) + "!/Game (Disc 2 of 2).iso";
        check(frontend::detect_disc_set(d2) == std::vector<std::string>{d1, d2}, "Next disc: the set in the archive, in order");
        check(frontend::detect_disc_set(str(set) + "!/Other.iso").empty(), "a lone disc is no set");
    }


    std::printf("format registry\n");
    {
        // The lists the hard-coded checks gave before the registry, in their order.
        const std::vector<std::string> archives = {".zip", ".7z", ".rar", ".tar", ".tgz", ".tar.gz", ".txz",
                                                   ".tar.xz", ".tar.lzma", ".gz", ".xz", ".lzma", ".cab"};
        check(vfs::archive_extensions() == archives, "archive extensions: as before, in order");
        const std::vector<std::string> dialog = {"iso", "chd", "xiso", "cci", "cso", "zip", "7z", "rar", "tar",
                                                 "tgz", "txz", "gz", "xz", "lzma", "cab"};
        check(vfs::dialog_extensions({vfs::FORMAT_CAP_VOLUME, vfs::FORMAT_CAP_CONTAINER}) == dialog &&
              vfs::dialog_extensions({vfs::FORMAT_CAP_LOADABLE}) == std::vector<std::string>{"xbe"},
              "file-dialog extensions: as before, in order");
        const vfs::FormatRegistry& reg = vfs::FormatRegistry::instance();
        check(reg.compound_extensions() == std::vector<std::string>{".tar.gz", ".tar.xz", ".tar.lzma"} &&
              vfs::extension("/a/b.tar.lzma") == ".tar.lzma" && vfs::extension("/a/b.TGZ") == ".tgz",
              "compound extensions stay whole");
        bool kinds = true;
        for (const char* e : {".iso", ".xiso", ".cci", ".cso"}) kinds &= vfs::is_image_extension(e) && !vfs::is_archive_extension(e);
        for (const std::string& e : archives) kinds &= vfs::is_archive_extension(e) && !vfs::is_image_extension(e);
        kinds &= !vfs::is_image_extension(".xbe") && !vfs::is_archive_extension(".xbe") && !reg.find_by_extension("");
        check(kinds, "each extension is one kind of format");
        size_t names = 0;
        bool described = true;
        for (const vfs::format_descriptor_t* f : reg.get_formats()) {
            ++names;
            described &= f->name && *f->name && f->description && f->extensions && *f->extensions;
            for (const char* const* e = f->extensions; e && *e; ++e) described &= reg.find_by_extension(*e) == f;
            if (f->capabilities & vfs::FORMAT_CAP_VOLUME) described &= (f->identify == nullptr) == (f->open == nullptr);
        }
        check(names == 15 && described, "every format is named, described and found by its extensions");
        check(vfs::extension_has(".ZIP", vfs::FORMAT_CAP_INDEPENDENT_MEMBERS) && vfs::extension_has(".gz", vfs::FORMAT_CAP_RAW_STREAM) &&
              !vfs::extension_has(".tar.gz", vfs::FORMAT_CAP_RAW_STREAM), "archive properties: zip members apart, lone streams");
        check(reg.get_file_dialog_filter(vfs::FORMAT_CAP_VOLUME) == ".iso,.chd,.xiso,.cci,.cso", "the file-dialog filter of the images");
        const uint8_t plain[16] = {'M', 'I', 'C', 'R'};
        std::string err;
        bool wrapped = true;
        auto mf = std::make_shared<vfs::MemFile>(plain, sizeof plain);
        check(!reg.identify(plain, sizeof plain, sizeof plain, ".iso") && vfs::open_image(mf, nullptr, err, &wrapped) == mf && !wrapped,
              "a plain image opens as itself");
    }

    std::printf("disc layouts\n");
    {
        // The bases the hard-coded list gave before the registry, in its order.
        std::vector<uint64_t> bases;
        for (const systems::xbox::media::DiscLayout& l : systems::xbox::media::disc_layouts()) bases.push_back(l.xdvdfs_base);
        check(bases == std::vector<uint64_t>{0, 0x18300000ull, 0x0FD90000ull, 0x02080000ull}, "layout bases: as before, in order");
        bool all = true;
        for (const systems::xbox::media::DiscLayout& l : systems::xbox::media::disc_layouts()) {
            uint64_t base = ~0ull;
            const systems::xbox::media::DiscLayout* found = systems::xbox::media::find_layout(SparseImage(l.xdvdfs_base, l.xdvdfs_base + (40ull << 11)), base);
            all &= found == &l && base == l.xdvdfs_base;
        }
        check(all, "each layout is found at its base");
        uint64_t base = 0;
        check(!systems::xbox::media::find_layout(SparseImage(0x1000000ull, 0x2000000ull), base) &&
              !systems::xbox::media::find_xdvdfs(vfs::MemFile(std::vector<uint8_t>(4096)), base), "an image in no layout is read raw");
    }

    std::printf("CCI and CSO images\n");
    {
        uint8_t out[2048];
        check(vfs::lz4_decode_block(kLz4Block1, sizeof kLz4Block1, out, sizeof out) == 2048 &&
              std::memcmp(out, image_block(1).data(), 2048) == 0, "LZ4: a block from lz4's high-compression encoder decodes");
        const uint8_t bad_offset[] = {0x10, 'a', 0x00, 0x00};   // match offset 0
        const uint8_t far_offset[] = {0x10, 'a', 0x05, 0x00};   // match before the start
        const std::vector<uint8_t> big = lz4_literals(image_block(2));
        check(vfs::lz4_decode_block(bad_offset, sizeof bad_offset, out, sizeof out) < 0 &&
              vfs::lz4_decode_block(far_offset, sizeof far_offset, out, sizeof out) < 0 &&
              vfs::lz4_decode_block(big.data(), big.size() - 1, out, sizeof out) < 0 &&
              vfs::lz4_decode_block(big.data(), big.size(), out, 100) < 0, "LZ4: bad offsets, truncation and overflow are refused");

        // The encoder, through the decoder: random, zero and repetitive
        // data, at sizes around the format's end limits and lengths that
        // need continuation bytes.
        {
            std::mt19937 rng(1234);
            bool round = true, ends = true, smaller = true;
            for (size_t n : {size_t(1), size_t(4), size_t(5), size_t(11), size_t(12), size_t(13), size_t(14), size_t(15),
                             size_t(16), size_t(17), size_t(19), size_t(20), size_t(31), size_t(100), size_t(255), size_t(256),
                             size_t(270), size_t(271), size_t(1000), size_t(2047), size_t(2048), size_t(2049), size_t(4096),
                             size_t(70000)}) {
                std::vector<uint8_t> rnd(n), zero(n, 0), rep(n), mix(n);
                for (uint8_t& b : rnd) b = uint8_t(rng());
                for (size_t i = 0; i < n; ++i) rep[i] = uint8_t("Xbox disc "[i % 10]);
                for (size_t i = 0; i < n; ++i) mix[i] = i % 600 < 300 ? uint8_t(rng()) : uint8_t(i / 600);
                std::vector<const std::vector<uint8_t>*> all = {&rnd, &zero, &rep, &mix};
                const std::vector<uint8_t> disc = image_block(3);
                if (n == disc.size()) all.push_back(&disc);
                for (const std::vector<uint8_t>* d : all) {
                    std::vector<uint8_t> c(n + n / 255 + 16), back(n + 64);
                    const size_t len = vfs::lz4_encode_block(d->data(), n, c.data(), c.size());
                    c.resize(len);
                    round &= len > 0 && vfs::lz4_decode_block(c.data(), len, back.data(), back.size()) == int(n) &&
                             std::memcmp(back.data(), d->data(), n) == 0;
                    ends &= lz4_ends_right(c, n);
                    if ((d == &zero || d == &rep) && n >= 256) smaller &= len < n / 4;
                }
            }
            check(round, "LZ4 encoder: random, zero and repetitive data of 1 to 70000 bytes decode back");
            check(ends, "LZ4 encoder: literals end every block, no match within its last 12 bytes");
            check(smaller, "LZ4 encoder: zero and repetitive data shrink");
            std::vector<uint8_t> rnd(2048), c(2048);
            for (uint8_t& b : rnd) b = uint8_t(rng());
            const std::vector<uint8_t> blk = image_block(1);
            check(vfs::lz4_encode_block(rnd.data(), rnd.size(), c.data(), c.size()) == 0 &&
                  vfs::lz4_encode_block(blk.data(), blk.size(), c.data(), 20) == 0 &&
                  vfs::lz4_encode_block(blk.data(), 0, c.data(), c.size()) == 0,
                  "LZ4 encoder: 0 when the output does not fit, or for no input");
        }

        const std::vector<int> seeds = {1, 2, 3, 1};
        std::string err;
        const std::vector<uint8_t> cci = make_cci(seeds, {false, true, false, false});
        check(std::string(vfs::FormatRegistry::instance().identify(cci.data(), 64, cci.size(), nullptr)->name) == "CCI", "a CCI header is recognised");
        vfs::FilePtr img = vfs::open_image(std::make_shared<vfs::MemFile>(cci), nullptr, err);
        check(reads_back(img, expected_image(seeds)), "CCI: compressed and stored blocks read back");

        // Split: name.1.cci and name.2.cci, each with its own header and index.
        const std::vector<uint8_t> p1 = make_cci({1, 2}, {false, true}), p2 = make_cci({3, 1}, {false, false});
        img = vfs::open_image(std::make_shared<vfs::MemFile>(p1), [&](int n) -> vfs::FilePtr {
            return n == 2 ? std::make_shared<vfs::MemFile>(p2) : nullptr;
        }, err);
        check(reads_back(img, expected_image(seeds)), "CCI: a split image reads as one");

        std::vector<uint8_t> broken = cci;
        broken[32] = 255;   // block 0's padding count, longer than the block
        img = vfs::open_image(std::make_shared<vfs::MemFile>(broken), nullptr, err);
        check(img && img->read(0, out, 2048) == 0 && img->read(2048, out, 2048) == 2048, "CCI: a damaged block reads short, not garbage");

        const std::vector<int> cseeds = {1, 2, 3, 2, 1};
        const auto cso = make_cso(cseeds, {1, 0, 1, 2, 1}, 99);
        check(std::string(vfs::FormatRegistry::instance().identify(cso[0].data(), 64, cso[0].size(), nullptr)->name) == "CSO", "a CSO header is recognised");
        img = vfs::open_image(std::make_shared<vfs::MemFile>(cso[0]), nullptr, err);
        check(reads_back(img, expected_image(cseeds)), "CSO: plain, LZ4 and stored frame blocks read back");
        const auto split = make_cso(cseeds, {1, 0, 1, 2, 1}, 3);
        img = vfs::open_image(std::make_shared<vfs::MemFile>(split[0]), [&](int n) -> vfs::FilePtr {
            return n == 2 ? std::make_shared<vfs::MemFile>(split[1]) : nullptr;
        }, err);
        check(split.size() == 2 && reads_back(img, expected_image(cseeds)), "CSO: name.2.cso continues where the offsets restart");
        img = vfs::open_image(std::make_shared<vfs::MemFile>(split[0]), nullptr, err);
        check(!img && err.find(".2.cso") != std::string::npos, "CSO: a missing second part is reported");

        std::string stem, ext;
        int part = 0;
        check(vfs::split_part_name("/g/Game.2.CCI", stem, part, ext) && stem == "/g/Game" && part == 2 && ext == ".CCI" &&
              !vfs::split_part_name("/g/Game.cci", stem, part, ext) && !vfs::split_part_name("/g/Game.2.zip", stem, part, ext) &&
              vfs::split_first_part("a.3.cso") == "a.1.cso" && vfs::split_first_part("a.1.cso").empty() &&
              vfs::split_first_part("Game v1.iso").empty(), "split part names");

        // On the host, through open_disc: part 2 opens the whole image.
        const fs::path cdir = dir / "cci";
        fs::create_directories(cdir);
        write_file(cdir / "Game.1.cci", p1);
        write_file(cdir / "Game.2.cci", p2);
        write_file(cdir / "Single.cso", cso[0]);
        systems::xbox::media::Disc d;
        check(systems::xbox::media::open_disc(str(cdir / "Game.2.cci"), d, err) && d.source == str(cdir / "Game.1.cci") &&
              reads_back(d.image, expected_image(seeds)), "open_disc: a split CCI from either part");
        check(systems::xbox::media::open_disc(str(cdir / "Single.cso"), d, err) && reads_back(d.image, expected_image(cseeds)), "open_disc: a CSO");
        check(vfs::is_image_extension(".cci") && vfs::is_image_extension(".CSO"), "CCI and CSO count as disc images");

        // Written by CciWriter: an image of random, zero and repetitive
        // blocks over several jobs (512 KiB each), its size no whole block.
        std::vector<uint8_t> mixed;
        std::mt19937 rng(99);
        for (int b = 0; b < 1200; ++b) {
            std::vector<uint8_t> blk(2048, 0);
            if (b % 3 == 0) for (uint8_t& x : blk) x = uint8_t(rng());
            else if (b % 3 == 1) blk = image_block(b);
            mixed.insert(mixed.end(), blk.begin(), blk.end());
        }
        mixed.resize(mixed.size() - 700);
        const fs::path wcci = cdir / "Written.cci";
        check(vfs::write_cci(vfs::MemFile(mixed), 0, mixed.size(), str(wcci), nullptr, err, 4), "CciWriter: an image written");
        std::vector<uint8_t> padded = mixed;
        padded.resize(1200 * 2048, 0);
        const std::vector<uint8_t> wbytes = slurp(wcci);
        auto get32 = [&](size_t at) { uint32_t v; std::memcpy(&v, wbytes.data() + at, 4); return v; };
        auto get64 = [&](size_t at) { uint64_t v; std::memcpy(&v, wbytes.data() + at, 8); return v; };
        check(wbytes.size() > 32 && get32(0) == 0x4D494343 && get32(4) == 32 && get64(8) == padded.size() &&
              get64(0x10) == wbytes.size() - 1201 * 4 && get32(0x18) == 2048 && wbytes[0x1C] == 1 && wbytes[0x1D] == 2 &&
              wbytes[0x1E] == 0 && wbytes[0x1F] == 0 && wbytes.size() < padded.size(),
              "CciWriter: the header (magic, size, index after the blocks, 2048, v1, shift 2), compressed");
        size_t packed = 0;
        bool aligned = true;
        for (size_t i = 0; i < 1200; ++i) {
            packed += get32(size_t(get64(0x10)) + i * 4) >> 31;
            aligned &= (get32(size_t(get64(0x10)) + (i + 1) * 4) & 0x7FFFFFFF) > (get32(size_t(get64(0x10)) + i * 4) & 0x7FFFFFFF);
        }
        check(packed == 800 && aligned, "CciWriter: random blocks stored, the others LZ4, in order");
        check(systems::xbox::media::open_disc(str(wcci), d, err) && same_all(d.image, padded) &&
              reads_back(d.image, padded), "CciWriter: the image reads back through open_cci, padded with zeros");
        // A built XDVDFS image through a CCI, read by the HLE's reader.
        const vfs::FilePtr game = systems::xbox::media::build_xdvdfs_from_host(str(dir / "Game"), err);
        const fs::path gcci = cdir / "Game.cci";
        check(game && vfs::write_cci(*game, 0, game->size(), str(gcci), nullptr, err), "CciWriter: a built XDVDFS image written");
        std::vector<uint8_t> game_bytes(game ? game->size() : 0);
        if (game) game->read(0, game_bytes.data(), game_bytes.size());
        xbe::XisoImage gx;
        xbe::XisoImage::Entry ge;
        std::vector<uint8_t> movie(300001);
        check(systems::xbox::media::open_disc(str(gcci), d, err) && d.xdvdfs && same_all(d.image, game_bytes) &&
              gx.open(str(gcci), err) && gx.lookup("media/Movie.bik", ge) && ge.size == movie.size() &&
              gx.read(ge, 0, movie.data(), movie.size()) == movie.size() && movie == data(300001, 2),
              "CciWriter: the XDVDFS image reads back identical, its files through XisoImage");
        // The same image as CSO (open_cso reads it back) and as a plain XISO.
        const fs::path wcso = cdir / "Written.cso", wiso = cdir / "Written.iso";
        check(vfs::write_cci(vfs::MemFile(mixed), 0, mixed.size(), str(wcso), nullptr, err, 3, vfs::ImageFormat::Cso),
              "CSO writer: an image written");
        const std::vector<uint8_t> cbytes = slurp(wcso);
        bool cso_hdr = cbytes.size() > 24 + 1201 * 4 && std::memcmp(cbytes.data(), "CISO", 4) == 0 && cbytes[4] == 0x18 &&
                       cbytes[0x14] == 2 && cbytes[0x15] == 2 && cbytes.size() < padded.size();
        uint64_t csize = 0;
        if (cso_hdr) std::memcpy(&csize, cbytes.data() + 8, 8);
        size_t cpacked = 0;
        for (size_t i = 0; cso_hdr && i < 1200; ++i) {
            uint32_t e;
            std::memcpy(&e, cbytes.data() + 24 + i * 4, 4);
            cpacked += e >> 31;
        }
        check(cso_hdr && csize == padded.size() && cpacked == 800, "CSO writer: the header, the index after it, LZ4 blocks flagged");
        check(systems::xbox::media::open_disc(str(wcso), d, err) && same_all(d.image, padded) && reads_back(d.image, padded),
              "CSO writer: the image reads back through open_cso");
        check(vfs::write_cci(vfs::MemFile(mixed), 0, mixed.size(), str(wiso), nullptr, err, 2, vfs::ImageFormat::Xiso) &&
              slurp(wiso) == padded, "XISO writer: the plain image, padded to whole blocks");
        // A cancel: no image, no temporary file.
        {
            vfs::CciProgress prog;
            vfs::CciWriter w;
            const fs::path ccan = cdir / "Cancelled.cci";
            bool wrote = w.open(str(ccan), err, 2, &prog) && w.write(mixed.data(), 1u << 20);
            prog.cancel = true;
            wrote = wrote && !w.write(mixed.data(), 4096) && w.error() == "cancelled" && fs::exists(w.temp_path());
            w.abort();
            check(wrote && !fs::exists(ccan) && !fs::exists(w.temp_path()), "CciWriter: a cancel leaves neither the image nor its temporary file");
        }
        // Split into parts no larger than a limit: name.1.cci, name.2.cci, ...
        {
            const fs::path sp = cdir / "Parts.cci";
            constexpr uint64_t limit = 300u << 10;
            vfs::CciWriter w;
            bool ok = w.open(str(sp), err, 3, nullptr, vfs::ImageFormat::Cci, 0, limit) && w.write(mixed.data(), mixed.size()) &&
                      w.finish(err);
            const int n = w.parts();
            bool sizes = n >= 3 && !fs::exists(sp);
            for (int k = 1; k <= n; ++k) {
                const fs::path pk = w.part_path(k);
                const std::vector<uint8_t> b = slurp(pk);
                sizes = sizes && b.size() <= limit && b.size() >= 32 &&
                        std::memcmp(b.data(), "CCIM", 4) == 0 && str(pk.filename()) == "Parts." + std::to_string(k) + ".cci";
            }
            check(ok && sizes && !fs::exists(cdir / ("Parts." + std::to_string(n + 1) + ".cci")),
                  "CciWriter: split into parts, none past the limit, each a CCI of its own");
            check(systems::xbox::media::open_disc(str(cdir / "Parts.1.cci"), d, err) && same_all(d.image, padded) &&
                  reads_back(d.image, padded) && systems::xbox::media::open_disc(str(cdir / "Parts.2.cci"), d, err) &&
                  same_all(d.image, padded), "CciWriter: the parts read back as one image, from either part");
            // Written again over an earlier image under its name: that
            // image's extra parts and its unsplit form go, or open_cci
            // would append them.
            const auto part = [&](int k) { return cdir / ("Parts." + std::to_string(k) + ".cci"); };
            d = {};   // (the parts open no more)
            std::ofstream(part(n + 1), std::ios::binary) << "stale";
            std::ofstream(part(n + 2), std::ios::binary) << "stale";
            std::ofstream(sp, std::ios::binary) << "stale";
            vfs::CciWriter w2;
            check(w2.open(str(sp), err, 3, nullptr, vfs::ImageFormat::Cci, 0, limit) && w2.write(mixed.data(), mixed.size()) &&
                  w2.finish(err) && w2.parts() == n && !fs::exists(sp) && !fs::exists(part(n + 1)) && !fs::exists(part(n + 2)) &&
                  systems::xbox::media::open_disc(str(part(1)), d, err) && same_all(d.image, padded),
                  "CciWriter: split over an earlier image: its extra parts and unsplit file removed, the parts read back");
            d = {};
            vfs::CciWriter w3;
            check(w3.open(str(sp), err, 3) && w3.write(mixed.data(), mixed.size()) && w3.finish(err) && w3.parts() == 1 &&
                  fs::exists(sp) && !fs::exists(part(1)) && !fs::exists(part(2)) &&
                  systems::xbox::media::open_disc(str(sp), d, err) && same_all(d.image, padded),
                  "CciWriter: one file over earlier parts: the parts removed, the file reads back");
            // Stale parts past a gap go too.
            d = {};
            vfs::CciWriter w5;
            std::ofstream(part(n + 2), std::ios::binary) << "stale";
            std::ofstream(part(n + 7), std::ios::binary) << "stale";
            check(w5.open(str(sp), err, 3, nullptr, vfs::ImageFormat::Cci, 0, limit) && w5.write(mixed.data(), mixed.size()) &&
                  w5.finish(err) && w5.parts() == n && !fs::exists(sp) && !fs::exists(part(n + 2)) && !fs::exists(part(n + 7)) &&
                  systems::xbox::media::open_disc(str(part(1)), d, err) && same_all(d.image, padded),
                  "CciWriter: stale parts past a gap removed, the parts read back");
#ifdef _WIN32
            const auto leftovers = [&] {   // temporary and moved-aside files
                size_t k = 0;
                for (const auto& e : fs::directory_iterator(cdir))
                    if (str(e.path().filename()).rfind("Parts.", 0) == 0 && e.path().extension() == ".tmp") ++k;
                return k;
            };
            // Files held open without delete sharing cannot move.
            const auto held_open = [&](const fs::path& p) { return std::fopen(str(p).c_str(), "rb"); };
            // A part past the new count that cannot move: finish fails, and
            // the earlier image, with more parts, stays as it was.
            {
                d = {};
                vfs::CciWriter wm;
                const bool more = wm.open(str(sp), err, 3, nullptr, vfs::ImageFormat::Cci, 0, limit / 2) &&
                                  wm.write(mixed.data(), mixed.size()) && wm.finish(err) && wm.parts() > n + 1;
                const int m = wm.parts();
                std::vector<std::vector<uint8_t>> before;
                for (int k = 1; k <= m; ++k) before.push_back(slurp(part(k)));
                std::FILE* held = held_open(part(n + 1));
                vfs::CciWriter w4;
                std::string e4;
                const bool opened = w4.open(str(sp), err, 3, nullptr, vfs::ImageFormat::Cci, 0, limit) &&
                                    w4.write(mixed.data(), mixed.size());
                const bool done = opened && w4.finish(e4);
                if (held) std::fclose(held);
                bool same = held != nullptr;
                for (int k = 1; same && k <= m; ++k) same = slurp(part(k)) == before[size_t(k - 1)];
                check(more && opened && !done && e4.find("cannot move") != std::string::npos && same && !fs::exists(part(m + 1)) &&
                          leftovers() == 0 && systems::xbox::media::open_disc(str(part(1)), d, err) && same_all(d.image, padded),
                      "CciWriter: a part past the new count that cannot move: finish fails, the earlier image intact and readable");
            }
            // The other form, held: harmless, the new image is kept.
            {
                d = {};
                std::ofstream(sp, std::ios::binary) << "stale";
                std::FILE* held = held_open(sp);
                vfs::CciWriter ws;
                const bool done = ws.open(str(sp), err, 3, nullptr, vfs::ImageFormat::Cci, 0, limit) &&
                                  ws.write(mixed.data(), mixed.size()) && ws.finish(err) && ws.parts() == n;
                if (held) std::fclose(held);
                check(held && done && fs::exists(sp) && !fs::exists(part(n + 1)) && leftovers() == 0 &&
                          systems::xbox::media::open_disc(str(part(1)), d, err) && same_all(d.image, padded),
                      "CciWriter: split beside an unsplit file that cannot move: the parts kept and read back");
                d = {};
                fs::remove(sp);
                held = held_open(part(1));
                vfs::CciWriter w6;
                const bool one = w6.open(str(sp), err, 3) && w6.write(mixed.data(), mixed.size()) && w6.finish(err) &&
                                 w6.parts() == 1;
                if (held) std::fclose(held);
                check(held && one && fs::exists(part(1)) && !fs::exists(part(2)) && leftovers() == 0 &&
                          systems::xbox::media::open_disc(str(sp), d, err) && same_all(d.image, padded),
                      "CciWriter: one file beside a part that cannot move: the file kept and read back");
                d = {};
                fs::remove(part(1));
            }
#endif
            vfs::CciWriter w1;
            check(w1.open(str(cdir / "One.cci"), err, 2, nullptr, vfs::ImageFormat::Cci, 0, 64u << 20) &&
                  w1.write(mixed.data(), mixed.size()) && w1.finish(err) && w1.parts() == 1 && fs::exists(cdir / "One.cci") &&
                  !fs::exists(cdir / "One.1.cci"), "CciWriter: an image under the limit is one file, under its name");
            vfs::CciWriter wc;
            vfs::CciProgress prog;
            // (One thread: the fifth job waits for the first, which is
            // written, in parts, before the cancel.)
            bool wrote = wc.open(str(cdir / "Gone.cci"), err, 1, &prog, vfs::ImageFormat::Cci, 0, 64u << 10) &&
                         wc.write(mixed.data(), mixed.size());
            const auto gone = [&] {
                size_t n = 0;
                for (const auto& e : fs::directory_iterator(cdir))
                    if (str(e.path().filename()).rfind("Gone.", 0) == 0) ++n;
                return n;
            };
            const size_t during = gone();
            prog.cancel = true;
            wrote = wrote && !wc.write(mixed.data(), 4096);
            wc.abort();
            check(wrote && during >= 2 && gone() == 0, "CciWriter: a cancelled split image leaves no part and no temporary file");
        }
        // A full dump's game partition, its filler left out.
        {
            namespace media = systems::xbox::media;
            constexpr uint64_t base = 0x02080000ull, vsectors = 400;   // (the XGD3 layout)
            DumpImage dump(base, vsectors);
            dump_volume(dump, 40, 100);
            const fs::path whole = cdir / "Dump whole.cci", trim = cdir / "Dump trimmed.cci";
            bool trimmed = false;
            check(vfs::write_cci(dump, base, vsectors * 2048, str(whole), nullptr, err) &&
                  media::write_xdvdfs_volume(dump, base, vsectors * 2048, str(trim), nullptr, err, 2, vfs::ImageFormat::Cci, &trimmed) &&
                  trimmed, "a full dump's volume written, trimmed");
            bool same = media::open_disc(str(trim), d, err) && d.xdvdfs && d.xdvdfs_base == 0 && d.image->size() == 203 * 2048;
            for (uint64_t s = 0; same && s < 203; ++s) {
                std::vector<uint8_t> got(2048);
                same = d.image->read_exact(s * 2048, got.data(), 2048) && got == dump.volume_sector(s);
            }
            xbe::XisoImage tx;
            xbe::XisoImage::Entry ta, tb;
            std::vector<uint8_t> ga(3000), gb(5000);
            check(same && tx.open(str(trim), err) && tx.lookup("a.bin", ta) && tx.lookup("sub/b.bin", tb) &&
                  tx.read(ta, 0, ga.data(), ga.size()) == ga.size() && tx.read(tb, 0, gb.data(), gb.size()) == gb.size() &&
                  ga == data(3000, 41) && gb == data(5000, 42),
                  "trimmed: every sector the volume uses at its offset, the filler zeros, the end after sub/b.bin; files read");
            const uint64_t ws = fs::file_size(whole), ts = fs::file_size(trim);
            std::printf("    a %llu-sector volume: %llu bytes whole, %llu trimmed\n", (unsigned long long)vsectors,
                        (unsigned long long)ws, (unsigned long long)ts);
            check(ts * 20 < ws, "trimmed: a twentieth of the whole volume's CCI or less");
            // A folder's table placed before the table that names it: not
            // followed in one pass, so the volume is written whole.
            DumpImage back(base, vsectors);
            dump_volume(back, 100, 40);
            const fs::path bw = cdir / "Dump back.cci";
            std::vector<uint8_t> all(vsectors * 2048);
            back.read(base, all.data(), all.size());
            check(media::write_xdvdfs_volume(back, base, vsectors * 2048, str(bw), nullptr, err, 2, vfs::ImageFormat::Cci, &trimmed) &&
                  !trimmed && media::open_disc(str(bw), d, err) && same_all(d.image, all),
                  "a table before the one naming it: the volume written whole, as it is");
            // CSO keeps the volume's size (its index comes first), the filler zeros.
            const fs::path tc = cdir / "Dump trimmed.cso";
            std::vector<uint8_t> want(vsectors * 2048, 0);
            for (uint64_t sct = 0; sct < 203; ++sct) {
                const std::vector<uint8_t> v = dump.volume_sector(sct);
                std::memcpy(&want[sct * 2048], v.data(), 2048);
            }
            check(media::write_xdvdfs_volume(dump, base, vsectors * 2048, str(tc), nullptr, err, 2, vfs::ImageFormat::Cso, &trimmed) &&
                  trimmed && media::open_disc(str(tc), d, err) && same_all(d.image, want), "trimmed as CSO: the volume's size, the filler zeros");
            // Extents inside and across others (a file within a larger
            // one, one overlapping its end): every sector of their union
            // is kept.
            const auto descriptor = [](DumpImage& img, uint32_t root, uint32_t root_size) {
                std::vector<uint8_t> vd(2048, 0);
                std::memcpy(vd.data(), "MICROSOFT*XBOX*MEDIA", 20);
                std::memcpy(&vd[20], &root, 4);
                std::memcpy(&vd[24], &root_size, 4);
                std::memcpy(&vd[0x7EC], "MICROSOFT*XBOX*MEDIA", 20);
                img.sectors[32] = vd;
            };
            DumpImage nest(base, vsectors);
            descriptor(nest, 40, 2048);
            nest.sectors[40] = xdvdfs_table({{"big.bin", 50, 100 * 2048, false}, {"in.bin", 60, 10 * 2048, false},
                                             {"over.bin", 140, 20 * 2048, false}});
            for (uint32_t sct = 50; sct < 160; ++sct) nest.sectors[sct] = data(2048, sct);
            const fs::path nc = cdir / "Dump nested.cci";
            bool nsame = media::write_xdvdfs_volume(nest, base, vsectors * 2048, str(nc), nullptr, err, 2, vfs::ImageFormat::Cci, &trimmed) &&
                         trimmed && media::open_disc(str(nc), d, err) && d.image->size() == 160 * 2048;
            for (uint64_t sct = 0; nsame && sct < 160; ++sct) {
                std::vector<uint8_t> got(2048);
                nsame = d.image->read_exact(sct * 2048, got.data(), 2048) && got == nest.volume_sector(sct);
            }
            check(nsame, "nested and overlapping extents: trimmed, every sector of their union kept");
            // A damaged table size past the volume's end: the volume is
            // written whole.
            DumpImage huge(base, vsectors);
            dump_volume(huge, 40, 100);
            descriptor(huge, 40, 0xFFFFF000u);
            huge.read(base, all.data(), all.size());
            const fs::path hc = cdir / "Dump huge table.cci";
            check(media::write_xdvdfs_volume(huge, base, vsectors * 2048, str(hc), nullptr, err, 2, vfs::ImageFormat::Cci, &trimmed) &&
                  !trimmed && media::open_disc(str(hc), d, err) && same_all(d.image, all),
                  "a table size past the volume's end: the volume written whole, as it is");
            // A damaged table size within a full-size volume (0xFFFFF000
            // bytes from sector 40 of 2.2M): the walk stops at the volume
            // descriptor, not after buffering it, and the volume is written
            // whole from its start.  (Cancelled after 64 MiB read: the
            // whole write is 4.5 GB.)
            {
                constexpr uint64_t big = 2200000;
                DumpImage large(base, big);
                dump_volume(large, 40, 100);
                descriptor(large, 40, 0xFFFFF000u);
                vfs::CciProgress prog;
                large.stop = &prog;
                large.stop_after = 64u << 20;
                const fs::path lc = cdir / "Dump large table.cci";
                const bool wrote = media::write_xdvdfs_volume(large, base, big * 2048, str(lc), &prog, err, 2, vfs::ImageFormat::Cci, &trimmed);
                check(!wrote && err == "cancelled" && large.restarted && !fs::exists(lc),
                      "a table size of 4 GiB in a full-size volume: not buffered, the volume written whole from its start");
            }
        }
    }

    std::printf("the CCI cache\n");
    {
        const fs::path cc = dir / "ccicache";
        vfs::set_cci_cache_dir(str(cc));
        const std::string a = vfs::cci_cache_path("/g/a.7z|1|2!/Game", "Game: One?"),
                          b = vfs::cci_cache_path("/g/a.7z|1|3!/Game", "Game: One?");
        const std::string an = str(vfs::u8path(a).filename());
        check(vfs::u8path(a).parent_path() == cc && an.size() == std::string("Game_ One_ [0123456789abcdef].cci").size() &&
              an.compare(0, 11, "Game_ One_ ") == 0 && a != b && a == vfs::cci_cache_path("/g/a.7z|1|2!/Game", "Game: One?"),
              "cache names: the title readable, a hash of the identity (size and time in it)");
        const std::string longn = str(vfs::u8path(vfs::cci_cache_path("x", std::string(200, 'L') + "\xc3\xa9")).filename());
        check(longn.size() == 80 + 23 && vfs::is_cci_cache_name(longn) &&
              str(vfs::u8path(vfs::cci_cache_path("y", "")).filename()).compare(0, 5, "disc ") == 0,
              "cache names: long titles cut, an empty one named");
        const std::string as_cso = vfs::cci_cache_path("/g/a.7z|1|2!/Game", "Game: One?", vfs::CacheFormat::Cso),
                          as_iso = vfs::cci_cache_path("/g/a.7z|1|2!/Game", "Game: One?", vfs::CacheFormat::Xiso);
        const auto stem = [](const std::string& p) { return str(vfs::u8path(p).stem()); };
        check(vfs::u8path(as_cso).extension() == ".cso" && vfs::u8path(as_iso).extension() == ".iso" &&
              stem(as_cso) != stem(a) && stem(as_iso) != stem(a) && stem(as_cso) != stem(as_iso) &&
              vfs::is_cci_cache_name(str(vfs::u8path(as_cso).filename())) && vfs::is_cci_cache_name(str(vfs::u8path(as_iso).filename())),
              "cache names: the format is part of the key (hash and extension)");
        vfs::CacheFormat fmt = vfs::CacheFormat::Off;
        check(vfs::cache_format_from_name("CSO", fmt) && fmt == vfs::CacheFormat::Cso && !vfs::cache_format_from_name("zip", fmt) &&
              std::string(vfs::cache_format_name(vfs::CacheFormat::Xiso)) == "xiso", "cache format names");
        bool tmp = false;
        check(vfs::is_cci_cache_name(an) && vfs::is_cci_cache_name(an + ".1234.tmp", &tmp) && tmp &&
              !vfs::is_cci_cache_name("ford2.cci") && !vfs::is_cci_cache_name("Game [0123].cci") &&
              !vfs::is_cci_cache_name("Game [0123456789ABCDEF].cci") && !vfs::is_cci_cache_name(an + ".tmp") &&
              !vfs::is_cci_cache_name(an + ".x1.tmp"), "only the cache's own names count");
        // Four cache files of 1 MiB, oldest first, and files of others.
        fs::create_directories(cc);
        std::vector<uint8_t> mib(1u << 20, 0);
        std::memcpy(mib.data(), "CCIM", 4);
        const auto now = fs::file_time_type::clock::now();
        std::vector<fs::path> c;
        for (int i = 0; i < 4; ++i) {
            c.push_back(vfs::u8path(vfs::cci_cache_path("ident" + std::to_string(i), "T" + std::to_string(i))));
            write_file(c.back(), mib);
            fs::last_write_time(c.back(), now - std::chrono::hours(10 - i));
        }
        write_file(cc / "mine.cci", mib);
        write_file(cc / "notes.txt", std::vector<uint8_t>(1u << 20, 0));
        fs::last_write_time(cc / "mine.cci", now - std::chrono::hours(100));
        const fs::path old_tmp = c[0].string() + ".77.tmp", new_tmp = c[1].string() + ".78.tmp";
        write_file(old_tmp, mib);
        write_file(new_tmp, mib);
        fs::last_write_time(old_tmp, now - std::chrono::hours(48));
        std::string err;
        vfs::set_cci_cache_limit(5u << 20);   // four files and a running conversion's 1 MiB
        check(vfs::cci_cache_make_room(0, err) && fs::exists(c[0]) && !fs::exists(old_tmp) && fs::exists(new_tmp),
              "make_room: what fits stays; a temporary file over a day old goes, a fresh one stays");
        check(vfs::cci_cache_make_room(2u << 20, err) && !fs::exists(c[0]) && !fs::exists(c[1]) && fs::exists(c[2]) &&
              fs::exists(c[3]), "make_room: the least recently used go first, until the new one fits");
        const bool used = vfs::cci_cache_use(str(c[2])), notes = vfs::cci_cache_use(str(cc / "notes.txt")),
                   gone = vfs::cci_cache_use(str(c[0]));
        check(used && !notes && !gone,
              "use: a cache file there is marked used; others are not CCIs");
        check(vfs::cci_cache_make_room(3u << 20, err, str(c[2])) && fs::exists(c[2]) && !fs::exists(c[3]),
              "make_room: the one used last (or kept) stays, the older one goes");
        check(!vfs::cci_cache_make_room(5u << 20, err) && err.find("room") != std::string::npos && fs::exists(c[2]),
              "make_room: false when even an empty cache would not do");
        check(vfs::cci_cache_usage() == (2u << 20), "usage: the cache's files (a temporary one too), not the others");
        // The image a running title reads: make_room and clear leave it.
        write_file(as_cso, mib);
        fs::last_write_time(vfs::u8path(as_cso), now - std::chrono::hours(50));
        fs::last_write_time(c[2], now - std::chrono::hours(60));   // the oldest now
        vfs::cci_cache_keep(str(c[2]));
        check(vfs::cci_cache_make_room(3u << 20, err) && fs::exists(c[2]) && !fs::exists(vfs::u8path(as_cso)),
              "make_room: the running title's image stays, though used longest ago");
        check(!vfs::cci_cache_make_room(4u << 20, err) && fs::exists(c[2]), "make_room: no room rather than the running title's image");
        write_file(as_cso, mib);
        uint64_t kept_bytes = 0;
        check(vfs::cci_cache_clear(&kept_bytes) == (1u << 20) && kept_bytes == (1u << 20) && fs::exists(c[2]) &&
              fs::exists(new_tmp) && vfs::cci_cache_usage() == (2u << 20),
              "clear: the running title's image and a running conversion's temporary file stay");
        vfs::cci_cache_keep("");
        fs::last_write_time(new_tmp, now - std::chrono::hours(48));
        check(vfs::cci_cache_clear(&kept_bytes) == (2u << 20) && kept_bytes == 0 && vfs::cci_cache_usage() == 0,
              "clear: every cache file goes (none kept, none reported kept)");
        check(fs::exists(cc / "mine.cci") && fs::exists(cc / "notes.txt"), "files the cache did not name are never removed");
        vfs::set_cci_cache_limit(0);
        check(vfs::cci_cache_limit() == 64ull << 30 || std::getenv("XERMU_CCI_CACHE_LIMIT_GB"), "the limit: 64 GiB by default");
    }

    std::printf("split ISO images\n");
    {
        // An XISO split in three (as dumps are at FATX's 4 GiB file limit),
        // the cuts off sector boundaries.
        std::string err;
        const vfs::FilePtr img = systems::xbox::media::build_xdvdfs_from_host(str(dir / "Game"), err);
        std::vector<uint8_t> iso(img ? img->size() : 0);
        if (img) img->read(0, iso.data(), iso.size());
        const size_t cut1 = 70001, cut2 = iso.size() - 3000;
        const fs::path sdir = dir / "split";
        fs::create_directories(sdir);
        write_file(sdir / "Game.1.iso", {iso.begin(), iso.begin() + ptrdiff_t(cut1)});
        write_file(sdir / "Game.2.iso", {iso.begin() + ptrdiff_t(cut1), iso.begin() + ptrdiff_t(cut2)});
        write_file(sdir / "Game.3.iso", {iso.begin() + ptrdiff_t(cut2), iso.end()});
        systems::xbox::media::Disc d;
        check(img && systems::xbox::media::open_disc(str(sdir / "Game.3.iso"), d, err) && d.source == str(sdir / "Game.1.iso") &&
              d.xdvdfs && same_all(d.image, iso), "open_disc: a split XISO from any part, read as one");
        check(d.image && same_at(*d.image, iso, cut1 - 100, 200) && same_at(*d.image, iso, cut2 - 5, 3005), "reads across the cuts");
        // A lone ISO whose name looks like a part: an image of its own.
        write_file(sdir / "Solo v1.2.iso", iso);
        check(systems::xbox::media::open_disc(str(sdir / "Solo v1.2.iso"), d, err) && d.source == str(sdir / "Solo v1.2.iso") &&
              same_all(d.image, iso), "a lone \"v1.2.iso\": itself");
        write_file(sdir / "Lone.1.iso", iso);
        check(systems::xbox::media::open_disc(str(sdir / "Lone.1.iso"), d, err) && same_all(d.image, iso), "a lone part 1: itself");
        // In an archive: part 1 is the title, a lone later part one too.
        Members m;
        m.add("Game.1.iso", {iso.begin(), iso.begin() + ptrdiff_t(cut1)}).add("Game.2.iso", {iso.begin() + ptrdiff_t(cut1), iso.end()})
         .add("Other.2.xiso", iso);
        const fs::path arc = dir / "split.zip";
        check(write_archive(arc, Kind::Zip, m.v), "a zip with a split XISO and a lone part 2");
        check(vfs::find_launch_files(str(arc)) == std::vector<std::string>{str(arc) + "!/Game.1.iso", str(arc) + "!/Other.2.xiso"},
              "find_launch_files: part 1 stands for its image; a lone part 2 for itself");
        check(systems::xbox::media::open_disc(str(arc), d, err) && d.xdvdfs && same_all(d.image, iso), "open_disc: the split XISO in it");
    }

    std::printf("CHD images\n");
    {
        std::string err;
        const vfs::FilePtr img = systems::xbox::media::build_xdvdfs_from_host(str(dir / "Game"), err);
        std::vector<uint8_t> iso(img ? img->size() : 0);
        if (img) img->read(0, iso.data(), iso.size());
        const std::vector<uint8_t> chd = make_chd(iso, 8192);
        bool wrapped = false;
        const vfs::FilePtr plain = vfs::open_image(std::make_shared<vfs::MemFile>(chd), nullptr, err, &wrapped);
        check(img && wrapped && same_all(plain, iso) && same_at(*plain, iso, 8192 - 10, 30) && chd.size() < iso.size(),
              "CHD: an uncompressed v5 image reads back, zero hunks too");
        std::vector<uint8_t> cut(chd.begin(), chd.begin() + 100);
        check(!vfs::open_image(std::make_shared<vfs::MemFile>(cut), nullptr, err) && err.find("CHD") == 0, "CHD: a truncated one is refused");
        const fs::path cdir = dir / "chd";
        fs::create_directories(cdir);
        write_file(cdir / "Game.chd", chd);
        systems::xbox::media::Disc d;
        check(systems::xbox::media::open_disc(str(cdir / "Game.chd"), d, err) && d.xdvdfs && same_all(d.image, iso), "open_disc: an XISO in a CHD");
        Members m;
        m.add("a_pc.iso", data(40 * 2048, 5)).add("Game.chd", chd);
        const fs::path arc = dir / "chd.zip";
        check(write_archive(arc, Kind::Zip, m.v) &&
              vfs::find_launch_files(str(arc)) == std::vector<std::string>{str(arc) + "!/Game.chd", str(arc) + "!/a_pc.iso"},
              "find_launch_files: an XDVDFS CHD with the XDVDFS images");
    }

    std::printf("conversion before the first start\n");
    {
        namespace media = systems::xbox::media;
        std::string err;
        vfs::set_cci_cache_dir(str(dir / "convcache"));
        vfs::set_cci_cache_limit(1ull << 30);
        // What is slow to read: archives, titles in them, CHDs.
        check(media::converts_to_cci("a.7z") && media::converts_to_cci("a.zip!/Game") && media::converts_to_cci("a.zip!/b.iso") &&
              media::converts_to_cci("g.chd") && media::converts_to_cci("a.tar.gz") && !media::converts_to_cci("g.iso") &&
              !media::converts_to_cci("g.xiso") && !media::converts_to_cci("g.cci") && !media::converts_to_cci("g.cso") &&
              !media::converts_to_cci("g/default.xbe") && !media::converts_to_cci("a.zip!/Samples/x.xbe") &&
              !media::converts_to_cci(str(dir / "Game")), "converted: archives, titles in them, CHDs; not plain images, CCI, CSO, XBEs, folders");
        // A game folder in a solid 7z, a folder below it, the XBE last.
        Members gm;
        gm.add("Game Three/maps/", {}, true).add("Game Three/maps/b.map", data(300000, 21)).add("Game Three/maps/a.map", data(200001, 22))
          .add("Game Three/Empty.dat").add("Game Three/media/sub/deep.bin", data(5000, 23))
          .add("Game Three/default.xbe", titled_xbe(0x41420004, "Game Three"));
        const fs::path g7 = dir / "Game Three.7z";
        check(write_archive(g7, Kind::SevenZip, gm.v), "a 7z holding a game folder");
        const auto vfs_files = [&] {
            size_t n = 0;
            for (const auto& e : fs::directory_iterator(dir / "cache")) n += e.path().extension() == ".ok";
            return n;
        };
        const size_t decoded_before = vfs_files();
        media::CciTarget t;
        check(media::cci_target(str(g7), vfs::CacheFormat::Cci, t, err) && t.disc == str(g7) + "!/Game Three" && !t.cached &&
              str(vfs::u8path(t.cci).filename()).compare(0, 12, "Game Three [") == 0 && vfs::u8path(t.cci).extension() == ".cci",
              "target: the archive's game folder, a cache name after it");
        vfs::CciProgress prog;
        const bool converted = media::convert_to_cci(t, prog, err, 3);
        check(converted && fs::exists(vfs::u8path(t.cci)) && prog.done == prog.total && prog.total > 0, "converted in one pass");
        check(vfs_files() == decoded_before, "nothing went to the disc cache");
        xbe::XisoImage x;
        xbe::XisoImage::Entry e;
        bool same = x.open(t.cci, err);
        for (const Member& m : gm.v) {
            if (m.dir) continue;
            const std::string rel = m.name.substr(std::string("Game Three/").size());
            std::vector<uint8_t> got(m.bytes.size());
            same = same && x.lookup(rel, e) && e.size == m.bytes.size() && x.read(e, 0, got.data(), got.size()) == got.size() &&
                   got == m.bytes;
        }
        check(same, "the CCI's XDVDFS holds every file, read back identical");
        media::CciTarget again;
        check(media::cci_target(str(g7) + "!/Game Three", vfs::CacheFormat::Cci, again, err) && again.cci == t.cci && again.cached,
              "the same title again: its CCI, cached");
        media::CciTarget as_cso;
        vfs::CciProgress p2;
        check(media::cci_target(str(g7), vfs::CacheFormat::Cso, as_cso, err) && as_cso.cci != t.cci && !as_cso.cached &&
              media::convert_to_cci(as_cso, p2, err) && x.open(as_cso.cci, err) && x.lookup("maps/b.map", e) && e.size == 300000,
              "as CSO: a cache file of its own, read back");
        check(fs::exists(vfs::u8path(t.cci)), "the CCI stays beside it (the LRU decides)");
        // A cancel: nothing left.
        media::CciTarget xt;
        vfs::CciProgress cancelled;
        cancelled.cancel = true;
        check(media::cci_target(str(g7), vfs::CacheFormat::Xiso, xt, err) && !media::convert_to_cci(xt, cancelled, err) &&
              !fs::exists(vfs::u8path(xt.cci)), "a cancelled conversion leaves no file");
        bool tmp_left = false;
        for (const auto& f : fs::directory_iterator(dir / "convcache")) tmp_left |= f.path().extension() == ".tmp";
        check(!tmp_left, "nor a temporary one");
        // An XISO in a zip, and a CHD on the host: the XDVDFS image itself.
        const vfs::FilePtr img = media::build_xdvdfs_from_host(str(dir / "Game"), err);
        std::vector<uint8_t> iso(img ? img->size() : 0);
        if (img) img->read(0, iso.data(), iso.size());
        const fs::path iz = dir / "iso.zip";
        check(write_archive(iz, Kind::Zip, Members().add("Disc.iso", iso).v), "a zip holding an XISO");
        media::CciTarget it;
        vfs::CciProgress p3;
        media::Disc d;
        check(media::cci_target(str(iz), vfs::CacheFormat::Cci, it, err) && it.disc == str(iz) + "!/Disc.iso" &&
              media::convert_to_cci(it, p3, err) && media::open_disc(it.cci, d, err) && same_all(d.image, iso),
              "an XISO in a zip: the same image, as a CCI");
        media::CciTarget ct;
        vfs::CciProgress p4;
        check(media::cci_target(str(dir / "chd" / "Game.chd"), vfs::CacheFormat::Cci, ct, err) &&
              media::convert_to_cci(ct, p4, err) && media::open_disc(ct.cci, d, err) && same_all(d.image, iso),
              "a CHD: the same image, as a CCI");
        // A lone compressed stream does not say its size: it starts as it is.
        const fs::path ixz = dir / "Disc.iso.xz";
        media::CciTarget lt;
        check(write_archive(ixz, Kind::RawXz, Members().add("Disc.iso", data(70000, 31)).v) &&
              media::cci_target(str(ixz) + "!/Disc.iso", vfs::CacheFormat::Cci, lt, err) && !lt.cached && !lt.as_is.empty(),
              "a disc in a lone .xz: not converted (its size is not in the archive), started as it is");
        // An XISO in a lone .xz or .gz: its leading zero sectors, which
        // libarchive takes for an empty tar, are the image's, so the stream
        // is found as its disc and read whole.
        for (const Kind k : {Kind::RawXz, Kind::RawGz}) {
            const fs::path lone = dir / (k == Kind::RawXz ? "Lone.iso.xz" : "Lone.iso.gz");
            media::CciTarget lx;
            const bool written = write_archive(lone, k, Members().add("Lone.iso", iso).v);
            const std::vector<vfs::Entry> ll = vfs::list(str(lone));
            check(written && ll.size() == 1 && ll[0].name == "Lone.iso" &&
                  vfs::find_launch_files(str(lone)) == std::vector<std::string>{str(lone) + "!/Lone.iso"} &&
                  media::cci_target(str(lone), vfs::CacheFormat::Cci, lx, err) && lx.disc == str(lone) + "!/Lone.iso" &&
                  !lx.as_is.empty() && media::open_disc(str(lone), d, err) && same_all(d.image, iso) &&
                  media::open_disc(str(lone) + "!/Lone.iso", d, err, vfs::Access::Scan) && same_all(d.image, iso),
                  k == Kind::RawXz ? "an XISO in a lone .xz: found as its disc, read whole (random access and forward)"
                                   : "an XISO in a lone .gz: found as its disc, read whole (random access and forward)");
        }
        // An ISO 9660 layout (zero sectors, then its descriptor at sector
        // 16) is a volume too; zeros alone, and a tar.xz of no files, are no
        // archive; a tar.xz whose member is an XISO is the tar.
        {
            std::vector<uint8_t> dump(40 * 2048, 0);
            std::memcpy(&dump[16 * 2048], "\x01" "CD001", 6);
            const fs::path dxz = dir / "Dump.iso.xz", zxz = dir / "Zeros.bin.xz", etx = dir / "Empty.tar.xz",
                           itx = dir / "Iso.tar.xz";
            const bool dw = write_archive(dxz, Kind::RawXz, Members().add("Dump.iso", dump).v);
            const std::vector<vfs::Entry> dl = vfs::list(str(dxz));
            check(dw && dl.size() == 1 &&
                  dl[0].name == "Dump.iso" && same_all(vfs::open(str(dxz) + "!/Dump.iso", err), dump),
                  "a lone .xz of an ISO 9660 layout: its one member");
            check(write_archive(zxz, Kind::RawXz, Members().add("Zeros.bin", std::vector<uint8_t>(40 * 2048, 0)).v) &&
                  vfs::list(str(zxz)).empty() && !vfs::open(str(zxz) + "!/Zeros.bin", err),
                  "a lone .xz of zeros only: an empty tar, as before");
            check(write_archive(etx, Kind::TarXz, {}) && vfs::list(str(etx)).empty(), "a tar.xz of no files: no archive");
            const bool iw = write_archive(itx, Kind::TarXz, Members().add("Game/Disc.iso", iso).v);
            const std::vector<vfs::Entry> il = vfs::list(str(itx));
            check(iw && il.size() == 1 &&
                  il[0].name == "Game" && same_all(vfs::open(str(itx) + "!/Game/Disc.iso", err), iso),
                  "a tar.xz holding an XISO: still the tar");
        }
        // A full dump in a zip: its game partition converted, the filler
        // left out.
        {
            DumpImage dump(0x02080000ull, 400);
            dump_volume(dump, 40, 100);
            std::vector<uint8_t> bytes(size_t(dump.size()));
            dump.read(0, bytes.data(), bytes.size());
            const fs::path dz = dir / "Dump.zip";
            media::CciTarget dt;
            vfs::CciProgress pd;
            check(write_archive(dz, Kind::Zip, Members().add("Dump.iso", bytes).v) &&
                  media::cci_target(str(dz), vfs::CacheFormat::Cci, dt, err) && dt.as_is.empty() &&
                  media::convert_to_cci(dt, pd, err) && media::open_disc(dt.cci, d, err) && d.xdvdfs_base == 0 &&
                  d.image->size() == 203 * 2048 && pd.done.load() == pd.total.load() && pd.total.load() == 400 * 2048,
                  "a full dump in a zip: converted, the game partition alone, its filler left out");
        }
        // A CSO in a lone .xz: its size is in its header, so it converts.
        const fs::path cso_src = dir / "Game.cso", cxz = dir / "Game.cso.xz";
        media::CciTarget wt;
        vfs::CciProgress p5;
        check(img && vfs::write_cci(*img, 0, img->size(), str(cso_src), nullptr, err, 2, vfs::ImageFormat::Cso) &&
              write_archive(cxz, Kind::RawXz, Members().add("Game.cso", slurp(cso_src)).v) &&
              media::cci_target(str(cxz), vfs::CacheFormat::Cci, wt, err) && wt.as_is.empty() && !wt.cached &&
              media::convert_to_cci(wt, p5, err) && media::open_disc(wt.cci, d, err) && same_all(d.image, iso),
              "a CSO in a lone .xz: converted (the size from its header), the same image");
        // A folder spelled two ways in the members' paths (MAPS/, maps/) is
        // one folder on the disc, holding both files.
        const fs::path cf = dir / "Case Game.7z";
        const std::vector<uint8_t> ma = data(3000, 1), mb = data(5000, 2);
        media::CciTarget cft;
        vfs::CciProgress p6;
        check(write_archive(cf, Kind::SevenZip, Members().add("Case Game/default.xbe", titled_xbe(0x41420005, "Case Game"))
                                                    .add("Case Game/MAPS/a.bin", ma).add("Case Game/maps/b.bin", mb).v) &&
              media::cci_target(str(cf), vfs::CacheFormat::Cci, cft, err) && cft.as_is.empty() &&
              media::convert_to_cci(cft, p6, err),
              "a game folder with MAPS/a.bin and maps/b.bin: converted");
        const auto both = [&](const std::string& image_path, vfs::FilePtr image) {
            xbe::XisoImage xi;
            xbe::XisoImage::Entry ea, eb, ed;
            std::string xe;
            std::vector<uint8_t> ga(ma.size()), gb(mb.size());
            return (image ? xi.open(image, image_path, xe) : xi.open(image_path, xe)) &&
                   xi.lookup("MAPS/a.bin", ea) && xi.lookup("MAPS/b.bin", eb) && xi.lookup("maps", ed) &&
                   xi.read(ea, 0, ga.data(), ga.size()) == ga.size() && ga == ma &&
                   xi.read(eb, 0, gb.data(), gb.size()) == gb.size() && gb == mb;
        };
        media::Disc cd;
        std::string ce;
        check(both(cft.cci, nullptr), "its CCI: both files in one folder, read back identical");
        check(media::open_disc(str(cf), cd, ce) && both(str(cf), cd.image) &&
              media::open_disc(str(cf), cd, ce, vfs::Access::Scan) && both(str(cf), cd.image),
              "open_disc (conversion Off): both files in one folder, identical");
        // Two files whose names differ only in case: no disc, converted or not.
        const fs::path cc2 = dir / "Clash Game.7z";
        media::CciTarget cct;
        check(write_archive(cc2, Kind::SevenZip, Members().add("Clash Game/default.xbe", titled_xbe(0x41420006, "Clash Game"))
                                                     .add("Clash Game/media/A.xmv", data(100, 1)).add("Clash Game/media/a.xmv", data(100, 2)).v) &&
              !media::cci_target(str(cc2), vfs::CacheFormat::Cci, cct, err) && err.find("only in case") != std::string::npos,
              "a game folder with media/A.xmv and media/a.xmv: refused for conversion, the error naming it");
        check(!media::open_disc(str(cc2), cd, ce) && ce.find("a.xmv") != std::string::npos && ce.find("only in case") != std::string::npos &&
              !media::open_disc(str(cc2), cd, ce, vfs::Access::Scan),
              "open_disc refuses it too (conversion Off), the error naming it");
        // A path listed twice, apart (tar -r): one file, the first copy,
        // converted or not.  (The copies the same size: one disc-cache key.)
        const fs::path dup = dir / "Dup Game.tar.xz";
        const std::vector<uint8_t> v1 = data(3000, 41), v2 = data(3000, 42), vb = data(2000, 43);
        media::CciTarget dt;
        vfs::CciProgress p7;
        check(write_archive(dup, Kind::TarXz, Members().add("Dup Game/default.xbe", titled_xbe(0x41420007, "Dup Game"))
                                                   .add("Dup Game/a.bin", v1).add("Dup Game/b.bin", vb).add("Dup Game/a.bin", v2).v) &&
              media::cci_target(str(dup), vfs::CacheFormat::Cci, dt, err) && media::convert_to_cci(dt, p7, err),
              "a game folder with a.bin, b.bin, then a.bin again: converted");
        const auto first_one = [&](vfs::FilePtr image, const std::string& p) {
            xbe::XisoImage xi;
            xbe::XisoImage::Entry ea, eb;
            std::string xe;
            std::vector<uint8_t> g(v1.size()), h(vb.size());
            return (image ? xi.open(image, p, xe) : xi.open(p, xe)) && xi.lookup("a.bin", ea) && ea.size == v1.size() &&
                   xi.read(ea, 0, g.data(), g.size()) == g.size() && g == v1 && xi.lookup("b.bin", eb) &&
                   xi.read(eb, 0, h.data(), h.size()) == h.size() && h == vb;
        };
        check(first_one(nullptr, dt.cci), "its CCI: one a.bin, the first copy's bytes, and b.bin");
        check(media::open_disc(str(dup), cd, ce) && first_one(cd.image, str(dup)) &&
              media::open_disc(str(dup), cd, ce, vfs::Access::Scan) && first_one(cd.image, str(dup)),
              "open_disc (conversion Off, through the disc cache and forward): the same bytes");
        {
            vfs::UnpackStatus us;
            us.check = [](const std::string& folder, std::string& e) { return media::check_disc_folder(folder, e, vfs::Access::Random); };
            check(vfs::unpack(str(dup), us, ce) && us.keep.size() == 3, "unpack: each path once (default.xbe, a.bin, b.bin)");
            vfs::UnpackStatus uc;
            uc.check = us.check;
            check(!vfs::unpack(str(cc2), uc, ce) && ce.find("only in case") != std::string::npos && uc.keep.empty() &&
                  !uc.ident.empty(), "unpack: a folder no disc can hold refused before decoding, its progress named");
            // A folder whose launch file is an image in it: the image is the
            // disc, not the folder (whose names clash in case).
            const fs::path img = dir / "Image Games.7z";
            check(write_archive(img, Kind::SevenZip, Members().add("Halo/Halo.iso", data(4096, 5))
                                                         .add("Halo/readme.txt", data(10, 6)).add("Halo/README.TXT", data(10, 7)).v) &&
                      media::check_disc_folder(str(img) + "!/Halo", ce) && !media::check_disc_folder(str(cc2) + "!/Clash Game", ce),
                  "check_disc_folder: follows a folder's disc image (not checked as a folder), checks a game folder");
            vfs::UnpackStatus ui;
            ui.check = us.check;
            check(vfs::unpack(str(img) + "!/Halo", ui, ce), "unpack: a folder holding a disc image is not refused by the folder check");
            const uint64_t opens = vfs::detail::member_opens();
            check(media::check_disc_folder(str(img) + "!/Halo", ce, vfs::Access::Scan) &&
                      media::check_disc_folder(str(img) + "!/Halo", ce, vfs::Access::Random) && vfs::detail::member_opens() == opens,
                  "check_disc_folder: a folder holding an image opens nothing (no probe), Scan or Random");
            // A cancel set before the unpack stops it in the listing, before the check.
            const fs::path cg = dir / "Cancel Game.tar.xz";
            check(write_archive(cg, Kind::TarXz, Members().add("Cancel Game/default.xbe", titled_xbe(0x41420008, "Cancel Game"))
                                                     .add("Cancel Game/a.bin", data(5000, 9)).v),
                  "a tar.xz game folder");
            vfs::UnpackStatus ux;
            bool asked = false;
            ux.check = [&](const std::string&, std::string&) { asked = true; return true; };
            ux.cancel = true;
            check(!vfs::unpack(str(cg) + "!/Cancel Game", ux, ce) && ce == "cancelled" && !asked && ux.ident.empty(),
                  "unpack: a cancel stops the listing (the check never asked)");
            const fs::path cgh = dir / "Cancel Host.tar.xz";   // (not listed before: title_in lists it)
            check(write_archive(cgh, Kind::TarXz, Members().add("Cancel Host/default.xbe", titled_xbe(0x41420009, "Cancel Host"))
                                                      .add("Cancel Host/a.bin", data(5000, 10)).v),
                  "a second tar.xz game folder");
            ce.clear();
            check(!vfs::unpack(str(cgh), ux, ce) && ce == "cancelled" && !asked && ux.ident.empty() && ux.keep.empty(),
                  "unpack: of the archive file (its first title), a cancel in its listing is no success");
            ux.cancel = false;
            check(vfs::unpack(str(cg) + "!/Cancel Game", ux, ce) && asked, "unpack: the same archive after, listed and checked");
            // More files than the C runtime has streams (512 on Windows):
            // the boot file last, every one waited for and held.
            const fs::path many = dir / "Many Files.7z";
            Members mm;
            for (int i = 0; i < 700; ++i) mm.add("Many Files/f" + std::to_string(i) + ".bin", data(100 + i, uint8_t(i)));
            mm.add("Many Files/default.xbe", titled_xbe(0x4142000A, "Many Files"));
            check(write_archive(many, Kind::SevenZip, mm.v), "a 7z game folder of 701 files, default.xbe last");
            vfs::UnpackStatus um;
            const uint64_t at_unpack = vfs::detail::read_handle_opens();
            check(vfs::unpack(str(many) + "!/Many Files", um, ce) && um.keep.size() == 701 &&
                      vfs::detail::read_handle_opens() - at_unpack == 701,
                  "unpack: all 701 decoded, held and open (up to the boot file, last)");
            bool same = true;
            for (int i = 0; i < 700 && same; i += 7) {
                std::vector<uint8_t> g(100 + i);
                same = um.keep[size_t(i)]->read_exact(0, g.data(), g.size()) && g == data(100 + i, uint8_t(i));
            }
            check(same, "  and read back right");
            // Read in rotation, twice over: opened by the unpack, kept open
            // while held, none reopened.
            const uint64_t before = vfs::detail::read_handle_opens();
            bool rot = true;
            for (int pass = 0; pass < 2 && rot; ++pass)
                for (int i = 0; i < 700 && rot; ++i) {
                    uint8_t b0 = 0;
                    rot = um.keep[size_t(i)]->read_exact(size_t(i % 50), &b0, 1) && b0 == data(100 + i, uint8_t(i))[size_t(i % 50)];
                }
            const uint64_t opened = vfs::detail::read_handle_opens() - before;
            const std::string msg = "  700 members read in rotation, twice: no open (" + std::to_string(opened) + ")";
            check(rot && opened == 0, msg.c_str());
            // Past the open budget (forced small): the rest held, opened on
            // their first read, all read right.
            const fs::path bf = dir / "Budget Files.7z";
            Members bm;
            for (int i = 0; i < 300; ++i) bm.add("Budget Files/g" + std::to_string(i) + ".bin", data(50 + i, uint8_t(i + 3)));
            bm.add("Budget Files/default.xbe", titled_xbe(0x4142000B, "Budget Files"));
            check(write_archive(bf, Kind::SevenZip, bm.v), "a 7z game folder of 301 files");
            vfs::detail::set_unpack_open_budget(100);
            vfs::UnpackStatus ub;
            const uint64_t b0 = vfs::detail::read_handle_opens();
            const bool bok = vfs::unpack(str(bf) + "!/Budget Files", ub, ce);
            const uint64_t b1 = vfs::detail::read_handle_opens();
            vfs::detail::set_unpack_open_budget(SIZE_MAX);
            bool ball = bok && ub.keep.size() == 301;
            for (int i = 0; i < 300 && ball; ++i) {
                std::vector<uint8_t> g(size_t(50 + i));
                ball = ub.keep[size_t(i)]->read_exact(0, g.data(), g.size()) && g == data(50 + i, uint8_t(i + 3));
            }
            check(ball && b1 - b0 == 100 && vfs::detail::read_handle_opens() - b1 == 200,
                  "unpack with an open budget of 100: 100 opened at once, the other 200 on their first read, all right");
            // An empty lone stream (its size known only once decoded).
            const fs::path ez = dir / "empty.iso.xz";
            vfs::UnpackStatus ue;
            check(write_archive(ez, Kind::RawXz, Members().add("empty.iso", {}).v) &&
                      vfs::unpack(str(ez) + "!/empty.iso", ue, ce) && ue.keep.size() == 1 && ue.keep[0]->size() == 0,
                  "unpack: an empty lone stream");
            std::vector<std::pair<size_t, size_t>> sunk_e;
            std::string se2;
            check(vfs::stream_tree(str(ez) + "!/", [&](size_t en, const void* p, size_t n) {
                      sunk_e.push_back({en, p ? n : size_t(~0)});
                      return true;
                  }, se2) && sunk_e.size() == 1 && sunk_e[0].first == 0 && sunk_e[0].second == size_t(~0),
                  "  stream_tree: its one file, delivered as its end");
            // No entries at all: not an archive.
            const fs::path e7 = dir / "nothing.7z", zg = dir / "zero.iso.gz";
            { std::ofstream(zg, std::ios::binary); }
            std::string ne;
            check(write_archive(e7, Kind::SevenZip, {}) && !vfs::open(str(e7) + "!/x", ne) && !vfs::is_directory(str(e7) + "!/") &&
                      !vfs::open(str(zg) + "!/zero.iso", ne) && !vfs::is_directory(str(zg) + "!/"),
                  "an empty .7z and a 0-byte .gz: no archive");
            {   // The archive's end is no member (it listed as an empty-named one).
                std::string le;
                const auto la = vfs::detail::Archive::get(vfs::HostFile::open(str(bf)), "listing-bf", "Budget Files.7z",
                                                          vfs::Access::Scan, le);
                check(la && la->members().size() == 302 && std::none_of(la->members().begin(), la->members().end(),
                                                                         [](const vfs::detail::Member& m) { return m.name.empty(); }),
                      "a listing: the 301 files and their folder, nothing after");
            }
        }
        {
            // A later copy of a path is not checked (only the first is used).
            std::string de;
            check(media::check_xdvdfs_entries({{"default.xbe", false, 1}, {"a.bin", false, 3000}, {"a.bin", false, 5ull << 30},
                                               {"a.bin", false, ~uint64_t(0)}}, de) &&
                      !media::check_xdvdfs_entries({{"a.bin", false, 5ull << 30}, {"a.bin", false, 3000}}, de),
                  "check_xdvdfs_entries: a later 5 GiB or unknown-size copy is no refusal; a first one is");
        }
        // A host folder: what cannot be stat-ed is left out; a layout for
        // timing only (lenient) leaves out what XDVDFS cannot hold.
        std::string le;
        std::vector<std::string> left;
        const vfs::FilePtr lenient = media::build_xdvdfs({{"default.xbe", false, 1}, {"huge.bin", false, 5ull << 30}, {"a", false, 2},
                                                          {"A", false, 3}},
                                                         [](const std::string&) { return vfs::FilePtr(); }, le, &left);
        check(lenient && le.find("huge.bin") != std::string::npos && left == std::vector<std::string>{"huge.bin", "A"},
              "lenient: built, the files left out listed (a 5 GiB one, a case clash)");
        std::string be;
        check(!media::build_xdvdfs({{"default.xbe", false, 1}, {"huge.bin", false, 5ull << 30}}, [](const std::string&) { return vfs::FilePtr(); }, be) &&
              be.find("huge.bin") != std::string::npos && be.find("4 GiB") != std::string::npos,
              "build_xdvdfs refuses a file of 4 GiB or more, naming it");
        // A game folder whose image would leave a file out: no conversion.
        using TE = vfs::TreeEntry;
        media::XdvdfsPlan plan;
        const std::vector<TE> fine{{"G", true, 0}, {"G/default.xbe", false, 4096}, {"G/a.bin", false, 10}};
        check(media::plan_folder_image(fine, plan, err) && plan.start[1] != media::XdvdfsPlan::NONE &&
              plan.start[2] != media::XdvdfsPlan::NONE, "plan: every file has its place");
        std::string e1, e2, e3;
        check(!media::plan_folder_image({{"default.xbe", false, 4096}, {"big.bin", false, vfs::detail::UNKNOWN_SIZE}}, plan, e1) &&
              e1.find("big.bin") != std::string::npos &&
              !media::plan_folder_image({{"default.xbe", false, 4096}, {"huge.bin", false, 5ull << 30}}, plan, e2) &&
              e2.find("4 GiB") != std::string::npos &&
              !media::plan_folder_image({{"default.xbe", false, 4096}, {"A.bin", false, 1}, {"a.bin", false, 2}}, plan, e3) &&
              e3.find("case") != std::string::npos &&
              media::plan_folder_image({{"default.xbe", false, 4096}, {"Media/a.xmv", false, 1}, {"media/b.xmv", false, 2}}, plan, e1) &&
              !media::plan_folder_image({{"default.xbe", false, 4096}, {"x", false, 1}, {"X/y", false, 2}}, plan, e2) &&
              media::plan_folder_image({{"d", true, 0}, {"d/x", false, 1}, {"d", true, 0}, {"default.xbe", false, 2}}, plan, e3),
              "plan: an unknown size, a file of 4 GiB or more, files alike but for case, a file beside a folder of its name: an error; folders spelled two ways: one");
        // A cancel ends the archive's reading: listing, skipping, decoding.
        {
            std::atomic<bool> stop{true};
            vfs::ReadCancel rc(&stop);
            bool sunk = false;
            std::string se;
            const bool streamed = vfs::stream_tree(str(g7), [&](size_t, const void*, size_t) { sunk = true; return true; }, se);
            media::CciTarget ct2;
            std::string te;
            check(!streamed && !sunk && vfs::read_cancelled() &&
                  !media::cci_target(str(g7), vfs::CacheFormat::Xiso, ct2, te),
                  "cancelled: the archive is not read (stream_tree, cci_target)");
        }
        media::CciTarget after;
        check(!vfs::read_cancelled() && media::cci_target(str(g7), vfs::CacheFormat::Xiso, after, err) &&
              after.disc == str(g7) + "!/Game Three", "after the cancel: the archive reads again");
        vfs::set_cci_cache_limit(0);
    }

    fs::remove_all(dir, ec);
    std::printf(g_failures ? "\n%d FAILURE(S)\n" : "\nall passed\n", g_failures);
    return g_failures ? 1 : 0;
}
