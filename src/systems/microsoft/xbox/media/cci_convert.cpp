// media/cci_convert.cpp — discs converted to CCI images (cci_convert.hpp).
#include "systems/microsoft/xbox/media/cci_convert.hpp"
#include "systems/microsoft/xbox/media/disc.hpp"
#include "vfs/cci_cache.hpp"
#include "vfs/format_registry.hpp"
#include "vfs/vfs.hpp"

#include <algorithm>

namespace systems::inline microsoft::xbox::media {

using namespace vfs;

namespace {

bool ends_with(const std::string& s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// The disc's name for people: its file or folder, less a disc image or
// archive extension ("a/Game.7z!/" -> "Game").
std::string title_of(const std::string& disc) {
    std::string t = disc;
    while (ends_with(t, ARCHIVE_DELIMITER) || ends_with(t, "/")) t.resize(t.size() - (ends_with(t, ARCHIVE_DELIMITER) ? ARCHIVE_DELIMITER.size() : 1));
    std::string name = filename(t);
    const std::string ext = extension(name);
    if (!ext.empty() && (is_image_extension(ext) || is_archive_extension(ext)) && name.size() > ext.size())
        name.resize(name.size() - ext.size());
    return name;
}

// An image whose format wraps the plain image (CCI, CSO, CHD): read
// anywhere by its reader, so from an archive through the disc cache.
bool wrapped(const std::string& path) {
    const format_descriptor_t* f = FormatRegistry::instance().find_by_extension(extension(path));
    return f && f->open;
}

// A folder in an archive (or an archive's root) as the title.
bool archive_folder(const std::string& path) { return is_archive_path(path) && is_directory(path, Access::Scan); }

} // namespace

bool converts_to_cci(const std::string& path) {
    return extension(path) != ".xbe" && is_slow_to_read(path);
}

bool cci_target(const std::string& path, CacheFormat format, CciTarget& out, std::string& err) {
    out = {};
    out.format = format == CacheFormat::Off ? CacheFormat::Cci : format;
    // As open_disc finds it: an archive's first title, a folder's.
    std::string disc = path;
    for (int depth = 0; depth < 8; ++depth) {
        const bool file = !is_archive_path(disc) && is_archive_extension(extension(disc));
        if (!file && !archive_folder(disc)) break;
        const std::vector<std::string> m = find_launch_files(disc, 4, Access::Scan);
        if (!m.empty() && m[0] != disc) { disc = m[0]; continue; }
        if (m.empty()) {
            const std::string where = file ? filename(disc) : disc;
            if (file && !exists(disc)) { err = "cannot open " + disc; return false; }
            // (open_disc boots a folder with an XBE at its top too.)
            std::vector<TreeEntry> tree = file ? std::vector<TreeEntry>() : archive_tree(disc, err, Access::Scan);
            const bool xbe = std::any_of(tree.begin(), tree.end(), [](const TreeEntry& t) {
                return !t.dir && t.rel.find('/') == std::string::npos && extension(t.rel) == ".xbe";
            });
            if (!xbe) { err = "no Xbox disc or game folder in " + where; return false; }
        }
        break;
    }
    // A later part of a split image stands for the whole: part 1.
    std::string stem, ext;
    int part = 0;
    if (split_part_name(disc, stem, part, ext) && part > 1 && exists(stem + ".1" + ext)) disc = stem + ".1" + ext;
    if (!archive_folder(disc) && !exists(disc)) { err = "cannot open " + disc; return false; }
    out.disc = disc;
    out.cci = cci_cache_path(identity(disc), title_of(disc), out.format);
    out.cached = cci_cache_use(out.cci);
    return true;
}

bool convert_to_cci(const CciTarget& t, CciProgress& progress, std::string& err, unsigned threads) {
    const ImageFormat fmt = t.format == CacheFormat::Cso ? ImageFormat::Cso : t.format == CacheFormat::Xiso ? ImageFormat::Xiso
                                                                                                          : ImageFormat::Cci;
    if (archive_folder(t.disc)) {
        // A game folder in an archive: its XDVDFS image, the files' data in
        // the archive's order, written as they decode.
        const std::vector<TreeEntry> tree = archive_tree(t.disc, err, Access::Scan);
        if (tree.empty()) { if (err.empty()) err = "nothing in " + t.disc; return false; }
        std::vector<BuildEntry> entries;
        for (const TreeEntry& e : tree) entries.push_back({e.rel, e.dir, e.size});
        const XdvdfsPlan plan = plan_xdvdfs(std::move(entries));
        progress.total = plan.size;
        if (!cci_cache_make_room(plan.size + plan.size / CciWriter::BLOCK * 4 + 64, err)) return false;
        CciWriter w;
        if (!w.open(t.cci, err, threads, &progress, fmt, plan.size)) return false;
        if (!w.write(plan.meta.data(), plan.meta.size())) { err = w.error(); return false; }
        size_t files = 0, expected = 0;
        for (size_t i = 0; i < tree.size(); ++i) expected += plan.start[i] != XdvdfsPlan::NONE;
        size_t cur = SIZE_MAX;
        uint64_t got = 0;
        std::string why;
        const bool ok = stream_tree(t.disc, [&](size_t i, const void* p, size_t n) {
            if (plan.start[i] == XdvdfsPlan::NONE) return true;   // left out (4 GiB or more)
            if (i != cur) {   // its first bytes: after the padding before it
                if (plan.start[i] < w.bytes()) { why = tree[i].rel + ": out of the archive's order"; return false; }
                if (!w.write_zeros(plan.start[i] - w.bytes())) return false;
                cur = i;
                got = 0;
            }
            if (!p && !n) {   // its end
                if (got != tree[i].size) { why = tree[i].rel + ": size mismatch"; return false; }
                ++files;
                cur = SIZE_MAX;
                return true;
            }
            got += n;
            return p ? w.write(p, n) : w.write_zeros(n);
        }, err);
        if (!ok) {
            err = !why.empty() ? why : !w.error().empty() ? w.error() : err;
            return false;
        }
        if (files != expected) { err = "files missing from the archive's stream"; return false; }
        if (!w.write_zeros(plan.size - w.bytes())) { err = w.error(); return false; }
        return w.finish(err);
    }
    // A disc image: its XDVDFS volume.  In an archive, a plain image is read
    // forward (decoded once, nothing cached); a wrapped one through the
    // disc cache, as its reader reads anywhere.
    const Access access = is_archive_path(t.disc) && !wrapped(t.disc) ? Access::Scan : Access::Random;
    Disc d;
    if (!open_disc(t.disc, d, err, access)) return false;
    const uint64_t base = d.xdvdfs ? d.xdvdfs_base : 0;
    const uint64_t size = d.image->size() - base;
    if (!cci_cache_make_room(size + size / CciWriter::BLOCK * 4 + 64, err)) return false;
    return write_cci(*d.image, base, size, t.cci, &progress, err, threads, fmt);
}

} // namespace systems::xbox::media
