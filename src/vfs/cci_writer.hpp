#pragma once
// ---------------------------------------------------------------------------
// vfs/cci_writer.hpp — writes CCI images (compressed_image.hpp's layout, as
// open_cci reads them): the 32-byte header, the blocks in order, then
// blocks+1 index entries (offset >> 2, bit 31 = LZ4).  A block is stored
// LZ4-compressed (a padding-count byte, the raw LZ4 block, that many zero
// bytes up to a multiple of 4) when that is smaller than 2048 bytes, else as
// is.  One file, never split (the index reaches 8 GiB, more than an Xbox
// game partition).
//
// The image bytes come in order, any amount at a time; blocks are
// compressed on several threads and written in order.  The file is written
// under a temporary name (<path>.<pid>.tmp), its header last, and renamed to
// `path` only when complete: a cancel or a crash leaves no file that looks
// like a CCI.
// ---------------------------------------------------------------------------
#include "vfs/file.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace vfs {

// A conversion's progress, read by other threads; `cancel` stops it.
struct CciProgress {
    std::atomic<bool>     cancel{false};
    std::atomic<uint64_t> done{0};    // image bytes taken
    std::atomic<uint64_t> total{0};   // the image's size, when known
};

class CciWriter {
public:
    CciWriter();
    ~CciWriter();   // an unfinished image is removed
    CciWriter(const CciWriter&) = delete;
    CciWriter& operator=(const CciWriter&) = delete;

    // Starts the image `path` (its temporary file); `threads` compress (0:
    // the host's threads but one).  `progress` (optional) counts the bytes
    // taken and is asked for a cancel.
    bool open(const std::string& path, std::string& err, unsigned threads = 0, CciProgress* progress = nullptr);
    // The image's next bytes.  False on a write error or a cancel (error()).
    bool write(const void* data, size_t len);
    bool write_zeros(uint64_t len);
    // Pads the last block with zeros, writes the index and the header and
    // renames the file to its name.  False with `err` on an error.
    bool finish(std::string& err);
    // Stops and removes the temporary file.
    void abort();

    uint64_t bytes() const { return taken_; }   // image bytes taken
    const std::string& error() const { return err_; }
    const std::string& temp_path() const { return tmp_; }

    static constexpr uint32_t BLOCK = 2048;

private:
    struct Impl;
    bool submit();
    bool drain(bool all);
    bool fail(const std::string& e);

    std::unique_ptr<Impl> impl_;
    std::string path_, tmp_, err_;
    uint64_t taken_ = 0;
    CciProgress* progress_ = nullptr;
};

// `size` bytes of `image` from `offset` (the last block padded with zeros)
// as the CCI image `path`.
bool write_cci(const File& image, uint64_t offset, uint64_t size, const std::string& path, CciProgress* progress,
               std::string& err, unsigned threads = 0);

} // namespace vfs
