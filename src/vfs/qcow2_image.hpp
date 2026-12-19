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
// A host image also opens for writing (open_qcow2_disk; create_qcow2 makes
// a new one, version 3, 64 KiB clusters, 16-bit refcounts): a write to an
// unallocated cluster takes a new cluster at the end of the file, so the
// file holds only what was written; all-zero writes there allocate
// nothing.  Not writable: images with stale refcounts (the dirty bit) or
// refcounts other than 16 bits wide.  A write to a compressed cluster
// copies it to a new one and leaks the old (qemu-img check: leaks).
//
// Crash safety: new clusters come from a reservation at the end of the
// file: its refcounts are set and the file extended (reading as zeros),
// then flushed to stable storage, before anything points into it.  After
// that, L2 and L1 entries are written straight to the host file, and data
// too, except that a run of consecutive writes is gathered (up to 256 KiB)
// and written as one when the run ends, before any read, and on flush()
// and closing: an emulator crash loses at most that run, like a disk's
// write cache.  Whatever part of these writes a power loss keeps leaves a
// valid image: a table or cluster that did not reach the disk reads as
// zeros.  At worst it leaks the unused rest of a reservation.  flush()
// syncs the file; closing returns the unused reservation and truncates
// the file.  Small reads that do not go on from the last one read only
// their bytes; a streaming read caches the whole cluster.
//
// Facts: QEMU's image format specification (docs/interop/qcow2.txt).
// ---------------------------------------------------------------------------
#include "vfs/format_registry.hpp"

#include <atomic>
#include <string>

namespace vfs {

// format_descriptor_t's identify and open: 1 for a qcow2 header ("QFI\xfb");
// the virtual disk it holds.
float identify_qcow2(const uint8_t* head, size_t n, uint64_t file_size, const char* ext);
FilePtr open_qcow2(FilePtr file, const PartOpener& parts, std::string& err);

// The qcow2 image at host path `path`, read and written in place.
std::shared_ptr<BlockDisk> open_qcow2_disk(const std::string& path, std::string& err);

// A new, empty qcow2 image of a virtual disk of `size` bytes at host path
// `path`, which must not exist.  False with `err` set on an error.
bool create_qcow2(const std::string& path, uint64_t size, std::string& err);

// Writes the virtual disk of the qcow2 image at `src` (a VFS path: on the
// host or in an archive) to the raw image `dst`, sparse: clusters that are
// unallocated or all zero are left as holes.  Written to dst + ".part",
// renamed when complete.  Refused, with `err`, when dst's file system has
// less free space than the allocated clusters need (plus a margin).
bool qcow2_import(const std::string& src, const std::string& dst, std::string& err);

// Converts the raw disk image at host path `src` to a new qcow2 image at
// `dst`, which must not exist: written to dst + ".part" (all-zero clusters
// left out), then read back and compared with `src` cluster by cluster, and
// renamed to `dst` only when both read the same.  `src` is left alone.
// `done`, if given, counts the bytes copied and compared (twice the disk
// size in all).  False with `err` set, and no `dst`, on any error.
bool qcow2_from_raw(const std::string& src, const std::string& dst, std::atomic<uint64_t>* done, std::string& err);

// The raw image a disk-image wrapper at `src` (a VFS path) is imported to by
// default: next to it (next to the archive for one inside an archive), the
// extension replaced by ".img".
std::string disk_import_path(const std::string& src);

} // namespace vfs
