// ---------------------------------------------------------------------------
// test_hle_xiso.cpp — an XISO image as the HLE's title media.
//
// A synthetic XDVDFS image (built here; no Microsoft data) holds a minimal
// generated XBE as default.xbe and a media directory.  Checks the reader
// (xiso.hpp: case-insensitive lookup, listing, reads), the HLE file system
// serving \Device\CdRom0 from it (opens, reads, queries, enumeration,
// refused writes) and a direct boot: boot_hle with only the image, no
// dashboard, runs the image's default.xbe with D: on the image; with a host
// dashboard, the dashboard runs with the image in the drive.  No GPU.
// ---------------------------------------------------------------------------
#include "systems/microsoft/xbox/xbox_system.hpp"
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/hle/relaunch.hpp"
#include "systems/microsoft/xbox/hle/xiso.hpp"

#include <archive.h>
#include <archive_entry.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

constexpr uint32_t SECTOR = 2048;
constexpr uint32_t BASE = 0x10000;

// A minimal XBE: one page of headers (no sections, an empty kernel thunk
// table), a title ID and name in its certificate, code that spins.
std::vector<uint8_t> tiny_xbe() {
    std::vector<uint8_t> f(0x1000, 0);
    auto put = [&](uint32_t off, uint32_t v) { memcpy(&f[off], &v, 4); };
    memcpy(f.data(), "XBEH", 4);
    put(0x104, BASE);
    put(0x108, 0x1000);                          // size of headers
    put(0x10C, 0x10000);                         // size of image
    put(0x110, 0x178);
    put(0x118, BASE + 0x400);                    // certificate
    put(0x11C, 0);                               // sections: none
    put(0x120, BASE + 0x800);
    put(0x128, (BASE + 0x900) ^ 0xA8FC57ABu);    // entry point (retail key)
    put(0x130, 0x10000);                         // stack
    put(0x158, (BASE + 0xA00) ^ 0x5B6D40B6u);    // kernel thunk table (empty)
    put(0x400, 0x1D0);                           // certificate size
    put(0x408, 0x58540001u);                     // title ID
    const char* name = "XISO Test";
    for (size_t i = 0; name[i]; ++i) f[0x40C + 2 * i] = uint8_t(name[i]);   // UTF-16LE
    const uint8_t code[] = {0xF3, 0x90, 0xEB, 0xFC};                        // spin: pause; jmp spin
    memcpy(&f[0x900], code, sizeof(code));
    return f;
}

// A relaunch request (XLaunchNewImage) from title `tid` into `path`.
xbe::RelaunchRequest relaunch_request(const char* path, uint32_t tid) {
    xbe::RelaunchRequest rq;
    rq.pending = true;
    rq.routine = 2;
    std::memcpy(rq.page.data() + xbe::LDP_OFF_TITLE_ID, &tid, 4);
    rq.set_launch_path(path);
    return rq;
}
std::string launch_path(const systems::xbox::RelaunchPlan& plan) {
    return plan.cfg.launch_data_page.size() > xbe::LDP_OFF_LAUNCH_PATH
               ? std::string(reinterpret_cast<const char*>(plan.cfg.launch_data_page.data() + xbe::LDP_OFF_LAUNCH_PATH))
               : std::string();
}

// A zip holding `name` with `bytes`.
bool write_zip(const std::string& out, const std::string& name, const std::vector<uint8_t>& bytes) {
    struct archive* a = archive_write_new();
    archive_write_set_format_zip(a);
    if (archive_write_open_filename(a, out.c_str()) != ARCHIVE_OK) { archive_write_free(a); return false; }
    struct archive_entry* e = archive_entry_new();
    archive_entry_set_pathname(e, name.c_str());
    archive_entry_set_filetype(e, AE_IFREG);
    archive_entry_set_perm(e, 0644);
    archive_entry_set_size(e, la_int64_t(bytes.size()));
    bool ok = archive_write_header(a, e) == ARCHIVE_OK &&
              archive_write_data(a, bytes.data(), bytes.size()) == la_ssize_t(bytes.size());
    archive_entry_free(e);
    ok = archive_write_close(a) == ARCHIVE_OK && ok;
    archive_write_free(a);
    return ok;
}

// One directory entry at `off` of a table.
void dirent(std::vector<uint8_t>& t, size_t off, uint16_t left, uint16_t right, uint32_t sector, uint32_t size,
            uint8_t attr, const char* name) {
    const size_t len = strlen(name);
    memcpy(&t[off], &left, 2);
    memcpy(&t[off + 2], &right, 2);
    memcpy(&t[off + 4], &sector, 4);
    memcpy(&t[off + 8], &size, 4);
    t[off + 12] = attr;
    t[off + 13] = uint8_t(len);
    memcpy(&t[off + 14], name, len);
}

// Sectors: 32 volume descriptor, 33 root directory {default.xbe, media},
// 34 media {a.txt, B.bin}, 35-36 default.xbe, 37 a.txt, 38 B.bin.
std::vector<uint8_t> make_xiso(const std::vector<uint8_t>& xbe) {
    std::vector<uint8_t> img(39 * SECTOR, 0);
    uint8_t* vd = &img[32 * SECTOR];
    memcpy(vd, "MICROSOFT*XBOX*MEDIA", 20);
    memcpy(vd + 0x7EC, "MICROSOFT*XBOX*MEDIA", 20);
    const uint32_t root_sector = 33, root_size = SECTOR;
    memcpy(vd + 0x14, &root_sector, 4);
    memcpy(vd + 0x18, &root_size, 4);
    const uint64_t stamp = 0x01C2000000000000ull;
    memcpy(vd + 0x1C, &stamp, 8);
    std::vector<uint8_t> root(SECTOR, 0xFF), media(SECTOR, 0xFF);
    // Root: "default.xbe" at 0 (the tree's root), "media" on its right at 28.
    dirent(root, 0, 0, 28 / 4, 35, uint32_t(xbe.size()), 0x20, "default.xbe");
    dirent(root, 28, 0, 0, 34, SECTOR, 0x10, "media");
    // media: "B.bin" at 0, "a.txt" on its left (A < B) at 20.
    dirent(media, 0, 20 / 4, 0, 38, 5, 0x20, "B.bin");
    dirent(media, 20, 0, 0, 37, 11, 0x20, "a.txt");
    memcpy(&img[33 * SECTOR], root.data(), SECTOR);
    memcpy(&img[34 * SECTOR], media.data(), SECTOR);
    memcpy(&img[35 * SECTOR], xbe.data(), xbe.size());
    memcpy(&img[37 * SECTOR], "Hello, XISO", 11);
    memcpy(&img[38 * SECTOR], "bytes", 5);
    return img;
}

void test_reader(const std::string& path) {
    std::printf("XisoImage: lookup, listing, reads\n");
    xbe::XisoImage x;
    std::string err;
    check(x.open(path, err), "the image opens");
    xbe::XisoImage::Entry e;
    check(x.lookup("DEFAULT.XBE", e) && !e.dir && e.size == 0x1000 && e.sector == 35, "default.xbe, any case");
    check(x.lookup("media\\A.TXT", e) && e.size == 11, "a file in a directory, '\\' separated");
    check(x.lookup("Media/b.bin", e) && e.size == 5, "'/' separated");
    check(!x.lookup("media/c.txt", e) && !x.lookup("default.xbe/x", e), "missing names");
    {   // The directory sectors a path walk reads (drive timing of opens).
        std::vector<uint32_t> v;
        check(x.lookup("media/a.txt", e, &v) && v == std::vector<uint32_t>({33, 33, 34, 34}),
              "a walk's visited sectors: root (default.xbe, media), media (B.bin, a.txt)");
        v.clear();
        check(!x.lookup("media/c.txt", e, &v) && v == std::vector<uint32_t>({33, 33, 34, 34}),
              "a failed walk still reads its directories (the whole table when the name is missing)");
    }
    char buf[16] = {};
    check(x.lookup("media/a.txt", e) && x.read(e, 7, buf, 16) == 4 && memcmp(buf, "XISO", 4) == 0, "a read at an offset stops at the end");
    xbe::XisoImage::Entry media;
    x.lookup("media", media);
    const auto list = x.list(media);
    check(media.dir && list.size() == 2 && list[0].name == "B.bin" && list[1].name == "a.txt",
          "a directory lists in table order, not name order (as the retail kernel enumerates)");
    check(x.list(x.root()).size() == 2, "the root lists");
    const std::string not_xiso = path + ".not";
    std::ofstream(not_xiso, std::ios::binary) << std::string(40 * SECTOR, '\0');
    check(!xbe::XisoImage::is_xiso(not_xiso) && xbe::XisoImage::is_xiso(path), "only XDVDFS images are taken");
    std::filesystem::remove(not_xiso);
}

// Direct boot: the image alone, no dashboard and no XBE path.
void test_direct_boot(const std::string& path, const std::filesystem::path& hdd) {
    std::printf("boot_hle from the image: default.xbe runs, D: is the image\n");
    systems::xbox::BootConfig cfg;
    cfg.xiso_path = path;
    cfg.hdd_dir = hdd.string();
    systems::xbox::XboxSystem sys;
    const bool ok = systems::xbox::boot_hle(sys, cfg);
    check(ok, "boots");
    if (!ok) return;
    check(sys.entry_eip == BASE + 0x900, "at the image's entry point");
    check(sys.xbe_info.title == "XISO Test", "with its certificate's title");
    auto& fs = sys.hle_heap.fs;
    check(fs.dvd_image() != nullptr, "the file system serves the image");
    uint32_t h = 0;
    auto r = fs.create("\\??\\D:\\MEDIA\\a.txt", 0, 0x80000000u, 1 /*FILE_OPEN*/, 0, h);
    check(r.status == 0 && h, "D:\\MEDIA\\a.txt opens");
    uint8_t buf[32] = {};
    uint32_t done = 0;
    check(fs.read(h, buf, sizeof buf, 0, done) == 0 && done == 11 && memcmp(buf, "Hello, XISO", 11) == 0, "and reads");
    check(fs.read(h, buf, 4, -1, done) != 0 && done == 0, "end of file after it");
    xbe::HleFs::Handle* hp = fs.get(h);
    check(hp && fs.file_size(*hp) == 11 && fs.stat_handle(*hp).exists && fs.stat_handle(*hp).mtime == 0x01C2000000000000ull,
          "size and the volume's time");
    check(hp && fs.write(h, buf, 4, 0, done) == xbe::fs_status::MEDIA_WRITE_PROTECTED, "writes are refused");
    fs.close(h);
    r = fs.create("\\Device\\CdRom0\\media\\c.txt", 0, 0x80000000u, 1, 0, h);
    check(r.status == xbe::fs_status::OBJECT_NAME_NOT_FOUND, "a missing file: name not found");
    r = fs.create("\\Device\\CdRom0\\nodir\\c.txt", 0, 0x80000000u, 1, 0, h);
    check(r.status == xbe::fs_status::OBJECT_PATH_NOT_FOUND, "a missing directory: path not found");
    r = fs.create("D:\\new.txt", 0, 0x40000000u, 2 /*FILE_CREATE*/, 0, h);
    check(r.status == xbe::fs_status::MEDIA_WRITE_PROTECTED, "creating is refused");
    r = fs.create("D:\\media", 0, 0x80000000u, 1, 1 /*FILE_DIRECTORY_FILE*/, h);
    check(r.status == 0, "a directory opens");
    std::string name, names;
    xbe::HleFs::Stat st;
    if (hp = fs.get(h); hp)
        for (bool first = true; fs.next_dir_entry(*hp, "*", first, name, st); first = false) names += name + (st.dir ? "/ " : " ");
    check(names == "B.bin a.txt ", "it enumerates in table order");
    fs.close(h);
    systems::xbox::run_step(sys);
    check(true, "the title runs a step");
}

} // namespace

int main() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_hle_xiso_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "hdd");
    const std::vector<uint8_t> img = make_xiso(tiny_xbe());
    const std::string path = (dir / "game.iso").string();
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(img.data()), std::streamsize(img.size()));
    test_reader(path);
    test_direct_boot(path, dir / "hdd");
    {
        // An XBE beside the image (the dashboard route) hosts the disc: the
        // image is not D:, the XBE's folder is.
        std::printf("boot_hle with an XBE and the image: the XBE runs, as before\n");
        const std::vector<uint8_t> xbe = tiny_xbe();
        std::ofstream((dir / "host.xbe"), std::ios::binary).write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));
        systems::xbox::BootConfig cfg;
        cfg.xbe_path = (dir / "host.xbe").string();
        cfg.xiso_path = path;
        cfg.hdd_dir = (dir / "hdd").string();
        systems::xbox::XboxSystem sys;
        check(systems::xbox::boot_hle(sys, cfg) && sys.hle_heap.fs.dvd_image() == nullptr, "boots, the image not served");
    }
    {
        // The dashboard on the host given the image (the frontend's Open
        // XISO): the dashboard runs from its folder (C: and Y:), the image
        // is in the drive.
        std::printf("boot_hle with a host dashboard and the image: the disc is in the drive\n");
        fs::create_directories(dir / "dash");
        const std::vector<uint8_t> xbe = tiny_xbe();
        std::ofstream((dir / "dash" / "xboxdash.xbe"), std::ios::binary).write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));
        systems::xbox::BootConfig cfg;
        cfg.xbe_path = (dir / "dash" / "xboxdash.xbe").string();
        cfg.xiso_path = path;
        cfg.hdd_dir = (dir / "hdd").string();
        systems::xbox::XboxSystem sys;
        const bool ok = systems::xbox::boot_hle(sys, cfg);
        check(ok && sys.hle_heap.fs.dvd_image() != nullptr, "boots, the image in the drive");
        if (ok) {
            auto& hfs = sys.hle_heap.fs;
            uint32_t h = 0;
            auto r = hfs.create("\\??\\D:\\MEDIA\\a.txt", 0, 0x80000000u, 1, 0, h);
            check(r.status == 0 && h, "D: is the image");
            if (h) hfs.close(h);
            h = 0;
            r = hfs.create("\\??\\C:\\xboxdash.xbe", 0, 0x80000000u, 1, 0, h);
            check(r.status == 0 && h, "C: is the dashboard's folder");
            if (h) hfs.close(h);
            h = 0;
            r = hfs.create("\\??\\Y:\\xboxdash.xbe", 0, 0x80000000u, 1, 0, h);
            check(r.status == 0 && h, "Y: too");
            if (h) hfs.close(h);
            // The disc's title relaunches into a copy of itself on the hard
            // disk (a title update, blocked by default): the plan boots the
            // disc's default.xbe, whose title ID is the disc's, not the
            // dashboard's.
            fs::create_directories(dir / "hdd" / "Partition1" / "games");
            const std::vector<uint8_t> copy = tiny_xbe();
            std::ofstream((dir / "hdd" / "Partition1" / "games" / "same.xbe"), std::ios::binary)
                .write(reinterpret_cast<const char*>(copy.data()), std::streamsize(copy.size()));
            std::vector<uint8_t> dash = tiny_xbe();   // (the dashboard: a title ID of its own)
            dash[0x408] = 0x02;
            std::ofstream((dir / "dash" / "xboxdash.xbe"), std::ios::binary)
                .write(reinterpret_cast<const char*>(dash.data()), std::streamsize(dash.size()));
            xbe::RelaunchRequest rq;
            rq.pending = true;
            rq.routine = 2;
            const uint32_t tid = 0x58540001u;
            std::memcpy(rq.page.data() + xbe::LDP_OFF_TITLE_ID, &tid, 4);
            rq.set_launch_path("\\Device\\Harddisk0\\Partition1\\games\\same.xbe");
            const systems::xbox::RelaunchPlan plan = systems::xbox::plan_relaunch(rq, hfs, cfg);
            const std::string lp(reinterpret_cast<const char*>(plan.cfg.launch_data_page.data() + xbe::LDP_OFF_LAUNCH_PATH));
            check(plan.ok && plan.blocked && plan.cfg.xbe_path.empty() && plan.cfg.xiso_path == path &&
                      lp == "\\Device\\CdRom0;default.xbe",
                  "a blocked relaunch from the disc: its default.xbe from the image, not the dashboard");
            systems::xbox::XboxSystem sys3;
            check(systems::xbox::boot_hle(sys3, plan.cfg) && sys3.entry_eip == BASE + 0x900 && sys3.hle_heap.fs.dvd_image() != nullptr,
                  "the plan boots the disc's default.xbe, the disc in the drive");
            // A disc in an archive named by an XBE of another name: its
            // title ID and its name from that XBE.
            const std::string zip = (dir / "game.zip").string();
            const bool zipped = write_zip(zip, "Game/x.xbe", tiny_xbe());
            systems::xbox::BootConfig zcfg = cfg;
            zcfg.xiso_path = zip + "!/Game/x.xbe";
            const systems::xbox::RelaunchPlan zplan = systems::xbox::plan_relaunch(
                relaunch_request("\\Device\\Harddisk0\\Partition1\\games\\same.xbe", 0x58540001u), hfs, zcfg);
            check(zipped && zplan.ok && zplan.blocked && zplan.cfg.xbe_path.empty() &&
                      zplan.cfg.xiso_path == zcfg.xiso_path && launch_path(zplan) == "\\Device\\CdRom0;x.xbe",
                  "a disc in an archive named by x.xbe: blocked by x.xbe's title ID, x.xbe booted");
            systems::xbox::XboxSystem sys4;
            check(zplan.ok && systems::xbox::boot_hle(sys4, zplan.cfg) && sys4.entry_eip == BASE + 0x900,
                  "the plan boots x.xbe from the archive");
        }
        // A disc it cannot read: the dashboard runs, the drive empty.
        const std::string bad = (dir / "bad.iso").string();
        std::ofstream(bad, std::ios::binary) << std::string(40 * SECTOR, '\0');
        cfg.xiso_path = bad;
        systems::xbox::XboxSystem sys2;
        const bool ok2 = systems::xbox::boot_hle(sys2, cfg);
        check(ok2 && sys2.hle_heap.fs.dvd_image() == nullptr && !sys2.hle_heap.fs.dvd_medium(),
              "with a disc it cannot read: boots, the drive empty");
        if (ok2) {
            uint32_t h = 0;
            auto r = sys2.hle_heap.fs.create("\\??\\C:\\xboxdash.xbe", 0, 0x80000000u, 1, 0, h);
            check(r.status == 0 && h, "C: is still the dashboard's folder");
            if (h) sys2.hle_heap.fs.close(h);
            // A blocked relaunch (a title update) with that disc: the
            // dashboard again, the drive empty, not a disc that fails.
            const systems::xbox::RelaunchPlan bplan = systems::xbox::plan_relaunch(
                relaunch_request("\\Device\\Harddisk0\\Partition1\\TDATA\\58540001\\$u\\default.xbe", 0x58540001u),
                sys2.hle_heap.fs, cfg);
            check(bplan.ok && bplan.blocked && bplan.cfg.xbe_path == cfg.xbe_path &&
                      launch_path(bplan) == "\\Device\\CdRom0;xboxdash.xbe",
                  "a blocked relaunch with a disc it cannot read: the dashboard again");
            systems::xbox::XboxSystem sys5;
            check(bplan.ok && systems::xbox::boot_hle(sys5, bplan.cfg) && !sys5.hle_heap.fs.dvd_medium(),
                  "which boots, the drive empty");
        }
    }
    fs::remove_all(dir);
    std::printf("test_hle_xiso: %s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
