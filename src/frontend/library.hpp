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
// in nested archives (vfs::find_launch_files), as VFS paths ("a.7z!/b.iso");
// what an archive held is cached by its path, size and time
// (vfs::cache_dir()/library.tsv, written after each archive, so that an
// interrupted scan keeps what it read).  Hidden directories are skipped.
// ---------------------------------------------------------------------------

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <string_view>
#include <vector>

namespace frontend {

struct TitleEntry {
    std::string path;          // XBE, XISO, or a disc in an archive (VFS path), UTF-8
    std::string title;         // certificate title, else the folder / file name
    std::string folder;        // name of the XBE's directory
    uint32_t    title_id = 0;
    uint32_t    region = 0;    // the certificate's game region (1 NTSC-U, 2 NTSC-J, 4 PAL); 0 unknown
    uint16_t    xdk = 0;       // the XDK build it was linked with (xbe_kernel_build); 0 unknown
    uint64_t    size = 0;      // its image or archive in bytes; 0 unknown (a game folder)
    bool        valid = false; // an XBE header was read, or (in a solid archive, where
                               // that would decode the game) its default.xbe is listed
    bool        available = true; // its file (or its archive) is on disk
};

// One entry from an XBE file or an XISO (also for paths outside the library).
TitleEntry make_entry(const std::string& xbe_path);
// The certificate's title ID and name of the XBE a boot runs, whatever
// reading it costs (an archive's member is decoded; a start does that
// anyway): `path` an XBE (on the host or in an archive) or a disc (its
// default.xbe), or with `member` that file of the disc `path`.  False if
// it has no XBE header (title_id 0).
bool peek_title_id(const std::string& path, const std::string& member, uint32_t& title_id, std::string& title);

// A title image: RGBA8 texels (R in the low byte), row by row.
struct TitleImage {
    uint32_t width = 0, height = 0;
    std::vector<uint32_t> rgba;
};
// An XPR0 / XPR1 resource of one 2D texture (an XBE's title image): magic
// at 0, header size at 8, the texture's data offset at 0x10 and FORMAT word
// at 0x18; its texels at the header size plus that offset.
bool decode_xpr_image(const uint8_t* data, size_t size, TitleImage& out);
// The title image of a title's XBE: its $$XTIMAGE section, else $$XSIMAGE
// (the save image).  False when it has none, or when reading it is not
// cheap (a disc image in an archive, a solid archive's late file).
bool read_title_image(const std::string& path, TitleImage& out);

// After a title in an archive started (its default.xbe decoded into the
// disc cache): its entry read again, headers too, and kept in the archive
// cache (library.tsv) for the next scans.  A title started from the disc
// image converted from it (`image`, a CCI) is read from that image: the
// conversion read the archive as a stream, so its default.xbe is not in
// the disc cache, and reading it there would decode the game again (the
// whole archive when 7-Zip stored default.xbe last).
TitleEntry learn_entry(const std::string& path, const std::string& image = {});

// Whether a title's file is on disk (for a path in an archive: the archive
// file), and whether a library folder is.  Nothing is opened.
bool path_available(const std::string& path);
bool dir_available(const std::string& dir);
// An entry for a title whose file is gone (named from its path, available
// false): shown dimmed in the recent list.
TitleEntry missing_entry(const std::string& path);

// A scan's progress, for a scan on another thread (LibraryScan): the folders
// are walked first (quick), then the archives are opened one by one (the
// slow part: a solid archive decodes up to its disc's header), then the
// titles are read.  `cancel` stops it between two items; what was found so
// far is returned, and what the archives held stays cached.
struct ScanProgress {
    std::atomic<bool> cancel{false};
    std::atomic<int>  done{0}, total{0};   // items: archives, then titles
    std::atomic<int>  found{0};            // titles found so far
    std::mutex        m;
    std::string       current;             // the item being read (guarded by m)
    // Titles outside archives, published as soon as the walk is over, so
    // that the list fills in before the archives are opened (guarded by m).
    std::vector<TitleEntry> partial;
    std::atomic<uint32_t> partial_version{0};
};

// All titles under `dirs` and their sub-folders at any depth (a folder that
// holds a default.xbe is a game: not walked further; each folder walked
// once, so links that loop end), missing folders skipped, duplicates
// removed, sorted by title.
inline constexpr int kScanAnyDepth = 64;
std::vector<TitleEntry> scan_library(const std::vector<std::string>& dirs, int max_depth = kScanAnyDepth,
                                     ScanProgress* progress = nullptr);

// scan_library on a thread of its own.
class LibraryScan {
public:
    ~LibraryScan();
    void start(std::vector<std::string> dirs);   // cancels a scan still running
    void cancel();                               // returns at once; the thread ends at the next item
    bool running() const { return job_ && !job_->finished.load(); }
    // Takes the result once the scan is over (true once per scan).
    bool take_result(std::vector<TitleEntry>& out, bool& cancelled);
    // The titles outside archives, if newer than `version` (updates it).
    bool take_partial(std::vector<TitleEntry>& out, uint32_t& version);
    ScanProgress* progress() { return job_ ? &job_->progress : nullptr; }
    // Waits up to `ms` for the thread; false if it still runs (it is then
    // left to end with the process).
    bool wait(int ms);

private:
    struct Job {
        ScanProgress progress;
        std::vector<TitleEntry> result;
        std::atomic<bool> finished{false};
        bool taken = false;
    };
    std::shared_ptr<Job> job_;
    std::thread thread_;
};

bool title_less(const TitleEntry& a, const TitleEntry& b);

// Indices of the entries matching `query`: every whitespace-separated word
// must occur (case-insensitive) in the title, the path or the title ID (hex).
bool title_matches(const TitleEntry& e, std::string_view query);
std::vector<int> filter_titles(const std::vector<TitleEntry>& entries, std::string_view query);

} // namespace frontend
