#pragma once
// A fresh emulated hard disk for each run of a tool (test_runner,
// xermu_capture): unless XERMU_HDD_DIR is set, a new temporary directory
// becomes XERMU_HDD_DIR for this process and is removed at exit.
//
// The HLE hard disk persists between runs (partition0.bin, the cache
// partitions, saves): a run that reads what an earlier run wrote is not
// reproducible.  Ultra Bust-A-Move reads the cache partition table from
// \Device\Harddisk0\Partition0 at boot, and with a shared disk every run's
// guest RAM differed from the previous one's.  The frontend keeps its
// persistent disk (the user's console); set XERMU_HDD_DIR to give a tool
// one.
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

namespace xermu_tools {

class TempHddDir {
public:
    TempHddDir() {
        if (const char* e = std::getenv("XERMU_HDD_DIR"); e && *e) return;
        std::error_code ec;
        const std::filesystem::path base = std::filesystem::temp_directory_path(ec);
        if (ec) return;
        const auto seed = (unsigned long long)std::chrono::steady_clock::now().time_since_epoch().count();
        for (unsigned i = 0; i < 100; ++i) {
            const std::filesystem::path p = base / ("xermu-hdd-" + std::to_string(seed + i));
            if (std::filesystem::create_directory(p, ec) && !ec) { dir_ = p; break; }
        }
        if (dir_.empty()) return;
        const std::string s = dir_.string();
#ifdef _WIN32
        _putenv_s("XERMU_HDD_DIR", s.c_str());
#else
        setenv("XERMU_HDD_DIR", s.c_str(), 1);
#endif
    }
    ~TempHddDir() {
        if (dir_.empty()) return;
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
        // The digest's contents hashes, beside the folder (HddContentHashes::file_path).
        std::filesystem::remove(dir_.string() + ".content-hashes", ec);
        std::filesystem::remove(dir_.string() + ".content-hashes.tmp", ec);
    }
    TempHddDir(const TempHddDir&) = delete;
    TempHddDir& operator=(const TempHddDir&) = delete;

    // The temporary directory ("" when XERMU_HDD_DIR was set or none could
    // be made).
    const std::filesystem::path& dir() const { return dir_; }

private:
    std::filesystem::path dir_;
};

} // namespace xermu_tools
