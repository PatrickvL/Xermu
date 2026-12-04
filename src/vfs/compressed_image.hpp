#pragma once
// ---------------------------------------------------------------------------
// vfs/compressed_image.hpp — block-compressed Xbox disc images, read as the
// plain image they hold, one 2048-byte block at a time (nothing is
// decompressed up front):
//
//   CCI  (Team Resurgent's format, read as XboxToolkit's CCIContainerReader
//        and CCISectorDecoder read it): a 32-byte header
//          0x00 u32 'CCIM' (0x4D494343)   0x04 u32 header size (32)
//          0x08 u64 uncompressed size     0x10 u64 index offset
//          0x18 u32 block size (2048)     0x1C u8 version (1)
//          0x1D u8 index shift (2)        0x1E u16 0
//        then the blocks, then blocks+1 u32 index entries: offset >> shift,
//        bit 31 = LZ4-compressed.  A compressed block is a padding-count
//        byte, a raw LZ4 block, then that many padding bytes; its length is
//        the distance to the next entry.  A split image (name.1.cci,
//        name.2.cci, ...) has a complete header and index in every part.
//
//   CSO  (the CISO variant MakeMHz's stellar-cso ciso.py writes): a 24-byte
//        header
//          0x00 u32 'CISO' (0x4F534943)   0x04 u32 header size (0x18)
//          0x08 u64 uncompressed size     0x10 u32 block size (2048)
//          0x14 u8 version (2)            0x15 u8 index shift (2)
//        then blocks+1 u32 index entries at 0x18 (offset >> shift, bit 31 =
//        compressed), then the blocks.  A compressed block is one LZ4 frame
//        block without the frame header: a u32 length (bit 31 = stored
//        uncompressed) and that many bytes of raw LZ4 block (checked against
//        python-lz4 4.0.2's output for ciso.py's settings).  ciso.py splits
//        at 0xFFBF6000 bytes into name.1.cso (header, index, first blocks)
//        and name.2.cso (blocks only), restarting the offsets at 0: the
//        index's offsets drop where the second part begins.
//
// Neither format has been tried with an image made by those tools yet: the
// tests build images to the layouts above.
// ---------------------------------------------------------------------------
#include "vfs/file.hpp"

#include <functional>
#include <string>

namespace vfs {

// True when `head` (at least 4 bytes of a file's start) is a CCI or CSO header.
bool is_compressed_image(const uint8_t* head, size_t len);

// The plain image in the compressed image `first` (a CCI or CSO file, or
// the first part of a split one).  `open_part(n)` opens part n (2, 3, ...)
// of a split image, or returns null when there is none.  Null with `err`
// when the image is damaged or not one of the two formats.
FilePtr open_compressed_image(FilePtr first, const std::function<FilePtr(int part)>& open_part, std::string& err);

// Split images: "Game.1.cci" -> ("Game", 1, ".cci").  False for any other name.
bool split_part_name(std::string_view path, std::string& stem, int& part, std::string& ext);

// "Game.2.cci", "Game.3.cso", ...: a part that only continues the image of
// part 1, left out of listings.
inline bool is_later_split_part(std::string_view path) {
    std::string stem, ext;
    int part = 0;
    return split_part_name(path, stem, part, ext) && part > 1;
}

// Raw LZ4 block decoder: the bytes written to `dst` (at most `cap`), or -1
// when `src` is not a valid LZ4 block for that space.
int lz4_decode_block(const uint8_t* src, size_t n, uint8_t* dst, size_t cap);

} // namespace vfs
