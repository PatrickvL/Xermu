#pragma once
// ---------------------------------------------------------------------------
// boot_files.hpp — the files a BIOS (LLE) start needs: a BIOS image and,
// for a BIOS whose 2BL is encrypted, the MCPX 1.0 boot ROM or its 2BL key.
//
// Files are identified by their SHA-256 alone (known_images.hpp: hashes,
// never data).  The launch-time search looks for them, read-only, in the
// user's folders and other emulators' folders (one table, below), bounded in
// depth, file count and time; it opens only plain files of the exact sizes
// such files have, and never archives.  Nothing is copied without the
// user's OK (adopt_boot_file).
// ---------------------------------------------------------------------------

#include "systems/microsoft/xbox/known_images.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace frontend {

using systems::xbox::KnownImage;
using systems::xbox::KnownKind;

// The roles a BIOS start fills.
enum BootFileRole { kBootBios, kBootMcpxRom, kBootKey, kBootRoles };
const char* boot_role_name(int role);                  // "BIOS image", ...
// The file name it gets in the per-user BIOS folder (adopt_boot_file).
const char* boot_role_file(int role);                  // "bios.bin", "mcpx_1.0.bin", "rc4_key.bin"

// A located file and what it is (name and kind null / other: unknown).
struct BootFile {
    std::string path;
    const char* name = nullptr;
    KnownKind   kind = KnownKind::other;
};

// The known item a file is: read only when its size is one such files have
// (16 B, 512 B, 256 KB, 512 KB, 1 MB).
const KnownImage* identify_boot_file(const std::string& path, const KnownImage* table, size_t n);
bool boot_file_size_ok(uint64_t size);

// The role a known kind fills (-1: none); `supported` false for the MCPX
// 1.1 (4817+) items, which are "not supported yet".
int boot_kind_role(KnownKind kind, bool* supported = nullptr);

// What a BIOS start still needs, from the files it has (paths may be empty).
// A BIOS is needed when none is readable; the MCPX ROM or key only for a
// known BIOS whose 2BL is encrypted (an unknown BIOS may be an open one,
// which boots without them).  `unsupported` names a supplied 4817+ item.
struct BootNeeds {
    bool        bios = false;
    bool        rom_or_key = false;
    const char* unsupported = nullptr;
    bool any() const { return bios || rom_or_key || unsupported; }
};
BootNeeds boot_needs(const std::string& bios, const std::string& mcpx, const std::string& key,
                     const KnownImage* table, size_t n);

// ---- The launch-time search ----

// Where other emulators and front-ends keep BIOS files: one row each.
// `base` names a folder (home, data, config, appdata, documents) the
// relative `path` hangs off; `toml_keys` (xemu) are keys of a TOML file at
// that path whose values are file paths.  Rows whose default path was not
// checked against the project's own docs say so (verified = false).
enum SearchBase { kBaseHome, kBaseData, kBaseConfig, kBaseAppData, kBaseAbsolute };
enum SearchOs : uint8_t { kOsLinux = 1, kOsWindows = 2, kOsMac = 4, kOsAll = 7 };
struct EmulatorFolder {
    const char* name;
    uint8_t     os;
    SearchBase  base;
    const char* path;
    const char* config_keys;   // "key1,key2" in the file at `path` (a TOML / cfg file), or null
    bool        verified;
};
extern const EmulatorFolder EMULATOR_FOLDERS[];
extern const size_t         EMULATOR_FOLDER_COUNT;

// The host's folders the table's bases resolve to (empty: absent).
struct HostFolders {
    std::string home, data, config, appdata;     // data: XDG_DATA_HOME / Application Support
    std::vector<std::string> user;               // Downloads, Documents, Desktop
};
HostFolders host_folders(const std::function<const char*(const char*)>& getenv);

// The folders to search, in order: the per-user BIOS folder, the user
// folders, then the emulator folders (and the files their configs name)
// that exist.
struct SearchPlan {
    std::vector<std::string> dirs;
    std::vector<std::string> files;
};
SearchPlan search_plan(const std::string& bios_dir, const HostFolders& host, uint8_t os);

struct SearchLimits {
    int      max_depth = 3;
    size_t   max_files = 20000;      // directory entries looked at, in all
    size_t   max_dir_entries = 4000; // a bigger folder is a huge tree: skipped
    double   max_seconds = 1.0;
};
// The first file found for each role still wanted (want[role]), supported
// kinds only.  Hidden folders and links are skipped.  `stop` may end the
// search early (the frontend's exit).
struct SearchResult {
    BootFile found[kBootRoles];
    size_t   files_seen = 0;
    bool     cut_short = false;    // a limit ended it
};
SearchResult search_boot_files(const SearchPlan& plan, const bool want[kBootRoles], const SearchLimits& limits,
                               const KnownImage* table, size_t n,
                               const std::function<bool()>& stop = nullptr);

// Copy an accepted file into the per-user BIOS folder under its role's
// name; false (and `err`) on failure.
bool adopt_boot_file(const std::string& src, const std::string& bios_dir, int role, std::string& err);

} // namespace frontend
