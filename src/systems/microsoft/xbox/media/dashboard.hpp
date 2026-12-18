#pragma once
// ---------------------------------------------------------------------------
// media/dashboard.hpp — the dashboards the user's sources hold (folders or
// archives, VFS paths), their versions, and the one a hard disk gets.
//
// A dashboard is an xboxdash.xbe and the files beside it (its runtime data
// tree).  Its version is the one it shows itself ("D:" in its system
// information screen): its GetXdashVersion formats four constants with
// "%d.%02d.%d.%02d", pushed just before that format string (measured on
// the 4034, 4400 and 4627 retail dashboards: 1.00.<build>.01).  The
// certificate version is 0 on those; the XDK library versions are the
// dashboard's build on some (4400) but not others (4034 and 4627 link 3944
// libraries), so they are only a fallback.
// ---------------------------------------------------------------------------
#include "vfs/file.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace systems::inline microsoft::xbox::media {

inline constexpr const char* DASHBOARD_XBE = "xboxdash.xbe";

struct DashboardVersion {
    // The version the dashboard shows (major.minor.build.qfe); build 0
    // when its code holds none that can be found.
    uint16_t major = 0, minor = 0, build = 0, qfe = 0;
    uint16_t xdk_build = 0;       // the XBOXKRNL import library's build
    uint32_t cert_version = 0;    // the certificate's version field
    uint32_t title_id = 0;
    // The build to show and to compare: its own, else the XDK's.
    uint16_t number() const { return build ? build : xdk_build; }
};

// Reads the version of the XBE `f`.  False when it is not an XBE.
bool dashboard_version(const vfs::File& f, DashboardVersion& out);

struct FoundDashboard {
    std::string xbe;              // the xboxdash.xbe (VFS path)
    size_t source = 0;            // index in the sources list
    DashboardVersion version;
};

// Every dashboard in `sources`, in their order: a source is a folder (its
// xboxdash.xbe files to a few levels down, and those in the archives
// there), an archive or a folder in one (all its xboxdash.xbe files; an
// archive inside it is not opened: name it with "!/" to scan it), or an
// xboxdash.xbe itself.
std::vector<FoundDashboard> find_dashboards(const std::vector<std::string>& sources);

// The dashboard a hard disk gets for the title `title_id`: the one the
// user chose (`choice`, an xbe path) when found, else the highest version.
// -1 when there is none.  The title is not used yet: the hook for a choice
// per title.
int pick_dashboard(const std::vector<FoundDashboard>& found, const std::string& choice, uint32_t title_id);

// Installs the dashboard `xbe` (its folder's files and folders, debugger
// databases left out) in the root of a FATX volume (`bytes` at `base` of
// `disk`) or of
// the host folder `dir`, streamed, the XBE last.  Files already there
// stay (on the host: unless their size differs, a copy cut short).  False
// with `err` on what cannot be read or written.
bool install_dashboard(const std::string& xbe, vfs::BlockDisk& disk, uint64_t base, uint64_t bytes,
                       std::string& err);
bool install_dashboard(const std::string& xbe, const std::string& dir, std::string& err);

// A system partition without xboxdash.xbe gets the dashboard
// pick_dashboard chooses among those in `sources`: the system partition
// of the disk `disk` (retail layout, or a generated disk's partition
// table), or the host folder `dir` (the HLE's C:).  Returns a line for the
// log, "" when it has one already.
std::string provide_dashboard(const std::vector<std::string>& sources, const std::string& choice,
                              uint32_t title_id, vfs::BlockDisk& disk);
std::string provide_dashboard(const std::vector<std::string>& sources, const std::string& choice,
                              uint32_t title_id, const std::string& dir);

// "4627" (its own build), "XDK 3944" (the fallback), "unknown".
std::string dashboard_label(const DashboardVersion& v);

} // namespace systems::xbox::media
