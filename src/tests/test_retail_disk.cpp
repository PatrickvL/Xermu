// test_retail_disk.cpp — the persistent hard disk of retail kernel boots
// (xkernel_boot.hpp: ensure_retail_disk, retail_disk_path), qcow2 and raw:
// created on first use with the retail layout and formatted partitions,
// small (qcow2) or sparse (raw) on the host, and reused with its contents
// on later boots; an older raw disk stays in use without a qcow2 one.
#include "systems/microsoft/xbox/xkernel_boot.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#ifndef _WIN32
#  include <sys/stat.h>
#endif

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { printf("  FAIL line %d: %s\n", __LINE__, #c); ++g_fail; } } while (0)

namespace xb = systems::xbox;

static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

int main() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) /
        ("xermu-retail-disk-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir, ec);
    const std::string d = vfs::u8str(dir);
#ifdef _WIN32
    _putenv_s("XERMU_HDD_DIR", d.c_str());
#else
    setenv("XERMU_HDD_DIR", d.c_str(), 1);
#endif
    std::string err;
    // Opens the disk at `path` as the machine does, raw or qcow2.
    auto open_disk = [&](const std::string& path, xb::HddImageFile& f) -> std::shared_ptr<vfs::BlockDisk> {
        if (xb::is_qcow2(path)) return vfs::open_qcow2_disk(path, err);
        if (!f.open(path, err)) return nullptr;
        return std::make_shared<vfs::MemDisk>(f.data(), f.size());
    };
    const uint64_t mark = xb::retail_hdd_partition(1).start + 0x200000;
    for (const bool raw : {false, true}) {
        const std::string path = xb::retail_disk_path(raw);
        CHECK(vfs::u8path(path) == dir / (raw ? "retail_disk.img" : "retail_disk.qcow2"));
        printf("%s, first boot: created and formatted\n", raw ? "raw" : "qcow2");
        CHECK(xb::ensure_retail_disk(path, err));
        CHECK(!fs::exists(vfs::u8path(path + ".new"), ec));
        CHECK(xb::is_qcow2(path) == !raw);
        if (raw) CHECK(fs::file_size(vfs::u8path(path), ec) == xb::retail_hdd_partition(0).length);
        else CHECK(fs::file_size(vfs::u8path(path), ec) < (4ull << 20));   // holds only what formatting wrote
#ifndef _WIN32
        struct stat st{};
        CHECK(stat(path.c_str(), &st) == 0 && uint64_t(st.st_blocks) * 512 < (64ull << 20));   // sparse
#endif
        {
            xb::HddImageFile f;
            const auto disk = open_disk(path, f);
            CHECK(disk && disk->size() == xb::retail_hdd_partition(0).length);
            if (!disk) continue;
            for (int p = 1; p <= 5; ++p) {
                uint8_t sb[12] = {};
                CHECK(disk->read_exact(xb::retail_hdd_partition(p).start, sb, sizeof sb));
                CHECK(rd32(sb) == 0x58544146u);           // 'FATX'
                CHECK(rd32(sb + 4) == 0x10000000u + uint32_t(p));
                CHECK(rd32(sb + 8) == 32);                // 16 KiB clusters
            }
            CHECK(disk->write(mark, "persist", 8));       // a guest write
            CHECK(disk->flush());
        }
        printf("second boot: reused, contents kept\n");
        CHECK(xb::ensure_retail_disk(path, err));
        {
            xb::HddImageFile f;
            const auto disk = open_disk(path, f);
            char got[8] = {};
            CHECK(disk && disk->read_exact(mark, got, 8) && memcmp(got, "persist", 8) == 0);
            uint8_t sb[4] = {};
            CHECK(disk && disk->read_exact(xb::retail_hdd_partition(5).start, sb, 4) && rd32(sb) == 0x58544146u);
        }
    }
    printf("a raw disk from before qcow2 stays in use while there is no qcow2\n");
    fs::remove(dir / "retail_disk.qcow2", ec);
    CHECK(vfs::u8path(xb::retail_disk_path(false)) == dir / "retail_disk.img");
    CHECK(vfs::u8path(xb::retail_disk_path(false, d + "/other")) == fs::path(d + "/other") / "retail_disk.qcow2");

    fs::remove_all(dir, ec);
    printf(g_fail ? "FAILED (%d)\n" : "all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
