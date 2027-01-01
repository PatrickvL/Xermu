#pragma once
// ---------------------------------------------------------------------------
// vfs.hpp — transparent access to files inside archives, nested without a
// limit (after cermu's src/core/vfs/vfs.hpp).
//
// A path inside an archive follows the archive's host path and "!/":
//
//     /games/Halo.7z!/Halo.iso
//     /games/set.zip!/disc2.7z!/Game/default.xbe
//
// "!/" separates the host path of the archive from the path inside it.  At
// every "!/" the file named so far is opened as an archive.  Names inside
// an archive use '/' and match case-insensitively when no exact match exists.
//
// Archives are read with libarchive: zip, 7z, rar, tar (also .tar.gz and
// .tar.xz), cab, and lone gzip / xz / lzma streams (a member named after the
// file without its compression extension).
//
// Members are decoded as a stream, never whole into memory.  With
// Access::Random a member decodes in the background into a cache file
// (cache_dir()), and a read waits only until its bytes are decoded.  Opening
// is immediate, and a decoded member is reused by later runs.  With
// Access::Scan (title library scans) a member decodes forward into a small
// window in memory and nothing is written; one decoded into the cache
// before is read from there.
// ---------------------------------------------------------------------------
#include "vfs/file.hpp"
#include "vfs/format_registry.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace vfs {

inline constexpr std::string_view ARCHIVE_DELIMITER = "!/";

// ---- Paths ----
struct PathParts {
    std::string real_path;      // the outermost archive's (or the file's) host path
    std::string archive_path;   // the rest after the first "!/" (empty: no archive)
};
bool is_archive_path(std::string_view path);
PathParts parse_path(std::string_view path);
// The last component: "/a/b.zip!/c/d.iso" -> "d.iso".
std::string filename(std::string_view path);
// Its extension, lower case, with the dot ("" if none).  The compound
// archive extensions (.tar.gz, .tar.xz) count as one.
std::string extension(std::string_view path);
// "/a/b.zip" + "c.iso" -> "/a/b.zip!/c.iso" when base is an archive (by
// extension) or already inside one; a host join otherwise.
std::string join_path(const std::string& base, const std::string& entry);
// "/a/b.zip!/c/d" -> "/a/b.zip!/c"; "/a/b.zip!/c" -> "/a/b.zip"; "/a/b" -> "/a".
std::string parent_path(std::string_view path);
// The host directory that holds the outermost file ("/a/b.zip!/c" -> "/a").
std::string host_directory(std::string_view path);

// Archive extensions the readers take (".zip", ".7z", ...; the format
// registry's FORMAT_CAP_CONTAINER, format_registry.hpp).
const std::vector<std::string>& archive_extensions();
bool is_archive_extension(std::string_view ext);
// Disc image extensions (FORMAT_CAP_VOLUME, never opened as archives):
// .iso, and those the systems register.
bool is_image_extension(std::string_view ext);
// A path that names a disc by its name: a disc image, an archive, or a
// path inside an archive (a system's disc code opens it).
bool is_disc_path(std::string_view path);
// A path slow to read: inside an archive, or a file whose format has
// FORMAT_CAP_SLOW_READ (an archive, a CHD).
bool is_slow_to_read(std::string_view path);
// File dialogs: the extensions without the dot of the formats with each of
// `caps` in turn ({FORMAT_CAP_VOLUME, FORMAT_CAP_CONTAINER}: "iso", ...,
// "zip", ...; compound ones left out, dialogs match the last extension),
// and those as one pattern ("iso;xiso;zip;...").
std::vector<std::string> dialog_extensions(std::initializer_list<uint32_t> caps);
std::string dialog_pattern(const std::vector<std::string>& exts);

// ---- Files ----
enum class Access {
    Random,   // seeks anywhere: archive members decode into the disk cache
    Scan,     // a few reads near the start: decoded in memory, nothing cached
};

// The file at `path` (host, or inside archives).  Null with `err` if
// a component is missing, a directory, or not an archive where one is
// needed.
FilePtr open(const std::string& path, std::string& err, Access access = Access::Random);

enum class EntryType { File, Directory, Archive };
struct Entry {
    std::string name;        // the last component
    std::string full_path;   // VFS path
    EntryType   type = EntryType::File;
    uint64_t    size = 0;
};
// A host directory's entries, an archive's root ("/a/b.zip" or "/a/b.zip!/"),
// or a directory inside one ("/a/b.zip!/sub").  Files with an archive
// extension are EntryType::Archive.  Sorted by name; empty if nothing is there.
std::vector<Entry> list(const std::string& path);
// A directory: on the host, or inside an archive (an archive's root too).
bool is_directory(const std::string& path, Access access = Access::Random);
bool exists(const std::string& path);
// Keeps the archive `path` lies in (or the archive file `path` names), and
// those around it, listed while held: paths in them resolve meanwhile
// without listing them again (a tar.xz decodes whole to list).  Null when
// `path` is on the host or cannot be resolved.
std::shared_ptr<const void> hold_archive(const std::string& path, Access access = Access::Scan);

// ---- Archive tree (for building images from folders) ----
// Every member below `dir` (a directory inside an archive, or an archive's
// root), path relative to it ('/' separated), directories included.
struct TreeEntry {
    std::string rel;
    bool        dir = false;
    uint64_t    size = 0;
};
std::vector<TreeEntry> archive_tree(const std::string& dir, std::string& err, Access access = Access::Random);
// The files archive_tree(dir) lists decoded in one forward pass, in
// archive order (the order archive_tree lists them in), nothing cached:
// `sink` gets the index of the file in that list and its bytes in order
// ((p, n); a sparse hole as (nullptr, n)), then (nullptr, 0) at its end.
// False with `err` on a read error, or when `sink` returns false.
bool stream_tree(const std::string& dir, const std::function<bool(size_t entry, const void* p, size_t n)>& sink,
                 std::string& err);
// About how many bytes a read of the member at `path` decodes first: in
// most formats (7z, rar, tar.*) the members before it in the archive, which
// a solid archive decodes to reach it; 0 in a zip (members compressed
// apart), outside archives, for a member decoded in the cache before, or
// for what cannot be resolved.
uint64_t decode_distance(const std::string& path);
// Whether the member at `path` was decoded whole into the cache before
// (Access::Random): a read of it, Access::Scan too, then decodes nothing.
bool is_decoded(const std::string& path);

// ---- Launch files ----
// The titles in an archive (`archive` names the archive file or a folder
// in one), by the launch rules the systems registered (format_registry.hpp),
// then the same inside nested archives, to `max_depth` levels.  `listing`
// adds the rules' LAUNCH_LOOSE files (title libraries).  VFS paths.
std::vector<std::string> find_launch_files(const std::string& archive, int max_depth = 4,
                                           Access access = Access::Random, bool listing = false);
// The file a title starts: the title itself when a launch rule names it
// (an executable, a disc image), else the folder rules' file in it
// ("a.7z!/Game" -> "a.7z!/Game/default.xbe").
std::string launch_file(const std::string& title);
// The first title in `folder` (an archive or a folder in one) that its
// listing alone shows, as find_launch_files finds it first: a folder title
// (the folder itself, or the first top folder when those hold everything).
// Nothing is opened.  "" when there is none; `probes` then says whether a
// file in it is one find_launch_files (without `listing`) would take by a
// rule other than a folder rule (a disc image) or descend into (a nested
// archive); when not, find_launch_files opens nothing there.
std::string listed_title(const std::string& folder, Access access, bool& probes);

// ---- Unpacking ----
// Decode every file of a game in an archive into the cache (Access::Random)
// in one pass: `path` is a folder or an archive's root (all files below
// it), one member (a disc image) or the archive file (its first title,
// find_launch_files).  A solid archive otherwise decodes from
// its start again for each large member read later (a game's level files),
// which stalls the title for as long.  Blocks until the file the boot reads
// first is decoded (launch_file: the folder's default.xbe; the image itself), failed,
// or `cancel` is set (checked between members, and by the reads that list
// the archive and run `check`); the other files go on
// decoding in the background (a below-normal priority thread) for as long
// as `keep` holds them open, and a read of one not decoded yet waits for
// it.  `ident` receives the archive's identity at once, for
// decode_progress on another thread.  A path listed twice in the archive
// is its first copy (as find takes it): counted and waited for once.
// Each file up to the boot file stays open in `keep` (its cache file is
// read once).  True when the boot file is cached.
struct UnpackStatus {
    std::atomic<bool> cancel{false};
    std::mutex        m;
    std::string       ident;   // guarded by m
    std::vector<FilePtr> keep; // the game's files, decoding (set by unpack)
    // For a folder (or an archive's root), asked once the archive is listed
    // (and `ident` set) and before anything decodes: false with its `err`
    // refuses the folder (one no disc can hold).  Optional.
    std::function<bool(const std::string& folder, std::string& err)> check;
};
bool unpack(const std::string& path, UnpackStatus& status, std::string& err);
// Whether `path` (a title in an archive: a disc image, a folder, its
// launch file; an archive file: its first title, as for unpack) is worth
// unpacking before its boot: a disc image, or a launch file more than
// 32 MiB into a solid stream.
bool needs_unpack(const std::string& path);
// How far the decoder of the archive `ident` has read the archive file:
// bytes read and its size.  False if it has not started.
bool decode_progress(const std::string& ident, uint64_t& done, uint64_t& total);

// ---- Cache ----
// Where Access::Random keeps decoded members.  Default: the platform's
// cache folder (XDG_CACHE_HOME or ~/.cache, %LOCALAPPDATA%,
// ~/Library/Caches), subfolder Xermu/vfs; XERMU_VFS_CACHE overrides it.
void set_cache_dir(const std::string& dir);
std::string cache_dir();
// The cache's size limit: the least recently used decoded members (none in
// use) are removed when a new one would pass it.  Default 64 GiB;
// XERMU_VFS_CACHE_LIMIT_GB overrides it.
void set_cache_limit(uint64_t bytes);
uint64_t cache_limit();

// A read of a member still decoding waits for its bytes (the emulation
// stands still meanwhile, as if the read took no time); it gives up, with
// a short read, once `abort` returns true (asked every 50 ms): the run's
// end (a time limit, quit), not to be held up by the decoder.
void set_wait_abort(std::function<bool()> abort);
// Where the VFS says what went wrong once (a decoded member it cannot open,
// the open file limit it cannot raise): one line each.  Default: nowhere.
void set_log(std::function<void(const std::string& line)> warning);

// For as long as it lives, this thread's archive reads give up once
// `*cancel` is set (a conversion's Cancel): decoding fails at its next read
// of the archive file (listing, skipping and solid streams included), and
// a wait for the decoder ends.  Nests; nullptr leaves the outer one.
class ReadCancel {
public:
    explicit ReadCancel(const std::atomic<bool>* cancel);
    ~ReadCancel();
    ReadCancel(const ReadCancel&) = delete;
    ReadCancel& operator=(const ReadCancel&) = delete;
private:
    const std::atomic<bool>* prev_;
};
// Whether this thread's ReadCancel is set.
bool read_cancelled();

// A stable identity of `path`'s content (host path, size and modification
// time of the outermost file, then the members), for caches keyed on it.
std::string identity(const std::string& path);

} // namespace vfs
