#pragma once
// ---------------------------------------------------------------------------
// vfs/qcow2_image.hpp — QEMU's qcow2 disk images (versions 2 and 3), read
// only, a disk-image wrapper in format_registry.hpp: the file reads as the
// virtual disk it holds, clusters looked up through the L1/L2 tables when
// read; unallocated and zero clusters read as zeros; compressed clusters
// (deflate, or zstd when the header names it) are decoded one at a time.
// Refused: backing files, encryption, internal snapshots, external data
// files, extended L2 entries, images marked corrupt.
//
// Facts: QEMU's image format specification (docs/interop/qcow2.txt).
// ---------------------------------------------------------------------------
#include "vfs/format_registry.hpp"

#include <string>

namespace vfs {

// format_descriptor_t's identify and open: 1 for a qcow2 header ("QFI\xfb");
// the virtual disk it holds.
float identify_qcow2(const uint8_t* head, size_t n, uint64_t file_size, const char* ext);
FilePtr open_qcow2(FilePtr file, const PartOpener& parts, std::string& err);

// Writes the virtual disk of the qcow2 image at `src` (a VFS path: on the
// host or in an archive) to the raw image `dst`, sparse: clusters that are
// unallocated or all zero are left as holes.  Written to dst + ".part",
// renamed when complete.  Refused, with `err`, when dst's file system has
// less free space than the allocated clusters need (plus a margin).
bool qcow2_import(const std::string& src, const std::string& dst, std::string& err);

// The raw image a disk-image wrapper at `src` (a VFS path) is imported to by
// default: next to it (next to the archive for one inside an archive), the
// extension replaced by ".img".
std::string disk_import_path(const std::string& src);

} // namespace vfs
