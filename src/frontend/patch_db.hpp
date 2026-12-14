#pragma once
// ---------------------------------------------------------------------------
// patch_db.hpp — the user's game patch database, for the frontend's Patches
// settings and per-title window (ui.cpp).
//
// The patch directory (xbe::patches::default_patch_dir()) holds
//   sources/<id>/          a source's files: a git clone, or an import
//   sources/<id>.source    where they came from: key=value lines (name, url,
//                          license, license_note, commit, fetched, origin)
//   enabled.txt            the patches the HLE loader applies (game_patches.hpp)
// No source states a license, so nothing of it ships with Xermu: a source is
// fetched (git, when it is installed) or imported (a folder or an archive
// the user downloaded) on the user's request, and each patch keeps its
// source, the source's commit and its license status.
// ---------------------------------------------------------------------------
#include "systems/microsoft/xbox/hle/game_patches.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace frontend::patches {

using xbe::patches::Enabled;
using xbe::patches::Format;

// Sources Xermu knows how to fetch (keep in step with tools/patches/sources.json).
struct KnownSource {
    const char* id;
    const char* name;
    const char* url;       // web page
    const char* git;       // clone URL
    const char* license;
    const char* license_note;
    const char* author;    // the author of all its patches, "" when each names its own
};
const std::vector<KnownSource>& known_sources();

struct SourceState {
    std::string id, name, url, license, license_note, commit, fetched, origin;
    int patches = 0;
};

struct PatchEntry {
    std::string rel;            // path below the patch directory ('/' separated)
    std::string file;           // its file name
    Format      fmt = Format::Unknown;
    std::string game, region, author, kind, notes, version;
    uint32_t    title_id = 0;   // JMP: from version=; 0 unknown
    std::optional<uint32_t> crc;    // JMP: the XBE's CRC32 it expects; BPS: its source's
    uint64_t    source_size = 0;    // BPS
    std::vector<std::string> records;          // JMP record names
    std::vector<bool>        records_default;  // on by default ([-] off)
    std::string source;         // source id (the folder below sources/)
};

struct Database {
    std::string dir;
    std::vector<SourceState> sources;
    std::vector<PatchEntry>  patches;
};

// Reads the patch directory (`dir`, default the user's).
Database scan(const std::string& dir = xbe::patches::default_patch_dir());

// The game name an IPS / BPS file name gives ("Rayman Arena (16-9
// Widescreen Patch).ips" -> "Rayman Arena") and the kind ("16-9 Widescreen Patch").
std::string name_from_file(const std::string& file, std::string* kind = nullptr);

// Whether `a` and `b` name the same game: every significant word of the
// shorter is in the longer (case, punctuation and "the" ignored).
bool names_match(const std::string& a, const std::string& b);

enum class Match : uint8_t {
    TitleId,   // a JMP made for this title id
    Crc,       // a BPS whose source is this XBE
    Name,      // an IPS / BPS whose file name names this title: unverified
};
struct Candidate { int index; Match how; };

// The patches for a title: JMPs by title id; BPS by the XBE's CRC32 (when
// `xbe` is given) or by name; IPS by name.  Names: the title's own, and the
// game names of the JMPs for its title id.
std::vector<Candidate> for_title(const Database& db, uint32_t title_id, const std::string& title,
                                 const std::vector<uint8_t>* xbe);

// Tries a patch on a copy of `xbe` (as the loader would).
xbe::patches::ApplyResult try_patch(const Database& db, const PatchEntry& p, const std::vector<uint8_t>& xbe,
                                    const std::string& xbe_name, const Enabled& how);

// The whole XBE of a library entry: an .xbe on the host, or the default.xbe
// of an XISO on the host.  Titles in archives are checked at launch only.
bool read_title_xbe(const std::string& path, std::vector<uint8_t>& out, std::string& err);

// enabled.txt.
std::vector<Enabled> load_enabled(const std::string& dir);
bool save_enabled(const std::string& dir, const std::vector<Enabled>& list, std::string& err);

// Imports the patch files (.jmp, .ips, .bps and text notes) of a folder or
// an archive (VFS path) as source "import-<name>"; never anything else (no
// XBEs).  Returns the number of patch files copied, -1 with `err`.
int import_path(const std::string& dir, const std::string& path, std::string& err);

// Removes a source's files and its .source record.
bool remove_source(const std::string& dir, const std::string& id, std::string& err);

// Fetches or updates a known source with git on a thread of its own.
class Fetcher {
public:
    ~Fetcher();
    bool start(const std::string& dir, const KnownSource& src);   // false while one runs
    bool running() const { return job_ && !job_->finished.load(); }
    std::string source_id() const { return job_ ? job_->id : std::string(); }
    // Once per fetch, when it is over: true and `ok`, `message`.
    bool take_result(bool& ok, std::string& message);

private:
    struct Job {
        std::string id;
        std::atomic<bool> finished{false};
        bool ok = false, taken = false;
        std::string message;
    };
    std::shared_ptr<Job> job_;
    std::thread thread_;
};

} // namespace frontend::patches
