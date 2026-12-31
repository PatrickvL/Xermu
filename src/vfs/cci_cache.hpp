#pragma once
// ---------------------------------------------------------------------------
// vfs/cci_cache.hpp — the conversion cache: discs converted before their
// first start (to CCI by default, or CSO, or a plain XISO: CacheFormat), so
// that later starts read that instead of decoding an archive or another
// image format again.
//
// A cache file is named "<title> [<16 hex digits>].<cci|cso|iso>": the hex
// digits are a hash of the source's identity (vfs::identity: its host path,
// size and modification time, and the path inside an archive) and of the
// format, the title keeps the name readable.  A file's modification time is
// its last use: the least recently used ones go first when the cache passes
// its size limit, or when the disk's free space would drop under 2 GiB (as
// the disc cache, vfs.hpp, leaves free).  Only files named in that form
// (and their temporary files) are ever removed: the folder may hold others.
// Files of another format than the one in use stay until the LRU takes them.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <string>

namespace vfs {

// What discs are converted to.  Off: none, they start from their source.
enum class CacheFormat { Off, Cci, Cso, Xiso };
const char* cache_format_name(CacheFormat f);              // "off", "cci", "cso", "xiso"
bool cache_format_from_name(const std::string& s, CacheFormat& out);
const char* cache_format_extension(CacheFormat f);         // ".cci", ".cso", ".iso"

// The cache folder.  Default: the per-user data folder's xermu/cci
// (%LOCALAPPDATA%\xermu\cci, ~/Library/Application Support/xermu/cci,
// $XDG_DATA_HOME or ~/.local/share/xermu/cci); XERMU_CCI_CACHE overrides it
// (tests, scripts).
void set_cci_cache_dir(const std::string& dir);
std::string cci_cache_dir();
// The size limit (the frontend sets it from its settings).  Default 64 GiB;
// XERMU_CCI_CACHE_LIMIT_GB overrides the default (tests, scripts).
void set_cci_cache_limit(uint64_t bytes);
uint64_t cci_cache_limit();

// The cache file of the source with identity `ident` in `format`, `title`
// naming it for people (characters file systems refuse become '_').
std::string cci_cache_path(const std::string& ident, const std::string& title, CacheFormat format = CacheFormat::Cci);
// Whether `name` (a file name, no folder) is a cache file's or one of their
// temporary files' (cci_writer.hpp: "<cache file>.<pid>.tmp").
bool is_cci_cache_name(const std::string& name, bool* temporary = nullptr);
// True when the cache file `path` is there, of the format its name says;
// marks it used now.
bool cci_cache_use(const std::string& path);
// The image a running title reads (empty: none): make_room and clear
// leave it, whatever its age (on POSIX a removed file would go from under
// the title, and its restart would find nothing).
void cci_cache_keep(const std::string& path);
// Room for `need` more bytes: removes the least recently used cache files
// (never `keep`, nor cci_cache_keep's) until the cache's files and `need` fit in its limit and
// the disk keeps its free space floor; temporary files over a day old
// (crashed runs) go too.  False with `err` (and nothing removed) when even
// an empty cache would not do.  make_room(0) applies a lowered limit.
bool cci_cache_make_room(uint64_t need, std::string& err, const std::string& keep = std::string());
// The bytes the cache's files hold.
uint64_t cci_cache_usage();
// Removes every cache file but cci_cache_keep's (and temporary files of
// conversions still running: those under a day old); the bytes freed, and
// in `kept` those of cci_cache_keep's image left (0: none there).
uint64_t cci_cache_clear(uint64_t* kept = nullptr);

} // namespace vfs
