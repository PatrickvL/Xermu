#pragma once
// ---------------------------------------------------------------------------
// vfs/file.hpp — a read-only, random-access byte source: a host file, a
// buffer, a range of another file, a member of an archive (vfs.hpp), or a
// disc image a system builds from a folder tree.
//
// Header-only so that devices (the ATAPI drive) can hold one without
// linking the archive readers; opening paths inside archives is
// vfs::open() (vfs.hpp, the xermu_vfs library).
// ---------------------------------------------------------------------------
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vfs {

class File {
public:
    virtual ~File() = default;
    virtual uint64_t size() const = 0;
    // Up to `len` bytes at `off`; fewer only at the end of the file or on
    // an error.  Safe to call from several threads.
    virtual size_t read(uint64_t off, void* buf, size_t len) const = 0;

    bool read_exact(uint64_t off, void* buf, size_t len) const { return read(off, buf, len) == len; }
};

using FilePtr = std::shared_ptr<const File>;

// UTF-8 text <-> std::filesystem::path (frontend/paths.hpp's helpers).
inline std::filesystem::path u8path(const std::string& s) {
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}
inline std::string u8str(const std::filesystem::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

namespace detail {
inline std::FILE* fopen_utf8(const std::string& path, const char* mode) {
#ifdef _WIN32
    // Paths are UTF-8: the wide API takes non-ASCII names.
    std::wstring w, m;
    for (size_t i = 0; i < path.size();) {
        uint32_t c = (unsigned char)path[i];
        int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        if (n > 1) c &= 0x3Fu >> (n - 1);
        for (int k = 1; k < n && i + k < path.size(); ++k) c = (c << 6) | ((unsigned char)path[i + k] & 0x3F);
        i += n;
        if (c >= 0x10000) { c -= 0x10000; w += wchar_t(0xD800 + (c >> 10)); w += wchar_t(0xDC00 + (c & 0x3FF)); }
        else w += wchar_t(c);
    }
    for (const char* p = mode; *p; ++p) m += wchar_t(*p);
    return _wfopen(w.c_str(), m.c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}
inline bool fseek64(std::FILE* f, uint64_t off) {
#ifdef _WIN32
    return _fseeki64(f, (long long)off, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t)off, SEEK_SET) == 0;
#endif
}
inline uint64_t fsize64(std::FILE* f) {
#ifdef _WIN32
    if (_fseeki64(f, 0, SEEK_END) != 0) return 0;
    const long long n = _ftelli64(f);
#else
    if (fseeko(f, 0, SEEK_END) != 0) return 0;
    const off_t n = ftello(f);
#endif
    return n > 0 ? (uint64_t)n : 0;
}
// A line to vfs::set_log's sink.
void log_warning(const std::string& line);
} // namespace detail

// A file on the host, opened read only.
class HostFile final : public File {
public:
    static std::shared_ptr<HostFile> open(const std::string& path) {
        std::FILE* f = detail::fopen_utf8(path, "rb");
        if (!f) return nullptr;
        return std::shared_ptr<HostFile>(new HostFile(f, detail::fsize64(f)));
    }
    ~HostFile() override { std::fclose(fp_); }
    uint64_t size() const override { return size_; }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        if (off >= size_) return 0;
        len = (size_t)std::min<uint64_t>(len, size_ - off);
        std::lock_guard<std::mutex> lock(m_);
        if (!detail::fseek64(fp_, off)) return 0;
        return std::fread(buf, 1, len, fp_);
    }

private:
    HostFile(std::FILE* f, uint64_t size) : fp_(f), size_(size) {}
    std::FILE* fp_;
    uint64_t size_;
    mutable std::mutex m_;
};

// Bytes in memory: owned, or borrowed (the owner keeps them alive).
class MemFile final : public File {
public:
    explicit MemFile(std::vector<uint8_t> data) : own_(std::move(data)), data_(own_.data()), size_(own_.size()) {}
    MemFile(const uint8_t* data, uint64_t size) : data_(data), size_(size) {}
    uint64_t size() const override { return size_; }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        if (off >= size_) return 0;
        len = (size_t)std::min<uint64_t>(len, size_ - off);
        std::memcpy(buf, data_ + off, len);
        return len;
    }

private:
    std::vector<uint8_t> own_;
    const uint8_t* data_;
    uint64_t size_;
};

// A disk that also takes writes: a hard disk image (qcow2_image.hpp's
// open_qcow2_disk), or bytes in memory (MemDisk).  Reads past what was
// ever written return zeros.
class BlockDisk : public File {
public:
    // False on an error or past the end.
    virtual bool write(uint64_t off, const void* buf, size_t len) = 0;
    // What was written reaches stable storage (a disk's FLUSH CACHE).
    virtual bool flush() { return true; }
};

// A disk in memory the owner keeps alive (a generated or mapped image).
class MemDisk final : public BlockDisk {
public:
    MemDisk(uint8_t* data, uint64_t size) : data_(data), size_(size) {}
    uint64_t size() const override { return size_; }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        if (off >= size_) return 0;
        len = (size_t)std::min<uint64_t>(len, size_ - off);
        std::memcpy(buf, data_ + off, len);
        return len;
    }
    bool write(uint64_t off, const void* buf, size_t len) override {
        if (off > size_ || len > size_ - off) return false;
        std::memcpy(data_ + off, buf, len);
        return true;
    }

private:
    uint8_t* data_;
    uint64_t size_;
};

// `size` bytes of `base` from `offset` (a stored archive member, a disc
// dump's game partition).
class SubFile final : public File {
public:
    SubFile(FilePtr base, uint64_t offset, uint64_t size) : base_(std::move(base)), off_(offset), size_(size) {}
    uint64_t size() const override { return size_; }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        if (off >= size_) return 0;
        len = (size_t)std::min<uint64_t>(len, size_ - off);
        return base_->read(off_ + off, buf, len);
    }

private:
    FilePtr base_;
    uint64_t off_, size_;
};

// Files one after another, read as one (the parts of a split disc image).
class ConcatFile final : public File {
public:
    explicit ConcatFile(std::vector<FilePtr> parts) : parts_(std::move(parts)) {
        for (const FilePtr& p : parts_) ends_.push_back(size_ += p->size());
    }
    uint64_t size() const override { return size_; }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        size_t done = 0;
        auto* out = static_cast<uint8_t*>(buf);
        // The first part that ends past `off`.
        size_t i = size_t(std::upper_bound(ends_.begin(), ends_.end(), off) - ends_.begin());
        for (; done < len && i < parts_.size(); ++i) {
            const uint64_t begin = ends_[i] - parts_[i]->size();
            const size_t want = (size_t)std::min<uint64_t>(len - done, ends_[i] - (off + done));
            const size_t got = parts_[i]->read(off + done - begin, out + done, want);
            done += got;
            if (got < want) break;
        }
        return done;
    }

private:
    std::vector<FilePtr> parts_;
    std::vector<uint64_t> ends_;   // where each part ends
    uint64_t size_ = 0;
};

} // namespace vfs
