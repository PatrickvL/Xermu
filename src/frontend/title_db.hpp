#pragma once
// ---------------------------------------------------------------------------
// title_db.hpp — title names from community metadata, for the library
// (Settings > Library > Title names, ui.cpp).
//
// The folder (default_dir(): "titledb" beside the patch folder) holds
//   <id>.tsv       a source's titles, one per line: title ID (hex), name,
//                  region, release date, editions (tab-separated)
//   <id>.source    where it came from: key=value lines (name, url, license,
//                  commit, fetched, titles)
//   xdb/           xdb's info.json files, as <code>-<number>.json
// Neither source's data ships with Xermu (xdb states no license, GameDB is
// GPL-3.0 data kept apart from the program): it is fetched over HTTPS (curl)
// on the user's request only.  A title ID's name comes from xdb, else from
// GameDB; the other fields from whichever has them.
// ---------------------------------------------------------------------------
#include "frontend/fetch.hpp"
#include "frontend/library.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace frontend::titles {

struct KnownSource {
    const char* id;
    const char* name;
    const char* url;       // web page
    const char* license;
    const char* note;
};
const std::vector<KnownSource>& known_sources();

struct Info {
    std::string name;
    std::string region;     // "NTSC-U", "PAL", "NTSC-J"
    std::string released;   // release date: "2001-11-15", "2003-01", "2003"
    std::string editions;   // per region: "USA: Original, Rerelease; Europe: Classics"
};
using Map = std::unordered_map<uint32_t, Info>;

// One xdb title (titles/<code>/<number>/info.json): an entry for each title
// ID it names (its own and its releases'), with that ID's releases' editions.
// False when it is not such a file.
bool add_xdb_title(std::string_view json, Map& out);
// GameDB's XBOX.data.json (serial "MS-004" -> title ID 0x4D530004).  The
// number of titles read; 0 when it does not parse.
int add_gamedb(std::string_view json, Map& out);

// A source's titles as its .tsv file holds them, and back (add_* fill only
// the fields an entry does not have yet).
std::string to_tsv(const Map& m);
void add_tsv(std::string_view tsv, Map& out);

struct SourceState {
    std::string id, commit, fetched;
    int titles = 0;
};

struct Database {
    std::string dir;
    std::vector<SourceState> sources;
    Map titles;
    const Info* find(uint32_t title_id) const {
        auto it = title_id ? titles.find(title_id) : titles.end();
        return it == titles.end() ? nullptr : &it->second;
    }
};

std::string default_dir();
// Reads the folder's sources (no network).
Database load(const std::string& dir = default_dir());
bool remove_source(const std::string& dir, const std::string& id);

// Names an entry the database knows; true when renamed.
bool name_title(const Database& db, TitleEntry& e);
// Names the entries the database knows; then sorted by title again.
void name_titles(const Database& db, std::vector<TitleEntry>& entries);

// Fetches or updates a known source on a thread of its own: GameDB's data
// file in one download; xdb's info.json files listed by one GitHub API call,
// those not already held (by their git blob hash) fetched in parallel and
// each checked against its hash.  A failed fetch keeps what was held.
class Fetcher : public fetch::Task {
public:
    bool start(const std::string& dir, const KnownSource& src);   // false while one runs
};

} // namespace frontend::titles
