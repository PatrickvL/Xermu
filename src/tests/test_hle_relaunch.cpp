// ---------------------------------------------------------------------------
// test_hle_relaunch.cpp — a relaunch stops the whole HLE machine.
//
// HalReturnToFirmware(QuickReboot) with a launch path (XLaunchNewImage)
// reboots the console into the image the launch data page names.  Under HLE
// the calling thread halts and run_step must then stop the machine, so the
// frontend and xermu_capture boot the next image.  It used to end only the
// calling thread: a title with other threads (DirectSound's, a loader) ran
// on and the relaunch was never followed (Namco Museum 50th's shell, which
// launches Namco50.xbe, stood on its last frame).
//
// A minimal generated XBE: a second thread spins; the main thread calls
// HalReturnToFirmware(2) through its kernel thunk table.  With a launch
// path, run_step returns false; without one (a plain reboot request the HLE
// kernel does not follow), only the calling thread ends.  No GPU.
// ---------------------------------------------------------------------------
#include "systems/microsoft/xbox/xbox_system.hpp"
#include "systems/microsoft/xbox/hle/bootstrap.hpp"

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
constexpr uint32_t ENTRY = 0x900, THUNKS = 0xA00, SPIN = 0xB00;

// The smallest XBE boot_hle takes (headers only, a 64 KB image at 0x10000),
// with one kernel import, HalReturnToFirmware (ordinal 49), and the code of
// both threads in the header page, which is loaded with the image.
std::vector<uint8_t> relaunch_xbe() {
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
    put(0x158, (BASE + THUNKS) ^ 0x5B6D40B6u);   // kernel thunk table
    put(THUNKS, 0x80000000u | 49);               // HalReturnToFirmware
    put(THUNKS + 4, 0);
    const uint32_t thunk = BASE + THUNKS;
    const uint8_t main_code[] = {
        0x6A, 0x02,                                                   // push 2 (QuickReboot)
        0xFF, 0x15, uint8_t(thunk), uint8_t(thunk >> 8),
        uint8_t(thunk >> 16), uint8_t(thunk >> 24),                   // call [HalReturnToFirmware]
        0xEB, 0xFE,                                                   // jmp $
    };
    memcpy(&f[ENTRY], main_code, sizeof(main_code));
    const uint8_t spin_code[] = {
        0xF3, 0x90,                              // spin: pause
        0xEB, 0xFC,                              //       jmp spin
    };
    memcpy(&f[SPIN], spin_code, sizeof(spin_code));
    return f;
}

// Boots the XBE, starts the spinning thread and, when `launch_path` is not
// empty, publishes a launch data page naming it; then runs up to 2000 steps.
// Returns whether the machine still runs.
bool run_title(const std::filesystem::path& dir, const char* launch_path, bool& pending) {
    systems::xbox::BootConfig cfg;
    cfg.xbe_path = (dir / "default.xbe").string();
    cfg.hdd_dir = (dir / "hdd").string();
    systems::xbox::XboxSystem sys;
    if (!systems::xbox::boot_hle(sys, cfg)) {
        check(false, "the generated XBE boots (HLE)");
        return false;
    }
    // The title starts once the kernel has loaded its XBE (drive timing).
    for (int i = 0; i < 100000 && sys.hw->device_time < sys.hle_heap.boot_ready_at; ++i) systems::xbox::run_step(sys);
    xbe::ps_create_thread(sys.hle_heap, *sys.exec, xbe::PendingThread{BASE + SPIN, 0}, false);
    if (*launch_path) {
        xbe::RelaunchRequest rq;
        rq.set_launch_path(launch_path);
        xbe::restore_launch_data_page(sys.hle_heap, *sys.exec, rq.page.data());
    }
    bool alive = true;
    for (int i = 0; i < 2000 && alive; ++i) alive = systems::xbox::run_step(sys, 10000);
    pending = sys.hle_heap.relaunch.pending;
    sys.shutdown();
    return alive;
}

void test_relaunch_stops_machine() {
    std::printf("HalReturnToFirmware(2) with a launch path stops every thread, not just the caller\n");
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_hle_relaunch_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "hdd");
    const std::vector<uint8_t> xbe = relaunch_xbe();
    std::ofstream(dir / "default.xbe", std::ios::binary)
        .write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));

    bool pending = false;
    bool alive = run_title(dir, "\\Device\\CdRom0;other.xbe", pending);
    check(pending, "the relaunch request is recorded");
    check(!alive, "run_step stops the machine although another thread could run");

    alive = run_title(dir, "", pending);
    check(!pending, "no launch path: no relaunch request");
    check(alive, "no launch path: the other thread runs on");

    std::error_code ec;
    fs::remove_all(dir, ec);
}

// The x87 control word a thread starts with: 027F (53-bit precision), as
// the kernel sets it (hardware, oxkrnl), for the main thread and a new one.
void test_fpu_control_word() {
    std::printf("Threads start with the x87 control word 027F\n");
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_hle_fcw_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "hdd");
    std::vector<uint8_t> xbe = relaunch_xbe();
    const uint32_t main_cw = BASE + 0xC00, new_cw = BASE + 0xC04;
    const uint8_t main_code[] = {0xD9, 0x3D, uint8_t(main_cw), uint8_t(main_cw >> 8), uint8_t(main_cw >> 16), 0,
                                 0xEB, 0xFE};   // fnstcw [main_cw]; jmp $
    const uint8_t new_code[] = {0xD9, 0x3D, uint8_t(new_cw), uint8_t(new_cw >> 8), uint8_t(new_cw >> 16), 0,
                                0xF3, 0x90, 0xEB, 0xFC};   // fnstcw [new_cw]; spin
    memcpy(&xbe[ENTRY], main_code, sizeof main_code);
    memcpy(&xbe[SPIN], new_code, sizeof new_code);
    std::ofstream(dir / "default.xbe", std::ios::binary)
        .write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));
    systems::xbox::BootConfig cfg;
    cfg.xbe_path = (dir / "default.xbe").string();
    cfg.hdd_dir = (dir / "hdd").string();
    systems::xbox::XboxSystem sys;
    if (systems::xbox::boot_hle(sys, cfg)) {
        for (int i = 0; i < 100000 && sys.hw->device_time < sys.hle_heap.boot_ready_at; ++i) systems::xbox::run_step(sys);
        xbe::ps_create_thread(sys.hle_heap, *sys.exec, xbe::PendingThread{BASE + SPIN, 0}, false);
        uint16_t a = 0, b = 0;
        for (int i = 0; i < 200 && !(a && b); ++i) {
            systems::xbox::run_step(sys, 10000);
            memcpy(&a, sys.exec->phys + xbe::hle_ram_pa(sys.exec->ctx, main_cw), 2);
            memcpy(&b, sys.exec->phys + xbe::hle_ram_pa(sys.exec->ctx, new_cw), 2);
        }
        check(a == 0x027F, "the main thread's control word is 027F");
        check(b == 0x027F, "a new thread's control word is 027F");
        sys.shutdown();
    } else {
        check(false, "the generated XBE boots (HLE)");
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace

int main() {
    test_relaunch_stops_machine();
    test_fpu_control_word();
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
