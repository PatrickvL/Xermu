// ---------------------------------------------------------------------------
// test_vfs.cpp — files inside archives (src/vfs).
//
// Archives are written here with libarchive's writers (zip with deflate, 7z
// with LZMA2 (solid), tar.xz, a lone .xz stream), from generated data.
// Checks:
//   - the path helpers ("!/" between an archive and the path inside it);
//   - members read in both access modes: Random (decoded into the cache in
//     the background, reads anywhere, reused by a later open) and Scan
//     (forward in memory, a read behind starts over), against the data;
//   - nesting: a zip in a 7z in a tar.xz, read without extracting by hand;
//   - listings of archive roots, folders (also implied ones) and nested
//     archives;
//   - XDVDFS images built from folders (host and archive), read back by
//     XisoImage (the HLE's reader) and as the ATAPI drive's disc;
//   - open_disc / find_mountables: the disc image or game folder an archive
//     holds, XDVDFS images first;
//   - the title library: titles in archives named from their certificates,
//     loose XBEs, and the scan cache.
// ---------------------------------------------------------------------------
#include "frontend/disc_set.hpp"
#include "frontend/library.hpp"
#include "vfs/disc.hpp"
#include "vfs/vfs.hpp"
#include "xbox/hle/xiso.hpp"

#include <archive.h>
#include <archive_entry.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

// Deterministic data that compresses somewhat (not all zeros).
std::vector<uint8_t> data(size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    uint32_t x = seed * 2654435761u + 1;
    for (size_t i = 0; i < n; ++i) {
        if (i % 7 == 0) x = x * 1664525u + 1013904223u;
        v[i] = uint8_t((x >> 24) & 0x3F);
    }
    return v;
}

std::string str(const fs::path& p) { return vfs::u8str(p); }

struct Member { std::string name; std::vector<uint8_t> bytes; bool dir = false; };
// Built with push_back: brace lists of these trip gcc's -Wmaybe-uninitialized.
struct Members {
    std::vector<Member> v;
    Members& add(const std::string& name, const std::vector<uint8_t>& bytes = {}, bool dir = false) {
        Member m;
        m.name = name;
        m.bytes = bytes;
        m.dir = dir;
        v.push_back(std::move(m));
        return *this;
    }
};

enum class Kind { Zip, SevenZip, TarXz, RawXz };

bool write_archive(const fs::path& out, Kind kind, const std::vector<Member>& members) {
    struct archive* a = archive_write_new();
    switch (kind) {
    case Kind::Zip: archive_write_set_format_zip(a); break;
    case Kind::SevenZip:
        archive_write_set_format_7zip(a);
        archive_write_set_format_option(a, "7zip", "compression", "lzma2");
        break;
    case Kind::TarXz: archive_write_set_format_pax_restricted(a); archive_write_add_filter_xz(a); break;
    case Kind::RawXz: archive_write_set_format_raw(a); archive_write_add_filter_xz(a); break;
    }
    if (archive_write_open_filename(a, str(out).c_str()) != ARCHIVE_OK) {
        std::printf("    write %s: %s\n", str(out).c_str(), archive_error_string(a));
        archive_write_free(a);
        return false;
    }
    for (const Member& m : members) {
        struct archive_entry* e = archive_entry_new();
        archive_entry_set_pathname(e, m.name.c_str());
        archive_entry_set_filetype(e, m.dir ? AE_IFDIR : AE_IFREG);
        archive_entry_set_perm(e, m.dir ? 0755 : 0644);
        archive_entry_set_size(e, m.dir ? 0 : (la_int64_t)m.bytes.size());
        archive_entry_set_mtime(e, 1000000000, 0);
        archive_write_header(a, e);
        if (!m.dir && !m.bytes.empty()) archive_write_data(a, m.bytes.data(), m.bytes.size());
        archive_entry_free(e);
    }
    const bool ok = archive_write_close(a) == ARCHIVE_OK;
    archive_write_free(a);
    return ok;
}

std::vector<uint8_t> slurp(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}
void spit(const fs::path& p, const std::vector<uint8_t>& v) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(v.data()), std::streamsize(v.size()));
}

bool same_at(const vfs::File& f, const std::vector<uint8_t>& want, uint64_t off, size_t len) {
    std::vector<uint8_t> got(len);
    const size_t n = f.read(off, got.data(), len);
    const size_t expect = off >= want.size() ? 0 : std::min<size_t>(len, want.size() - (size_t)off);
    return n == expect && std::memcmp(got.data(), want.data() + off, n) == 0;
}

bool same_all(const vfs::FilePtr& f, const std::vector<uint8_t>& want) {
    if (!f || f->size() != want.size()) return false;
    std::vector<uint8_t> got(want.size());
    return f->read(0, got.data(), got.size()) == got.size() && got == want;
}

// A game folder's files: default.xbe, media.
std::vector<Member> game_folder(const std::string& prefix, uint32_t seed) {
    std::vector<uint8_t> xbe = data(0x3000, seed);
    std::memcpy(xbe.data(), "XBEH", 4);
    return Members()
        .add(prefix + "default.xbe", xbe)
        .add(prefix + "media/", {}, true)
        .add(prefix + "media/Movie.bik", data(300000 + seed, seed + 1))
        .add(prefix + "media/sub/empty.txt")
        .add(prefix + "Readme.TXT", data(123, seed + 2))
        .v;
}

// An XBE header with a certificate: title ID and name (UTF-16LE).
std::vector<uint8_t> titled_xbe(uint32_t title_id, const char* name) {
    std::vector<uint8_t> f(0x1000, 0);
    auto put = [&](uint32_t off, uint32_t v) { std::memcpy(&f[off], &v, 4); };
    std::memcpy(f.data(), "XBEH", 4);
    put(0x104, 0x10000);
    put(0x118, 0x10000 + 0x400);
    put(0x408, title_id);
    for (size_t i = 0; name[i]; ++i) f[0x40C + 2 * i] = uint8_t(name[i]);
    return f;
}

} // namespace

int main() {
    // A directory of this run's own: parallel ctest runs (both thread modes,
    // other worktrees) must not share one, nor its archive cache.
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_test_vfs_" + std::to_string(std::random_device{}()) + "_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "cache");
    vfs::set_cache_dir(str(dir / "cache"));

    std::printf("paths\n");
    {
        const vfs::PathParts p = vfs::parse_path("/a/b.zip!/c/d.iso");
        check(p.real_path == "/a/b.zip" && p.archive_path == "c/d.iso", "parse_path splits at the first \"!/\"");
        check(vfs::filename("/a/b.zip!/c/d.iso") == "d.iso" && vfs::filename("/a/b.7z!/inner.zip!/x") == "x", "filename");
        check(vfs::extension("/a/Game.TAR.GZ") == ".tar.gz" && vfs::extension("a.zip!/b.ISO") == ".iso", "extension");
        check(vfs::parent_path("/a/b.zip!/c/d") == "/a/b.zip!/c" && vfs::parent_path("/a/b.zip!/c") == "/a/b.zip" &&
              vfs::parent_path("/a/b") == "/a", "parent_path");
        check(vfs::join_path("/a/b.zip", "c") == "/a/b.zip!/c" && vfs::join_path("/a/b.zip!/c", "d") == "/a/b.zip!/c/d" &&
              vfs::join_path("/a/b.zip!/", "d") == "/a/b.zip!/d", "join_path");
        check(vfs::host_directory("/a/b.zip!/c/d.iso") == "/a", "host_directory: the archive's folder");
        check(vfs::is_disc_path("x.7z") && vfs::is_disc_path("x.iso") && vfs::is_disc_path("a.zip!/b") &&
              !vfs::is_disc_path("x.xbe"), "is_disc_path");
    }

    // ---- Archives ----
    const std::vector<uint8_t> big = data(5u << 20, 7);       // 5 MiB: decoded in several steps
    const std::vector<uint8_t> small_data = data(1000, 8);
    const std::vector<Member> files = Members().add("big.bin", big).add("Dir/Small.dat", small_data).add("Dir/Deeper/x.txt", data(10, 9)).v;
    const fs::path zip = dir / "t.zip", sz = dir / "t.7z", txz = dir / "t.tar.xz";
    check(write_archive(zip, Kind::Zip, files) && write_archive(sz, Kind::SevenZip, files) &&
          write_archive(txz, Kind::TarXz, files), "archives written");

    for (const fs::path& a : {zip, sz, txz}) {
        std::printf("%s\n", str(a.filename()).c_str());
        const std::string base = str(a);
        std::string err;
        vfs::FilePtr f = vfs::open(base + "!/big.bin", err);
        check(f && f->size() == big.size(), "Random: the member opens with its size");
        // Reads far into the member first (waits for the decoder), then back.
        check(f && same_at(*f, big, big.size() - 5000, 8000) && same_at(*f, big, 12345, 70000) &&
              same_at(*f, big, 0, 4096), "Random: reads anywhere, in any order");
        check(same_all(vfs::open(base + "!/dir/small.DAT", err), small_data), "a member found case-insensitively");
        vfs::FilePtr s = vfs::open(base + "!/big.bin", err, vfs::Access::Scan);
        check(s && same_at(*s, big, 3000000, 5000) && same_at(*s, big, 100, 100) && same_at(*s, big, 4000000, 70000),
              "Scan: forward, then behind (decoded again), then on");
        check(!vfs::open(base + "!/missing", err) && !err.empty(), "a missing member: an error");
        check(!vfs::open(base + "!/Dir", err), "a folder is not a file");

        const std::vector<vfs::Entry> root = vfs::list(base);
        bool has_big = false, has_dir = false;
        for (const vfs::Entry& e : root) {
            if (e.name == "big.bin" && e.type == vfs::EntryType::File && e.size == big.size()) has_big = true;
            if (e.name == "Dir" && e.type == vfs::EntryType::Directory && e.full_path == base + "!/Dir") has_dir = true;
        }
        check(root.size() == 2 && has_big && has_dir, "list: the archive's root");
        const std::vector<vfs::Entry> sub = vfs::list(base + "!/Dir");
        check(sub.size() == 2 && sub[0].name == "Deeper" && sub[0].type == vfs::EntryType::Directory &&
              sub[1].name == "Small.dat", "list: a folder (\"Deeper\" only implied by its file)");
        check(vfs::is_directory(base + "!/Dir/Deeper") && vfs::exists(base + "!/Dir/Deeper/x.txt") &&
              !vfs::exists(base + "!/nope"), "is_directory / exists");
    }

    std::printf("the cache\n");
    {
        std::string err;
        // The members decoded above are in the cache: a new archive object
        // (the old ones are gone) reads them from there.
        size_t oks = 0;
        for (const auto& e : fs::directory_iterator(dir / "cache")) if (e.path().extension() == ".ok") ++oks;
        check(oks >= 3, "decoded members are kept (.bin + .ok)");
        vfs::FilePtr f = vfs::open(str(zip) + "!/big.bin", err);
        check(same_all(f, big), "and read again from it");
    }

    std::printf("nesting\n");
    {
        // inner.zip in mid.7z in outer.tar.xz.
        const fs::path inner = dir / "inner.zip", mid = dir / "mid.7z", outer = dir / "outer.tar.xz";
        const std::vector<uint8_t> payload = data(200000, 11);
        check(write_archive(inner, Kind::Zip, Members().add("deep/payload.bin", payload).v) &&
              write_archive(mid, Kind::SevenZip, Members().add("other.txt", data(50, 12)).add("pack/inner.zip", slurp(inner)).v) &&
              write_archive(outer, Kind::TarXz, Members().add("mid.7z", slurp(mid)).v), "nested archives written");
        const std::string p = str(outer) + "!/mid.7z!/pack/inner.zip!/deep/payload.bin";
        std::string err;
        check(same_all(vfs::open(p, err), payload), "Random: three levels deep");
        check(same_all(vfs::open(p, err, vfs::Access::Scan), payload), "Scan: three levels deep");
        const std::vector<vfs::Entry> l = vfs::list(str(outer) + "!/mid.7z!/pack");
        check(l.size() == 1 && l[0].name == "inner.zip" && l[0].type == vfs::EntryType::Archive, "a nested archive lists as one");
        const std::vector<vfs::Entry> li = vfs::list(str(outer) + "!/mid.7z!/pack/inner.zip");
        check(li.size() == 1 && li[0].name == "deep", "listing it lists the archive's root");
        // A lone compressed stream: its member is named after the file.
        const fs::path xz = dir / "payload.bin.xz";
        check(write_archive(xz, Kind::RawXz, Members().add("payload.bin", payload).v), "a lone .xz stream written");
        check(same_all(vfs::open(str(xz) + "!/payload.bin", err), payload), "a lone .xz stream reads as its member");
    }

    std::printf("XDVDFS images built from folders\n");
    {
        const fs::path game = dir / "Game";
        for (const Member& m : game_folder("", 1))
            if (m.dir) fs::create_directories(game / m.name); else spit(game / m.name, m.bytes);
        std::string err;
        vfs::FilePtr img = vfs::build_xdvdfs_from_host(str(game), err);
        uint64_t base = 1;
        check(img && vfs::find_xdvdfs(*img, base) && base == 0, "a host folder: XDVDFS at sector 32");
        xbe::XisoImage iso;
        check(iso.open(img, "built", err), "XisoImage reads it");
        xbe::XisoImage::Entry e;
        const std::vector<Member> want = game_folder("", 1);
        bool all = true;
        for (const Member& m : want) {
            if (m.dir) { all = all && iso.lookup(m.name, e) && e.dir; continue; }
            std::vector<uint8_t> got(m.bytes.size());
            all = all && iso.lookup(m.name, e) && !e.dir && e.size == m.bytes.size() &&
                  iso.read(e, 0, got.data(), got.size()) == got.size() && got == m.bytes;
        }
        check(all, "every file and folder found (case-insensitively too) with its bytes");
        check(iso.lookup("MEDIA/movie.BIK", e) && iso.list(iso.root()).size() == 3, "lookup, listing");
        xbe::XisoImage::Entry sub;
        check(iso.lookup("media/sub", sub) && sub.dir && iso.list(sub).size() == 1, "a nested folder");

        // Many names in one folder: the tree spans several sectors.
        const fs::path wide = dir / "Wide";
        for (int i = 0; i < 300; ++i) spit(wide / ("file_with_a_long_name_" + std::to_string(i) + ".dat"), data(10 + i, i));
        vfs::FilePtr wimg = vfs::build_xdvdfs_from_host(str(wide), err);
        xbe::XisoImage w;
        bool found = w.open(wimg, "wide", err) && w.list(w.root()).size() == 300;
        for (int i = 0; found && i < 300; i += 37) {
            std::vector<uint8_t> got(10 + i);
            found = w.lookup("FILE_WITH_A_LONG_NAME_" + std::to_string(i) + ".DAT", e) &&
                    w.read(e, 0, got.data(), got.size()) == got.size() && got == data(10 + i, i);
        }
        check(found, "300 entries over several table sectors: listed, found by the tree, read");
    }

    std::printf("discs in archives\n");
    {
        std::string err;
        // An XISO (built from a folder, written out) in a 7z, beside a
        // game folder and a non-Xbox ISO.
        vfs::FilePtr img = vfs::build_xdvdfs_from_host(str(dir / "Game"), err);
        std::vector<uint8_t> iso_bytes(img->size());
        img->read(0, iso_bytes.data(), iso_bytes.size());
        std::vector<Member> m = game_folder("Folder Game/", 2);
        Members more;
        more.add("Disc.iso", iso_bytes).add("a_pc_disc.iso", data(40 * 2048, 3));
        m.insert(m.end(), more.v.begin(), more.v.end());
        const fs::path set = dir / "set.7z";
        check(write_archive(set, Kind::SevenZip, m), "a 7z with an XISO, a game folder and a PC ISO");
        const std::vector<std::string> found = vfs::find_mountables(str(set));
        check(found.size() == 3 && found[0] == str(set) + "!/Disc.iso" && found[1] == str(set) + "!/Folder Game" &&
              found[2] == str(set) + "!/a_pc_disc.iso", "find_mountables: XDVDFS image, game folder, other image");
        vfs::Disc d;
        check(vfs::open_disc(str(set), d, err) && d.source == found[0] && d.xdvdfs && !d.built, "open_disc: the XISO first");
        xbe::XisoImage x;
        xbe::XisoImage::Entry e;
        check(x.open(str(set), err) && x.lookup("default.xbe", e) && e.size == 0x3000, "XisoImage::open on the archive");
        check(vfs::open_disc(str(set) + "!/Folder Game", d, err) && d.built, "a game folder in it: a built image");
        check(x.open(str(set) + "!/Folder Game", err) && x.lookup("media/movie.bik", e) && e.size == 300002,
              "the folder's files through the built image");
        std::vector<uint8_t> got(e.size);
        check(x.read(e, 0, got.data(), got.size()) == got.size() && got == data(300002, 3), "and their bytes");
        check(xbe::XisoImage::is_xiso(str(set)) && !xbe::XisoImage::is_xiso(str(set) + "!/a_pc_disc.iso"),
              "is_xiso (scan mode) on archives");
        // A zip with only a game folder at its root.
        const fs::path root_game = dir / "rootgame.zip";
        check(write_archive(root_game, Kind::Zip, game_folder("", 4)), "a zip holding a game at its root");
        check(vfs::find_mountables(str(root_game)) == std::vector<std::string>{str(root_game) + "!/"} &&
              vfs::open_disc(str(root_game), d, err) && d.built, "the archive itself is the game folder");
        check(!vfs::open_disc(str(zip), d, err) && !err.empty(), "an archive without a disc: an error");
    }

    std::printf("an \"HDD ready\" archive: one game folder in a 7z\n");
    {
        // As 7-Zip stores them: the game's data first, default.xbe last.
        std::string err;
        const fs::path hdd = dir / "hdd_ready.7z";
        check(write_archive(hdd, Kind::SevenZip,
                            Members().add("Game Two/maps/a.map", data(200000, 5))
                                     .add("Game Two/maps/b.map", data(300000, 6))
                                     .add("Game Two/default.xbe", titled_xbe(0x41420003, "Game Two")).v),
              "a 7z holding one game folder");
        const std::string folder = str(hdd) + "!/Game Two";
        check(vfs::find_mountables(str(hdd)) == std::vector<std::string>{folder},
              "find_mountables: the game folder, nothing else opened");
        check(vfs::decode_distance(folder + "/default.xbe") == 500000,
              "decode_distance: the members before default.xbe in the 7z");
        check(vfs::decode_distance(str(zip) + "!/" + files[1].name) == 0, "decode_distance: 0 in a zip");
        vfs::UnpackStatus st;
        check(vfs::unpack(folder, st, err), "unpack: the folder decoded into the cache");
        uint64_t done = 0, total = 0;
        check(!st.ident.empty() && vfs::decode_progress(st.ident, done, total) && total == fs::file_size(hdd) && done > 0,
              "decode_progress: the archive read, of its size");
        xbe::XisoImage x;
        xbe::XisoImage::Entry e;
        std::vector<uint8_t> got(300000);
        check(x.open(folder, err) && x.lookup("maps/b.map", e) && x.read(e, 0, got.data(), got.size()) == got.size() &&
              got == data(300000, 6), "and its files read from there");
        vfs::UnpackStatus cancelled;
        cancelled.cancel = true;
        check(!vfs::unpack(folder, cancelled, err), "a cancelled unpack returns false");
    }

    std::printf("the title library\n");
    {
        const fs::path lib = dir / "library";
        fs::create_directories(lib);
        check(write_archive(lib / "games.zip", Kind::Zip,
                            Members().add("Game One/default.xbe", titled_xbe(0x41420001, "Game One"))
                                     .add("Game One/media/a.bin", data(100, 1))
                                     .add("Samples/Fog/Fog.xbe", titled_xbe(0x41420002, "Fog Sample")).v), "a zip with a game and a sample");
        const std::vector<frontend::TitleEntry> t = frontend::scan_library({str(lib)});
        bool game = false, sample = false;
        for (const frontend::TitleEntry& e : t) {
            if (e.path == str(lib / "games.zip") + "!/Game One" && e.title == "Game One" && e.title_id == 0x41420001 && e.valid) game = true;
            if (e.path == str(lib / "games.zip") + "!/Samples/Fog/Fog.xbe" && e.title == "Fog Sample" && e.folder == "Fog") sample = true;
        }
        check(t.size() == 2 && game && sample, "listed: the game folder and the loose XBE, named from their certificates");
        check(fs::exists(dir / "cache" / "library.tsv"), "what the archive held is cached");
        const std::vector<frontend::TitleEntry> again = frontend::scan_library({str(lib)});
        check(again.size() == 2 && again[0].title == t[0].title && again[1].path == t[1].path, "a rescan gives the same from the cache");
    }

    std::printf("disc sets in archives\n");
    {
        const fs::path set = dir / "discs.zip";
        check(write_archive(set, Kind::Zip, Members().add("Game (Disc 2 of 2).iso", data(4096, 1))
                                                     .add("Game (Disc 1 of 2).iso", data(4096, 2))
                                                     .add("Other.iso", data(4096, 3)).v), "a zip with a two-disc set");
        const std::string d1 = str(set) + "!/Game (Disc 1 of 2).iso", d2 = str(set) + "!/Game (Disc 2 of 2).iso";
        check(frontend::detect_disc_set(d2) == std::vector<std::string>{d1, d2}, "Next disc: the set in the archive, in order");
        check(frontend::detect_disc_set(str(set) + "!/Other.iso").empty(), "a lone disc is no set");
    }

    fs::remove_all(dir, ec);
    std::printf(g_failures ? "\n%d FAILURE(S)\n" : "\nall passed\n", g_failures);
    return g_failures ? 1 : 0;
}
