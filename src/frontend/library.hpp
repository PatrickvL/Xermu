#pragma once
// ---------------------------------------------------------------------------
// library.hpp — the title library: XBEs found under the user's library
// folders, named by their certificate titles.
//
// Scan rule, per directory (to a limited depth): a default.xbe (any case)
// stands for the whole directory (its other XBEs and subdirectories are
// the title's own); otherwise every *.xbe is listed and subdirectories are
// searched.  XISO images (.iso / .xiso holding an XDVDFS volume) are listed
// beside the XBEs, named from the default.xbe inside.  Archives (vfs.hpp:
// zip, 7z, rar, tar...) list each disc image and game folder in them, also
// in nested archives (vfs::find_mountables), as VFS paths ("a.7z!/b.iso");
// what an archive held is cached by its path, size and time
// (vfs::cache_dir()/library.tsv).  Hidden directories are skipped.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace frontend {

struct TitleEntry {
    std::string path;          // XBE, XISO, or a disc in an archive (VFS path), UTF-8
    std::string title;         // certificate title, else the folder / file name
    std::string folder;        // name of the XBE's directory
    uint32_t    title_id = 0;
    bool        valid = false; // an XBE header was read
};

// One entry from an XBE file or an XISO (also for paths outside the library).
TitleEntry make_entry(const std::string& xbe_path);

// All titles under `dirs` (missing folders skipped, duplicates removed),
// sorted by title.
std::vector<TitleEntry> scan_library(const std::vector<std::string>& dirs, int max_depth = 3);

bool title_less(const TitleEntry& a, const TitleEntry& b);

// Indices of the entries matching `query`: every whitespace-separated word
// must occur (case-insensitive) in the title, the path or the title ID (hex).
bool title_matches(const TitleEntry& e, std::string_view query);
std::vector<int> filter_titles(const std::vector<TitleEntry>& entries, std::string_view query);

} // namespace frontend
