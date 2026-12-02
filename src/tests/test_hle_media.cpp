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
#include "xbox/setup.hpp"
#include "xbox/hle/bootstrap.hpp"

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
        xbox::BootConfig cfg;
        cfg.xbe_path = (dir / "default.xbe").string();
        cfg.hdd_dir = (dir / "hdd").string();
        cfg.saved_settings = {{0x34, 0x00080000u}};      // VideoFlags 480p, saved by the last image
        xbox::XboxSystem sys;
        const bool ok = xbox::boot_hle(sys, cfg);
        check(ok, "the generated XBE boots (HLE)");
        if (ok) {
            auto& smbus = sys.hw->smbus;
            xbe::XbeHeap& heap = sys.hle_heap;
            uint32_t mode = 0;
            memcpy(&mode, xbe::pptr(*sys.exec, xbe::KDATA_HalBootSMCVideoMode()), 4);
            check(mode == xbox::smc::AVPACK_HDTV, "HalBootSMCVideoMode is the SMC's AV pack (HDTV)");
            check(xbe::hle_av_capabilities(heap, mode) == (4u | 0x00400100u | 0x00080000u),
                  "AV capabilities: HDTV pack, NTSC-M 60 Hz, the saved 480p flag");
            check(smbus.smc_irq_enabled, "the kernel enabled the SMC's events");
            check(smbus.tray_state() == xbox::smc::TRAY_MEDIA, "closed tray, the title's disc in it");

            for (int i = 0; i < 4; ++i) xbox::run_step(sys);
            smbus.press_eject();
            xbox::run_step(sys);
            check(smbus.smc_tray_open && heap.fs.dvd_tray_open(), "the eject button opened the tray");
            check(!(sys.hw->acpi.gpe0_sts & xbox::AcpiState::GPE0_EXTSMI) && !sys.hw->acpi.sci_level,
                  "the SCI was acknowledged");
            check(heap.tray_changes == 2, "two tray changes counted (eject, opening)");
            uint32_t st = 0;
            check(xbe::hle_smc_tray_state(&smbus, &st) == 0 && st == 0x10, "HalReadSMCTrayState: open");
            uint32_t h = 0;
            check(heap.fs.create("\\Device\\CdRom0\\default.xbe", 0, 0x80000000u, 1, 0, h).status ==
                      xbe::fs_status::NO_MEDIA_IN_DEVICE,
                  "the title media has no disc while the tray is open");

            smbus.press_eject();
            xbox::run_step(sys);
            check(!smbus.smc_tray_open && heap.fs.dvd_ready(), "pressed again: the tray closed on the disc");
            check(heap.fs.create("\\Device\\CdRom0\\default.xbe", 0, 0x80000000u, 1, 0, h).status == 0,
                  "the title media reads again");
            heap.fs.close(h);

            smbus.press_power();
            bool alive = true;
            for (int i = 0; i < 4 && alive; ++i) alive = xbox::run_step(sys);
            check(heap.shutdown_started && heap.powered_off, "the power button ran the shutdown");
            check(!alive && !sys.running, "the machine stopped");
        }
        sys.shutdown();
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace

int main() {
    test_front_panel();
    std::printf("test_hle_media: %s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
