#pragma once
// ---------------------------------------------------------------------------
// vfs/compressed_image.hpp — block-compressed disc images (the readers of
// volume wrappers, format_registry.hpp; a system registers the formats), read as the plain image they hold, one
// 2048-byte block at a time (nothing is decompressed up front):
//
//   CCI  (Team Resurgent's format, read as Team Resurgent's CCIContainerReader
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
#include "vfs/format_registry.hpp"

namespace vfs {

// format_descriptor_t's identify and open for each: 1 for its header; the
// plain image it holds (format_registry.hpp's open()).
float identify_cci(const uint8_t* head, size_t n, uint64_t file_size, const char* ext);
FilePtr open_cci(FilePtr first, const PartOpener& parts, std::string& err);
float identify_cso(const uint8_t* head, size_t n, uint64_t file_size, const char* ext);
FilePtr open_cso(FilePtr first, const PartOpener& parts, std::string& err);

// Raw LZ4 block decoder: the bytes written to `dst` (at most `cap`), or -1
// when `src` is not a valid LZ4 block for that space.
int lz4_decode_block(const uint8_t* src, size_t n, uint8_t* dst, size_t cap);

// Raw LZ4 block encoder (written from the LZ4 block format description:
// sequences of a token, literals, a 16-bit offset and a match length; the
// last five bytes are literals and no match starts in the last twelve):
// a greedy matcher over hash chains.  The bytes written to `dst`, or 0 when
// they would not fit in `cap` (or `n` is 0).
size_t lz4_encode_block(const uint8_t* src, size_t n, uint8_t* dst, size_t cap);

} // namespace vfs
