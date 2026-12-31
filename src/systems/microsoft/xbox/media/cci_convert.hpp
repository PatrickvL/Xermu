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
// an XISO), or the whole image when it has none.  A game folder in an
// archive becomes the XDVDFS image build_xdvdfs makes of it, with the
// files' data in the archive's order.
// ---------------------------------------------------------------------------
#include "vfs/cci_cache.hpp"
#include "vfs/cci_writer.hpp"

#include <string>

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
};
// The disc `path` names and its cache file in `format` (CCI for Off).
// False with `err` when there is no disc.
bool cci_target(const std::string& path, vfs::CacheFormat format, CciTarget& out, std::string& err);

// Converts `t.disc` to `t.cci` in `t.format`, making room in the cache
// first.  False with `err` on an error or a cancel (progress.cancel;
// nothing is left behind).
bool convert_to_cci(const CciTarget& t, vfs::CciProgress& progress, std::string& err, unsigned threads = 0);

} // namespace systems::xbox::media
