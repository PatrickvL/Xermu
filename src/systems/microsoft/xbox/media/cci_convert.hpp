#pragma once
// ---------------------------------------------------------------------------
// media/cci_convert.hpp — discs slow to read converted before they start,
// into the conversion cache (vfs/cci_cache.hpp; CCI unless the setting says
// CSO or XISO): a title in an archive or a CHD is converted once, the
// blocks compressed on several threads (vfs/cci_writer.hpp), and every
// start after that reads the converted image.  A title in an archive is
// decoded in one forward pass and nothing goes to the disc cache.
//
// What is stored is the disc's XDVDFS volume (the game partition; all of
// an XISO), or the whole image when it has none; of a full dump's game
// partition only the sectors the volume uses (write_xdvdfs_volume).  A game folder in an
// archive becomes the XDVDFS image build_xdvdfs makes of it, with the
// files' data in the archive's order.
// ---------------------------------------------------------------------------
#include "systems/microsoft/xbox/media/disc.hpp"
#include "vfs/cci_cache.hpp"
#include "vfs/cci_writer.hpp"
#include "vfs/vfs.hpp"

#include <memory>
#include <string>
#include <vector>

namespace systems::inline microsoft::xbox::media {

// Whether `path` (a title as the library, a drop or the command line names
// it) is slow to read, so starts from an image converted from it: a disc
// or game folder in an archive (not an XBE in one), an archive, a CHD
// (vfs::is_slow_to_read).  A plain image (ISO, XISO), a CCI or CSO, an XBE
// and a folder on the host are fast already: they start as they are.
bool converts_to_cci(const std::string& path);

struct CciTarget {
    std::string disc;     // the disc `path` names (an archive's first title), a VFS path
    std::string cci;      // its cache file
    vfs::CacheFormat format = vfs::CacheFormat::Cci;
    bool        cached = false;   // there already (and marked used)
    // Not cached, and not to be converted: it starts from its source as it
    // would with conversion Off.  Why: a plain image whose size the archive
    // does not record (a lone compressed stream), which a conversion must
    // know before it writes.
    std::string as_is;
    std::shared_ptr<const void> hold;   // the disc's archive, listed (vfs::hold_archive)
};
// The disc `path` names and its cache file in `format` (CCI for Off).
// False with `err` when there is no disc, or a game folder XDVDFS cannot
// hold whole (check_xdvdfs_entries: no disc either way).  `cancel` (a conversion's
// Cancel) ends the archive reading it does to find the disc.
bool cci_target(const std::string& path, vfs::CacheFormat format, CciTarget& out, std::string& err,
                const std::atomic<bool>* cancel = nullptr);

// Whether the game folder `folder` in an archive can be a disc: false with
// `err` when check_xdvdfs_entries refuses its files (cci_target, and an
// unpack before it decodes: vfs::UnpackStatus::check).  The game folder
// is found as cci_target finds the disc, from the listing alone: when that
// would take opening a file (a disc image or an archive in the folder),
// nothing is checked (true) and the disc is left to open_disc.  The
// trade-off: any file with a disc-image or archive extension in the folder
// skips this check, even when find_disc would end at a game folder after
// all (the image no Xbox disc); such a folder is still refused, at open_disc
// or at conversion, but only after the unpack.
bool check_disc_folder(const std::string& folder, std::string& err, vfs::Access access = vfs::Access::Scan);

// The image of a game folder in an archive (archive_tree's entries): false
// with `err` when check_xdvdfs_entries refuses the tree (a file lost or
// read as another), as the image would then pass for whole.
bool plan_folder_image(const std::vector<vfs::TreeEntry>& tree, XdvdfsPlan& plan, std::string& err);

// The XDVDFS volume at `base` in `image` (`size` bytes from there) as the
// image `path` in `fmt`, the filler left out: only the sectors the volume
// uses (its descriptor, directory tables and files' data) are stored, each
// at its own offset, every other one as zeros, and the image ends after the
// last one used (a CSO keeps `size`: its index comes first).  A full dump's
// game partition holds random filler between and after its files, which
// does not compress.  The image is read forward once: the tables are
// parsed as they pass.  A table or file placed before the table that names
// it, or a damaged table, cannot be followed so: the volume is then written
// whole, read a second time (`trimmed` false).
bool write_xdvdfs_volume(const File& image, uint64_t base, uint64_t size, const std::string& path,
                         vfs::CciProgress* progress, std::string& err, unsigned threads = 0,
                         vfs::ImageFormat fmt = vfs::ImageFormat::Cci, bool* trimmed = nullptr);

// Converts `t.disc` to `t.cci` in `t.format`, making room in the cache
// first.  False with `err` on an error or a cancel (progress.cancel, which
// ends the archive's reading too; nothing is left behind: "cancelled").
bool convert_to_cci(const CciTarget& t, vfs::CciProgress& progress, std::string& err, unsigned threads = 0);

} // namespace systems::xbox::media
