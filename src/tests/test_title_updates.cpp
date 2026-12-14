// test_title_updates.cpp — title update policy (src/systems/microsoft/xbox/hle/title_updates.hpp):
// setting parsing, the hidden TDATA\<id>\$u directories of the HLE file
// system, and relaunch redirection (src/systems/microsoft/xbox/hle/relaunch.hpp).
#include "systems/microsoft/xbox/hle/relaunch.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace fsys = std::filesystem;
using namespace xbe;
using namespace xbe::fs_status;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

enum { SUPERSEDE, OPEN, CREATE, OPEN_IF, OVERWRITE, OVERWRITE_IF };
constexpr uint32_t X_GENERIC_READ  = 0x80000000u;
constexpr uint32_t X_GENERIC_WRITE = 0x40000000u;
constexpr uint32_t X_FILE_DIRECTORY_FILE = 0x00000001;

static void write_host(const fsys::path& p, const std::string& data) {
    fsys::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << data;
}

// A minimal XBE: the header fields xbe_file_title_id reads.
static void write_xbe(const fsys::path& p, uint32_t title_id) {
    std::string img(0x200, '\0');
    memcpy(&img[0], "XBEH", 4);
    const uint32_t base = 0x10000, cert = base + 0x180;
    memcpy(&img[0x104], &base, 4);
    memcpy(&img[0x118], &cert, 4);
    memcpy(&img[0x180 + 8], &title_id, 4);
    write_host(p, img);
}

static void test_parsing() {
    printf("=== parsing ===\n");
    TitleUpdatePolicy p = TitleUpdatePolicy::Allow;
    CHECK(parse_title_update_policy("block", p) && p == TitleUpdatePolicy::Block);
    CHECK(parse_title_update_policy("ALLOW", p) && p == TitleUpdatePolicy::Allow);
    CHECK(parse_title_update_policy("Block", p) && p == TitleUpdatePolicy::Block);
    p = TitleUpdatePolicy::Allow;
    CHECK(!parse_title_update_policy("ask", p) && p == TitleUpdatePolicy::Allow);
    CHECK(!parse_title_update_policy("", p) && !parse_title_update_policy("blocked", p));
    CHECK(!strcmp(title_update_policy_name(TitleUpdatePolicy::Block), "block"));
    CHECK(!strcmp(title_update_policy_name(TitleUpdatePolicy::Allow), "allow"));

    // The environment variable; unset or unknown keeps the fallback.
#ifdef _WIN32
    _putenv_s("XERMU_TITLE_UPDATES", "allow");
#else
    setenv("XERMU_TITLE_UPDATES", "allow", 1);
#endif
    CHECK(title_update_policy_from_env() == TitleUpdatePolicy::Allow);
#ifdef _WIN32
    _putenv_s("XERMU_TITLE_UPDATES", "maybe");
#else
    setenv("XERMU_TITLE_UPDATES", "maybe", 1);
#endif
    CHECK(title_update_policy_from_env() == TitleUpdatePolicy::Block);
    CHECK(title_update_policy_from_env(TitleUpdatePolicy::Allow) == TitleUpdatePolicy::Allow);
#ifdef _WIN32
    _putenv_s("XERMU_TITLE_UPDATES", "");
#else
    unsetenv("XERMU_TITLE_UPDATES");
#endif
    CHECK(title_update_policy_from_env() == TitleUpdatePolicy::Block);
    CHECK(systems::xbox::BootConfig{}.title_updates == TitleUpdatePolicy::Block);
}

static void test_paths() {
    printf("=== update paths ===\n");
    CHECK(is_title_update_rel_path("TDATA\\4D4A000C\\$u"));
    CHECK(is_title_update_rel_path("\\tdata\\4d4a000c\\$U\\default.xbe"));
    CHECK(is_title_update_rel_path("TDATA/4d4a000c/$u/contentmeta.xbx"));
    CHECK(!is_title_update_rel_path("TDATA\\4D4A000C"));
    CHECK(!is_title_update_rel_path("TDATA\\4D4A000C\\$c\\0000000100000001"));   // downloadable content
    CHECK(!is_title_update_rel_path("TDATA\\4D4A000C\\$ux"));
    CHECK(!is_title_update_rel_path("TDATA\\4D4A00\\$u"));
    CHECK(!is_title_update_rel_path("UDATA\\4D4A000C\\$u"));
    CHECK(is_title_update_nt_path("\\Device\\Harddisk0\\Partition1\\TDATA\\4d4a000c\\$u\\default.xbe"));
    CHECK(!is_title_update_nt_path("\\Device\\Harddisk0\\Partition2\\TDATA\\4d4a000c\\$u\\default.xbe"));
    CHECK(!is_title_update_nt_path("\\Device\\CdRom0\\default.xbe"));

    CHECK(launch_path_to_nt("\\Device\\Cdrom0;default.xbe") == "\\Device\\Cdrom0\\default.xbe");
    CHECK(launch_path_to_nt("\\Device\\Cdrom0\\;\\Namco50.xbe") == "\\Device\\Cdrom0\\Namco50.xbe");
    CHECK(launch_path_to_nt("\\Device\\Harddisk0\\Partition1\\TDATA\\4d4a000c\\$u\\update.xbe") ==
          "\\Device\\Harddisk0\\Partition1\\TDATA\\4d4a000c\\$u\\update.xbe");
}

// What the guest sees of T:\$u under each policy.
static void test_hidden_updates(const fsys::path& dvd, const fsys::path& hdd) {
    printf("=== hidden update directory ===\n");
    const fsys::path tdata = hdd / "Partition1" / "TDATA" / "4d4a000c";
    HleFs fs;
    fs.configure(dvd.string(), hdd.string());
    write_host(tdata / "$u" / "contentmeta.xbx", "meta");
    write_xbe(tdata / "$u" / "default.xbe", 0x4D4A000C);
    write_host(tdata / "settings.dat", "title data");
    write_host(hdd / "Partition1" / "UDATA" / "4d4a000c" / "save.dat", "save");
    fs.create_link("\\??\\T:", "\\Device\\Harddisk0\\Partition1\\TDATA\\4d4a000c");
    fs.create_link("\\??\\U:", "\\Device\\Harddisk0\\Partition1\\UDATA\\4d4a000c");
    CHECK(fs.title_update_policy() == TitleUpdatePolicy::Block);   // the default

    uint32_t h = 0;
    // XAPI's start-up check: nothing there.
    CHECK(fs.create("T:\\$u\\contentmeta.xbx", 0, X_GENERIC_READ, OPEN, 0, h).status == OBJECT_PATH_NOT_FOUND);
    CHECK(fs.create("T:\\$U", 0, X_GENERIC_READ, OPEN, X_FILE_DIRECTORY_FILE, h).status == OBJECT_NAME_NOT_FOUND);
    CHECK(fs.create("\\Device\\Harddisk0\\Partition1\\TDATA\\4D4A000C\\$u\\default.xbe", 0, X_GENERIC_READ,
                    OPEN, 0, h).status == OBJECT_PATH_NOT_FOUND);
    // An installer: no room.
    CHECK(fs.create("T:\\$u", 0, X_GENERIC_WRITE, CREATE, X_FILE_DIRECTORY_FILE, h).status == DISK_FULL);
    CHECK(fs.create("T:\\$u\\new.xbe", 0, X_GENERIC_WRITE, OVERWRITE_IF, 0, h).status == DISK_FULL);
    CHECK(fs.create("T:\\$u\\default.xbe", 0, X_GENERIC_WRITE, SUPERSEDE, 0, h).status == DISK_FULL);
    CHECK(fs.remove_path("T:\\$u\\default.xbe", 0) == OBJECT_NAME_NOT_FOUND);
    // A file renamed into it.
    CHECK(fs.create("T:\\staging.bin", 0, X_GENERIC_WRITE, CREATE, 0, h).status == SUCCESS);
    if (HleFs::Handle* f = fs.get(h)) CHECK(fs.rename(*f, "T:\\$u\\staging.bin", 0, true) == DISK_FULL);
    fs.close(h);
    // Enumerating T:\ does not list it; the rest of the title's data is there.
    CHECK(fs.create("T:\\", 0, X_GENERIC_READ, OPEN, X_FILE_DIRECTORY_FILE, h).status == SUCCESS);
    if (HleFs::Handle* d = fs.get(h)) {
        std::string name, names;
        HleFs::Stat st;
        bool restart = true;
        while (fs.next_dir_entry(*d, "*", restart, name, st)) { names += name + ";"; restart = false; }
        CHECK(names.find("$u") == std::string::npos);
        CHECK(names.find("settings.dat") != std::string::npos);
    }
    fs.close(h);
    CHECK(fs.create("T:\\settings.dat", 0, X_GENERIC_READ, OPEN, 0, h).status == SUCCESS);
    fs.close(h);
    CHECK(fs.create("U:\\save.dat", 0, X_GENERIC_READ | X_GENERIC_WRITE, OPEN, 0, h).status == SUCCESS);
    fs.close(h);
    CHECK(fs.title_update_blocks() >= 8);
    // Nothing on the host changed.
    CHECK(fsys::exists(tdata / "$u" / "default.xbe") && fsys::exists(tdata / "$u" / "contentmeta.xbx"));
    CHECK(!fsys::exists(tdata / "$u" / "new.xbe") && !fsys::exists(tdata / "$u" / "staging.bin"));
    CHECK(fsys::exists(hdd / "Partition1" / "UDATA" / "4d4a000c" / "save.dat"));

    // Allow: as a console.
    fs.set_title_update_policy(TitleUpdatePolicy::Allow);
    const uint32_t blocks = fs.title_update_blocks();
    CHECK(fs.create("T:\\$u\\contentmeta.xbx", 0, X_GENERIC_READ, OPEN, 0, h).status == SUCCESS);
    fs.close(h);
    CHECK(fs.create("T:\\$u\\new.xbe", 0, X_GENERIC_WRITE, CREATE, 0, h).status == SUCCESS);
    fs.close(h);
    CHECK(fs.title_update_blocks() == blocks);
    std::error_code ec;
    fsys::remove(tdata / "$u" / "new.xbe", ec);
}

static RelaunchRequest request(const std::string& path, uint32_t title_id) {
    RelaunchRequest rq;
    rq.pending = true;
    rq.routine = 2;
    memcpy(rq.page.data() + LDP_OFF_TITLE_ID, &title_id, 4);
    rq.page[0x400] = 0x5A;   // launch data
    rq.set_launch_path(path);
    return rq;
}

static void test_relaunch(const fsys::path& dvd, const fsys::path& hdd) {
    printf("=== relaunch ===\n");
    const uint32_t tid = 0x4D4A000C;
    const fsys::path tdata = hdd / "Partition1" / "TDATA" / "4d4a000c";
    write_xbe(dvd / "default.xbe", tid);
    write_xbe(dvd / "Other.xbe", tid);
    write_xbe(tdata / "$u" / "default.xbe", tid);
    write_xbe(tdata / "$u" / "update.xbe", tid);
    write_xbe(hdd / "Partition1" / "games" / "same.xbe", tid);
    write_xbe(hdd / "Partition1" / "games" / "other.xbe", 0x41540004);

    HleFs fs;
    fs.configure(dvd.string(), hdd.string());
    fs.create_link("\\??\\D:", "\\Device\\CdRom0");
    fs.create_link("\\??\\T:", "\\Device\\Harddisk0\\Partition1\\TDATA\\4d4a000c");
    systems::xbox::BootConfig session;
    session.xbe_path = (dvd / "default.xbe").string();
    session.hdd_dir = hdd.string();

    // XAPI's relaunch into the downloaded update: the disc image instead,
    // with the launch data and the disc image's own path in the page.
    auto plan = systems::xbox::plan_relaunch(
        request("\\Device\\Harddisk0\\Partition1\\TDATA\\4d4a000c\\$u\\default.xbe", tid), fs, session);
    CHECK(plan.ok && plan.blocked);
    CHECK(plan.cfg.xbe_path == session.xbe_path);
    CHECK(plan.cfg.image_nt_path.empty());
    CHECK(plan.cfg.media_dir == dvd.string());
    CHECK(plan.cfg.hdd_dir == hdd.string());
    CHECK(plan.cfg.launch_data_page.size() == LAUNCH_DATA_PAGE_SIZE && plan.cfg.launch_data_page[0x400] == 0x5A);
    CHECK(std::string(reinterpret_cast<const char*>(plan.cfg.launch_data_page.data() + LDP_OFF_LAUNCH_PATH)) ==
          "\\Device\\CdRom0;default.xbe");
    CHECK(plan.message.find("blocked") != std::string::npos);

    // XOnlineTitleUpdate's installer on the hard disk: blocked too.
    plan = systems::xbox::plan_relaunch(request("\\Device\\Harddisk0\\Partition1\\TDATA\\4d4a000c\\$u\\update.xbe", tid),
                               fs, session);
    CHECK(plan.ok && plan.blocked && plan.cfg.xbe_path == session.xbe_path);
    // Even when it is not there (blocked before it was ever written).
    plan = systems::xbox::plan_relaunch(request("\\Device\\Harddisk0\\Partition1\\TDATA\\4d4a000c\\$u\\gone.xbe", tid),
                               fs, session);
    CHECK(plan.ok && plan.blocked);
    // Another image on the hard disk with the disc's title id.
    plan = systems::xbox::plan_relaunch(request("\\Device\\Harddisk0\\Partition1\\games\\same.xbe", tid), fs, session);
    CHECK(plan.ok && plan.blocked);

    // Another disc image ("dir;file"): launched, D: unchanged.
    plan = systems::xbox::plan_relaunch(request("\\Device\\Cdrom0;Other.xbe", tid), fs, session);
    CHECK(plan.ok && !plan.blocked);
    CHECK(fsys::path(plan.cfg.xbe_path) == dvd / "Other.xbe");
    CHECK(plan.cfg.image_nt_path == "\\Device\\Cdrom0\\Other.xbe");
    CHECK(plan.cfg.media_dir == dvd.string());
    // A different title on the hard disk: launched.
    plan = systems::xbox::plan_relaunch(request("\\Device\\Harddisk0\\Partition1\\games\\other.xbe", tid), fs, session);
    CHECK(plan.ok && !plan.blocked);
    // Missing image: not bootable.
    plan = systems::xbox::plan_relaunch(request("\\Device\\Cdrom0;missing.xbe", tid), fs, session);
    CHECK(!plan.ok);
    // No request: nothing.
    CHECK(!systems::xbox::plan_relaunch(RelaunchRequest{}, fs, session).ok);

    // Allow: the update runs, D: stays the disc.
    session.title_updates = TitleUpdatePolicy::Allow;
    plan = systems::xbox::plan_relaunch(
        request("\\Device\\Harddisk0\\Partition1\\TDATA\\4d4a000c\\$u\\default.xbe", tid), fs, session);
    CHECK(plan.ok && !plan.blocked);
    CHECK(fsys::path(plan.cfg.xbe_path) == tdata / "$u" / "default.xbe");
    CHECK(plan.cfg.image_nt_path == "\\Device\\Harddisk0\\Partition1\\TDATA\\4d4a000c\\$u\\default.xbe");
    CHECK(plan.cfg.media_dir == dvd.string());
}

int main() {
    fsys::path root = fsys::temp_directory_path() / ("xermu_title_updates_test_" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    fsys::path dvd = root / "dvd", hdd = root / "hdd";
    write_xbe(dvd / "default.xbe", 0x4D4A000C);
    test_parsing();
    test_paths();
    test_hidden_updates(dvd, hdd);
    test_relaunch(dvd, hdd);
    std::error_code ec;
    fsys::remove_all(root, ec);
    printf(g_failures ? "FAILED (%d)\n" : "PASS\n", g_failures);
    return g_failures ? 1 : 0;
}
