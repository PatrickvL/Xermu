#pragma once
// ---------------------------------------------------------------------------
// media/disc.hpp — an Xbox disc for the emulated DVD drive and the HLE title media
// from any path the VFS reaches:
//   - a disc image file: XISO, a full dump (XDVDFS after the video
//     partition), or any other ISO (read raw);
//   - an archive (nested to any depth): the disc image or the game folder in
//     it, found by the launch rules (register_formats,
//     vfs::find_launch_files);
//   - a folder with an Xbox game's files, on the host or in an archive: an
//     XDVDFS image is built for it (build_xdvdfs), its files read in place.
// ---------------------------------------------------------------------------
#include "vfs/format_registry.hpp"
#include "vfs/vfs.hpp"

#include <functional>
#include <string>
#include <vector>

namespace systems::inline microsoft::xbox::media {

using vfs::Access;
using vfs::File;
using vfs::FilePtr;

// Registers the Xbox formats and launch rules with the VFS's format
// registry (media/formats.cpp).  Done at start-up by disc.cpp, so with
// every program that opens discs; calling it again does nothing.
void register_formats();

// ---- Disc layouts ----
// Where the Xbox filesystem (XDVDFS) sits in a plain image: at the start
// (an XISO) or after the video partition of a full disc dump.  Checked in
// the table's order; an image matching none is read raw (another ISO).
struct DiscLayout {
    const char* name;           // "XGD1 full dump"
    const char* description;
    uint64_t    xdvdfs_base;    // where its XDVDFS volume starts
    // A layout that cannot be told by a fixed base: true with `base` when
    // `f` has it.  Null: the volume descriptor at xdvdfs_base decides.
    bool (*locate)(const File& f, uint64_t& base) = nullptr;
};
const std::vector<DiscLayout>& disc_layouts();

struct Disc {
    FilePtr     image;          // 2048-byte sectors
    std::string source;         // the image file or folder chosen (a VFS path)
    bool        built = false;  // an XDVDFS image built from a folder
    bool        xdvdfs = false; // an XDVDFS volume at xdvdfs_base
    uint64_t    xdvdfs_base = 0;
    const DiscLayout* layout = nullptr;   // the image's layout (disc_layouts), when found in one
};

// The disc `path` names.  False with `err` if there is none.
bool open_disc(const std::string& path, Disc& out, std::string& err, Access access = Access::Random);

// The image of the disc `path` names (open_disc), for a drive's
// insert_disc; null with `err` if there is none.
FilePtr open_disc_image(const std::string& path, std::string& err);

// The discs in an archive are vfs::find_launch_files' titles, by the
// launch rules register_formats adds.

// The XDVDFS volume base in `f` (0 for an XISO, the game partition of a
// full dump), if there is one, by the disc layouts.
bool find_xdvdfs(const File& f, uint64_t& base);
// The same, with the layout found (null: none).
const DiscLayout* find_layout(const File& f, uint64_t& base);

// ---- A built image ----
struct BuildEntry {
    std::string rel;            // '/' separated, relative to the image root
    bool        dir = false;
    uint64_t    size = 0;
};
// Whether XDVDFS holds the tree `entries` whole: false with `err` naming
// the file when one would be lost or read as another (its size unknown,
// as in a lone compressed stream; 4 GiB or more, XDVDFS sizes being
// 32-bit; or a file whose name differs from another's, a file's or a
// folder's, in the same folder only in case, XDVDFS comparing names
// without it).  A folder spelled two ways is one folder (build_xdvdfs
// merges them, named as first seen).
bool check_xdvdfs_entries(const std::vector<BuildEntry>& entries, std::string& err);
// An XDVDFS image of the tree `entries`: directory tables in memory, file
// data read through `open_file(rel)` when first read.  Null with `err`
// when check_xdvdfs_entries refuses the tree.
FilePtr build_xdvdfs(std::vector<BuildEntry> entries, std::function<FilePtr(const std::string& rel)> open_file,
                     std::string& err, std::vector<std::string>* left_out = nullptr);
// (`left_out` given: the entries check_xdvdfs_entries refuses are left out
// instead and listed there, `err` naming the first, as for a layout that
// only times reads.)  A file
// listed twice under one path is one, the first (as vfs finds it).
// The XDVDFS image of a host folder (null with `err` as build_xdvdfs); what
// cannot be read (a dangling link) is left out.
FilePtr build_xdvdfs_from_host(const std::string& dir, std::string& err, std::vector<std::string>* left_out = nullptr);
// build_xdvdfs's layout of `entries` with the files' data in the order of
// `entries` (an archive's order: an image written as its members decode,
// in one pass): the sectors before the file data (volume descriptor,
// directory tables), where each entry's data starts (NONE: a folder, or a
// file left out) and the image's size.
struct XdvdfsPlan {
    static constexpr uint64_t NONE = ~uint64_t(0);
    std::vector<uint8_t>  meta;
    std::vector<uint64_t> start;
    uint64_t              size = 0;
};
XdvdfsPlan plan_xdvdfs(std::vector<BuildEntry> entries);

} // namespace systems::xbox::media
