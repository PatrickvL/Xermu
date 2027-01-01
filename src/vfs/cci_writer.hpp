#pragma once
// ---------------------------------------------------------------------------
// vfs/cci_writer.hpp — writes disc images: CCI (compressed_image.hpp's
// layout, as open_cci reads it; the default), CSO (the same LZ4 blocks in
// the CSO layout open_cci reads), or the plain image (XISO).
//
// CCI: the 32-byte header, the blocks in order, then
// blocks+1 index entries (offset >> 2, bit 31 = LZ4).  A block is stored
// LZ4-compressed (a padding-count byte, the raw LZ4 block, that many zero
// bytes up to a multiple of 4) when that is smaller than 2048 bytes, else as
// is.  One file (the index reaches 8 GiB, more than an Xbox game
// partition), or, with a part limit, parts no larger than it: name.1.cci,
// name.2.cci, ... (split_part_name), each a CCI of its own blocks (its
// header, its blocks, its index), as open_cci reads them in turn.  A part
// ends before the block that would take its file past the limit.
//
// CSO (version 2, the layout open_cso reads): the 24-byte header
// (CISO, 0x18, image size, 2048, version 2, index shift 2), blocks+1 index
// entries (offset >> 2, bit 31 = LZ4), then the blocks: an LZ4 one as its
// u32 length and the raw LZ4 block, padded with zeros to a multiple of 4.
// The image's size must be known first (the index comes before the
// blocks); never split.
//
// The image bytes come in order, any amount at a time; blocks are
// compressed on several threads and written in order.  The file is written
// under a temporary name (<path>.<pid>.tmp), its header last, and renamed to
// `path` only when complete: a cancel or a crash leaves no file under the
// image's name.
// ---------------------------------------------------------------------------
#include "vfs/file.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace vfs {

enum class ImageFormat { Cci, Cso, Xiso };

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

    // Starts the image `path` (its temporary file) in `fmt`; `threads`
    // compress (0: the host's threads but one).  `progress` (optional)
    // counts the bytes taken and is asked for a cancel.  `size`: the
    // image's, which CSO needs first.
    // `part_limit` (CCI only; 0: one file): the parts' largest file size.
    bool open(const std::string& path, std::string& err, unsigned threads = 0, CciProgress* progress = nullptr,
              ImageFormat fmt = ImageFormat::Cci, uint64_t size = 0, uint64_t part_limit = 0);
    // The image's next bytes.  False on a write error or a cancel (error()).
    bool write(const void* data, size_t len);
    bool write_zeros(uint64_t len);
    // Pads the last block with zeros, writes the index and the header and
    // renames the file to its name (the parts to theirs, when it was split),
    // removing an earlier image there in the other form or with more parts.
    // False with `err` on an error, also when an earlier part that would be
    // read with this image cannot be moved aside (the earlier image then
    // stays as it was, and this one is not written).
    bool finish(std::string& err);
    // After finish: the parts written (1: one file, under its name).
    int parts() const { return parts_; }
    // Part n's name (1, 2, ...: name.n.cci); 0: the one file's.
    std::string part_path(int n) const;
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
    bool write_zeros_raw(uint64_t n);
    bool next_part();
    std::string current_tmp() const;
    static bool write_cci_tail(std::FILE* f, const std::vector<uint32_t>& index, uint64_t pos);

    std::unique_ptr<Impl> impl_;
    std::string path_, tmp_, err_;
    uint64_t taken_ = 0;
    int parts_ = 0;
    CciProgress* progress_ = nullptr;
};

// `size` bytes of `image` from `offset` (the last block padded with zeros)
// as the image `path` (CCI unless `fmt` says otherwise; split at
// `part_limit`, CciWriter::open).
bool write_cci(const File& image, uint64_t offset, uint64_t size, const std::string& path, CciProgress* progress,
               std::string& err, unsigned threads = 0, ImageFormat fmt = ImageFormat::Cci, uint64_t part_limit = 0);

} // namespace vfs
