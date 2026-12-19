// vfs/qcow2_image.cpp — qcow2 disk images (qcow2_image.hpp).
#include "vfs/qcow2_image.hpp"
#include "vfs/vfs.hpp"

#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <winioctl.h>
#else
#  include <fcntl.h>
#  include <unistd.h>
#endif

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
constexpr uint64_t COPIED          = 1ull << 63;              // L1/L2: the cluster's refcount is 1
constexpr uint32_t NEW_CLUSTER_BITS = 16;                     // create_qcow2: 64 KiB clusters
constexpr uint64_t RESERVE_CLUSTERS = 256;                    // clusters reserved at a time (16 MiB)

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint64_t be64(const uint8_t* p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }
void put_be32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (24 - 8 * i)); }
void put_be64(uint8_t* p, uint64_t v) { put_be32(p, uint32_t(v >> 32)); put_be32(p + 4, uint32_t(v)); }

// A host file read and written at offsets (one syscall each).
class HostRwFile final : public File {
public:
    static std::shared_ptr<HostRwFile> open(const std::string& path, bool create, std::string& err) {
        auto f = std::shared_ptr<HostRwFile>(new HostRwFile);
#ifdef _WIN32
        const int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        std::wstring w(size_t(wn > 0 ? wn : 1), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), wn);
        f->h_ = CreateFileW(w.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                            create ? CREATE_NEW : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f->h_ == INVALID_HANDLE_VALUE) { err = path + ": cannot open it for writing"; return nullptr; }
        DWORD ret = 0;   // only what is written takes space (not on FAT: still works)
        if (create) DeviceIoControl(f->h_, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ret, nullptr);
        LARGE_INTEGER sz;
        f->size_ = GetFileSizeEx(f->h_, &sz) ? uint64_t(sz.QuadPart) : 0;
#else
        f->fd_ = ::open(path.c_str(), O_RDWR | O_CLOEXEC | (create ? O_CREAT | O_EXCL : 0), 0644);
        if (f->fd_ < 0) { err = path + ": cannot open it for writing"; return nullptr; }
        const off_t end = lseek(f->fd_, 0, SEEK_END);
        f->size_ = end > 0 ? uint64_t(end) : 0;
#endif
        return f;
    }
    ~HostRwFile() override {
#ifdef _WIN32
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
#else
        if (fd_ >= 0) ::close(fd_);
#endif
    }
    uint64_t size() const override { return size_; }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        size_t done = 0;
        while (done < len) {
#ifdef _WIN32
            OVERLAPPED o{};
            o.Offset = DWORD(off + done);
            o.OffsetHigh = DWORD((off + done) >> 32);
            DWORD got = 0;
            const DWORD want = DWORD(std::min<size_t>(len - done, 1u << 30));
            if (!ReadFile(h_, static_cast<uint8_t*>(buf) + done, want, &got, &o) || !got) break;
#else
            const ssize_t got = pread(fd_, static_cast<uint8_t*>(buf) + done, len - done, off_t(off + done));
            if (got <= 0) break;
#endif
            done += size_t(got);
        }
        return done;
    }
    bool write(uint64_t off, const void* buf, size_t len) {
        size_t done = 0;
        while (done < len) {
#ifdef _WIN32
            OVERLAPPED o{};
            o.Offset = DWORD(off + done);
            o.OffsetHigh = DWORD((off + done) >> 32);
            DWORD put = 0;
            const DWORD want = DWORD(std::min<size_t>(len - done, 1u << 30));
            if (!WriteFile(h_, static_cast<const uint8_t*>(buf) + done, want, &put, &o) || !put) return false;
#else
            const ssize_t put = pwrite(fd_, static_cast<const uint8_t*>(buf) + done, len - done, off_t(off + done));
            if (put <= 0) return false;
#endif
            done += size_t(put);
        }
        size_ = std::max<uint64_t>(size_, off + len);
        return true;
    }
    bool resize(uint64_t size) {
#ifdef _WIN32
        FILE_END_OF_FILE_INFO e;
        e.EndOfFile.QuadPart = LONGLONG(size);
        if (!SetFileInformationByHandle(h_, FileEndOfFileInfo, &e, sizeof e)) return false;
#else
        if (ftruncate(fd_, off_t(size)) != 0) return false;
#endif
        size_ = size;
        return true;
    }
    bool sync() {
#ifdef _WIN32
        return FlushFileBuffers(h_) != 0;
#elif defined(__APPLE__)
        return fsync(fd_) == 0;
#else
        return fdatasync(fd_) == 0;
#endif
    }

private:
    HostRwFile() = default;
#ifdef _WIN32
    HANDLE h_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
    uint64_t size_ = 0;
};

// Where a writable image keeps its refcounts (16-bit entries).
struct Refcounts {
    uint64_t table_off = 0;
    std::vector<uint64_t> table;   // refcount block offsets (0: none yet)
};

class Qcow2Image final : public BlockDisk {
public:
    enum class Kind { unallocated, zero, data };

    Qcow2Image(FilePtr file, uint32_t cluster_bits, uint64_t size, std::vector<uint64_t> l1, bool zstd)
        : file_(std::move(file)), cluster_bits_(cluster_bits), cluster_(1u << cluster_bits),
          l2_entries_(cluster_ / 8), size_(size), l1_(std::move(l1)), zstd_(zstd) {
        cluster_buf_.resize(cluster_);
        comp_buf_.resize(cluster_ + 1024);
    }
    ~Qcow2Image() override {
        if (!rw_) return;
        std::lock_guard<std::mutex> lock(m_);
        write_pending();
        release_reservation();
    }
    // Makes the image writable through `rw` (the file it reads from).
    void make_writable(std::shared_ptr<HostRwFile> rw, uint64_t l1_off, Refcounts rc) {
        rw_ = std::move(rw);
        l1_off_ = l1_off;
        rc_ = std::move(rc);
        next_free_ = reserved_end_ = (rw_->size() + cluster_ - 1) >> cluster_bits_;
    }
    uint64_t size() const override { return size_; }
    uint32_t cluster_size() const { return cluster_; }
    uint64_t clusters() const { return (size_ + cluster_ - 1) >> cluster_bits_; }

    size_t read(uint64_t off, void* buf, size_t len) const override {
        if (off >= size_) return 0;
        len = size_t(std::min<uint64_t>(len, size_ - off));
        std::lock_guard<std::mutex> lock(m_);
        if (!write_pending()) return 0;
        auto* out = static_cast<uint8_t*>(buf);
        for (size_t done = 0; done < len;) {
            const uint64_t at = off + done;
            const uint32_t in = uint32_t(at & (cluster_ - 1));
            const size_t n = std::min<size_t>(len - done, cluster_ - in);
            const uint64_t vc = at >> cluster_bits_;
            // A read that does not go on from the last one (not streaming)
            // takes only its bytes from a stored cluster, not the cluster.
            const bool streaming = at == read_end_;
            read_end_ = at + n;
            uint64_t e;
            if (vc != cached_vc_ && !streaming && n < cluster_ && l2_entry(vc, e) && !(e & (L2_COMPRESSED | L2_ZERO)) &&
                (e & OFFSET_MASK)) {
                if (!file_->read_exact((e & OFFSET_MASK) + in, out + done, n)) return done;
                done += n;
                continue;
            }
            const uint8_t* src = nullptr;
            if (!cluster_data(vc, src)) return done;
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

    bool write(uint64_t off, const void* buf, size_t len) override {
        if (!rw_ || off > size_ || len > size_ - off) return false;
        std::lock_guard<std::mutex> lock(m_);
        const auto* in = static_cast<const uint8_t*>(buf);
        for (size_t done = 0; done < len;) {
            const uint64_t at = off + done;
            const uint32_t pos = uint32_t(at & (cluster_ - 1));
            const size_t n = std::min<size_t>(len - done, cluster_ - pos);
            if (!write_in_cluster(at >> cluster_bits_, pos, in + done, n)) return false;
            done += n;
        }
        dirty_ = true;
        return true;
    }
    bool flush() override {
        if (!rw_) return true;
        std::lock_guard<std::mutex> lock(m_);
        if (!dirty_) return true;
        dirty_ = false;
        return write_pending() && rw_->sync();
    }

private:
    // The L2 table of virtual cluster `vc`'s L1 entry, read into the cache
    // (null when it has none, `ok` false on a read error).
    uint8_t* l2_table(uint64_t vc, bool& ok) const {
        const uint64_t l1i = vc / l2_entries_;
        ok = true;
        if (l1i >= l1_.size()) return nullptr;
        const uint64_t l2_off = l1_[l1i] & OFFSET_MASK;
        if (!l2_off) return nullptr;
        L2Slot& s = l2_cache_[l1i % L2_SLOTS];
        if (s.offset != l2_off) {
            s.raw.resize(cluster_);
            if (!file_->read_exact(l2_off, s.raw.data(), cluster_)) { s.offset = 0; ok = false; return nullptr; }
            s.offset = l2_off;
        }
        return s.raw.data();
    }
    // The L2 entry of virtual cluster `vc` (0: unallocated).
    bool l2_entry(uint64_t vc, uint64_t& e) const {
        bool ok;
        const uint8_t* t = l2_table(vc, ok);
        e = t ? be64(t + (vc % l2_entries_) * 8) : 0;
        return ok;
    }

    // ---- Writing ----
    // `n` bytes at `pos` of virtual cluster `vc`.
    bool write_in_cluster(uint64_t vc, uint32_t pos, const uint8_t* src, size_t n) {
        uint64_t e;
        if (!l2_entry(vc, e)) return false;
        const uint64_t host = e & OFFSET_MASK;
        const bool compressed = (e & L2_COMPRESSED) != 0;
        if (!compressed && host && !(e & L2_ZERO)) {   // allocated: in place
            if (vc == cached_vc_) std::memcpy(cluster_buf_.data() + pos, src, n);
            return put_pending(host + pos, src, n);
        }
        if (!compressed) {   // reads as zeros: nothing to store for zeros
            bool zeros = true;
            for (size_t i = 0; i < n && zeros; ++i) zeros = src[i] == 0;
            if (zeros) return true;
        }
        // A preallocated zero cluster keeps its place; compressed and
        // unallocated ones get a new cluster.  A fresh cluster reads as zeros.
        uint64_t to = compressed ? 0 : host;
        if (!to && !(to = alloc())) return false;
        if ((compressed || host) && !write_pending()) return false;
        if (compressed || host) {   // the whole cluster: its old bytes (or zeros), then the new
            const uint8_t* old = nullptr;
            cached_vc_ = ~0ull;
            if (compressed && !cluster_data(vc, old)) return false;
            if (!old) std::memset(cluster_buf_.data(), 0, cluster_);
            std::memcpy(cluster_buf_.data() + pos, src, n);
            if (!rw_->write(to, cluster_buf_.data(), cluster_)) return false;
            cached_vc_ = vc;
        } else if (!put_pending(to + pos, src, n)) {
            return false;
        }
        return set_l2_entry(vc, to | COPIED);
    }

    // Data writes to stored clusters gather while each goes on from the
    // last (a guest writes a run of sectors one at a time) and go to the
    // file as one write: before any read, a flush, closing, a write
    // elsewhere, or when PENDING_MAX bytes have gathered.
    static constexpr size_t PENDING_MAX = 256u << 10;
    bool put_pending(uint64_t host, const uint8_t* src, size_t n) {
        if (host != pending_at_ + pending_.size() || pending_.size() + n > PENDING_MAX) {
            if (!write_pending()) return false;
            pending_at_ = host;
        }
        pending_.insert(pending_.end(), src, src + n);
        return true;
    }
    bool write_pending() const {
        if (pending_.empty()) return true;
        const bool ok = rw_->write(pending_at_, pending_.data(), pending_.size());
        pending_.clear();
        return ok;
    }

    // Points virtual cluster `vc` at `entry`, after giving its L1 entry an
    // L2 table when it has none.
    bool set_l2_entry(uint64_t vc, uint64_t entry) {
        const uint64_t l1i = vc / l2_entries_;
        if (!(l1_[l1i] & OFFSET_MASK)) {   // a fresh cluster: an empty table
            const uint64_t l2 = alloc();
            if (!l2) return false;
            uint8_t be[8];
            put_be64(be, l2 | COPIED);
            if (!rw_->write(l1_off_ + l1i * 8, be, 8)) return false;
            l1_[l1i] = l2 | COPIED;
        }
        bool ok;
        uint8_t* t = l2_table(vc, ok);
        if (!t) return false;
        uint8_t* slot = t + (vc % l2_entries_) * 8;
        put_be64(slot, entry);
        return rw_->write((l1_[l1i] & OFFSET_MASK) + (vc % l2_entries_) * 8, slot, 8);
    }

    // A fresh cluster's file offset; 0 when none can be had.
    uint64_t alloc() {
        if (next_free_ == reserved_end_ && !reserve()) return 0;
        return next_free_++ << cluster_bits_;
    }

    // Sets the refcounts of host clusters [first, end), all in one refcount
    // block, to `value`.
    bool set_refcounts(uint64_t first, uint64_t end, uint16_t value) {
        const uint64_t per_block = cluster_ / 2;
        const uint64_t block = rc_.table[first / per_block] & OFFSET_MASK;
        std::vector<uint8_t> be(size_t(end - first) * 2);
        for (size_t i = 0; i < be.size(); i += 2) { be[i] = uint8_t(value >> 8); be[i + 1] = uint8_t(value); }
        return block && rw_->write(block + (first % per_block) * 2, be.data(), be.size());
    }

    // Reserves up to RESERVE_CLUSTERS clusters at the end of the file (not
    // past the refcount block that covers the first): a refcount block
    // first when that one has none, then the refcounts, the file extended,
    // all on stable storage before any is used.
    bool reserve() {
        const uint64_t per_block = cluster_ / 2;
        uint64_t first = reserved_end_;
        const uint64_t bi = first / per_block;
        if (bi >= rc_.table.size()) return false;   // the refcount table is full
        if (!(rc_.table[bi] & OFFSET_MASK)) {   // the new block takes the first cluster and counts itself
            std::vector<uint8_t> block(cluster_, 0);
            block[(first % per_block) * 2 + 1] = 1;
            uint8_t be[8];
            put_be64(be, first << cluster_bits_);
            if (!rw_->write(first << cluster_bits_, block.data(), cluster_) || !rw_->sync() ||
                !rw_->write(rc_.table_off + bi * 8, be, 8))
                return false;
            rc_.table[bi] = first << cluster_bits_;
            ++first;
        }
        const uint64_t end = std::min((bi + 1) * per_block, first + RESERVE_CLUSTERS);
        if (first == end) { reserved_end_ = next_free_ = end; return reserve(); }
        if (!set_refcounts(first, end, 1) || !rw_->resize(end << cluster_bits_) || !rw_->sync()) return false;
        next_free_ = first;
        reserved_end_ = end;
        return true;
    }

    // The unused rest of the reservation: refcounts back to 0, then the
    // file cut after the last used cluster.
    void release_reservation() {
        if (next_free_ < reserved_end_ && set_refcounts(next_free_, reserved_end_, 0) && rw_->sync())
            rw_->resize(next_free_ << cluster_bits_);
        reserved_end_ = next_free_;
        rw_->sync();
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
    std::shared_ptr<HostRwFile> rw_;   // set when writable (the same file as file_)
    uint64_t l1_off_ = 0;
    Refcounts rc_;
    uint64_t next_free_ = 0, reserved_end_ = 0;   // host clusters: the reservation [next_free_, reserved_end_)
    bool dirty_ = false;                          // written since the last flush
    mutable std::vector<uint8_t> pending_;        // data writes gathered (put_pending), for pending_at_
    mutable uint64_t pending_at_ = 0;
    mutable uint64_t read_end_ = ~0ull;           // where the last read ended
    uint32_t cluster_bits_, cluster_, l2_entries_;
    uint64_t size_;
    std::vector<uint64_t> l1_;
    bool zstd_;
    mutable std::mutex m_;
    mutable L2Slot l2_cache_[L2_SLOTS];
    mutable std::vector<uint8_t> cluster_buf_, comp_buf_;
    mutable uint64_t cached_vc_ = ~0ull;
};

std::shared_ptr<Qcow2Image> open_image_of(FilePtr file, std::string& err) {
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
    return std::make_shared<Qcow2Image>(std::move(file), cluster_bits, size, std::move(l1), zstd);
}

} // namespace

float identify_qcow2(const uint8_t* head, size_t n, uint64_t, const char*) {
    return n >= 8 && be32(head) == QCOW2_MAGIC ? 1.0f : 0.0f;
}

FilePtr open_qcow2(FilePtr file, const PartOpener&, std::string& err) { return open_image_of(std::move(file), err); }

std::shared_ptr<BlockDisk> open_qcow2_disk(const std::string& path, std::string& err) {
    const auto rw = HostRwFile::open(path, false, err);
    const auto img = rw ? open_image_of(rw, err) : nullptr;
    if (!img) {
        if (rw) err = path + ": " + err;
        return nullptr;
    }
    uint8_t h[104] = {};
    rw->read(0, h, sizeof h);
    const bool v3 = be32(h + 4) == 3;
    if (v3 && (be64(h + 72) & INCOMPAT_DIRTY)) {
        err = path + ": its refcounts are stale (qemu-img check -r all repairs them)";
        return nullptr;
    }
    if (v3 && be32(h + 96) != 4) { err = path + ": only 16-bit refcounts are writable"; return nullptr; }
    Refcounts rc;
    rc.table_off = be64(h + 48);
    std::vector<uint8_t> raw(size_t(be32(h + 56)) << be32(h + 20));
    if (raw.size() > (64u << 20) || !rw->read_exact(rc.table_off, raw.data(), raw.size())) {
        err = path + ": cannot read its refcount table";
        return nullptr;
    }
    for (size_t i = 0; i < raw.size(); i += 8) rc.table.push_back(be64(raw.data() + i));
    const uint8_t no_autoclear[8] = {};   // features this writer does not keep up to date
    if (v3 && be64(h + 88) && !rw->write(88, no_autoclear, 8)) { err = path + ": cannot be written"; return nullptr; }
    img->make_writable(rw, be64(h + 40), std::move(rc));
    return img;
}

bool create_qcow2(const std::string& path, uint64_t size, std::string& err) {
    const uint64_t cl = 1ull << NEW_CLUSTER_BITS, clusters = (size + cl - 1) / cl;
    const uint64_t l1_size = (clusters + cl / 8 - 1) / (cl / 8), l1_clusters = std::max<uint64_t>(1, (l1_size * 8 + cl - 1) / cl);
    const uint64_t rt = 1 + l1_clusters, used = rt + 2;   // header, L1, refcount table, refcount block 0
    if (!size || used > cl / 2 || l1_size > (1u << 26)) { err = "qcow2: unsupported disk size"; return false; }
    const auto f = HostRwFile::open(path, true, err);
    if (!f) return false;
    std::vector<uint8_t> c(size_t(cl), 0);
    put_be32(&c[0], QCOW2_MAGIC);
    put_be32(&c[4], 3);
    put_be32(&c[20], NEW_CLUSTER_BITS);
    put_be64(&c[24], size);
    put_be32(&c[36], uint32_t(l1_size));
    put_be64(&c[40], cl);                 // L1 table
    put_be64(&c[48], rt * cl);            // refcount table, one cluster
    put_be32(&c[56], 1);
    put_be32(&c[96], 4);                  // refcount order: 16 bits
    put_be32(&c[100], 112);               // header length; compression type 0 (deflate), no extensions
    bool ok = f->write(0, c.data(), c.size());
    std::fill(c.begin(), c.end(), 0);
    put_be64(&c[0], (rt + 1) * cl);
    ok = ok && f->write(rt * cl, c.data(), c.size());
    std::fill(c.begin(), c.end(), 0);
    for (uint64_t i = 0; i < used; ++i) c[i * 2 + 1] = 1;
    ok = ok && f->write((rt + 1) * cl, c.data(), c.size()) && f->resize(used * cl) && f->sync();
    if (!ok) err = path + ": cannot be written";
    return ok;
}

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

namespace {

// Copies `src` to the writable qcow2 disk `dst`, skipping all-zero clusters.
bool copy_nonzero(const File& src, BlockDisk& dst, std::atomic<uint64_t>* done) {
    std::vector<uint8_t> buf(size_t(1) << NEW_CLUSTER_BITS);
    for (uint64_t at = 0; at < src.size(); at += buf.size()) {
        const size_t n = size_t(std::min<uint64_t>(buf.size(), src.size() - at));
        if (src.read(at, buf.data(), n) != n) return false;
        const bool zero = std::all_of(buf.begin(), buf.begin() + ptrdiff_t(n), [](uint8_t b) { return b == 0; });
        if (!zero && !dst.write(at, buf.data(), n)) return false;
        if (done) *done += n;
    }
    return dst.flush();
}

// Whether `a` and `b` hold the same bytes.
bool same_contents(const File& a, const File& b, std::atomic<uint64_t>* done) {
    if (a.size() != b.size()) return false;
    std::vector<uint8_t> x(size_t(1) << NEW_CLUSTER_BITS), y(x.size());
    for (uint64_t at = 0; at < a.size(); at += x.size()) {
        const size_t n = size_t(std::min<uint64_t>(x.size(), a.size() - at));
        if (a.read(at, x.data(), n) != n || b.read(at, y.data(), n) != n) return false;
        if (std::memcmp(x.data(), y.data(), n) != 0) return false;
        if (done) *done += n;
    }
    return true;
}

} // namespace

bool qcow2_from_raw(const std::string& src, const std::string& dst, std::atomic<uint64_t>* done, std::string& err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (fs::exists(u8path(dst), ec)) { err = dst + " exists already"; return false; }
    const FilePtr raw = vfs::open(src, err);
    if (!raw) return false;
    const std::string part = dst + ".part";
    fs::remove(u8path(part), ec);
    bool ok = create_qcow2(part, raw->size(), err);
    if (ok) {
        const auto disk = open_qcow2_disk(part, err);
        ok = disk && copy_nonzero(*raw, *disk, done);
        if (disk && !ok && err.empty()) err = "cannot copy " + src + " to " + part;
    }
    if (ok) {   // read back through a fresh open, after the writer closed
        const auto back = open_qcow2_disk(part, err);
        ok = back && same_contents(*raw, *back, done);
        if (back && !ok) err = part + " does not read the same as " + src;
    }
    if (ok) fs::rename(u8path(part), u8path(dst), ec);
    if (!ok || ec) {
        if (ec) err = "cannot rename " + part + " to " + dst;
        fs::remove(u8path(part), ec);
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
