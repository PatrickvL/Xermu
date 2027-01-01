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

bool CciWriter::open(const std::string& path, std::string& err, unsigned threads, CciProgress* progress, ImageFormat fmt,
                     uint64_t size) {
    if (fmt == ImageFormat::Cso && !size) { err = "a CSO image's size is needed first"; return false; }
    abort();
    err_.clear();
    taken_ = 0;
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
        const uint64_t blocks = im.index.size();
        im.index.push_back(uint32_t(im.pos >> kShift));
        std::vector<uint8_t> raw(im.index.size() * 4);
        for (size_t i = 0; i < im.index.size(); ++i) put32(&raw[i * 4], im.index[i]);
        if (im.fmt == ImageFormat::Cci) {   // the index after the blocks, then the header
            uint8_t h[kHeader] = {};
            put32(h, kMagic);
            put32(h + 4, kHeader);
            put64(h + 8, blocks * BLOCK);
            put64(h + 0x10, im.pos);
            put32(h + 0x18, BLOCK);
            h[0x1C] = 1;
            h[0x1D] = uint8_t(kShift);
            ok = std::fwrite(raw.data(), 1, raw.size(), im.f) == raw.size() && std::fflush(im.f) == 0 &&
                 detail::fseek64(im.f, 0) && std::fwrite(h, 1, kHeader, im.f) == kHeader && std::fflush(im.f) == 0;
        } else {   // CSO: the index after the header, the header last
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
        if (!ok) fail("cannot write " + tmp_ + " (disk full?)");
    }
    const bool closed = im.f && std::fclose(im.f) == 0;   // (no file: a failure)
    im.f = nullptr;
    ok = ok && closed;
    std::error_code ec;
    if (ok) {
        fs::rename(u8path(tmp_), u8path(path_), ec);
        if (ec) { ok = false; fail("cannot rename " + tmp_ + ": " + ec.message()); }
    }
    if (!ok) {
        fs::remove(u8path(tmp_), ec);
        err = err_.empty() ? "cannot write " + tmp_ : err_;
    }
    impl_.reset();
    return ok;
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
    impl_.reset();
    std::error_code ec;
    fs::remove(u8path(tmp_), ec);
}

bool write_cci(const File& image, uint64_t offset, uint64_t size, const std::string& path, CciProgress* progress,
               std::string& err, unsigned threads, ImageFormat fmt) {
    CciWriter w;
    if (progress) progress->total.store(size);
    if (!w.open(path, err, threads, progress, fmt, size)) return false;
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
