#pragma once
// ---------------------------------------------------------------------------
// vfs/chd_image.hpp — CHD images (MAME's "compressed hunks of data", read
// with libchdr), a volume wrapper in format_registry.hpp: the file reads
// as the data it holds (a DVD CHD's 2048-byte sectors, a CD CHD's frames;
// the system that mounts it knows which), decoded one hunk at a time when
// read, the last few kept.  Read only; a CHD with a parent is refused.
// ---------------------------------------------------------------------------
#include "vfs/format_registry.hpp"

namespace vfs {

// format_descriptor_t's identify and open: 1 for a CHD header ("MComprHD");
// the data it holds.
float identify_chd(const uint8_t* head, size_t n, uint64_t file_size, const char* ext);
FilePtr open_chd(FilePtr file, const PartOpener& parts, std::string& err);

} // namespace vfs
