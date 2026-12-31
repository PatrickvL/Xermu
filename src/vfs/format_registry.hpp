#pragma once
// ---------------------------------------------------------------------------
// vfs/format_registry.hpp — the file formats the VFS knows, in one registry,
// with cermu's API (src/core/formats/format_registry.hpp: the same type,
// enum and method names, so the two can merge).  Differences from cermu:
//   - identify() sees the file's head and size, not the whole file: disc
//     images are gigabytes, and nothing is read whole;
//   - open() (FORMAT_CAP_VOLUME wrappers) streams the plain image a file
//     holds, in place of cermu's load();
//   - registration is explicit (register_format), not REGISTER_FORMAT's
//     static objects: a static library's unreferenced objects are dropped
//     by the linker.  The VFS registers its own formats (archives, plain
//     disc images) on first use; a system registers its own on top.
//
// A path inside a container (archive) puts "!/" after its name (vfs.hpp).
// ---------------------------------------------------------------------------
#include "vfs/file.hpp"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace vfs {

enum format_capability_t : uint32_t {
    FORMAT_CAP_NONE      = 0,
    FORMAT_CAP_LOADABLE  = 1u << 0,   // an executable a system starts
    FORMAT_CAP_CONTAINER = 1u << 1,   // an archive: members, read through libarchive
    FORMAT_CAP_STREAMABLE = 1u << 2,
    FORMAT_CAP_METADATA  = 1u << 3,
    FORMAT_CAP_VOLUME    = 1u << 4,   // a disc image (2048-byte sectors)
    // Beyond cermu's bits:
    FORMAT_CAP_RAW_STREAM          = 1u << 8,    // a lone compressed stream (gzip): one member, the name without the extension
    FORMAT_CAP_INDEPENDENT_MEMBERS = 1u << 9,    // members compressed apart (zip): reaching one decodes no other
    FORMAT_CAP_SPLIT_PARTS         = 1u << 10,   // split into name.1.ext, name.2.ext, ...: part 1 stands for the whole
    FORMAT_CAP_DISK                = 1u << 11,   // a hard-disk image (512-byte sectors), not a disc
    // Slow to read (an archive's decoding, a CHD's codecs): a disc in it is
    // converted before it starts (vfs::is_slow_to_read).  Plain images and
    // the LZ4 ones (CCI, CSO) are read as they are.
    FORMAT_CAP_SLOW_READ           = 1u << 12,
};

// Opens part n (2, 3, ...) of a split image; null when there is none.
using PartOpener = std::function<FilePtr(int part)>;

struct format_descriptor_t {
    const char*        name;           // "CCI"
    const char*        description;    // "Block-compressed disc image (CCI, LZ4)"
    const char* const* extensions;     // null-terminated, lower case, with the dot; compound ones whole (".tar.gz")
    uint32_t           capabilities;   // format_capability_t bits
    // Confidence (0..1) that a file is this format, from its first bytes
    // (`head`, up to HEAD_BYTES), its size and its extension (may be null).
    // Null: the extension alone decides.
    float (*identify)(const uint8_t* head, size_t head_size, uint64_t file_size, const char* ext) = nullptr;
    // FORMAT_CAP_VOLUME wrappers: the plain image in `file` (the first part
    // of a split one: `parts` opens the others), read on demand.  Null with
    // `err` when damaged.  Null for a plain image.
    FilePtr (*open)(FilePtr file, const PartOpener& parts, std::string& err) = nullptr;
};

// ---- Launch rules ----
// Which file in an archive (or a folder in one) a system starts: each
// system registers its rules, in its order of preference, and
// vfs::find_launch_files lists the titles by them.  A file goes to the
// first rule that takes it.
enum launch_flag_t : uint32_t {
    // The title is the folder holding the file, with everything below it:
    // listed shallowest first, never one inside another.  One at the root
    // makes the whole archive the title; top-level ones that hold every
    // file are the archive's titles, and nothing else is opened.
    LAUNCH_FOLDER = 1u << 0,
    // Listed only for title libraries (find_launch_files' `listing`), and
    // only outside the folder titles of the rules before it.
    LAUNCH_LOOSE  = 1u << 1,
};
struct launch_rule_t {
    const char* name;            // the file's name, any case ("default.xbe"); "*.ext": any with that extension; null: any
    uint32_t    capabilities;    // its format has one of these (FORMAT_CAP_VOLUME); 0: any
    uint32_t    flags;           // launch_flag_t bits
    bool (*probe)(const File& f) = nullptr;   // the file must pass this too (opened for a scan); null: none
};

class FormatRegistry {
public:
    static constexpr size_t HEAD_BYTES = 64;    // what identify() sees at most

    // The registry, the VFS's own formats registered.
    static FormatRegistry& instance();
    // Adds a format (once per descriptor), after the ones registered.
    void register_format(const format_descriptor_t* descriptor);
    // All formats, in the order registered (which orders the extension lists).
    const std::vector<const format_descriptor_t*>& get_formats() const { return formats_; }
    // The format of an extension (vfs::extension()'s: compound ones whole), any case; or null.
    const format_descriptor_t* find_by_extension(std::string_view extension) const;
    // The format whose identify() is most confident about the file, or null.
    const format_descriptor_t* identify(const uint8_t* head, size_t head_size, uint64_t file_size,
                                        const char* extension) const;
    // The extensions of the formats with any of `caps`, in registry order.
    std::vector<std::string> get_all_extensions(uint32_t caps = ~0u) const;
    // ".a,.b,..." of the same (cermu's file-dialog filter).
    std::string get_file_dialog_filter(uint32_t caps = ~0u) const;
    // Adds a system's launch rules after the ones registered (once per table).
    void register_launch_rules(const launch_rule_t* rules, size_t count);
    const std::vector<launch_rule_t>& launch_rules() const { return launch_rules_; }
    // The compound extensions (".tar.gz", ...), which vfs::extension() keeps whole.
    const std::vector<std::string>& compound_extensions() const { return compound_; }

private:
    FormatRegistry() = default;
    std::vector<const format_descriptor_t*> formats_;
    std::vector<std::string> compound_;
    std::vector<launch_rule_t> launch_rules_;
    std::vector<const launch_rule_t*> launch_tables_;
};

// Case-insensitive extension comparison, dots included (cermu's).
bool format_ext_match(std::string_view ext, std::string_view target);

// True when the format of `ext` has any of `caps`.
bool extension_has(std::string_view ext, uint32_t caps);

// The plain image in `file` when its header names a volume wrapper (`file`
// itself otherwise; `wrapped` says which).  Null with `err` when the
// wrapper finds it damaged.  A plain image split into parts reads as one:
// `file`, then what `parts` opens for 2, 3, ... up to the first it has not.
FilePtr open_image(FilePtr file, const PartOpener& parts, std::string& err, bool* wrapped = nullptr);

// Split images: "Game.1.cci" -> ("Game", 1, ".cci") when the extension's
// format has FORMAT_CAP_SPLIT_PARTS.  False for any other name.
bool split_part_name(std::string_view path, std::string& stem, int& part, std::string& ext);

// "Game.2.iso" -> "Game.1.iso": the part 1 whose image a later part only
// continues (left out of listings when part 1 is there; otherwise it is an
// image of its own, "Game v1.2.iso").  "" for part 1 and any other name.
std::string split_first_part(std::string_view path);

} // namespace vfs
