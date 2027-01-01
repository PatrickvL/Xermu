// test_console_mac.cpp — the console's MAC address at boot (load_eeprom,
// apply_console_mac): the built-in EEPROM on the SMBus and the HLE's copy
// take BootConfig::mac, with a valid factory checksum; without one they keep
// the fixed default (xermu_capture, the tests); an imported EEPROM keeps its
// own.  The EEPROM file here is synthetic (made-up serial and MAC).
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/xbox_system.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace systems::xbox;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

struct Machine {
    XboxSystem sys;
    std::string log;
    Machine() {
        sys.exec = make_test_executor();
        XboxOptions opts;
        opts.device_threads = false;
        sys.hw = xbox_setup(*sys.exec, opts);
    }
    ~Machine() { sys.shutdown(); }
    void boot(const BootConfig& cfg) {
        load_eeprom(sys, cfg, [&](const char* m) { log += m; log += '\n'; });
    }
    XboxEeprom smbus() const {
        XboxEeprom e;
        memcpy(e.raw, sys.hw->smbus.eeprom.data, XboxEeprom::SIZE);
        return e;
    }
};

static void clear_env() {
#ifdef _WIN32
    _putenv("XERMU_MAC=");
    _putenv("XERMU_EEPROM=");
#else
    unsetenv("XERMU_MAC");
    unsetenv("XERMU_EEPROM");
#endif
}

int main() {
    clear_env();
    const uint8_t mine[6] = {0x02, 0x12, 0x34, 0x56, 0x78, 0x9A};

    printf("no MAC given: the built-in default (deterministic runs)\n");
    {
        Machine m;
        m.boot(BootConfig{});
        const XboxEeprom e = m.smbus();
        CHECK(memcmp(e.mac(), XboxEeprom::DEFAULT_MAC, 6) == 0 && e.factory_checksum_ok() && e.user_checksum_ok());
        CHECK(memcmp(m.sys.hle_heap.mac, XboxEeprom::DEFAULT_MAC, 6) == 0);
        CHECK(m.log.find("MAC") == std::string::npos);
    }

    printf("the install's MAC: SMBus EEPROM (checksum fixed) and the HLE\n");
    {
        Machine m;
        BootConfig cfg;
        cfg.mac = "02-12-34-56-78-9a";
        m.boot(cfg);
        const XboxEeprom e = m.smbus();
        CHECK(memcmp(e.mac(), mine, 6) == 0 && e.factory_checksum_ok() && e.user_checksum_ok());
        CHECK(memcmp(m.sys.hle_heap.mac, mine, 6) == 0);
        CHECK(m.log.find("console MAC address: 02:12:34:56:78:9A") != std::string::npos);
        // A second boot of the same machine object without one: the default again.
        m.boot(BootConfig{});
        CHECK(memcmp(m.sys.hle_heap.mac, XboxEeprom::DEFAULT_MAC, 6) == 0);
    }

    printf("XERMU_MAC, when the config has none\n");
    {
#ifdef _WIN32
        _putenv("XERMU_MAC=02:12:34:56:78:9A");
#else
        setenv("XERMU_MAC", "02:12:34:56:78:9A", 1);
#endif
        Machine m;
        m.boot(BootConfig{});
        CHECK(memcmp(m.smbus().mac(), mine, 6) == 0 && m.smbus().factory_checksum_ok());
        clear_env();
    }

    printf("XERMU_MAC wins over the settings' MAC; a bad one falls back to it\n");
    {
        const uint8_t env_mac[6] = {0x06, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
#ifdef _WIN32
        _putenv("XERMU_MAC=06:aa:bb:cc:dd:ee");
#else
        setenv("XERMU_MAC", "06:aa:bb:cc:dd:ee", 1);
#endif
        Machine m;
        BootConfig cfg;
        cfg.mac = "02:12:34:56:78:9A";   // the settings'
        m.boot(cfg);
        CHECK(memcmp(m.smbus().mac(), env_mac, 6) == 0 && memcmp(m.sys.hle_heap.mac, env_mac, 6) == 0);
        CHECK(m.log.find("console MAC address: 06:AA:BB:CC:DD:EE (XERMU_MAC)") != std::string::npos);
#ifdef _WIN32
        _putenv("XERMU_MAC=01:00:5E:00:00:01");
#else
        setenv("XERMU_MAC", "01:00:5E:00:00:01", 1);
#endif
        Machine m2;
        m2.boot(cfg);
        CHECK(memcmp(m2.smbus().mac(), mine, 6) == 0);
        CHECK(m2.log.find("(XERMU_MAC) ignored") != std::string::npos &&
              m2.log.find("console MAC address: 02:12:34:56:78:9A (settings)") != std::string::npos);
        clear_env();
    }

    printf("not a unicast address: ignored, said\n");
    {
        Machine m;
        BootConfig cfg;
        cfg.mac = "01:00:5E:00:00:01";
        m.boot(cfg);
        CHECK(memcmp(m.smbus().mac(), XboxEeprom::DEFAULT_MAC, 6) == 0 && m.smbus().factory_checksum_ok());
        CHECK(m.log.find("ignored") != std::string::npos);
    }

    printf("a user's EEPROM keeps its own MAC\n");
    {
        uint8_t img[XboxEeprom::SIZE];
        XboxEeprom::init_default(img);
        memcpy(img + XboxEeprom::SERIAL, "123456789012", 12);
        const uint8_t theirs[6] = {0x00, 0x50, 0xF2, 0xAA, 0xBB, 0xCC};
        XboxEeprom::set_mac(img, theirs);
        const std::string path = "test_console_mac_eeprom.bin";
        FILE* f = fopen(path.c_str(), "wb");
        CHECK(f != nullptr);
        if (f) { fwrite(img, 1, sizeof img, f); fclose(f); }
        Machine m;
        BootConfig cfg;
        cfg.eeprom_path = path;
        cfg.mac = "02:12:34:56:78:9A";
        m.boot(cfg);
        CHECK(m.sys.eeprom.imported);
        CHECK(memcmp(m.sys.eeprom.raw, img, XboxEeprom::SIZE) == 0);      // the import untouched
        const XboxEeprom e = m.smbus();
        CHECK(memcmp(e.raw + XboxEeprom::FACTORY_CHECKSUM, img + XboxEeprom::FACTORY_CHECKSUM, 0x30) == 0);
        CHECK(memcmp(e.mac(), theirs, 6) == 0);
        CHECK(m.log.find("console MAC address") == std::string::npos);
        remove(path.c_str());
    }

    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
