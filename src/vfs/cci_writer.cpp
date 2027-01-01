// vfs/cci_writer.cpp — CCI images written (cci_writer.hpp).
#include "vfs/cci_writer.hpp"
#include "vfs/compressed_image.hpp"

#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <io.h>
#include <process.h>
#define xermu_getpid _getpid
#else
#include <unistd.h>
#define xermu_getpid getpid
#endif

namespace fs = std::filesystem;

namespace vfs {

namespace {

constexpr uint32_t kMagic = 0x4D494343;   // "CCIM"
constexpr uint32_t kHeader = 32;
constexpr uint32_t kCsoMagic = 0x4F534943;   // "CISO"
constexpr uint32_t kCsoHeader = 0x18;
constexpr uint32_t kShift = 2;
constexpr int kMaxParts = 999;   // the parts of an earlier image looked for, past gaps
constexpr uint32_t kFlag = 0x80000000;
constexpr size_t kBatchBlocks = 256;      // 512 KiB of image per job

void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); }
void put64(uint8_t* p, uint64_t v) { put32(p, uint32_t(v)); put32(p + 4, uint32_t(v >> 32)); }

// A run of blocks: the image bytes in, what is stored out.
struct Batch {
    std::vector<uint8_t> in;
    size_t blocks = 0;
    std::vector<uint8_t> out;
    std::vector<uint32_t> len;      // each block's stored bytes
    std::vector<uint8_t> packed;    // each block LZ4 or not
    bool taken = false, done = false;
    ImageFormat fmt = ImageFormat::Cci;

    void compress() {
        len.assign(blocks, CciWriter::BLOCK);
        packed.assign(blocks, 0);
        if (fmt == ImageFormat::Xiso) {   // stored as it is
            out = std::move(in);
            return;
        }
        out.resize(blocks * CciWriter::BLOCK);
        size_t at = 0;
        uint8_t c[CciWriter::BLOCK];
        // Before the LZ4 block: CCI's padding count byte, CSO's u32 length.
        const size_t lead = fmt == ImageFormat::Cci ? 1 : 4;
        for (size_t b = 0; b < blocks; ++b) {
            const uint8_t* src = in.data() + b * CciWriter::BLOCK;
            // Stored compressed only when the whole (lead, LZ4 block,
            // padding to a multiple of 4) is under a block.
            const size_t n = lz4_encode_block(src, CciWriter::BLOCK, c, CciWriter::BLOCK - 1);
            const size_t pad = (0 - (lead + n)) & 3;
            if (n && lead + n + pad < CciWriter::BLOCK) {
                if (lead == 1) out[at] = uint8_t(pad);
                else put32(&out[at], uint32_t(n));
                std::memcpy(&out[at + lead], c, n);
                std::memset(&out[at + lead + n], 0, pad);
                len[b] = uint32_t(lead + n + pad);
                packed[b] = 1;
            } else {
                std::memcpy(&out[at], src, CciWriter::BLOCK);
                len[b] = CciWriter::BLOCK;
                packed[b] = 0;
            }
            at += len[b];
        }
        out.resize(at);
        in.clear();
        in.shrink_to_fit();
    }
};

} // namespace

struct CciWriter::Impl {
    std::FILE* f = nullptr;
    ImageFormat fmt = ImageFormat::Cci;
    uint64_t part_limit = 0;             // CCI: a part's file at most this (0: one file)
    std::vector<std::string> parts;      // the temporary files of the parts finished
    uint64_t blocks = 0;                 // CSO: the image's, its index before them
    uint64_t pos = kHeader;              // where the next block goes
    std::vector<uint32_t> index;
    std::shared_ptr<Batch> filling;
    std::deque<std::shared_ptr<Batch>> queue;   // submitted, in image order
    size_t max_queued = 0;
    std::mutex m;
    std::condition_variable work, finished;
    std::vector<std::thread> threads;
    bool stop = false;

    void worker() {
        for (;;) {
            std::shared_ptr<Batch> b;
            {
                std::unique_lock<std::mutex> lock(m);
                work.wait(lock, [&] {
                    if (stop) return true;
                    for (auto& q : queue) if (!q->taken) return true;
                    return false;
                });
                if (stop) return;
                for (auto& q : queue) if (!q->taken) { b = q; break; }
                b->taken = true;
            }
            b->compress();
            {
                std::lock_guard<std::mutex> lock(m);
                b->done = true;
            }
            finished.notify_all();
        }
    }

    void stop_threads() {
        {
            std::lock_guard<std::mutex> lock(m);
            stop = true;
        }
        work.notify_all();
        for (std::thread& t : threads) t.join();
        threads.clear();
    }
};

CciWriter::CciWriter() = default;

CciWriter::~CciWriter() { abort(); }

bool CciWriter::fail(const std::string& e) {
    if (err_.empty()) err_ = e;
    return false;
}

std::string CciWriter::part_path(int n) const {
    if (n == 0) return path_;
    const size_t dot = path_.rfind('.');
    const size_t slash = path_.find_last_of("/\\");
    const bool ext = dot != std::string::npos && (slash == std::string::npos || dot > slash);
    return ext ? path_.substr(0, dot) + "." + std::to_string(n) + path_.substr(dot) : path_ + "." + std::to_string(n);
}

bool CciWriter::open(const std::string& path, std::string& err, unsigned threads, CciProgress* progress, ImageFormat fmt,
                     uint64_t size, uint64_t part_limit) {
    if (fmt == ImageFormat::Cso && !size) { err = "a CSO image's size is needed first"; return false; }
    // (The smallest part: its header, a stored block and its index.)
    if (part_limit && part_limit < kHeader + BLOCK + 8) { err = "a CCI part limit under one block"; return false; }
    abort();
    err_.clear();
    taken_ = 0;
    parts_ = 0;
    path_ = path;
    tmp_ = path + "." + std::to_string((long long)xermu_getpid()) + ".tmp";
    progress_ = progress;
    impl_ = std::make_unique<Impl>();
    impl_->f = detail::fopen_utf8(tmp_, "wb");
    if (!impl_->f) {
        err = "cannot write " + tmp_;
        impl_.reset();
        return false;
    }
    std::setvbuf(impl_->f, nullptr, _IOFBF, 1u << 20);
    impl_->fmt = fmt;
    impl_->part_limit = fmt == ImageFormat::Cci ? part_limit : 0;
    // The header (and a CSO's index) go in last: until then the file
    // starts with zeros.
    impl_->blocks = (size + BLOCK - 1) / BLOCK;
    impl_->pos = fmt == ImageFormat::Cci ? kHeader : fmt == ImageFormat::Cso ? kCsoHeader + (impl_->blocks + 1) * 4 : 0;
    if (impl_->pos && !write_zeros_raw(impl_->pos)) { err = "cannot write " + tmp_; abort(); return false; }
    if (!threads) {
        const unsigned hw = std::thread::hardware_concurrency();
        threads = hw > 1 ? hw - 1 : 1;
    }
    threads = std::min(threads, 64u);
    impl_->max_queued = size_t(threads) * 2 + 2;
    for (unsigned i = 0; i < threads; ++i) impl_->threads.emplace_back([im = impl_.get()] { im->worker(); });
    return true;
}

// Writes the finished batches at the front of the queue (all of them, in
// order, waiting for each, when `all`).
bool CciWriter::drain(bool all) {
    Impl& im = *impl_;
    for (;;) {
        std::shared_ptr<Batch> b;
        {
            std::unique_lock<std::mutex> lock(im.m);
            if (im.queue.empty()) return true;
            if (all || im.queue.size() >= im.max_queued) im.finished.wait(lock, [&] { return im.queue.front()->done; });
            if (!im.queue.front()->done) return true;
            b = im.queue.front();
            im.queue.pop_front();
        }
        if (im.part_limit) {   // block by block: a part ends before one that would pass its limit
            size_t at = 0;
            for (size_t i = 0; i < b->blocks; ++i) {
                if (!im.index.empty() && im.pos + b->len[i] + (im.index.size() + 2) * 4 > im.part_limit && !next_part())
                    return false;
                if ((im.pos >> kShift) >= kFlag) return fail("the image is too large for its index");
                im.index.push_back(uint32_t(im.pos >> kShift) | (b->packed[i] ? kFlag : 0));
                if (std::fwrite(b->out.data() + at, 1, b->len[i], im.f) != b->len[i])
                    return fail("cannot write " + current_tmp() + " (disk full?)");
                im.pos += b->len[i];
                at += b->len[i];
            }
            continue;
        }
        for (size_t i = 0; i < b->blocks && im.fmt != ImageFormat::Xiso; ++i) {
            if ((im.pos >> kShift) >= kFlag) return fail("the image is too large for its index");
            im.index.push_back(uint32_t(im.pos >> kShift) | (b->packed[i] ? kFlag : 0));
            im.pos += b->len[i];
        }
        if (im.fmt == ImageFormat::Xiso) im.pos += b->out.size();
        if (!b->out.empty() && std::fwrite(b->out.data(), 1, b->out.size(), im.f) != b->out.size())
            return fail("cannot write " + tmp_ + " (disk full?)");
    }
}

bool CciWriter::submit() {
    Impl& im = *impl_;
    if (!im.filling) return true;
    std::shared_ptr<Batch> b = std::move(im.filling);
    b->blocks = b->in.size() / BLOCK;
    b->fmt = im.fmt;
    {
        std::lock_guard<std::mutex> lock(im.m);
        im.queue.push_back(std::move(b));
    }
    im.work.notify_one();
    return drain(false);
}

bool CciWriter::write(const void* data, size_t len) {
    if (!impl_ || !err_.empty()) return fail("not open");
    if (progress_ && progress_->cancel.load(std::memory_order_relaxed)) return fail("cancelled");
    Impl& im = *impl_;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    while (len) {
        if (!im.filling) {
            im.filling = std::make_shared<Batch>();
            im.filling->in.reserve(kBatchBlocks * BLOCK);
        }
        std::vector<uint8_t>& in = im.filling->in;
        const size_t n = std::min(len, kBatchBlocks * BLOCK - in.size());
        if (p) in.insert(in.end(), p, p + n);
        else in.resize(in.size() + n, 0);
        if (p) p += n;
        len -= n;
        taken_ += n;
        if (progress_) progress_->done.store(taken_, std::memory_order_relaxed);
        if (in.size() == kBatchBlocks * BLOCK && !submit()) return false;
    }
    return true;
}

bool CciWriter::write_zeros(uint64_t len) {
    while (len) {
        const size_t n = size_t(std::min<uint64_t>(len, 1u << 20));
        if (!write(nullptr, n)) return false;
        len -= n;
    }
    return true;
}

bool CciWriter::finish(std::string& err) {
    if (!impl_) { err = "not open"; return false; }
    Impl& im = *impl_;
    bool ok = err_.empty();
    if (ok && im.filling) {
        const size_t rem = im.filling->in.size() % BLOCK;
        if (rem) im.filling->in.resize(im.filling->in.size() + (BLOCK - rem), 0);
        ok = submit();
    }
    ok = ok && drain(true);
    im.stop_threads();
    if (ok && im.fmt == ImageFormat::Cso && im.index.size() != im.blocks) ok = fail("the CSO image's size differs from the size given");
    if (ok && im.fmt == ImageFormat::Xiso) {
        ok = std::fflush(im.f) == 0;
    } else if (ok) {
        if (im.fmt == ImageFormat::Cci) {   // the index after the blocks, then the header
            ok = write_cci_tail(im.f, im.index, im.pos);
        } else {   // CSO: the index after the header, the header last
            const uint64_t blocks = im.index.size();
            std::vector<uint8_t> raw((blocks + 1) * 4);
            for (size_t i = 0; i < blocks; ++i) put32(&raw[i * 4], im.index[i]);
            put32(&raw[blocks * 4], uint32_t(im.pos >> kShift));
            uint8_t h[kCsoHeader] = {};
            put32(h, kCsoMagic);
            put32(h + 4, kCsoHeader);
            put64(h + 8, blocks * BLOCK);
            put32(h + 0x10, BLOCK);
            h[0x14] = 2;
            h[0x15] = uint8_t(kShift);
            ok = std::fflush(im.f) == 0 && detail::fseek64(im.f, kCsoHeader) &&
                 std::fwrite(raw.data(), 1, raw.size(), im.f) == raw.size() && std::fflush(im.f) == 0 &&
                 detail::fseek64(im.f, 0) && std::fwrite(h, 1, kCsoHeader, im.f) == kCsoHeader && std::fflush(im.f) == 0;
        }
#ifdef _WIN32
        ok = ok && _commit(_fileno(im.f)) == 0;
#else
        ok = ok && fsync(fileno(im.f)) == 0;
#endif
        if (!ok) fail("cannot write " + current_tmp() + " (disk full?)");
    }
    // (No file after a part that could not be started: a failure.)
    const bool closed = im.f && std::fclose(im.f) == 0;
    im.f = nullptr;
    ok = ok && closed;
    std::error_code ec;
    // One file under its name, or the parts as name.1.cci, name.2.cci, ...
    std::vector<std::string> tmps = im.parts;
    tmps.push_back(current_tmp());
    const int n = int(tmps.size());
    // An earlier image under this name first goes aside (name.cci.old.<pid>.tmp):
    // its parts past this image's count, which open_cci would append to
    // this image's parts, and its other form (harmless: an image in one
    // file reads no parts, parts no unsplit file), which may stay if it
    // cannot move.  A needed move that fails moves the others back: the
    // earlier image stays as it was, this one is not written.
    std::vector<std::pair<std::string, std::string>> aside;   // its name, the name aside
    const std::string aside_tail = ".old" + tmp_.substr(path_.size());
    const auto move_aside = [&](int k, bool needed) {
        const std::string from = part_path(k);
        std::error_code rc;
        if (!fs::exists(u8path(from), rc)) return !rc || !needed || fail("cannot check for " + from + ": " + rc.message());
        const std::string to = from + aside_tail;
        fs::rename(u8path(from), u8path(to), rc);
        if (!rc) aside.emplace_back(from, to);
        else if (needed) return fail("cannot move " + from + " aside (a part of an earlier image): " + rc.message());
        else detail::log_warning("[vfs] " + from + " stays beside " + path_ + " (" + rc.message() + ")");
        return true;
    };
    const auto move_back = [&] {
        for (auto it = aside.rbegin(); it != aside.rend(); ++it) fs::rename(u8path(it->second), u8path(it->first), ec);
        aside.clear();
    };
    if (ok) {   // (Parts past a gap too, up to name.999.cci.)
        if (n > 1) move_aside(0, false);
        for (int k = n == 1 ? 1 : n + 1; ok && k <= kMaxParts; ++k) ok = move_aside(k, n > 1);
        if (!ok) move_back();
    }
    for (size_t k = 0; ok && k < tmps.size(); ++k) {
        const std::string to = part_path(n == 1 ? 0 : int(k + 1));
        fs::rename(u8path(tmps[k]), u8path(to), ec);
        if (ec) {
            ok = false;
            fail("cannot rename " + tmps[k] + ": " + ec.message());
            for (size_t j = 0; j < k; ++j) fs::remove(u8path(part_path(int(j + 1))), ec);   // (no image, not half of one)
            move_back();
        }
    }
    // (Named so that nothing reads them: a failure only logged.)
    for (const auto& a : aside)
        if (fs::remove(u8path(a.second), ec); ec) detail::log_warning("[vfs] cannot remove " + a.second + ": " + ec.message());
    if (!ok) {
        for (const std::string& t : tmps) fs::remove(u8path(t), ec);
        err = err_.empty() ? "cannot write " + current_tmp() : err_;
    }
    parts_ = ok ? int(tmps.size()) : 0;
    impl_.reset();
    return ok;
}

std::string CciWriter::current_tmp() const {
    const size_t n = impl_ ? impl_->parts.size() : 0;
    return n == 0 ? tmp_ : tmp_.substr(0, tmp_.size() - 4) + "." + std::to_string(n + 1) + ".tmp";
}

bool CciWriter::write_cci_tail(std::FILE* f, const std::vector<uint32_t>& index, uint64_t pos) {
    const uint64_t blocks = index.size();
    std::vector<uint8_t> raw((blocks + 1) * 4);
    for (size_t i = 0; i < blocks; ++i) put32(&raw[i * 4], index[i]);
    put32(&raw[blocks * 4], uint32_t(pos >> kShift));
    uint8_t h[kHeader] = {};
    put32(h, kMagic);
    put32(h + 4, kHeader);
    put64(h + 8, blocks * BLOCK);
    put64(h + 0x10, pos);
    put32(h + 0x18, BLOCK);
    h[0x1C] = 1;
    h[0x1D] = uint8_t(kShift);
    return std::fwrite(raw.data(), 1, raw.size(), f) == raw.size() && std::fflush(f) == 0 && detail::fseek64(f, 0) &&
           std::fwrite(h, 1, kHeader, f) == kHeader && std::fflush(f) == 0;
}

// The part being written is complete: its index and header, and the next
// part's file started.
bool CciWriter::next_part() {
    Impl& im = *impl_;
    const std::string done = current_tmp();
    bool ok = write_cci_tail(im.f, im.index, im.pos);
#ifdef _WIN32
    ok = ok && _commit(_fileno(im.f)) == 0;
#else
    ok = ok && fsync(fileno(im.f)) == 0;
#endif
    ok = std::fclose(im.f) == 0 && ok;
    im.f = nullptr;
    if (!ok) return fail("cannot write " + done + " (disk full?)");
    im.parts.push_back(done);
    im.index.clear();
    im.pos = kHeader;
    im.f = detail::fopen_utf8(current_tmp(), "wb");
    if (!im.f) return fail("cannot write " + current_tmp());
    std::setvbuf(im.f, nullptr, _IOFBF, 1u << 20);
    return write_zeros_raw(kHeader) || fail("cannot write " + current_tmp() + " (disk full?)");
}

bool CciWriter::write_zeros_raw(uint64_t n) {
    static const uint8_t zero[4096] = {};
    while (n) {
        const size_t k = size_t(std::min<uint64_t>(n, sizeof zero));
        if (std::fwrite(zero, 1, k, impl_->f) != k) return false;
        n -= k;
    }
    return true;
}

void CciWriter::abort() {
    if (!impl_) return;
    impl_->stop_threads();
    if (impl_->f) std::fclose(impl_->f);
    std::error_code ec;
    for (const std::string& t : impl_->parts) fs::remove(u8path(t), ec);
    fs::remove(u8path(current_tmp()), ec);
    impl_.reset();
}

bool write_cci(const File& image, uint64_t offset, uint64_t size, const std::string& path, CciProgress* progress,
               std::string& err, unsigned threads, ImageFormat fmt, uint64_t part_limit) {
    CciWriter w;
    if (progress) progress->total.store(size);
    if (!w.open(path, err, threads, progress, fmt, size, part_limit)) return false;
    std::vector<uint8_t> buf(4u << 20);
    for (uint64_t at = 0; at < size;) {
        const size_t n = size_t(std::min<uint64_t>(buf.size(), size - at));
        if (image.read(offset + at, buf.data(), n) != n) {
            err = progress && progress->cancel.load() ? "cancelled" : "cannot read the image at byte " + std::to_string(offset + at);
            return false;
        }
        if (!w.write(buf.data(), n)) { err = w.error(); return false; }
        at += n;
    }
    return w.finish(err);
}

} // namespace vfs
