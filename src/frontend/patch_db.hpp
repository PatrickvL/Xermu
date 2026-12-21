#pragma once
// ---------------------------------------------------------------------------
// patch_db.hpp — the user's game patch database, for the frontend's Patches
// settings and per-title window (ui.cpp).
//
// The patch directory (xbe::patches::default_patch_dir()) holds
//   sources/<id>/          a source's files: a git clone, an archive.org
//                          item's files (fetched one by one), or an import
//   sources/<id>.source    where they came from: key=value lines (name, url,
//                          license, license_note, commit, fetched, origin)
//   patches.ini            which patches apply (game_patch_rules.hpp)
// No source states a license, so nothing of it ships with Xermu: a source is
// fetched (git, when it is installed) or imported (a folder or an archive
// the user downloaded) on the user's request, and each patch keeps its
// source, the source's commit and its license status.
// ---------------------------------------------------------------------------
#include "systems/microsoft/xbox/hle/game_patch_rules.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace frontend::patches {

using xbe::patches::Enabled;
using xbe::patches::Format;
using xbe::patches::PatchEntry;
using xbe::patches::name_from_file;

// Sources Xermu knows how to fetch (keep in step with tools/patches/sources.json).
struct KnownSource {
    const char* id;
    const char* name;
    const char* url;       // web page
    const char* git;       // clone URL
    const char* license;
    const char* license_note;
    const char* author;    // the author of all its patches, "" when each names its own
    const char* archive;   // an archive.org item: its files over HTTPS (curl), not git; "" none
};
const std::vector<KnownSource>& known_sources();

// An archive.org item, from its metadata (archive.org/metadata/<item>):
// the server holding it, its directory there, its files.
struct ArchiveFile { std::string name, sha1; uint64_t size = 0; };
struct ArchiveItem { std::string server, dir; std::vector<ArchiveFile> files; };
ArchiveItem archive_item(std::string_view metadata_json);
// `name` as a file name every host file system takes (others' characters
// replaced); "" when it cannot be one (a path, nothing left).
std::string safe_file_name(const std::string& name);

struct SourceState {
    std::string id, name, url, license, license_note, commit, fetched, origin;
    int patches = 0;
};

struct Database {
    std::string dir;
    std::vector<SourceState> sources;
    std::vector<PatchEntry>  patches;
    xbe::patches::Choices    choices;   // patches.ini
};

// Reads the patch directory (`dir`, default the user's), and its choices.
Database scan(const std::string& dir = xbe::patches::default_patch_dir());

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

// Writes db.choices to patches.ini.
bool save_choices(const Database& db, std::string& err);

// Tries a patch on a copy of `xbe` (as the loader would).
xbe::patches::ApplyResult try_patch(const Database& db, const PatchEntry& p, const std::vector<uint8_t>& xbe,
                                    const std::string& xbe_name, const Enabled& how);

// The whole XBE of a library entry: an .xbe on the host, or the default.xbe
// of an XISO on the host.  Titles in archives are checked at launch only.
bool read_title_xbe(const std::string& path, std::vector<uint8_t>& out, std::string& err);

// A title's patches as the rules see them (game_patch_rules.hpp): the
// candidates of for_title (verified ones first) and what each gets.
// `fits` (per candidate, optional): 1 applies to the title's XBE, 0 does
// not, -1 unknown; a rival "first that applies" then names one patch.
struct TitlePlan {
    std::vector<Candidate> cands;
    std::vector<xbe::patches::Candidate> rules;
    std::vector<xbe::patches::Decision> decisions;
    std::vector<bool> active;   // applies when the title starts (as far as known)
};
TitlePlan plan_title(const Database& db, const xbe::patches::Choices& ch, std::vector<Candidate> cands, uint32_t title_id,
                     bool online, const std::vector<int>& fits = {});

// The one-line summary (xbe::patches::summary) of a plan.
std::string plan_summary(const Database& db, const TitlePlan& plan);

// A title's plan from its title ID alone (the library's Patches column):
// the JMPs for it and the patches picked for it; nothing read from disk,
// so a JMP made for another release of the title counts as fitting.
TitlePlan plan_for_id(const Database& db, uint32_t title_id, bool online);
// The short form of a plan's patches: their categories ("Widescreen, Fix").
std::string plan_short(const TitlePlan& plan);

// Imports the patch files (.jmp, .ips, .bps and text notes) of a folder or
// an archive (VFS path) as source "import-<name>"; never anything else (no
// XBEs).  Returns the number of patch files copied, -1 with `err`.
int import_path(const std::string& dir, const std::string& path, std::string& err);

// Removes a source's files and its .source record.
bool remove_source(const std::string& dir, const std::string& id, std::string& err);

// Fetches or updates a known source on a thread of its own: git clones a
// repository; an archive.org item's patch files come one by one over HTTPS
// (curl), each checked against the item's SHA-1.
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
