#pragma once
// ---------------------------------------------------------------------------
// vfs/archive.hpp — internal: one archive's members, read with libarchive
// (archive.cpp is the only file that includes it, as in cermu's
// os_archive.cpp).
// ---------------------------------------------------------------------------
#include "vfs/vfs.hpp"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace vfs::detail {

inline constexpr uint64_t UNKNOWN_SIZE = ~uint64_t(0);

struct Member {
    std::string name;        // '/' separated, no leading "./" or '/', no trailing '/'
    bool        dir = false;
    bool        encrypted = false;
    uint64_t    size = 0;    // UNKNOWN_SIZE: a lone compressed stream without a size
    int         index = -1;  // position in the archive's entry order (-1: an implied directory)
    bool        repeat = false;   // a path listed before (find takes the first): never decoded to the cache
};

class Extractor;

class Archive : public std::enable_shared_from_this<Archive> {
public:
    // The archive in `file`.  `ident` names its content (vfs::identity),
    // `name` is its file name (the extension picks the lone-stream formats
    // and names their member).  Shared per identity and access mode.
    static std::shared_ptr<Archive> get(FilePtr file, const std::string& ident, const std::string& name,
                                        Access access, std::string& err);
    ~Archive();

    const std::vector<Member>& members() const { return members_; }
    // The member at `rel` (exact, else case-insensitive; "" is no member).
    const Member* find(std::string_view rel) const;
    // The direct children of directory `rel` ("" = the root).
    std::vector<const Member*> children(std::string_view rel) const;
    // Access::Scan reads a member decoded in the cache before from there.
    FilePtr open_member(const Member& m, std::string& err);
    // Wait until `m`, opened (and so held in the cache) with open_member,
    // is decoded whole, without opening it for reading (Access::Random;
    // true at once otherwise): false with `err` when it failed or the wait
    // gave up (a cancel: "cancelled").
    bool wait_decoded(const Member& m, std::string& err);
    // The cache file of a member decoded whole before; "" none.
    std::string cached(const Member& m) const;
    // The members `want` picks decoded in one pass, in archive order,
    // nothing cached: `data` gets each one's bytes in order ((p, n); a
    // sparse hole as (nullptr, n)), then (nullptr, 0) at its end.  False on
    // a read error (`err`) or when `data` returns false.
    bool stream(const std::function<bool(const Member&)>& want,
                const std::function<bool(const Member&, const void*, size_t)>& data, std::string& err);

    const std::string& ident() const { return ident_; }
    Access access() const { return access_; }

    // For the readers (archive.cpp).
    FilePtr file_;
    std::string ident_, name_;
    Access access_ = Access::Random;
    bool raw_ = false;            // a lone gzip / xz / lzma stream
    bool raw_only_ = false;       // ... read as one, not as the empty archive libarchive took it for
    std::vector<Member> members_;
    std::unique_ptr<Extractor> extractor_;   // Access::Random, made on first use
};

// How far the decoder of the archive with identity `ident` read its file
// (false before it started).
bool decode_progress_of(const std::string& ident, uint64_t& done, uint64_t& total);
// Bytes the disc cache may hold in all: its limit, or what its folder holds
// now plus the room its disk has (less the free space it always leaves).
uint64_t cache_capacity();
// The members opened (Archive::open_member) so far, in all archives (tests).
uint64_t member_opens();
// The read handles opened for decoded members so far (tests).
uint64_t read_handle_opens();
// How many members an unpack opens for reading at once (held open, so
// another process cannot remove their cache files): the open file limit in
// effect, raised first, less a margin.  Those past it stay held and open
// on their first read.
size_t unpack_open_budget();
// Tests: force the budget to `n` (0 too); SIZE_MAX: back to the limit's.
void set_unpack_open_budget(size_t n);

// The host file's identity part: absolute path, size, modification time.
std::string host_identity(const std::string& host_path);
uint64_t fnv1a64(std::string_view s, uint64_t h = 0xcbf29ce484222325ull);
// Strip ".", "./", leading and trailing '/', turn '\' into '/'.
std::string normalize_member(std::string_view name);
bool iequals(std::string_view a, std::string_view b);

} // namespace vfs::detail
