// test_retail_disk.cpp — the persistent hard disk of retail kernel boots
// (xkernel_boot.hpp: ensure_retail_disk, retail_disk_path): created on
// first use with the retail layout and formatted partitions, sparse on the
// host, and reused with its contents on later boots.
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
    const std::string path = xb::retail_disk_path();
    CHECK(vfs::u8path(path) == dir / "retail_disk.img");

    printf("first boot: created and formatted\n");
    std::string err;
    CHECK(xb::ensure_retail_disk(path, err));
    CHECK(fs::file_size(vfs::u8path(path), ec) == xb::retail_hdd_partition(0).length);
    CHECK(!fs::exists(vfs::u8path(path + ".new"), ec));
#ifndef _WIN32
    struct stat st{};
    CHECK(stat(path.c_str(), &st) == 0 && uint64_t(st.st_blocks) * 512 < (64ull << 20));   // sparse: formatting wrote little
#endif
    const uint64_t mark = xb::retail_hdd_partition(1).start + 0x200000;
    {
        xb::HddImageFile f;
        CHECK(f.open(path, err));
        CHECK(f.size() == xb::retail_hdd_partition(0).length);
        for (int p = 1; p <= 5; ++p) {
            const uint8_t* sb = f.data() + xb::retail_hdd_partition(p).start;
            CHECK(rd32(sb) == 0x58544146u);           // 'FATX'
            CHECK(rd32(sb + 4) == 0x10000000u + uint32_t(p));
            CHECK(rd32(sb + 8) == 32);                // 16 KiB clusters
        }
        memcpy(f.data() + mark, "persist", 8);        // a guest write
    }

    printf("second boot: reused, contents kept\n");
    CHECK(xb::ensure_retail_disk(path, err));
    {
        xb::HddImageFile f;
        CHECK(f.open(path, err));
        CHECK(memcmp(f.data() + mark, "persist", 8) == 0);
        CHECK(rd32(f.data() + xb::retail_hdd_partition(5).start) == 0x58544146u);
    }

    fs::remove_all(dir, ec);
    printf(g_fail ? "FAILED (%d)\n" : "all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
