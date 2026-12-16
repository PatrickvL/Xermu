// vfs/chd_image.cpp — CHD images through libchdr (chd_image.hpp).
#include "vfs/chd_image.hpp"

#include <libchdr/chd.h>

#include <cstring>
#include <mutex>

namespace vfs {

namespace {

// libchdr reads the CHD through these, from a vfs::File (on the host or in
// an archive).
struct Source {
    FilePtr file;
    uint64_t pos = 0;
};

uint64_t src_size(void* p) { return static_cast<Source*>(p)->file->size(); }
size_t src_read(void* buf, size_t size, size_t count, void* p) {
    auto* s = static_cast<Source*>(p);
    const size_t n = s->file->read(s->pos, buf, size * count);
    s->pos += n;
    return size ? n / size : 0;
}
int src_close(void* p) { delete static_cast<Source*>(p); return 0; }
int src_seek(void* p, int64_t off, int whence) {
    auto* s = static_cast<Source*>(p);
    const int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (int64_t)s->pos : (int64_t)s->file->size();
    if (base + off < 0) return -1;
    s->pos = uint64_t(base + off);
    return 0;
}
const core_file_callbacks kCallbacks = {src_size, src_read, src_close, src_seek};

class ChdImage final : public File {
public:
    ChdImage(chd_file* chd, const chd_header& h) : chd_(chd), hunk_bytes_(h.hunkbytes), size_(h.logicalbytes) {
        for (Slot& s : cache_) s.data.resize(hunk_bytes_);
    }
    ~ChdImage() override { chd_close(chd_); }
    uint64_t size() const override { return size_; }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        if (off >= size_) return 0;
        len = (size_t)std::min<uint64_t>(len, size_ - off);
        std::lock_guard<std::mutex> lock(m_);
        auto* out = static_cast<uint8_t*>(buf);
        for (size_t done = 0; done < len;) {
            const uint64_t at = off + done;
            const Slot* s = hunk(uint32_t(at / hunk_bytes_));
            if (!s) return done;
            const size_t in = size_t(at % hunk_bytes_), n = std::min<size_t>(len - done, hunk_bytes_ - in);
            std::memcpy(out + done, s->data.data() + in, n);
            done += n;
        }
        return len;
    }

private:
    struct Slot {
        uint32_t hunk = ~0u;
        uint64_t used = 0;               // when last read (the oldest is reused)
        std::vector<uint8_t> data;
    };
    // The decoded hunk `n`, from the cache or decoded into its oldest slot.
    const Slot* hunk(uint32_t n) const {
        Slot* oldest = &cache_[0];
        for (Slot& s : cache_) {
            if (s.hunk == n) { s.used = ++clock_; return &s; }
            if (s.used < oldest->used) oldest = &s;
        }
        oldest->hunk = ~0u;
        if (chd_read(chd_, n, oldest->data.data()) != CHDERR_NONE) return nullptr;
        oldest->hunk = n;
        oldest->used = ++clock_;
        return oldest;
    }

    chd_file* chd_;
    uint32_t hunk_bytes_;
    uint64_t size_;
    mutable std::mutex m_;
    mutable Slot cache_[4];
    mutable uint64_t clock_ = 0;
};

} // namespace

float identify_chd(const uint8_t* head, size_t n, uint64_t, const char*) {
    return n >= 8 && std::memcmp(head, "MComprHD", 8) == 0 ? 1.0f : 0.0f;
}

FilePtr open_chd(FilePtr file, const PartOpener&, std::string& err) {
    chd_file* chd = nullptr;
    auto* src = new Source{std::move(file)};
    const chd_error e = chd_open_core_file_callbacks(&kCallbacks, src, CHD_OPEN_READ, nullptr, &chd);
    if (e != CHDERR_NONE) { err = std::string("CHD: ") + chd_error_string(e); return nullptr; }
    return std::make_shared<ChdImage>(chd, *chd_get_header(chd));
}

} // namespace vfs
