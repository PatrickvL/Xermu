// vfs/qcow2_image.cpp — qcow2 disk images (qcow2_image.hpp).
#include "vfs/qcow2_image.hpp"
#include "vfs/vfs.hpp"

#include <zlib.h>
#include <zstd.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>

namespace vfs {

namespace {

constexpr uint32_t QCOW2_MAGIC = 0x514649FBu;   // "QFI\xfb"
// Incompatible feature bits (version 3).
constexpr uint64_t INCOMPAT_DIRTY       = 1ull << 0;   // refcounts may be stale: the data reads fine
constexpr uint64_t INCOMPAT_CORRUPT     = 1ull << 1;
constexpr uint64_t INCOMPAT_DATA_FILE   = 1ull << 2;
constexpr uint64_t INCOMPAT_COMPRESSION = 1ull << 3;   // the header's compression type byte counts
constexpr uint64_t INCOMPAT_EXTENDED_L2 = 1ull << 4;
constexpr uint64_t INCOMPAT_KNOWN = INCOMPAT_DIRTY | INCOMPAT_CORRUPT | INCOMPAT_DATA_FILE | INCOMPAT_COMPRESSION |
                                    INCOMPAT_EXTENDED_L2;
// L1 / L2 entries.
constexpr uint64_t OFFSET_MASK     = 0x00FFFFFFFFFFFE00ull;   // bits 9-55
constexpr uint64_t L2_COMPRESSED   = 1ull << 62;
constexpr uint64_t L2_ZERO         = 1ull << 0;               // standard cluster reads as zeros (v3)

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint64_t be64(const uint8_t* p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }

class Qcow2Image final : public File {
public:
    enum class Kind { unallocated, zero, data };

    Qcow2Image(FilePtr file, uint32_t cluster_bits, uint64_t size, std::vector<uint64_t> l1, bool zstd)
        : file_(std::move(file)), cluster_bits_(cluster_bits), cluster_(1u << cluster_bits),
          l2_entries_(cluster_ / 8), size_(size), l1_(std::move(l1)), zstd_(zstd) {
        cluster_buf_.resize(cluster_);
        comp_buf_.resize(cluster_ + 1024);
    }
    uint64_t size() const override { return size_; }
    uint32_t cluster_size() const { return cluster_; }
    uint64_t clusters() const { return (size_ + cluster_ - 1) >> cluster_bits_; }

    size_t read(uint64_t off, void* buf, size_t len) const override {
        if (off >= size_) return 0;
        len = size_t(std::min<uint64_t>(len, size_ - off));
        std::lock_guard<std::mutex> lock(m_);
        auto* out = static_cast<uint8_t*>(buf);
        for (size_t done = 0; done < len;) {
            const uint64_t at = off + done;
            const uint32_t in = uint32_t(at & (cluster_ - 1));
            const size_t n = std::min<size_t>(len - done, cluster_ - in);
            const uint8_t* src = nullptr;
            if (!cluster_data(at >> cluster_bits_, src)) return done;
            if (src) std::memcpy(out + done, src + in, n);
            else std::memset(out + done, 0, n);
            done += n;
        }
        return len;
    }

    // Kind of virtual cluster `vc`, for the importer; false on a read error.
    bool kind(uint64_t vc, Kind& k) const {
        std::lock_guard<std::mutex> lock(m_);
        uint64_t e;
        if (!l2_entry(vc, e)) return false;
        k = e == 0 ? Kind::unallocated
            : (!(e & L2_COMPRESSED) && ((e & L2_ZERO) || !(e & OFFSET_MASK))) ? Kind::zero : Kind::data;
        return true;
    }

private:
    // The L2 entry of virtual cluster `vc` (0: unallocated).
    bool l2_entry(uint64_t vc, uint64_t& e) const {
        const uint64_t l1i = vc / l2_entries_;
        e = 0;
        if (l1i >= l1_.size()) return true;
        const uint64_t l2_off = l1_[l1i] & OFFSET_MASK;
        if (!l2_off) return true;
        L2Slot& s = l2_cache_[l1i % L2_SLOTS];
        if (s.offset != l2_off) {
            s.raw.resize(cluster_);
            if (!file_->read_exact(l2_off, s.raw.data(), cluster_)) { s.offset = 0; return false; }
            s.offset = l2_off;
        }
        e = be64(s.raw.data() + (vc % l2_entries_) * 8);
        return true;
    }

    // Virtual cluster `vc`'s bytes: `src` null when it reads as zeros.
    bool cluster_data(uint64_t vc, const uint8_t*& src) const {
        src = nullptr;
        if (vc == cached_vc_) { src = cluster_buf_.data(); return true; }
        uint64_t e;
        if (!l2_entry(vc, e)) return false;
        if (e & L2_COMPRESSED) {
            const uint32_t x = 62 - (cluster_bits_ - 8);
            const uint64_t host = e & ((1ull << x) - 1);
            const uint64_t sectors = ((e & ((1ull << 62) - 1)) >> x) + 1;
            const size_t csize = size_t(std::min<uint64_t>(sectors * 512 - (host & 511), comp_buf_.size()));
            const size_t got = file_->read(host, comp_buf_.data(), csize);
            if (!decompress(comp_buf_.data(), got)) return false;
        } else {
            const uint64_t host = e & OFFSET_MASK;
            if (!host || (e & L2_ZERO)) return true;
            if (!file_->read_exact(host, cluster_buf_.data(), cluster_)) return false;
        }
        cached_vc_ = vc;
        src = cluster_buf_.data();
        return true;
    }

    bool decompress(const uint8_t* in, size_t n) const {
        cached_vc_ = ~0ull;
        if (zstd_) {   // one zstd frame; the stored size may run past it
            const size_t r = ZSTD_decompress(cluster_buf_.data(), cluster_, in, n);
            if (ZSTD_isError(r)) {
                ZSTD_DStream* ds = ZSTD_createDStream();
                ZSTD_inBuffer ib{in, n, 0};
                ZSTD_outBuffer ob{cluster_buf_.data(), cluster_, 0};
                size_t z = ZSTD_initDStream(ds);
                while (!ZSTD_isError(z) && ob.pos < ob.size && ib.pos < ib.size) z = ZSTD_decompressStream(ds, &ob, &ib);
                ZSTD_freeDStream(ds);
                return ob.pos == cluster_;
            }
            return r == cluster_;
        }
        z_stream zs{};   // raw deflate
        if (inflateInit2(&zs, -12) != Z_OK) return false;
        zs.next_in = const_cast<Bytef*>(in);
        zs.avail_in = uInt(n);
        zs.next_out = cluster_buf_.data();
        zs.avail_out = cluster_;
        const int r = inflate(&zs, Z_FINISH);
        const bool ok = (r == Z_STREAM_END || r == Z_BUF_ERROR || r == Z_OK) && zs.avail_out == 0;
        inflateEnd(&zs);
        return ok;
    }

    static constexpr size_t L2_SLOTS = 16;
    struct L2Slot {
        uint64_t offset = 0;
        std::vector<uint8_t> raw;
    };

    FilePtr file_;
    uint32_t cluster_bits_, cluster_, l2_entries_;
    uint64_t size_;
    std::vector<uint64_t> l1_;
    bool zstd_;
    mutable std::mutex m_;
    mutable L2Slot l2_cache_[L2_SLOTS];
    mutable std::vector<uint8_t> cluster_buf_, comp_buf_;
    mutable uint64_t cached_vc_ = ~0ull;
};

std::shared_ptr<const Qcow2Image> open_image_of(FilePtr file, std::string& err) {
    uint8_t h[112] = {};
    const size_t n = file ? file->read(0, h, sizeof h) : 0;
    if (n < 72 || be32(h) != QCOW2_MAGIC) { err = "not a qcow2 image"; return nullptr; }
    const uint32_t version = be32(h + 4);
    if (version != 2 && version != 3) { err = "qcow2 version " + std::to_string(version) + " is not supported"; return nullptr; }
    if (be64(h + 8) != 0) { err = "qcow2 images with a backing file are not supported"; return nullptr; }
    const uint32_t cluster_bits = be32(h + 20);
    if (cluster_bits < 9 || cluster_bits > 21) { err = "qcow2: bad cluster size"; return nullptr; }
    const uint64_t size = be64(h + 24);
    if (be32(h + 32) != 0) { err = "encrypted qcow2 images are not supported"; return nullptr; }
    const uint32_t l1_size = be32(h + 36);
    const uint64_t l1_off = be64(h + 40);
    if (be32(h + 60) != 0) { err = "qcow2 images with internal snapshots are not supported"; return nullptr; }
    bool zstd = false;
    if (version == 3) {
        if (n < 104) { err = "qcow2: short header"; return nullptr; }
        const uint64_t incompat = be64(h + 72);
        if (incompat & ~INCOMPAT_KNOWN) { err = "qcow2: unknown incompatible features"; return nullptr; }
        if (incompat & INCOMPAT_CORRUPT) { err = "the qcow2 image is marked corrupt"; return nullptr; }
        if (incompat & INCOMPAT_DATA_FILE) { err = "qcow2 images with an external data file are not supported"; return nullptr; }
        if (incompat & INCOMPAT_EXTENDED_L2) { err = "qcow2 images with extended L2 entries are not supported"; return nullptr; }
        if (incompat & INCOMPAT_COMPRESSION) {
            const uint32_t header_length = be32(h + 100);
            if (header_length < 105 || n < 105) { err = "qcow2: short header"; return nullptr; }
            if (h[104] > 1) { err = "qcow2: unknown compression type"; return nullptr; }
            zstd = h[104] == 1;
        }
    }
    const uint64_t l2_entries = (1ull << cluster_bits) / 8;
    const uint64_t clusters = (size + (1ull << cluster_bits) - 1) >> cluster_bits;
    if (l1_size < (clusters + l2_entries - 1) / l2_entries || l1_size > (1u << 26)) {
        err = "qcow2: bad L1 table size";
        return nullptr;
    }
    std::vector<uint8_t> raw(size_t(l1_size) * 8);
    if (!file->read_exact(l1_off, raw.data(), raw.size())) { err = "qcow2: cannot read the L1 table"; return nullptr; }
    std::vector<uint64_t> l1(l1_size);
    for (uint32_t i = 0; i < l1_size; ++i) l1[i] = be64(raw.data() + 8 * i);
    return std::make_shared<const Qcow2Image>(std::move(file), cluster_bits, size, std::move(l1), zstd);
}

} // namespace

float identify_qcow2(const uint8_t* head, size_t n, uint64_t, const char*) {
    return n >= 8 && be32(head) == QCOW2_MAGIC ? 1.0f : 0.0f;
}

FilePtr open_qcow2(FilePtr file, const PartOpener&, std::string& err) { return open_image_of(std::move(file), err); }

bool qcow2_import(const std::string& src, const std::string& dst, std::string& err) {
    FilePtr f = vfs::open(src, err);
    if (!f) return false;
    const auto img = open_image_of(std::move(f), err);
    if (!img) return false;
    // Free space: every allocated cluster may hold data.
    const uint64_t clusters = img->clusters();
    uint64_t allocated = 0;
    for (uint64_t vc = 0; vc < clusters; ++vc) {
        Qcow2Image::Kind k;
        if (!img->kind(vc, k)) { err = "qcow2: cannot read an L2 table"; return false; }
        allocated += k == Qcow2Image::Kind::data;
    }
    namespace fs = std::filesystem;
    const fs::path out = u8path(dst), part = u8path(dst + ".part");
    std::error_code ec;
    fs::path dir = out.parent_path();
    if (dir.empty()) dir = ".";
    const fs::space_info sp = fs::space(dir, ec);
    const uint64_t need = allocated * img->cluster_size() + (512ull << 20);
    if (ec || sp.available < need) {
        err = "not enough free space for " + dst + ": needs " + std::to_string(need >> 20) + " MiB, " +
              (ec ? std::string("unknown") : std::to_string(sp.available >> 20) + " MiB") + " free";
        return false;
    }
    std::FILE* o = detail::fopen_utf8(u8str(part), "wb");
    if (!o) { err = "cannot create " + u8str(part); return false; }
    std::vector<uint8_t> buf(img->cluster_size());
    bool ok = true;
    for (uint64_t vc = 0; vc < clusters && ok; ++vc) {
        Qcow2Image::Kind k;
        if (!img->kind(vc, k)) { ok = false; break; }
        if (k != Qcow2Image::Kind::data) continue;
        const uint64_t at = vc * img->cluster_size();
        const size_t n = size_t(std::min<uint64_t>(buf.size(), img->size() - at));
        if (img->read(at, buf.data(), n) != n) { ok = false; break; }
        bool zero = true;
        for (size_t i = 0; i < n && zero; ++i) zero = buf[i] == 0;
        if (zero) continue;
        ok = detail::fseek64(o, at) && std::fwrite(buf.data(), 1, n, o) == n;
    }
    ok = std::fclose(o) == 0 && ok;
    if (ok) fs::resize_file(part, img->size(), ec);
    if (ok && !ec) fs::rename(part, out, ec);
    if (!ok || ec) {
        fs::remove(part, ec);
        err = "cannot write " + dst;
        return false;
    }
    return true;
}

std::string disk_import_path(const std::string& src) {
    const PathParts pp = parse_path(src);
    std::filesystem::path p = u8path(pp.real_path);
    p = p.parent_path() / u8path(filename(src));
    p.replace_extension(".img");
    return u8str(p);
}

} // namespace vfs
