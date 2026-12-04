#pragma once
// ---------------------------------------------------------------------------
// vfs/formats.hpp — the file formats the VFS reads, in one registry (after
// cermu's src/core/formats/format_registry.hpp, with an explicit table in
// place of self-registration: xermu_vfs is a static library, whose
// unreferenced objects the linker drops, and with streaming in place of
// whole-file loads).
//
// Two kinds:
//   Archive  members in a container, read through libarchive (archive.cpp):
//            zip, 7z, rar, tar (also compressed), cab, lone gzip / xz /
//            lzma streams.  A path inside one puts "!/" after its name.
//   Image    a disc image (its layout: DiscLayout below).  A plain one (ISO, XISO) is read as it is; an
//            image wrapper (CCI, CSO) recognises its header (probe) and
//            reads the plain image it holds, a block at a time (open).
//
// Every question about formats goes through here: which extensions are
// archives or images (vfs.hpp's is_archive_extension, is_image_extension,
// the file-dialog patterns), how a disc image opens (disc.cpp), where its
// XDVDFS volume is (disc layouts), which files of a split image to list.  Adding a format is a descriptor next
// to its code, one line in formats.cpp's table, and a test in test_vfs.
// ---------------------------------------------------------------------------
#include "vfs/file.hpp"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace vfs {

enum class FormatKind { Archive, Image };

// Opens part n (2, 3, ...) of a split image; null when there is none.
using PartOpener = std::function<FilePtr(int part)>;

struct Format {
    const char*              name;          // "CCI"
    const char*              description;   // "Compressed Xbox disc image (CCI)"
    FormatKind               kind;
    std::vector<std::string> extensions;    // lower case, with the dot (".cci"; compound: ".tar.gz")

    // ---- Archives ----
    // A lone compressed stream (gzip, xz, lzma): one member, named after
    // the file without this extension.
    bool raw_stream = false;
    // Members compressed apart (zip): reaching one decodes no other
    // (decode_distance is 0).
    bool members_independent = false;

    // ---- Images ----
    // An image wrapper: true when `head` (the file's first bytes) is this
    // format's header.  Null for a plain image.
    bool (*probe)(const uint8_t* head, size_t n) = nullptr;
    // The plain image in `file` (the first part of a split one: `parts`
    // opens the others), read on demand.  Null with `err` when damaged.
    FilePtr (*open)(FilePtr file, const PartOpener& parts, std::string& err) = nullptr;
    // Split into "name.1.ext", "name.2.ext", ...: part 1 stands for the
    // whole image (listed alone, and opened for any part).
    bool split_parts = false;
    // Always an Xbox disc (listed with the XDVDFS images without looking
    // inside).
    bool xbox_only = false;
};

// All formats, in the table's order (images first; that order also orders
// the extension lists and file-dialog patterns).
const std::vector<const Format*>& formats();

// The format of an extension (vfs::extension()'s: lower case, compound
// ones as one), or null.
const Format* format_for_extension(std::string_view ext);

// The image wrapper whose header `head` holds, or null.
const Format* image_wrapper_for(const uint8_t* head, size_t n);

// The plain image in `file` when its header names an image wrapper (`file`
// itself otherwise; `wrapped` says which).  Null with `err` when the
// wrapper finds it damaged.
FilePtr open_image(FilePtr file, const PartOpener& parts, std::string& err, bool* wrapped = nullptr);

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

// The compound extensions (".tar.gz", ...), which vfs::extension() keeps whole.
const std::vector<std::string>& compound_extensions();

// Split images: "Game.1.cci" -> ("Game", 1, ".cci") when the extension's
// format is split into parts.  False for any other name.
bool split_part_name(std::string_view path, std::string& stem, int& part, std::string& ext);

// "Game.2.cci", "Game.3.cso", ...: a part that only continues the image of
// part 1, left out of listings.
inline bool is_later_split_part(std::string_view path) {
    std::string stem, ext;
    int part = 0;
    return split_part_name(path, stem, part, ext) && part > 1;
}

} // namespace vfs
