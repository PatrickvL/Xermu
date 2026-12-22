// title_watch.hpp — telling the user why a running title shows nothing,
// instead of leaving a silent black screen.
//
// Under HLE a title's XBE folder is its D: drive.  A lone .xbe copied away
// from its game folder starts, asks for its data on D:, finds none and
// usually stays black.  The frontend polls a few counters once a frame
// (app_boot.cpp: the HLE file system's misses on D:, the NV2A's scanout and
// overlay frame counts, the device clock) and TitleWatch decides, once per
// boot, whether to say:
//   - MissingData: the title asked for files on D: that are not in the
//     folder, and either the folder holds nothing but .xbe files or nothing
//     was shown after kNoPictureSeconds of emulated time;
//   - NoPicture: nothing was shown after kNoPictureSeconds of emulated time.
// A halt is the halt dialog's (app_boot.cpp), with missing_data_hint() added.
#pragma once

#include <cctype>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

namespace frontend {

struct TitleWatch {
    // Emulated seconds without a picture before the user is told.
    static constexpr double kNoPictureSeconds = 15.0;
    // Frames counted (PCRTC_START writes plus overlay frames) that make a
    // picture: the first PCRTC_START write may be the mode set alone.
    static constexpr uint32_t kPictureFrames = 2;

    enum class Notice { None, MissingData, NoPicture };

    bool folder_is_d = false;   // HLE, the XBE's folder serves D: (an XISO, which holds the
                                // whole disc, is not watched for missing data)
    bool lone_xbe = false;      // that folder holds nothing but .xbe files
    bool told_missing = false;
    bool told_no_picture = false;

    void reset(bool folder_is_d_, bool lone_xbe_) { *this = {}; folder_is_d = folder_is_d_; lone_xbe = lone_xbe_; }

    // `guest_seconds`: emulated time since the boot; `frames`: scanout and
    // overlay frames so far; `dvd_misses`: opens of missing files on D:.
    Notice check(double guest_seconds, uint32_t frames, uint32_t dvd_misses) {
        const bool no_picture = guest_seconds >= kNoPictureSeconds && frames < kPictureFrames;
        if (!told_missing && folder_is_d && dvd_misses > 0 && (lone_xbe || no_picture)) {
            told_missing = told_no_picture = true;
            return Notice::MissingData;
        }
        if (!told_no_picture && no_picture) {
            told_no_picture = true;
            return Notice::NoPicture;
        }
        return Notice::None;
    }
};

// The folder holds only .xbe files (no data files, no subfolders).  Stops at
// the first other entry; an unreadable or missing folder is not "lone".
inline bool folder_has_only_xbes(const std::filesystem::path& dir) {
    std::error_code ec;
    std::filesystem::directory_iterator it(dir, ec), end;
    if (ec) return false;
    bool any = false;
    for (; it != end; it.increment(ec)) {
        if (ec) return false;
        std::string ext = it->path().extension().string();
        for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
        if (ext != ".xbe" || !it->is_regular_file(ec)) return false;
        any = true;
    }
    return any;
}

// "The title tried to open D:\media\x.xpr, which isn't in the folder next
// to its XBE." and what to do about it.
inline std::string missing_data_hint(const std::string& first_miss, uint32_t misses) {
    std::string s = "The title tried to open " + (first_miss.empty() ? std::string("a file on D:") : first_miss) +
                    ", which isn't in the folder next to its XBE";
    if (misses > 1) s += " (" + std::to_string(misses - 1) + " more missing file" + (misses > 2 ? "s" : "") + ")";
    s += ".\n\nThe XBE's folder is the title's D: drive: load default.xbe from inside the complete, "
         "extracted game folder (all the game's files next to it), or load the game's XISO "
         "(its default.xbe starts with the image as D:).";
    return s;
}

} // namespace frontend
