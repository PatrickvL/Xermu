// ---------------------------------------------------------------------------
// test_qcow2.cpp — qcow2 disk images (src/vfs/qcow2_image.cpp).
//
// Tiny images are built here to QEMU's layout (512-byte clusters): a data
// cluster, a deflate-compressed one, a v3 zero cluster, unallocated ones;
// a v3 image with zstd compression (a raw-block zstd frame); images the
// reader must refuse (backing file, encryption, snapshots).  Checks: reads
// through the format registry, and the sparse import to a raw image.
// Writing: a new image (create_qcow2) reads as zeros, takes writes
// (unaligned, across clusters, all-zero ones that store nothing), reads
// them back after it is closed and opened again, stays small; with
// qemu-img installed, `qemu-img check` accepts it and its raw conversion
// matches, also for a qemu-made image with 512-byte clusters that needs
// new refcount blocks.
// ---------------------------------------------------------------------------
#include "vfs/format_registry.hpp"
#include "vfs/qcow2_image.hpp"
#include "vfs/vfs.hpp"

#include <zlib.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace fs = std::filesystem;

namespace {

int failures = 0;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++failures;                                                  \
        }                                                                \
    } while (0)

constexpr uint32_t CL = 512;   // cluster_bits 9
constexpr uint64_t VSIZE = 8 * CL;

void put32(std::vector<uint8_t>& v, size_t o, uint32_t x) {
    for (int i = 0; i < 4; ++i) v[o + i] = uint8_t(x >> (24 - 8 * i));
}
void put64(std::vector<uint8_t>& v, size_t o, uint64_t x) {
    put32(v, o, uint32_t(x >> 32));
    put32(v, o + 4, uint32_t(x));
}

std::vector<uint8_t> pattern(uint8_t seed) {
    std::vector<uint8_t> c(CL);
    for (uint32_t i = 0; i < CL; ++i) c[i] = uint8_t(seed + i * 7 + (i >> 5));
    return c;
}

std::vector<uint8_t> deflate_raw(const std::vector<uint8_t>& in) {
    z_stream zs{};
    deflateInit2(&zs, 9, Z_DEFLATED, -12, 9, Z_DEFAULT_STRATEGY);
    std::vector<uint8_t> out(CL * 2);
    zs.next_in = const_cast<Bytef*>(in.data());
    zs.avail_in = uInt(in.size());
    zs.next_out = out.data();
    zs.avail_out = uInt(out.size());
    deflate(&zs, Z_FINISH);
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}

// A zstd frame holding `in` as one raw block (single segment, 2-byte content size).
std::vector<uint8_t> zstd_raw(const std::vector<uint8_t>& in) {
    std::vector<uint8_t> f = {0x28, 0xB5, 0x2F, 0xFD, 0x60};
    const uint32_t fcs = uint32_t(in.size()) - 256;
    f.push_back(uint8_t(fcs));
    f.push_back(uint8_t(fcs >> 8));
    const uint32_t bh = uint32_t(in.size()) << 3 | 1;   // raw, last
    f.push_back(uint8_t(bh));
    f.push_back(uint8_t(bh >> 8));
    f.push_back(uint8_t(bh >> 16));
    f.insert(f.end(), in.begin(), in.end());
    return f;
}

// Clusters: 0 header, 1 L1, 2 L2, 3 data (vc 0), 4.. compressed (vc 2).
// vc 5: zero flag (v3 only), others unallocated.
std::vector<uint8_t> build(uint32_t version, bool zstd, const std::vector<uint8_t>& c0,
                           const std::vector<uint8_t>& c2) {
    std::vector<uint8_t> img(4 * CL, 0);
    put32(img, 0, 0x514649FBu);
    put32(img, 4, version);
    put32(img, 20, 9);
    put64(img, 24, VSIZE);
    put32(img, 36, 1);          // l1_size
    put64(img, 40, 1 * CL);     // l1 offset
    put64(img, 48, 0);          // refcounts: not read
    if (version == 3) {
        put64(img, 72, zstd ? 1ull << 3 : 0);
        put32(img, 96, 4);
        put32(img, 100, 112);
        img[104] = zstd ? 1 : 0;
    }
    put64(img, 1 * CL, (1ull << 63) | 2 * CL);   // L1[0] -> L2
    std::memcpy(img.data() + 3 * CL, c0.data(), CL);
    put64(img, 2 * CL + 0 * 8, (1ull << 63) | 3 * CL);
    // Compressed cluster at 4*CL: offset in the low x bits (x = 62 - (9 - 8) = 61),
    // additional 512-byte sectors above them.
    const std::vector<uint8_t> comp = zstd ? zstd_raw(c2) : deflate_raw(c2);
    const uint64_t host = 4 * CL;
    img.resize(host + comp.size() + CL, 0);
    std::memcpy(img.data() + host, comp.data(), comp.size());
    const uint64_t sectors = (comp.size() + 511) / 512 - 1;
    put64(img, 2 * CL + 2 * 8, (1ull << 62) | (sectors << 61) | host);
    if (version == 3) put64(img, 2 * CL + 5 * 8, 1);   // zero cluster
    img.resize((img.size() + CL - 1) / CL * CL);
    return img;
}

void write_file(const fs::path& p, const std::vector<uint8_t>& d) {
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
}

std::vector<uint8_t> expected(const std::vector<uint8_t>& c0, const std::vector<uint8_t>& c2) {
    std::vector<uint8_t> v(VSIZE, 0);
    std::memcpy(v.data(), c0.data(), CL);
    std::memcpy(v.data() + 2 * CL, c2.data(), CL);
    return v;
}

void check_image(const fs::path& dir, const char* name, uint32_t version, bool zstd) {
    const auto c0 = pattern(1), c2 = pattern(99);
    const fs::path p = dir / name;
    write_file(p, build(version, zstd, c0, c2));
    std::string err;
    vfs::FilePtr raw = vfs::open(vfs::u8str(p), err);
    CHECK(raw != nullptr);
    if (!raw) return;
    uint8_t head[vfs::FormatRegistry::HEAD_BYTES];
    const size_t n = raw->read(0, head, sizeof head);
    const vfs::format_descriptor_t* f = vfs::FormatRegistry::instance().identify(head, n, raw->size(), ".qcow2");
    CHECK(f && std::strcmp(f->name, "qcow2") == 0 && (f->capabilities & vfs::FORMAT_CAP_DISK));
    vfs::FilePtr disk = vfs::open_qcow2(raw, nullptr, err);
    CHECK(disk != nullptr);
    if (!disk) { std::fprintf(stderr, "  %s: %s\n", name, err.c_str()); return; }
    CHECK(disk->size() == VSIZE);
    const auto want = expected(c0, c2);
    std::vector<uint8_t> got(VSIZE, 0xEE);
    CHECK(disk->read(0, got.data(), got.size()) == VSIZE);
    CHECK(got == want);
    // A read across a cluster boundary, starting inside the compressed one.
    std::vector<uint8_t> part(CL, 0xEE);
    CHECK(disk->read(2 * CL + 100, part.data(), CL) == CL);
    CHECK(std::memcmp(part.data(), want.data() + 2 * CL + 100, CL) == 0);
    // The sparse import.
    const fs::path out = dir / (std::string(name) + ".img");
    CHECK(vfs::qcow2_import(vfs::u8str(p), vfs::u8str(out), err));
    std::ifstream in(out, std::ios::binary);
    std::vector<uint8_t> imported((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(imported == want);
    CHECK(!fs::exists(dir / (std::string(name) + ".img.part")));
}

void check_refused(const fs::path& dir, const char* name, size_t off, uint64_t value, bool wide) {
    auto img = build(2, false, pattern(1), pattern(2));
    if (wide) put64(img, off, value);
    else put32(img, off, uint32_t(value));
    const fs::path p = dir / name;
    write_file(p, img);
    std::string err;
    vfs::FilePtr raw = vfs::open(vfs::u8str(p), err);
    CHECK(raw && !vfs::open_qcow2(raw, nullptr, err) && !err.empty());
}

bool have_qemu_img() { return std::system("qemu-img --version > /dev/null 2>&1") == 0; }

bool qemu_check(const fs::path& p) {
    return std::system(("qemu-img check -q '" + p.string() + "' > /dev/null 2>&1").c_str()) == 0;
}

// The image's virtual disk as qemu-img converts it.
std::vector<uint8_t> qemu_raw(const fs::path& p) {
    const fs::path out = p.string() + ".raw";
    if (std::system(("qemu-img convert -O raw '" + p.string() + "' '" + out.string() + "' 2>/dev/null").c_str()) != 0)
        return {};
    std::ifstream in(out, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Writes `n` bytes of a pattern at `off` to the disk and to `want`.
void put(vfs::BlockDisk& d, std::vector<uint8_t>& want, uint64_t off, size_t n, uint8_t seed) {
    std::vector<uint8_t> b(n);
    for (size_t i = 0; i < n; ++i) b[i] = uint8_t(seed + i * 13 + (i >> 9));
    CHECK(d.write(off, b.data(), n));
    if (off + n <= want.size()) std::memcpy(want.data() + off, b.data(), n);
}

bool reads_as(const vfs::File& d, const std::vector<uint8_t>& want) {
    std::vector<uint8_t> got(1u << 20);
    for (uint64_t off = 0; off < want.size(); off += got.size()) {
        const size_t n = size_t(std::min<uint64_t>(got.size(), want.size() - off));
        if (d.read(off, got.data(), n) != n || std::memcmp(got.data(), want.data() + off, n) != 0) return false;
    }
    return true;
}

void check_writes(const fs::path& dir, bool qemu) {
    constexpr uint64_t SIZE = 64ull << 20;   // 64 MiB virtual
    const fs::path p = dir / "new.qcow2";
    std::string err;
    CHECK(vfs::create_qcow2(vfs::u8str(p), SIZE, err));
    CHECK(!vfs::create_qcow2(vfs::u8str(p), SIZE, err));   // exists
    std::vector<uint8_t> want(SIZE, 0);
    {
        auto d = vfs::open_qcow2_disk(vfs::u8str(p), err);
        CHECK(d != nullptr);
        if (!d) { std::fprintf(stderr, "  %s\n", err.c_str()); return; }
        CHECK(d->size() == SIZE);
        CHECK(reads_as(*d, want));   // unallocated: zeros
        put(*d, want, 0, 512, 1);
        put(*d, want, 65536 - 100, 300, 2);          // across a cluster boundary
        put(*d, want, 5 * 65536 + 7, 3 * 65536, 3);  // several clusters, unaligned
        put(*d, want, 40ull << 20, 4096, 4);
        put(*d, want, 0, 512, 5);                    // overwrite in place
        const std::vector<uint8_t> zeros(65536, 0);
        CHECK(d->write(20ull << 20, zeros.data(), zeros.size()));   // stores nothing
        CHECK(!d->write(SIZE - 10, zeros.data(), 20));               // past the end
        CHECK(d->flush());
        CHECK(reads_as(*d, want));
    }
    // Small: header, L1, refcounts, one L2, the written clusters.
    CHECK(fs::file_size(p) <= 16 * 65536);
    if (qemu) {
        CHECK(qemu_check(p));
        CHECK(qemu_raw(p) == want);
    }
    {   // open again: the data is there, and more goes in
        auto d = vfs::open_qcow2_disk(vfs::u8str(p), err);
        CHECK(d && reads_as(*d, want));
        if (d) put(*d, want, 63ull << 20, 70000, 6);
    }
    vfs::FilePtr raw = vfs::open(vfs::u8str(p), err);
    vfs::FilePtr ro = raw ? vfs::open_qcow2(raw, nullptr, err) : nullptr;
    CHECK(ro && reads_as(*ro, want));
    if (qemu) {
        CHECK(qemu_check(p));
        CHECK(qemu_raw(p) == want);
    }
}

// A qemu-made image with 512-byte clusters: a refcount block covers only
// 256 clusters, so writes need new ones.
void check_qemu_image(const fs::path& dir) {
    const fs::path p = dir / "qemu.qcow2";
    constexpr uint64_t SIZE = 4ull << 20;
    if (std::system(("qemu-img create -q -f qcow2 -o cluster_size=512 '" + p.string() + "' 4M").c_str()) != 0) {
        CHECK(false);
        return;
    }
    std::string err;
    std::vector<uint8_t> want(SIZE, 0);
    {
        auto d = vfs::open_qcow2_disk(vfs::u8str(p), err);
        CHECK(d != nullptr);
        if (!d) { std::fprintf(stderr, "  %s\n", err.c_str()); return; }
        for (uint64_t off = 0; off < SIZE; off += 3 * 4096) put(*d, want, off, 1000, uint8_t(off >> 12));
        put(*d, want, 100000, 600000, 9);
    }
    CHECK(qemu_check(p));
    CHECK(qemu_raw(p) == want);
}

} // namespace

// A raw image converted to qcow2: data and holes read the same, the raw
// image stays, no .part is left, and an existing target is refused.
void check_from_raw(const fs::path& dir) {
    constexpr uint64_t SIZE = (3ull << 20) + 4096;   // not a whole number of 64 KiB clusters
    std::vector<uint8_t> want(SIZE, 0);
    for (uint64_t off : {uint64_t(0), uint64_t(70000), SIZE - 5000})
        for (size_t i = 0; i < 4096; ++i) want[off + i] = uint8_t(off + i * 7 + 1);
    const fs::path raw = dir / "disk.img", q = dir / "disk.qcow2";
    write_file(raw, want);
    std::atomic<uint64_t> done{0};
    std::string err;
    CHECK(vfs::qcow2_from_raw(vfs::u8str(raw), vfs::u8str(q), &done, err));
    CHECK(done == 2 * SIZE);
    CHECK(fs::exists(raw) && !fs::exists(dir / "disk.qcow2.part"));
    {
        const auto disk = vfs::open_qcow2_disk(vfs::u8str(q), err);
        CHECK(disk && disk->size() == SIZE && reads_as(*disk, want));
    }
    CHECK(fs::file_size(q) < SIZE);   // the holes take no clusters
    CHECK(!vfs::qcow2_from_raw(vfs::u8str(raw), vfs::u8str(q), nullptr, err));   // exists
}

int main() {
    const fs::path dir = fs::temp_directory_path() / ("xermu_test_qcow2_" + std::to_string(std::rand()));
    fs::create_directories(dir);
    check_image(dir, "v2_deflate.qcow2", 2, false);
    check_image(dir, "v3_deflate.qcow2", 3, false);
    check_image(dir, "v3_zstd.qcow2", 3, true);
    check_refused(dir, "backing.qcow2", 8, 0x200, true);      // backing file offset
    check_refused(dir, "encrypted.qcow2", 32, 1, false);      // crypt method
    check_refused(dir, "snapshots.qcow2", 60, 1, false);      // nb_snapshots
    CHECK(vfs::disk_import_path("/a/b.zip!/hdd/disk.qcow2") == vfs::u8str(fs::path("/a") / "disk.img"));
    CHECK(vfs::disk_import_path("/a/disk.qcow2") == vfs::u8str(fs::path("/a") / "disk.img"));
    const bool qemu = have_qemu_img();
    if (!qemu) std::printf("test_qcow2: qemu-img not installed, its checks skipped\n");
    check_writes(dir, qemu);
    check_from_raw(dir);
    if (qemu) check_qemu_image(dir);
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (failures) {
        std::fprintf(stderr, "test_qcow2: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("test_qcow2: ok\n");
    return 0;
}
