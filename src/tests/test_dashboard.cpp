// test_dashboard.cpp — dashboard versions and the dashboard a hard disk gets
// (media/dashboard.hpp), on synthetic XBE headers: the version pushes before
// the format string (also across the scanner's chunk boundary), the XDK
// fallback, the scan of a folder and pick_dashboard; the install into a
// FATX volume and a host folder (FatxVolume), never over a dashboard.
#include "systems/microsoft/xbox/media/dashboard.hpp"
#include "systems/microsoft/xbox/fatx_volume.hpp"
#include "systems/microsoft/xbox/hdd_layout.hpp"
#include "vfs/vfs.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { printf("  FAIL line %d: %s\n", __LINE__, #c); ++g_fail; } } while (0)

namespace media = systems::xbox::media;
namespace fs = std::filesystem;
using xb_part = systems::xbox::HddPartition;

static void put32(std::vector<uint8_t>& v, size_t off, uint32_t x) { memcpy(&v[off], &x, 4); }

// An XBE of `size` bytes: base 0x10000, the certificate (title FFFE0000),
// one section mapping file 0x1000.. at VA 0x11000, the XBOXKRNL library
// entry of build `xdk`; with `build`, the format string at file 0x1100 and
// GetXdashVersion's pushes (1.00.<build>.01) at file `code`.
static std::vector<uint8_t> make_xbe(size_t size, uint16_t xdk, uint16_t build, size_t code, bool imm8 = false) {
    constexpr uint32_t BASE = 0x10000;
    std::vector<uint8_t> x(size, 0xCC);
    memcpy(&x[0], "XBEH", 4);
    put32(x, 0x104, BASE);
    put32(x, 0x118, BASE + 0x200);           // certificate
    put32(x, 0x11C, 1);                      // sections
    put32(x, 0x120, BASE + 0x300);
    put32(x, 0x168, BASE + 0x400);           // kernel library version
    put32(x, 0x200 + 0x08, 0xFFFE0000u);
    put32(x, 0x200 + 0xAC, 0);
    put32(x, 0x300 + 4, 0x11000);            // VA
    put32(x, 0x300 + 12, 0x1000);            // raw address
    put32(x, 0x300 + 16, uint32_t(size - 0x1000));
    memcpy(&x[0x400], "XBOXKRNL", 8);
    x[0x400 + 8] = 1;
    x[0x400 + 12] = uint8_t(xdk);
    x[0x400 + 13] = uint8_t(xdk >> 8);
    if (build) {
        static const char16_t fmt[] = u"%d.%02d.%d.%02d";
        memcpy(&x[0x1100], fmt, sizeof fmt);
        // A decoy first: GetROMVersion pushes registers before the format.
        const uint8_t decoy[] = {0x51, 0x50, 0x68, 0x00, 0x11, 0x01, 0x00};
        memcpy(&x[code - 0x40], decoy, sizeof decoy);
        std::vector<uint8_t> c;
        if (imm8) c = {0x6A, 0x01, 0x6A, uint8_t(build), 0x6A, 0x00, 0x6A, 0x01};
        else c = {0x6A, 0x01, 0x68, uint8_t(build), uint8_t(build >> 8), 0, 0, 0x6A, 0x00, 0x6A, 0x01};
        const uint8_t push_fmt[] = {0x68, 0x00, 0x11, 0x01, 0x00};
        c.insert(c.end(), push_fmt, push_fmt + 5);
        memcpy(&x[code], c.data(), c.size());
    }
    return x;
}

struct MemFile : vfs::File {
    std::vector<uint8_t> v;
    uint64_t size() const override { return v.size(); }
    size_t read(uint64_t off, void* buf, size_t len) const override {
        if (off >= v.size()) return 0;
        const size_t n = std::min<size_t>(len, size_t(v.size() - off));
        memcpy(buf, &v[size_t(off)], n);
        return n;
    }
};

static media::DashboardVersion version_of(const std::vector<uint8_t>& x, bool& ok) {
    MemFile f;
    f.v = x;
    media::DashboardVersion v;
    ok = media::dashboard_version(f, v);
    return v;
}

static void write(const fs::path& p, const std::vector<uint8_t>& v) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(v.data()), std::streamsize(v.size()));
}

int main(int argc, char** argv) {
    if (argc > 1) {   // test_dashboard <source>...: list the dashboards found there
        const std::vector<media::FoundDashboard> found = media::find_dashboards(std::vector<std::string>(argv + 1, argv + argc));
        for (const media::FoundDashboard& d : found)
            printf("%-10s certificate version %u, XDK %u: %s\n", media::dashboard_label(d.version).c_str(),
                   d.version.cert_version, d.version.xdk_build, d.xbe.c_str());
        return found.empty() ? 1 : 0;
    }
    bool ok;
    printf("version pushes before the format string\n");
    media::DashboardVersion v = version_of(make_xbe(0x8000, 3944, 4034, 0x3000), ok);
    CHECK(ok && v.major == 1 && v.minor == 0 && v.build == 4034 && v.qfe == 1);
    CHECK(v.xdk_build == 3944 && v.title_id == 0xFFFE0000u && v.cert_version == 0);
    CHECK(v.number() == 4034 && media::dashboard_label(v) == "4034");

    printf("pushes across the scanner's 64 KiB chunk boundary\n");
    for (size_t at = 0x10000 - 16; at <= 0x10000 + 2; ++at) {
        v = version_of(make_xbe(0x20000, 3944, 4627, at), ok);
        CHECK(ok && v.build == 4627);
    }
    printf("a build pushed as imm8\n");
    v = version_of(make_xbe(0x8000, 3944, 100, 0x3000, true), ok);
    CHECK(ok && v.build == 100 && v.qfe == 1);

    printf("no version in the code: the XDK build\n");
    v = version_of(make_xbe(0x8000, 4400, 0, 0), ok);
    CHECK(ok && v.build == 0 && v.number() == 4400 && media::dashboard_label(v) == "XDK 4400");
    std::vector<uint8_t> bad = make_xbe(0x2000, 3944, 0, 0);
    memcpy(&bad[0], "MZ\0\0", 4);
    version_of(bad, ok);
    CHECK(!ok);

    printf("a folder scan and pick_dashboard\n");
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) /
        ("xermu-dash-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    write(dir / "a" / "xboxdash.xbe", make_xbe(0x8000, 3944, 4034, 0x3000));
    write(dir / "b" / "sub" / "XBOXDASH.XBE", make_xbe(0x8000, 3944, 4627, 0x3000));
    write(dir / "c" / "default.xbe", make_xbe(0x8000, 3944, 5960, 0x3000));   // not a dashboard
    write(dir / "d" / "xboxdash.xbe", {'M', 'Z'});                             // not an XBE
    const std::string a = vfs::u8str(dir / "a" / "xboxdash.xbe");
    const std::vector<media::FoundDashboard> found =
        media::find_dashboards({vfs::u8str(dir), a, vfs::u8str(dir / "missing")});
    CHECK(found.size() == 2);   // the second source repeats a found one
    if (found.size() == 2) {
        CHECK(found[0].xbe == a && found[0].version.build == 4034 && found[0].source == 0);
        CHECK(found[1].version.build == 4627);
    }
    CHECK(media::pick_dashboard(found, "", 0) == 1);                 // the highest
    CHECK(media::pick_dashboard(found, a, 0x4D530004u) == 0);        // the chosen one
    CHECK(media::pick_dashboard(found, "/gone/xboxdash.xbe", 0) == 1);
    CHECK(media::pick_dashboard({}, a, 0) == -1);

    printf("install into a FATX system partition (a generated disk's table)\n");
    write(dir / "a" / "Audio" / "Main" / "beep.wav", std::vector<uint8_t>(40000, 0x5A));
    write(dir / "a" / "xboxdash.pdb", {1, 2, 3});                                  // left out
    for (int i = 0; i < 300; ++i) write(dir / "a" / "many" / ("f" + std::to_string(i)), {uint8_t(i)});   // a folder over one cluster
    const xb_part g = {4096, 32u << 20};
    std::vector<uint8_t> disk(size_t(g.start + g.length));
    memcpy(&disk[0], "****PARTINFO****", 16);
    const uint32_t lba = uint32_t(g.start / 512), sectors = uint32_t(g.length / 512);
    memcpy(&disk[48 + 32 + 20], &lba, 4);
    memcpy(&disk[48 + 32 + 24], &sectors, 4);
    CHECK(systems::xbox::disk_partition(disk.data(), disk.size(), 2).start == g.start);
    uint8_t* part = &disk[size_t(g.start)];
    const uint32_t sb[4] = {0x58544146u, 2, 32, 1};
    memcpy(part, sb, sizeof sb);
    const uint16_t head[2] = {0xFFF8, 0xFFFF};
    memcpy(part + 0x1000, head, sizeof head);
    const uint64_t clusters = (g.length - 0x1000) / 16384, fat_bytes = (clusters * 2 + 0xFFF) & ~0xFFFull;
    memset(part + 0x1000 + fat_bytes, 0xFF, 16384);
    std::string msg = media::provide_dashboard({vfs::u8str(dir / "a")}, "", 0, disk.data(), disk.size());
    CHECK(msg.find("installed version 4034") != std::string::npos);
    systems::xbox::FatxVolume vol;
    CHECK(vol.open(part, g.length));
    const uint8_t* xbe_e = vol.find(vol.ROOT, "XBOXDASH.XBE");
    CHECK(xbe_e && !vol.find(vol.ROOT, "xboxdash.pdb"));
    uint32_t audio = 0, main_dir = 0, many = 0;
    if (const uint8_t* e = vol.find(vol.ROOT, "Audio")) audio = vol.first_cluster(e);
    if (const uint8_t* e = audio ? vol.find(audio, "Main") : nullptr) main_dir = vol.first_cluster(e);
    const uint8_t* wav = main_dir ? vol.find(main_dir, "beep.wav") : nullptr;
    CHECK(wav != nullptr);
    if (wav) {
        uint32_t c, size;
        memcpy(&c, wav + 44, 4);
        memcpy(&size, wav + 48, 4);
        const uint8_t* data = part + 0x1000 + fat_bytes + uint64_t(c - 1) * 16384;
        CHECK(size == 40000 && data[0] == 0x5A && data[39999] == 0x5A);
    }
    if (const uint8_t* e = vol.find(vol.ROOT, "many")) many = vol.first_cluster(e);
    CHECK(many && vol.find(many, "f0") && vol.find(many, "f299"));
    printf("a dashboard there stays\n");
    CHECK(media::provide_dashboard({vfs::u8str(dir / "b")}, "", 0, disk.data(), disk.size()).empty());
    CHECK(vol.find(vol.ROOT, "xboxdash.xbe") == xbe_e);

    printf("install into a host folder, and no sources\n");
    const std::string c_drive = vfs::u8str(dir / "c_drive");
    msg = media::provide_dashboard({vfs::u8str(dir / "b")}, "", 0, c_drive);
    CHECK(msg.find("installed version 4627") != std::string::npos);
    CHECK(fs::file_size(dir / "c_drive" / "XBOXDASH.XBE", ec) == 0x8000);   // the picked XBE's folder is the root
    CHECK(media::provide_dashboard({vfs::u8str(dir / "a")}, "", 0, c_drive).empty());   // there, in any case
    CHECK(media::provide_dashboard({}, "", 0, vfs::u8str(dir / "empty")).find("--dashboard") != std::string::npos);
    fs::remove_all(dir, ec);

    printf(g_fail ? "FAILED (%d)\n" : "all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
