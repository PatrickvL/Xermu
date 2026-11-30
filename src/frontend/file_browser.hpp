#pragma once
// ---------------------------------------------------------------------------
// file_browser.hpp — the directory listing behind the frontend's own file
// browser (ui.cpp), used instead of the desktop's file dialog when the
// user drives Xermu with a controller or runs in Steam's Gaming Mode,
// where a portal dialog may not show or cannot be used with a gamepad.
// ---------------------------------------------------------------------------

#include <string>
#include <vector>

namespace frontend {

struct BrowserEntry {
    std::string name;   // file name (UTF-8)
    std::string path;   // full path (UTF-8)
    bool        dir = false;
};

// The entries of `dir`: folders first, then files whose extension is one
// of `exts` (lower case, without the dot; empty: every file), each group
// sorted by name without regard to case.  No hidden entries (".name"),
// no files at all with `folders_only`.  Empty if `dir` cannot be read.
std::vector<BrowserEntry> list_dir(const std::string& dir, const std::vector<std::string>& exts,
                                   bool folders_only);

// The folder above `dir` ("" at the root).
std::string parent_dir(const std::string& dir);

// Starting places worth a shortcut: home, and on Linux removable media
// (/run/media/<user>/<label>, /run/media/<label>: a Deck's microSD card)
// that exist.  {label, path} pairs.
std::vector<std::pair<std::string, std::string>> browser_places(const std::string& home);

} // namespace frontend
