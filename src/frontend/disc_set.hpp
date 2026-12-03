#pragma once
// ---------------------------------------------------------------------------
// disc_set.hpp — the discs of a multi-disc title and which one is in the
// drive, for "Next disc".
//
// A launched disc image whose name marks it as one of a set ("Game (Disc 1
// of 2).iso", "Game [Disk 2].iso", "Game (Side A).iso", "Game (Part 1).iso",
// "Game_1.iso", "Game-2.iso", "Game 3.iso", "Game_b.iso") brings its
// siblings in the same folder with the same base name and extension; they
// are ordered by their number (letters a-d count as 1-4).  One disc alone
// is no set.  An extracted disc (a folder with a default.xbe, "Game (Disc
// 1)/") brings its sibling folders named likewise that hold a default.xbe.
// Inside an archive ("set.zip!/Game (Disc 1).iso") the siblings are the
// archive's members next to it; archives named as a set ("Game (Disc 1).7z")
// are siblings on the host like images.
// ---------------------------------------------------------------------------

#include <string>
#include <vector>

namespace frontend {

// The set's base name (lower case) and the disc's 1-based index, if `filename`
// (no folder) is named as one of a set.
bool disc_set_name(const std::string& filename, std::string& base, int& index);

// The members of `path`'s set, in order, `path` among them; empty when it is
// not one of a set of at least two discs.
std::vector<std::string> detect_disc_set(const std::string& path);

struct DiscSet {
    std::vector<std::string> discs;   // in order; empty: no set
    int current = -1;                 // index of the disc in the drive, -1 none of them

    // Detect `path`'s set; `path` is the disc in the drive.
    void reset(const std::string& path);
    // Another disc went in (Insert disc...): the set it belongs to, or none.
    void inserted(const std::string& path);
    bool empty() const { return discs.size() < 2; }
    // The disc after the current one (wrapping); "" without a set.
    std::string next() const;
    // "Disc 2 of 3" for the current one ("" without a set).
    std::string label() const;
};

} // namespace frontend
