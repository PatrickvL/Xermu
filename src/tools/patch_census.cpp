// ---------------------------------------------------------------------------
// xermu_patch_census — which game patches of the local patch database
// (frontend/patch_db: the same matching and checks as Settings > Patches)
// apply to which titles.
//
//   xermu_patch_census [--dir <patch dir>] [--all] <title> ...
//
// A title is anything systems::xbox::media::open_disc takes (an image, a game folder, a disc
// in an archive) or an .xbe file.  Every XBE on a disc is checked against
// every patch made for its title (title ID, BPS source CRC, or file name).
// Output: one tab-separated line per (XBE, patch):
//   title  xbe  title_id  title_name  patch  match  result  records  message  category
// with result applied / failed, or with --all also n/a (the patch has no
// record for that XBE) and none (no patch for it).  The patch files are
// only read: nothing is written anywhere.
// ---------------------------------------------------------------------------
#include "frontend/patch_db.hpp"
#include "systems/microsoft/xbox/hle/game_patch_boot.hpp"
#include "systems/microsoft/xbox/media/disc.hpp"
#include "vfs/file.hpp"
#include "vfs/vfs.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

namespace fp = frontend::patches;

std::string xbe_title_name(const std::vector<uint8_t>& x) {
    auto rd32 = [&](size_t o) -> uint32_t {
        uint32_t v = 0;
        if (o + 4 <= x.size()) std::memcpy(&v, x.data() + o, 4);
        return v;
    };
    if (x.size() < 0x178 || std::memcmp(x.data(), "XBEH", 4) != 0) return {};
    const uint32_t base = rd32(0x104), cert = rd32(0x118);
    if (cert < base) return {};
    const size_t at = size_t(cert - base) + 0x0C;
    std::string out;
    for (size_t i = 0; i < 40 && at + i * 2 + 2 <= x.size(); ++i) {
        const uint16_t c = uint16_t(x[at + i * 2] | (x[at + i * 2 + 1] << 8));
        if (!c) break;
        if (c < 0x80) out += char(c);
        else if (c < 0x800) { out += char(0xC0 | (c >> 6)); out += char(0x80 | (c & 0x3F)); }
        else { out += char(0xE0 | (c >> 12)); out += char(0x80 | ((c >> 6) & 0x3F)); out += char(0x80 | (c & 0x3F)); }
    }
    return out;
}

const char* match_name(fp::Match m) {
    switch (m) {
    case fp::Match::TitleId: return "title-id";
    case fp::Match::Crc:     return "crc";
    case fp::Match::Name:    return "name";
    }
    return "?";
}

std::string clean(std::string s) {
    for (char& c : s) if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    return s;
}

struct Totals { int titles = 0, xbes = 0, applied = 0, failed = 0, unread = 0; };

void check_xbe(const fp::Database& db, const std::string& title, const std::string& xbe_path,
               const std::vector<uint8_t>& xbe, bool all, Totals& t) {
    ++t.xbes;
    const uint32_t tid = xbe::patches::xbe_title_id(xbe);
    const std::string name = xbe_title_name(xbe);
    const std::string file = xbe_path.substr(xbe_path.find_last_of('/') + 1);
    const std::vector<fp::Candidate> cands = fp::for_title(db, tid, name, &xbe);
    if (cands.empty()) {
        if (all) printf("%s\t%s\t%08X\t%s\t-\t-\tnone\t0\t\n", clean(title).c_str(), xbe_path.c_str(), tid, clean(name).c_str());
        return;
    }
    for (const fp::Candidate& c : cands) {
        const fp::PatchEntry& p = db.patches[size_t(c.index)];
        fp::Enabled how;
        how.path = p.rel;
        const xbe::patches::ApplyResult r = fp::try_patch(db, p, xbe, file, how);
        // A patch with no record for this XBE (another file of the title).
        const bool na = !r.applied && r.message.rfind("no record of it applies", 0) == 0;
        if (na && !all) continue;
        if (!na) (r.applied ? t.applied : t.failed)++;
        printf("%s\t%s\t%08X\t%s\t%s\t%s\t%s\t%d\t%s\t%s\n", clean(title).c_str(), xbe_path.c_str(), tid, clean(name).c_str(),
               clean(p.rel).c_str(), match_name(c.how), r.applied ? "applied" : na ? "n/a" : "failed", r.records, clean(r.message).c_str(),
               xbe::patches::info(p.cat).id);
    }
}

void check_title(const fp::Database& db, const std::string& path, bool all, Totals& t) {
    ++t.titles;
    std::string err;
    const std::string ext = xbe::patches::lower(vfs::extension(path));
    if (ext == ".xbe") {
        std::vector<uint8_t> x;
        if (!fp::read_title_xbe(path, x, err)) { ++t.unread; fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str()); return; }
        check_xbe(db, path, path.substr(path.find_last_of("/\\") + 1), x, all, t);
        return;
    }
    // An archive: its XBEs streamed (Access::Scan decodes in memory and
    // caches nothing), never the whole archive unpacked into the disk cache.
    if (vfs::is_archive_extension(vfs::extension(path))) {
        const std::vector<vfs::TreeEntry> tree = vfs::archive_tree(path, err, vfs::Access::Scan);
        if (tree.empty()) { ++t.unread; fprintf(stderr, "%s: %s\n", path.c_str(), err.empty() ? "empty" : err.c_str()); return; }
        int xbes = 0;
        for (const vfs::TreeEntry& e : tree) {
            const std::string ext = xbe::patches::lower(vfs::extension(e.rel));
            if (!e.dir && vfs::is_image_extension(ext)) {
                fprintf(stderr, "%s: holds the disc image %s, not checked (it would unpack into the cache)\n", path.c_str(), e.rel.c_str());
                continue;
            }
            if (e.dir || ext != ".xbe" || e.size < 0x200 || e.size > (256u << 20)) continue;
            vfs::FilePtr f = vfs::open(path + std::string(vfs::ARCHIVE_DELIMITER) + e.rel, err, vfs::Access::Scan);
            std::vector<uint8_t> x(size_t(e.size));
            if (!f || !f->read_exact(0, x.data(), x.size())) {
                fprintf(stderr, "%s: cannot read %s: %s\n", path.c_str(), e.rel.c_str(), err.c_str());
                continue;
            }
            ++xbes;
            check_xbe(db, path, e.rel, x, all, t);
        }
        if (!xbes) ++t.unread;
        return;
    }
    systems::xbox::media::Disc disc;
    xbe::XisoImage iso;
    if (!systems::xbox::media::open_disc(path, disc, err) || !iso.open(disc.image, path, err)) {
        ++t.unread;
        fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str());
        return;
    }
    for (const systems::xbox::DiscXbe& d : systems::xbox::disc_xbes(iso)) {
        std::vector<uint8_t> x(d.entry.size);
        if (iso.read(d.entry, 0, x.data(), x.size()) != x.size()) {
            fprintf(stderr, "%s: cannot read %s\n", path.c_str(), d.path.c_str());
            continue;
        }
        check_xbe(db, path, d.path, x, all, t);
    }
}

} // namespace

int main(int argc, char** argv) {
    std::string dir = xbe::patches::default_patch_dir();
    bool all = false;
    std::vector<std::string> titles;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--dir" && i + 1 < argc) dir = argv[++i];
        else if (a == "--all") all = true;
        else if (a == "-h" || a == "--help") {
            printf("usage: %s [--dir <patch dir>] [--all] <title> ...\n", argv[0]);
            return 0;
        } else titles.push_back(a);
    }
    if (titles.empty()) {
        fprintf(stderr, "usage: %s [--dir <patch dir>] [--all] <title> ...\n", argv[0]);
        return 2;
    }
    const fp::Database db = fp::scan(dir);
    fprintf(stderr, "[census] %zu patches from %zu sources in %s\n", db.patches.size(), db.sources.size(), dir.c_str());
    printf("title\txbe\ttitle_id\ttitle_name\tpatch\tmatch\tresult\trecords\tmessage\tcategory\n");
    Totals t;
    for (const std::string& p : titles) check_title(db, p, all, t);
    fprintf(stderr, "[census] %d titles (%d unreadable), %d XBEs: %d patch(es) apply, %d do not\n", t.titles, t.unread, t.xbes,
            t.applied, t.failed);
    return 0;
}
