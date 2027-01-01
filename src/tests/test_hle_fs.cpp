// test_hle_fs.cpp — unit tests for the HLE kernel's host-backed file system
// (src/systems/microsoft/xbox/hle/hle_fs.hpp): name resolution, create dispositions, file I/O,
// directory enumeration, raw partitions and the title media's tray.
#include "systems/microsoft/xbox/hle/hle_fs.hpp"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fsys = std::filesystem;
using namespace xbe;
using namespace xbe::fs_status;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

constexpr uint32_t GENERIC_READ  = 0x80000000u;
constexpr uint32_t GENERIC_WRITE = 0x40000000u;
constexpr uint32_t FILE_DIRECTORY_FILE  = 0x00000001;
constexpr uint32_t FILE_DELETE_ON_CLOSE = 0x00001000;
enum { SUPERSEDE, OPEN, CREATE, OPEN_IF, OVERWRITE, OVERWRITE_IF };

static void write_host(const fsys::path& p, const std::string& data) {
    fsys::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << data;
}

static std::string read_all(HleFs& fs, uint32_t h) {
    std::string out;
    uint8_t buf[64];
    uint32_t done = 0;
    while (fs.read(h, buf, sizeof(buf), -1, done) == SUCCESS && done) out.append((char*)buf, done);
    return out;
}

static void test_resolution(HleFs& fs, const fsys::path& dvd) {
    printf("=== resolution ===\n");
    auto r = fs.resolve("D:\\Media\\FONT.XPR");
    CHECK(r.device >= 0);
    CHECK(r.host == (dvd / "media" / "Font.xpr").string() ||
          fsys::equivalent(r.host, dvd / "media" / "Font.xpr"));
    // XAPI opens DOS paths relative to ObDosDevicesDirectory() = (HANDLE)-3.
    auto r2 = fs.resolve("d:\\media\\font.xpr", 0xFFFFFFFDu);
    // (A case-insensitive host may keep the guest's spelling.)
    CHECK(r2.device == r.device && (r2.host == r.host || fsys::equivalent(r2.host, r.host)));
    // Links to directories inside a device (XAPI's T: drive).
    fs.create_link("\\??\\T:", "\\Device\\Harddisk0\\Partition1\\TDATA\\4d530004");
    auto t = fs.resolve("T:\\save.dat");
    CHECK(t.host.find("Partition1/TDATA/4d530004/save.dat") != std::string::npos);
    CHECK(fs.delete_link("\\??\\t:"));
    CHECK(fs.resolve("T:\\save.dat").device < 0);
    // Volume opens.
    CHECK(fs.resolve("\\Device\\Harddisk0\\Partition5").volume);
    CHECK(fs.resolve("\\Device\\Harddisk0\\Partition0").volume);
    CHECK(fs.resolve("\\Device\\Nope\\x").device < 0);
}

static void test_media_read_only(HleFs& fs) {
    printf("=== title media is read-only ===\n");
    uint32_t h = 0;
    auto o = fs.create("D:\\media\\font.xpr", 0, GENERIC_READ, OPEN, 0, h);
    CHECK(o.status == SUCCESS && o.information == 1 /*FILE_OPENED*/);
    CHECK(read_all(fs, h) == "font-data");
    uint32_t done = 0;
    CHECK(fs.write(h, (const uint8_t*)"x", 1, 0, done) == MEDIA_WRITE_PROTECTED);
    fs.close(h);
    o = fs.create("D:\\new.txt", 0, GENERIC_WRITE, CREATE, 0, h);
    CHECK(o.status == MEDIA_WRITE_PROTECTED);
    CHECK(fs.remove_path("D:\\media\\font.xpr", 0) == MEDIA_WRITE_PROTECTED);
}

static void test_duplicate_handle(HleFs& fs) {
    printf("=== duplicated handles share the file ===\n");
    uint32_t h = 0;
    CHECK(fs.create("D:\\media\\font.xpr", 0, GENERIC_READ, OPEN, 0, h).status == SUCCESS);
    uint32_t d = fs.duplicate(h);
    CHECK(d != 0 && d != h);
    CHECK(fs.duplicate(0x1234) == 0);
    uint8_t buf[4] = {};
    uint32_t done = 0;
    CHECK(fs.read(h, buf, 4, 0, done) == SUCCESS && done == 4);
    CHECK(fs.get(d)->pos == 4);                 // one file object, one position
    fs.close(h);                                // the copy stays usable
    CHECK(fs.get(h) == nullptr);
    CHECK(fs.read(d, buf, 4, -1, done) == SUCCESS && done == 4 && memcmp(buf, "-dat", 4) == 0);
    fs.close(d);
    CHECK(fs.get(d) == nullptr);
}

static void test_dispositions_and_io(HleFs& fs) {
    printf("=== dispositions and file I/O ===\n");
    // E: starts with a retail disk's folders (CACHE: Xbox Live titles).
    uint32_t h = 0;
    for (const char* d : { "CACHE", "TDATA", "UDATA" }) {
        CHECK(fs.create(std::string("\\Device\\Harddisk0\\Partition1\\") + d, 0, GENERIC_READ, OPEN,
                        FILE_DIRECTORY_FILE, h).status == SUCCESS);
        fs.close(h);
    }
    // No device: a name missing from an object directory is a missing name,
    // one under a missing component a missing path (GTA III: "x.dds").
    CHECK(fs.create("simpletree_leavesc256.dds", 0, GENERIC_READ, OPEN, 0, h).status == OBJECT_NAME_NOT_FOUND);
    CHECK(fs.create("x.dds", 0xFFFFFFFDu, GENERIC_READ, OPEN, 0, h).status == OBJECT_NAME_NOT_FOUND);
    CHECK(fs.create("\\Device\\Nothing", 0, GENERIC_READ, OPEN, 0, h).status == OBJECT_NAME_NOT_FOUND);
    CHECK(fs.create("\\??\\Q:\\x.dds", 0, GENERIC_READ, OPEN, 0, h).status == OBJECT_PATH_NOT_FOUND);
    const char* dir = "\\Device\\Harddisk0\\Partition1\\TDATA\\4d530004";
    CHECK(fs.create(dir, 0, GENERIC_READ, OPEN, FILE_DIRECTORY_FILE, h).status == OBJECT_NAME_NOT_FOUND);
    auto o = fs.create(dir, 0, GENERIC_READ, OPEN_IF, FILE_DIRECTORY_FILE, h);
    CHECK(o.status == SUCCESS && o.information == 2 /*FILE_CREATED*/);
    fs.close(h);
    o = fs.create(dir, 0, GENERIC_READ, OPEN_IF, FILE_DIRECTORY_FILE, h);
    CHECK(o.status == SUCCESS && o.information == 1);
    fs.close(h);

    std::string file = std::string(dir) + "\\game.sav";
    CHECK(fs.create(std::string(dir) + "\\missing\\x.sav", 0, GENERIC_WRITE, CREATE, 0, h).status == OBJECT_PATH_NOT_FOUND);
    o = fs.create(file, 0, GENERIC_READ | GENERIC_WRITE, CREATE, 0, h);
    CHECK(o.status == SUCCESS && o.information == 2);
    uint32_t done = 0;
    CHECK(fs.write(h, (const uint8_t*)"hello", 5, -1, done) == SUCCESS && done == 5);
    CHECK(fs.write(h, (const uint8_t*)"XY", 2, 1, done) == SUCCESS);       // explicit offset
    CHECK(fs.get(h)->pos == 3);
    uint8_t buf[16] = {};
    CHECK(fs.read(h, buf, sizeof(buf), 0, done) == SUCCESS && done == 5 && memcmp(buf, "hXYlo", 5) == 0);
    CHECK(fs.read(h, buf, sizeof(buf), -1, done) == END_OF_FILE && done == 0);
    CHECK(fs.file_size(*fs.get(h)) == 5);
    CHECK(fs.set_end_of_file(*fs.get(h), 2) == SUCCESS);
    CHECK(fs.file_size(*fs.get(h)) == 2);
    fs.close(h);

    CHECK(fs.create(file, 0, GENERIC_WRITE, CREATE, 0, h).status == OBJECT_NAME_COLLISION);
    o = fs.create(file, 0, GENERIC_WRITE, OVERWRITE, 0, h);
    CHECK(o.status == SUCCESS && o.information == 3 /*FILE_OVERWRITTEN*/);
    CHECK(fs.file_size(*fs.get(h)) == 0);
    // Rename within the partition, then delete on close.
    CHECK(fs.rename(*fs.get(h), std::string(dir) + "\\renamed.sav", 0, false) == SUCCESS);
    fs.get(h)->delete_on_close = true;
    fs.close(h);
    CHECK(fs.create(std::string(dir) + "\\renamed.sav", 0, GENERIC_READ, OPEN, 0, h).status == OBJECT_NAME_NOT_FOUND);
    CHECK(fs.create(file, 0, GENERIC_READ, OPEN, 0, h).status == OBJECT_NAME_NOT_FOUND);

    // FILE_DELETE_ON_CLOSE and directory deletion.
    o = fs.create(std::string(dir) + "\\tmp.bin", 0, GENERIC_WRITE, CREATE, FILE_DELETE_ON_CLOSE, h);
    CHECK(o.status == SUCCESS);
    fs.close(h);
    CHECK(fs.remove_path(std::string(dir) + "\\tmp.bin", 0) == OBJECT_NAME_NOT_FOUND);
    o = fs.create(std::string(dir) + "\\keep.bin", 0, GENERIC_WRITE, CREATE, 0, h);
    fs.close(h);
    CHECK(fs.remove_path(dir, 0) == DIRECTORY_NOT_EMPTY);
    CHECK(fs.remove_path(std::string(dir) + "\\keep.bin", 0) == SUCCESS);
    CHECK(fs.remove_path(dir, 0) == SUCCESS);
}

// Knights' Apprentice reads 3 bytes past the end of a 77-byte file: the read
// returns the 77 bytes with SUCCESS and leaves the rest of the buffer as it
// was; a read starting at the end gets END_OF_FILE.  (What the retail kernel
// leaves in those bytes on a non-cached, sector-sized read is not measured.)
static void test_read_past_eof(HleFs& fs, const fsys::path& dvd) {
    printf("=== read past the end of a file ===\n");
    write_host(dvd / "eof77.bin", std::string(77, 'k'));
    uint32_t h = 0, done = 0;
    CHECK(fs.create("D:\\eof77.bin", 0, GENERIC_READ, OPEN, 0, h).status == SUCCESS);
    uint8_t buf[80];
    memset(buf, 0xEE, sizeof buf);
    CHECK(fs.read(h, buf, 80, 0, done) == SUCCESS && done == 77);
    CHECK(buf[76] == 'k' && buf[77] == 0xEE && buf[78] == 0xEE && buf[79] == 0xEE);
    CHECK(fs.get(h)->pos == 77);
    CHECK(fs.read(h, buf, 3, -1, done) == END_OF_FILE && done == 0);
    CHECK(fs.read(h, buf, 3, 76, done) == SUCCESS && done == 1);
    fs.close(h);
}

static void test_directory_enumeration(HleFs& fs, const fsys::path& hdd) {
    printf("=== directory enumeration ===\n");
    uint32_t h = 0;
    fs.create_link("\\??\\Z:", "\\Device\\Harddisk0\\Partition5");
    for (const char* n : { "Z:\\cache001.map", "Z:\\cache000.map", "Z:\\readme.txt" }) {
        CHECK(fs.create(n, 0, GENERIC_WRITE, CREATE, 0, h).status == SUCCESS);
        fs.close(h);
    }
    CHECK(fs.create("Z:\\", 0, GENERIC_READ, OPEN, FILE_DIRECTORY_FILE, h).status == SUCCESS);
    HleFs::Handle* d = fs.get(h);
    CHECK(d && d->dir);
    std::string name;
    HleFs::Stat st;
    // Entries created in this session come in creation order (FATX slot order)
    CHECK(fs.next_dir_entry(*d, "*.MAP", false, name, st) && name == "cache001.map");
    CHECK(fs.next_dir_entry(*d, "", false, name, st) && name == "cache000.map");
    CHECK(!fs.next_dir_entry(*d, "", false, name, st));
    CHECK(fs.next_dir_entry(*d, "*", true, name, st) && name == "cache001.map");   // restart
    fs.close(h);

    // Entries already on the host come first, in case-insensitive name order:
    // "XboxLive" before "XGame" (byte order would put 'G' before 'b'), "Z_"
    // after "ZZ" (upper-case comparison).
    fs.create_link("\\??\\Y:", "\\Device\\Harddisk0\\Partition3");
    for (const char* n : { "XGame.int", "XboxLive.int", "Z_.int", "ZZ.int" }) write_host(hdd / "Partition3" / n, "x");
    CHECK(fs.create("Y:\\", 0, GENERIC_READ, OPEN, FILE_DIRECTORY_FILE, h).status == SUCCESS);
    d = fs.get(h);
    std::string order;
    for (bool first = true; d && fs.next_dir_entry(*d, "*.int", first, name, st); first = false) order += name + " ";
    CHECK(order == "XboxLive.int XGame.int ZZ.int Z_.int ");
    fs.close(h);

    // A new entry takes the slot of one deleted in the same directory (the
    // lowest such slot), else comes last; a move to another directory frees
    // its slot and takes a new one there (FATX on the retail kernel).
    for (const char* n : { "Y:\\m.t", "Y:\\Z.t", "Y:\\a.t", "Y:\\B.t" }) {
        CHECK(fs.create(n, 0, GENERIC_WRITE, CREATE, 0, h).status == SUCCESS);
        fs.close(h);
    }
    CHECK(fs.remove_path("Y:\\Z.t", 0) == SUCCESS);
    CHECK(fs.remove_path("Y:\\m.t", 0) == SUCCESS);
    for (const char* n : { "Y:\\c.t", "Y:\\y.t", "Y:\\d.t" }) {
        CHECK(fs.create(n, 0, GENERIC_WRITE, CREATE, 0, h).status == SUCCESS);
        fs.close(h);
    }
    auto list_t = [&](const char* dir) {
        std::string s;
        CHECK(fs.create(dir, 0, GENERIC_READ, OPEN, FILE_DIRECTORY_FILE, h).status == SUCCESS);
        d = fs.get(h);
        for (bool first = true; d && fs.next_dir_entry(*d, "*.t", first, name, st); first = false) s += name + " ";
        fs.close(h);
        return s;
    };
    CHECK(list_t("Y:\\") == "c.t y.t a.t B.t d.t ");
    CHECK(fs.create("Y:\\sub", 0, GENERIC_WRITE, CREATE, FILE_DIRECTORY_FILE, h).status == SUCCESS);
    fs.close(h);
    CHECK(fs.create("Y:\\sub\\e.t", 0, GENERIC_WRITE, CREATE, 0, h).status == SUCCESS);
    fs.close(h);
    CHECK(fs.create("Y:\\a.t", 0, GENERIC_READ | GENERIC_WRITE, OPEN, 0, h).status == SUCCESS);
    CHECK(fs.rename(*fs.get(h), "Y:\\sub\\a.t", 0, false) == SUCCESS);
    fs.close(h);
    CHECK(list_t("Y:\\sub") == "e.t a.t ");
    CHECK(fs.create("Y:\\f.t", 0, GENERIC_WRITE, CREATE, 0, h).status == SUCCESS);
    fs.close(h);
    CHECK(list_t("Y:\\") == "c.t y.t f.t B.t d.t ");

    CHECK(HleFs::wildcard_match("*.*", "anything"));
    CHECK(HleFs::wildcard_match("cache0??.map", "CACHE012.MAP"));
    CHECK(!HleFs::wildcard_match("cache0??.map", "cache0123.map"));
    CHECK(HleFs::wildcard_match("*save*", "my_SAVE_1"));
    CHECK(!HleFs::wildcard_match("*.xbe", "default.xbx"));
    // A '.' followed only by '*' also matches the end of the name (50 Cent:
    // Bulletproof finds its save "~P49E71C1B" with "~*.*").
    CHECK(HleFs::wildcard_match("~*.*", "~P49E71C1B"));
    CHECK(HleFs::wildcard_match("~*.*", "~a.b"));
    CHECK(HleFs::wildcard_match("save.*", "SAVE"));
    CHECK(!HleFs::wildcard_match("~*.*", "P49E71C1B"));
    CHECK(!HleFs::wildcard_match("*.x*", "nodot"));
}

static void test_raw_partitions(HleFs& fs, const fsys::path& hdd, const fsys::path& dvd) {
    printf("=== raw partitions ===\n");
    uint32_t h = 0, done = 0;
    // A FATX boot sector written to a cache partition formats it.
    CHECK(fs.create("\\Device\\Harddisk0\\Partition5", 0, GENERIC_READ | GENERIC_WRITE, OPEN, 0, h).status == SUCCESS);
    CHECK(fs.get(h)->volume);
    uint8_t sector[512] = {};
    CHECK(fs.read(h, sector, 512, 0x1000, done) == SUCCESS && done == 512 && sector[0] == 0);
    CHECK(fs.cluster_sectors(5) == 32);           // 16 KB until formatted otherwise
    memcpy(sector, "FATX", 4);
    uint32_t spc = 64;                              // 32 KB clusters (XBE init flags)
    memcpy(sector + 8, &spc, 4);
    CHECK(fs.write(h, sector, 512, 0, done) == SUCCESS);
    CHECK(fsys::is_empty(hdd / "Partition5"));
    CHECK(fs.cluster_sectors(5) == 64);
    uint8_t back[8] = {};
    CHECK(fs.read(h, back, 8, 0, done) == SUCCESS && memcmp(back, "FATX", 4) == 0);
    fs.close(h);

    // Partition0 (the cache partition table) persists across sessions.
    CHECK(fs.create("\\Device\\Harddisk0\\Partition0", 0, GENERIC_READ | GENERIC_WRITE, OPEN, 0, h).status == SUCCESS);
    uint32_t sig = 0x97315286u;
    CHECK(fs.write(h, (const uint8_t*)&sig, 4, 0x800, done) == SUCCESS);
    fs.close(h);
    HleFs fs2;
    fs2.configure(dvd.string(), hdd.string());
    CHECK(fs2.create("\\Device\\Harddisk0\\partition0", 0, GENERIC_READ, OPEN, 0, h).status == SUCCESS);
    uint32_t got = 0;
    CHECK(fs2.read(h, (uint8_t*)&got, 4, 0x800, done) == SUCCESS && got == sig);
    fs2.close(h);
    CHECK(fs2.cluster_sectors(5) == 64);           // the format persists

    auto g = HleFs::partition_geometry(5);
    CHECK(g.start == 0x5DC80000ull && g.length == 0x2EE00000ull);
}

// The files a title creates or changes carry its system time, never the
// host's (two runs of Halo parted where it read back the times of files it
// had written), and a time converts the same way at every read.
static void test_guest_file_times(HleFs& fs, const fsys::path& dvd) {
    printf("File times: the guest's clock for its files, stable conversion\n");
    uint64_t now = 0x01C0'0000'0000'0000ull;   // a FILETIME (100 ns since 1601)
    fs.guest_now = [&now] { return now; };
    uint32_t h = 0;
    CHECK(fs.create("Z:\\times.bin", 0, GENERIC_READ | GENERIC_WRITE, CREATE, 0, h).status == SUCCESS);
    CHECK(fs.stat_handle(*fs.get(h)).mtime == now);
    // What the host records for the file does not matter (Windows reports
    // an open file's time late, from its directory entry).
    std::error_code ec;
    fsys::last_write_time(fs.get(h)->host, fsys::file_time_type::clock::now() - std::chrono::hours(48), ec);
    CHECK(!ec && fs.stat_handle(*fs.get(h)).mtime == now);
    now += 12'345'678;                         // 1.23 s later
    uint32_t done = 0;
    CHECK(fs.write(h, (const uint8_t*)"x", 1, -1, done) == SUCCESS && done == 1);
    CHECK(fs.stat_handle(*fs.get(h)).mtime == now);
    now += 10'000'000;
    CHECK(fs.set_end_of_file(*fs.get(h), 0) == SUCCESS);
    CHECK(fs.stat_handle(*fs.get(h)).mtime == now);
    fs.close(h);
    CHECK(fs.create("Z:\\times_dir", 0, GENERIC_READ, CREATE, FILE_DIRECTORY_FILE, h).status == SUCCESS);
    CHECK(fs.stat_handle(*fs.get(h)).mtime == now);
    fs.close(h);
    fs.guest_now = nullptr;
    // A file the title did not write (media): the same time at every read.
    CHECK(fs.create("D:\\media\\font.xpr", 0, GENERIC_READ, OPEN, 0, h).status == SUCCESS);
    const uint64_t t = fs.stat_handle(*fs.get(h)).mtime;
    bool same = true;
    for (int i = 0; i < 1000; ++i) same &= fs.stat_handle(*fs.get(h)).mtime == t;
    CHECK(same && t != 0);
    fs.close(h);
    (void)dvd;
}

static void test_dvd_tray(HleFs& fs, const fsys::path& dvd, const fsys::path& dvd2) {
    printf("=== the title media's tray and disc changes ===\n");
    uint32_t h = 0, h2 = 0;
    CHECK(fs.dvd_ready());
    CHECK(fs.create("D:\\media\\font.xpr", 0, GENERIC_READ, OPEN, 0, h).status == SUCCESS);
    uint8_t buf[4] = {};
    uint32_t done = 0;
    // Tray open: no medium for opens and reads.
    fs.set_dvd_tray(true);
    CHECK(!fs.dvd_ready() && fs.dvd_medium());
    CHECK(fs.create("D:\\default.xbe", 0, GENERIC_READ, OPEN, 0, h2).status == NO_MEDIA_IN_DEVICE && h2 == 0);
    CHECK(fs.read(h, buf, 4, 0, done) == NO_MEDIA_IN_DEVICE);
    // The same disc back: its files read on.
    fs.set_dvd_tray(false);
    CHECK(fs.read(h, buf, 4, 0, done) == SUCCESS && done == 4 && memcmp(buf, "font", 4) == 0);
    // Taken out: closed without a disc, still no medium.
    fs.set_dvd_tray(true);
    fs.set_dvd_none();
    fs.set_dvd_tray(false);
    CHECK(!fs.dvd_medium() && !fs.dvd_ready());
    CHECK(fs.create("D:\\default.xbe", 0, GENERIC_READ, OPEN, 0, h2).status == NO_MEDIA_IN_DEVICE);
    // Another disc: new opens see it, files of the old one are invalid.
    fs.set_dvd_tray(true);
    fs.set_dvd_dir(dvd2.string());
    fs.set_dvd_tray(false);
    CHECK(fs.dvd_ready());
    CHECK(fs.read(h, buf, 4, 0, done) == FILE_INVALID);
    CHECK(fs.create("D:\\default.xbe", 0, GENERIC_READ, OPEN, 0, h2).status == SUCCESS);
    CHECK(read_all(fs, h2) == "DISC2");
    fs.close(h2);
    fs.close(h);
    // set_dvd_image(nullptr) takes the disc out too; the first disc back.
    fs.set_dvd_image(nullptr);
    CHECK(!fs.dvd_medium());
    fs.set_dvd_dir(dvd.string());
    CHECK(fs.create("D:\\default.xbe", 0, GENERIC_READ, OPEN, 0, h2).status == SUCCESS);
    CHECK(read_all(fs, h2) == "XBEH");
    fs.close(h2);
}

// GuestMem over two virtual pages whose RAM is swapped (VA 0x1000 is RAM
// page 2, VA 0x2000 RAM page 1): ranges across VA 0x2000 go page by page.
static uint32_t swap_pages(const void*, uint32_t va) {
    const uint32_t page = va & ~0xFFFu;
    return page == 0x1000 ? va + 0x1000 : page == 0x2000 ? va - 0x1000 : va;
}
// A synchronous unbuffered hard disk read's stand-in place on the disk
// (drive timing) follows the guest's path, not where the host keeps the
// hard disk's folder: the same title's reads seek alike on every host.
static void test_hdd_extent_host_independent(const fsys::path& root) {
    printf("=== hard disk stand-in extents ===\n");
    constexpr uint32_t UNBUFFERED_SYNC = 0x00000008u | 0x00000020u;   // FILE_NO_INTERMEDIATE_BUFFERING, _SYNCHRONOUS_IO_NONALERT
    auto extent = [&](const fsys::path& hdd, const char* name, int64_t off, HleFs::HddExtent& e) {
        HleFs fs;
        fs.configure((root / "dvd").string(), hdd.string());
        uint32_t h = 0;
        if (fs.create(name, 0, GENERIC_READ | GENERIC_WRITE, OVERWRITE_IF, UNBUFFERED_SYNC, h).status != SUCCESS) return false;
        const bool ok = fs.hdd_extent(h, off, 4096, e);
        fs.close(h);
        return ok;
    };
    HleFs::HddExtent a, b, c, d;
    const char* file = "\\Device\\Harddisk0\\Partition1\\TDATA\\Cache.Bin";
    CHECK(extent(root / "hdd_a", file, 8192, a));
    CHECK(extent(root / "some other folder" / "deeper" / "hdd_b", file, 8192, b));
    CHECK(a.lba == b.lba && a.count == b.count && a.count == 8);
    // The guest's spelling does not matter (FATX ignores case); another
    // file or partition lies elsewhere.
    CHECK(extent(root / "hdd_c", "\\Device\\Harddisk0\\Partition1\\tdata\\CACHE.BIN", 8192, c) && c.lba == a.lba);
    CHECK(extent(root / "hdd_d", "\\Device\\Harddisk0\\Partition1\\TDATA\\Other.Bin", 8192, d) && d.lba != a.lba);
}

static void test_guest_mem_scattered() {
    printf("=== GuestMem across scattered pages ===\n");
    std::vector<uint8_t> ram(0x4000);
    const GuestMem m{ram.data(), (uint32_t)ram.size(), swap_pages, nullptr};
    const uint32_t edge = 0x2000;
    CHECK(m.ok(edge - 4, 8) && !m.ok(0x3FFC, 8));
    m.wr32(edge - 2, 0x44332211u);
    CHECK(ram[0x2FFE] == 0x11 && ram[0x2FFF] == 0x22 && ram[0x1000] == 0x33 && ram[0x1001] == 0x44);
    CHECK(m.rd32(edge - 2) == 0x44332211u && m.rd16(edge - 1) == 0x3322);
    char text[] = "across the edge";
    CHECK(m.write(edge - 5, text, sizeof text) && m.cstring(edge - 5) == text);
    // OBJECT_STRING {Length, MaximumLength, Buffer} across the edge.
    m.wr16(edge - 6, 15); m.wr16(edge - 4, 16); m.wr32(edge - 2, edge - 5 + 0x100);
    CHECK(m.write(edge - 5 + 0x100, text, sizeof text) && m.object_string(edge - 6) == text);
    // move: overlapping both ways, as memmove.
    std::string ref(48, '\0');
    for (int i = 0; i < 48; ++i) ref[i] = char('a' + i % 26);
    auto get = [&](uint32_t va, uint32_t n) { std::string s(n, '\0'); CHECK(m.read(va, s.data(), n)); return s; };
    CHECK(m.write(edge - 24, ref.data(), 48));
    CHECK(m.move(edge - 20, edge - 24, 30));
    memmove(&ref[4], &ref[0], 30);
    CHECK(get(edge - 24, 48) == ref);
    CHECK(m.move(edge - 24, edge - 21, 40));
    memmove(&ref[0], &ref[3], 40);
    CHECK(get(edge - 24, 48) == ref);
    CHECK(m.fill(edge - 3, 'z', 6) && get(edge - 4, 8) == ref.substr(20, 1) + "zzzzzz" + ref.substr(27, 1));
    CHECK(!m.move(0x3FF0, edge, 0x20) && !m.write(0x3FFE, text, 4));   // past RAM: nothing
}

int main() {
    fsys::path root = fsys::temp_directory_path() / ("xermu_hle_fs_test_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    fsys::path dvd = root / "dvd", hdd = root / "hdd";
    write_host(dvd / "media" / "Font.xpr", "font-data");
    write_host(dvd / "default.xbe", "XBEH");
    const fsys::path dvd2 = root / "dvd2";
    write_host(dvd2 / "default.xbe", "DISC2");

    {
        test_guest_mem_scattered();
        test_hdd_extent_host_independent(root);
        HleFs fs;
        fs.configure(dvd.string(), hdd.string());
        fs.create_link("\\??\\D:", "\\Device\\CdRom0");
        for (int p = 1; p <= 5; ++p) CHECK(fsys::is_directory(hdd / ("Partition" + std::to_string(p))));
        test_resolution(fs, dvd);
        test_media_read_only(fs);
        test_duplicate_handle(fs);
        test_dispositions_and_io(fs);
        test_read_past_eof(fs, dvd);
        test_directory_enumeration(fs, hdd);
        test_raw_partitions(fs, hdd, dvd);
        test_guest_file_times(fs, dvd);
        test_dvd_tray(fs, dvd, dvd2);
    }
    std::error_code ec;
    fsys::remove_all(root, ec);
    printf(g_failures ? "FAILED (%d)\n" : "PASS\n", g_failures);
    return g_failures ? 1 : 0;
}
