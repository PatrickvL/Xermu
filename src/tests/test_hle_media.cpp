// ---------------------------------------------------------------------------
// test_hle_media.cpp — the HLE kernel and the SMC's front panel: the DVD
// tray, the eject and power buttons, the AV pack at boot.
//
// A minimal generated XBE spins in its main thread under boot_hle.  The
// host presses the eject button (SmbusState::press_eject): the SMC reports
// it through EXTSMI# (ACPI GPE0, the SCI on IRQ 12), the HLE kernel answers
// with TRAY_EJECT, the tray opens and the title media (HleFs) has no disc
// until it closes again.  The power button runs the shutdown and the SMC is
// told to power off: the machine stops.  No GPU.
// ---------------------------------------------------------------------------
#include "systems/microsoft/xbox/xbox_system.hpp"
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/hle/relaunch.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

constexpr uint32_t BASE = 0x10000;
constexpr uint32_t ENTRY = 0x900;

// The smallest XBE boot_hle takes (headers only, a 64 KB image at 0x10000,
// an empty kernel thunk table), its main thread spinning in the header page.
std::vector<uint8_t> spin_xbe() {
    std::vector<uint8_t> f(0x1000, 0);
    auto put = [&](uint32_t off, uint32_t v) { memcpy(&f[off], &v, 4); };
    memcpy(f.data(), "XBEH", 4);
    put(0x104, BASE);
    put(0x108, 0x1000);                          // size of headers
    put(0x10C, 0x10000);                         // size of image
    put(0x110, 0x178);
    put(0x120, BASE + 0x800);                    // section headers (none)
    put(0x128, (BASE + ENTRY) ^ 0xA8FC57ABu);    // entry point (retail key)
    put(0x130, 0x10000);                         // stack
    put(0x158, (BASE + 0xA00) ^ 0x5B6D40B6u);    // kernel thunk table (empty)
    const uint8_t main_code[] = {
        0xF3, 0x90,                              // spin: pause
        0xEB, 0xFC,                              //       jmp spin
    };
    memcpy(&f[ENTRY], main_code, sizeof(main_code));
    return f;
}

void test_front_panel() {
    std::printf("The SMC's tray, eject and power buttons under the HLE kernel\n");
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_hle_media_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "hdd");
    const std::vector<uint8_t> xbe = spin_xbe();
    std::ofstream(dir / "default.xbe", std::ios::binary)
        .write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));
    {
        systems::xbox::BootConfig cfg;
        cfg.xbe_path = (dir / "default.xbe").string();
        cfg.hdd_dir = (dir / "hdd").string();
        cfg.saved_settings = {{0x34, 0x00080000u}};      // VideoFlags 480p, saved by the last image
        systems::xbox::XboxSystem sys;
        const bool ok = systems::xbox::boot_hle(sys, cfg);
        check(ok, "the generated XBE boots (HLE)");
        if (ok) {
            auto& smbus = sys.hw->smbus;
            xbe::XbeHeap& heap = sys.hle_heap;
            uint32_t mode = 0;
            memcpy(&mode, xbe::pptr(*sys.exec, xbe::KDATA_HalBootSMCVideoMode()), 4);
            check(mode == chip::pic16lc_smc::AVPACK_HDTV, "HalBootSMCVideoMode is the SMC's AV pack (HDTV)");
            check(xbe::hle_av_capabilities(heap, mode) == (4u | 0x00400100u | 0x00080000u),
                  "AV capabilities: HDTV pack, NTSC-M 60 Hz, the saved 480p flag");
            check(smbus.smc.irq_enabled, "the kernel enabled the SMC's events");
            check(smbus.smc.tray_state() == chip::pic16lc_smc::TRAY_MEDIA, "closed tray, the title's disc in it");

            for (int i = 0; i < 4; ++i) systems::xbox::run_step(sys);
            smbus.smc.press_eject();
            systems::xbox::run_step(sys);
            check(smbus.smc.tray_open && heap.fs.dvd_tray_open(), "the eject button opened the tray");
            check(!(sys.hw->acpi.gpe0_sts & systems::xbox::AcpiState::GPE0_EXTSMI) && !sys.hw->acpi.sci_level,
                  "the SCI was acknowledged");
            check(heap.tray_changes == 2, "two tray changes counted (eject, opening)");
            uint32_t st = 0;
            check(xbe::hle_smc_tray_state(&smbus, &st) == 0 && st == 0x10, "HalReadSMCTrayState: open");
            uint32_t h = 0;
            check(heap.fs.create("\\Device\\CdRom0\\default.xbe", 0, 0x80000000u, 1, 0, h).status ==
                      xbe::fs_status::NO_MEDIA_IN_DEVICE,
                  "the title media has no disc while the tray is open");

            smbus.smc.press_eject();
            systems::xbox::run_step(sys);
            check(!smbus.smc.tray_open && heap.fs.dvd_ready(), "pressed again: the tray closed on the disc");
            check(heap.fs.create("\\Device\\CdRom0\\default.xbe", 0, 0x80000000u, 1, 0, h).status == 0,
                  "the title media reads again");
            heap.fs.close(h);

            smbus.smc.press_power();
            bool alive = true;
            for (int i = 0; i < 4 && alive; ++i) alive = systems::xbox::run_step(sys);
            check(heap.shutdown_started && heap.powered_off, "the power button ran the shutdown");
            check(!alive && !sys.running, "the machine stopped");
        }
        sys.shutdown();
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// BootConfig::video_flags (H6): the console's video modes applied at boot,
// to the HLE's settings and the SMBus EEPROM, by override and by whether
// the EEPROM has modes of its own (set bits, or saved by the last image).
void test_video_flags() {
    std::printf("BootConfig::video_flags at boot (override x saved x EEPROM)\n");
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_hle_video_flags_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "hdd");
    const std::vector<uint8_t> xbe = spin_xbe();
    std::ofstream(dir / "default.xbe", std::ios::binary)
        .write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));
    // A synthetic EEPROM whose user section holds `video` as VideoFlags.
    auto eeprom_file = [&](uint32_t video) {
        uint8_t raw[256] = {};
        memcpy(raw + systems::xbox::XboxEeprom::USER + 0x34, &video, 4);
        const uint32_t sum = systems::xbox::XboxEeprom::checksum(raw + systems::xbox::XboxEeprom::USER + 4, 0x5C);
        memcpy(raw + systems::xbox::XboxEeprom::USER, &sum, 4);
        const fs::path p = dir / ("eeprom_" + std::to_string(video) + ".bin");
        std::ofstream(p, std::ios::binary).write(reinterpret_cast<const char*>(raw), 256);
        return p.string();
    };
    struct Case {
        const char* what;
        uint32_t eeprom;          // ~0u: no EEPROM
        bool saved;               // the last image saved VideoFlags 720p (0x00020000)
        bool override_;
        int choice;
        uint32_t want;
    };
    const Case cases[] = {
        {"no EEPROM, nothing saved: applied",             ~0u,         false, false, 0x08, 0x00080000u},
        {"no EEPROM, saved 720p: the saved choice stays",  ~0u,         true,  false, 0x08, 0x00020000u},
        {"no EEPROM, saved 720p, override: applied",       ~0u,         true,  true,  0x08, 0x00080000u},
        {"EEPROM with 1080i + letterbox: its own stays",   0x00140000u, false, false, 0x08, 0x00140000u},
        {"EEPROM with letterbox only: applied, kept",      0x00100000u, false, false, 0x08, 0x00180000u},
        {"EEPROM with 1080i + letterbox, override",        0x00140000u, false, true,  0x01, 0x00110000u},
        {"EEPROM with letterbox, saved 720p",              0x00100000u, true,  false, 0x08, 0x00020000u},
        {"EEPROM with letterbox, saved 720p, override",    0x00100000u, true,  true,  0x0F, 0x000F0000u},
        {"no choice (-1): the EEPROM's own",               0x00140000u, false, true,  -1,   0x00140000u},
    };
    for (const Case& c : cases) {
        systems::xbox::BootConfig cfg;
        cfg.xbe_path = (dir / "default.xbe").string();
        cfg.hdd_dir = (dir / "hdd").string();
        if (c.eeprom != ~0u) cfg.eeprom_path = eeprom_file(c.eeprom);
        if (c.saved) cfg.saved_settings = {{0x34, 0x00020000u}};
        cfg.video_flags = c.choice;
        cfg.video_flags_override = c.override_;
        systems::xbox::XboxSystem sys;
        if (!systems::xbox::boot_hle(sys, cfg)) { check(false, c.what); continue; }
        uint8_t user[0x60];
        xbe::hle_user_settings(sys.hle_heap, user);
        uint32_t hle = 0, smb = 0, sum = 0;
        memcpy(&hle, user + 0x34, 4);
        const uint8_t* raw = sys.hw->smbus.eeprom.data;
        memcpy(&smb, raw + systems::xbox::XboxEeprom::USER + 0x34, 4);
        memcpy(&sum, raw + systems::xbox::XboxEeprom::USER, 4);
        const bool sum_ok = sum == systems::xbox::XboxEeprom::checksum(raw + systems::xbox::XboxEeprom::USER + 4, 0x5C) &&
                            (c.eeprom == ~0u || sys.eeprom.user_checksum_ok());
        std::printf("    HLE %08X, SMBus %08X\n", hle, smb);
        check(hle == c.want && smb == c.want && sum_ok, c.what);
        // A relaunch carries the settings saved so far (the overridden one too).
        systems::xbox::BootConfig next = cfg;
        systems::xbox::carry_saved_settings(sys.hle_heap, next);
        if (c.saved) {
            bool carried = false;
            for (const auto& [off, v] : next.saved_settings) carried |= off == 0x34 && v == c.want;
            check(carried, "  ... and a relaunch carries that VideoFlags");
        }
        sys.shutdown();
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// The video standard (XboxOptions::video_standard / pal60) as the HLE
// reports it: the factory AV region, the AV capabilities, the PAL-60 bit,
// and the refresh rate AvSetDisplayMode's mode gets (hle_av_mode_refresh).
void test_video_standard() {
    std::printf("Video standard under the HLE (NTSC default, PAL-I 50 Hz, PAL-60)\n");
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_hle_video_std_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "hdd");
    const std::vector<uint8_t> xbe = spin_xbe();
    std::ofstream(dir / "default.xbe", std::ios::binary)
        .write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));
    struct Case { const char* what; systems::xbox::VideoStandard std; bool pal60; uint32_t region; bool flag60; uint64_t num, den; };
    const Case cases[] = {
        {"NTSC-M default: 0x00400100, 59.94 Hz", systems::xbox::VideoStandard::Auto, false, 0x00400100u, false, 60000, 1001},
        {"PAL-I: 0x00800300, SD modes at 50 Hz", systems::xbox::VideoStandard::PalI, false, 0x00800300u, false, 50, 1},
        {"PAL-I + PAL-60: the 60 Hz flag, 59.94 Hz", systems::xbox::VideoStandard::PalI, true, 0x00800300u, true, 60000, 1001},
        {"NTSC-J: 0x00400200, 59.94 Hz", systems::xbox::VideoStandard::NtscJ, false, 0x00400200u, false, 60000, 1001},
        {"NTSC-M with pal60 asked: no 60 Hz flag", systems::xbox::VideoStandard::NtscM, true, 0x00400100u, false, 60000, 1001},
    };
    for (const Case& c : cases) {
        systems::xbox::BootConfig cfg;
        cfg.xbe_path = (dir / "default.xbe").string();
        cfg.hdd_dir = (dir / "hdd").string();
        cfg.options.video_standard = c.std;
        cfg.options.pal60 = c.pal60;
        systems::xbox::XboxSystem sys;
        if (!systems::xbox::boot_hle(sys, cfg)) { check(false, c.what); continue; }
        if (&c == cases)   // the NV2A's subsystems as the kernel leaves them
            check(sys.hw->nv2a.pmc_regs[systems::xbox::pmc::ENABLE / 4] == systems::xbox::pmc::ENABLE_LAUNCH,
                  "PMC_ENABLE 01110000 at the title's start");
        if (&c == cases) {   // the PIC masks and the ACPI block as the kernel leaves them
            auto& a = sys.hw->acpi;
            check(sys.hw->pic.master.imr == 0xF0 && sys.hw->pic.slave.imr == 0xA6 && a.pm1a_sts == 0x0100 &&
                  a.pm1a_en == 0x0001 && a.pm1a_cnt == 0x0001 && a.gpe0_sts == 0x0040 && a.gpe0_en == 0x0002 &&
                  a.other[0x26] == 1 && a.other[0x28] == 1 && a.other[0x40] == 4 && a.other[0x41] == 4 &&
                  a.other[0x46] == 1 && a.other[0x49] == 8 && !a.sci_level,
                  "PIC masks F0 A6, PM1 and GPE0 at the title's start");
        }
        xbe::XbeHeap& heap = sys.hle_heap;
        uint8_t user[0x60];
        xbe::hle_user_settings(heap, user);
        uint32_t vf = 0;
        memcpy(&vf, user + 0x34, 4);
        uint32_t mode = 0;
        memcpy(&mode, xbe::pptr(*sys.exec, xbe::KDATA_HalBootSMCVideoMode()), 4);
        const uint32_t caps = xbe::hle_av_capabilities(heap, mode);
        sys.hw->nv2a.refresh_num = sys.hw->nv2a.refresh_den = 0;
        xbe::hle_av_mode_refresh(heap, mode, 0, 0x12, 640 * 4);               // a 640-wide 32-bit SD front buffer
        const bool ok = heap.av_region == c.region && (caps & 0x00C00F00u) == ((c.region & 0x00C00F00u) | (c.flag60 ? 0x00400000u : 0)) &&
                        ((vf & 0x00400000u) != 0) == c.flag60 &&
                        sys.hw->nv2a.refresh_num == c.num && sys.hw->nv2a.refresh_den == c.den;
        std::printf("    region %08X caps %08X VideoFlags %08X refresh %llu/%llu\n", heap.av_region, caps, vf,
                    (unsigned long long)sys.hw->nv2a.refresh_num, (unsigned long long)sys.hw->nv2a.refresh_den);
        check(ok, c.what);
        if (c.std == systems::xbox::VideoStandard::PalI && !c.pal60) {
            xbe::hle_av_mode_refresh(heap, mode, 0, 0x12, 1280 * 4);           // HD is 59.94 Hz
            check(sys.hw->nv2a.refresh_num == 60000, "  ... a 1280-wide mode at 59.94 Hz");
        }
        if (c.std == systems::xbox::VideoStandard::Auto) {
            // RASTER's lines a frame follow the mode: 750 at 720p, 1125 at
            // 1080i (also a 1080i field buffer: half the pitch, the mode's
            // width), 525 for SD at 59.94 Hz.
            xbe::hle_av_mode_refresh(heap, mode, 0, 0x12, 1280 * 4);
            const uint32_t l720 = sys.hw->nv2a.raster_total();
            xbe::hle_av_mode_refresh(heap, mode, 0, 0x12, 1920 * 4);
            const uint32_t l1080 = sys.hw->nv2a.raster_total();
            xbe::hle_av_mode_refresh(heap, mode, 0x0C000000u | 0x0C00u, 0x12, 1920 * 2);
            const uint32_t l1080f = sys.hw->nv2a.raster_total();
            xbe::hle_av_mode_refresh(heap, mode, 0, 0x12, 640 * 4);
            const uint32_t l480 = sys.hw->nv2a.raster_total();
            char what[96];
            std::snprintf(what, sizeof what, "  ... RASTER lines: 720p %u, 1080i %u (field buffer %u), SD %u", l720, l1080,
                          l1080f, l480);
            check(l720 == 750 && l1080 == 1125 && l1080f == 1125 && l480 == 525, what);
        }
        sys.shutdown();
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace

int main() {
    test_front_panel();
    test_video_flags();
    test_video_standard();
    std::printf("test_hle_media: %s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
