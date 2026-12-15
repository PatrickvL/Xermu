#pragma once
// ---------------------------------------------------------------------------
// vfs/disc.hpp — a disc for the emulated DVD drive and the HLE title media
// from any path the VFS reaches:
//   - a disc image file: XISO, a full dump (XDVDFS after the video
//     partition), or any other ISO (read raw);
//   - an archive (nested to any depth): the disc image or the game folder in
//     it, found as find_mountables() says;
//   - a folder with an Xbox game's files, on the host or in an archive: an
//     XDVDFS image is built for it (build_xdvdfs), its files read in place.
// ---------------------------------------------------------------------------
#include "vfs/format_registry.hpp"
#include "vfs/vfs.hpp"

#include <functional>
#include <string>
#include <vector>

namespace vfs {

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

// Discs in an archive (`archive` names the archive file or a folder in
// one), in this order: the archive's own folder if it holds default.xbe;
// disc images (.iso / .xiso, XDVDFS first, by name); folders holding a
// default.xbe (shallowest first); with `loose_xbes`, the other XBEs, in
// folders without a default.xbe (the title library lists those, as it
// does on the host); disc images without XDVDFS; then the same inside
// nested archives, to `max_depth` levels.  VFS paths.
std::vector<std::string> find_mountables(const std::string& archive, int max_depth = 4,
                                         Access access = Access::Random, bool loose_xbes = false);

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
// An XDVDFS image of the tree `entries`: directory tables in memory, file
// data read through `open_file(rel)` when first read.  Files of 4 GiB or
// more are left out (XDVDFS sizes are 32-bit).
FilePtr build_xdvdfs(std::vector<BuildEntry> entries, std::function<FilePtr(const std::string& rel)> open_file);
// The XDVDFS image of a host folder.
FilePtr build_xdvdfs_from_host(const std::string& dir, std::string& err);

} // namespace vfs
