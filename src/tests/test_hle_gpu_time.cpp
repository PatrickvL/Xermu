// ---------------------------------------------------------------------------
// test_hle_gpu_time.cpp — device time advances while an ISR keeps releasing
// the GPU and its interrupt comes right back.
//
// Under HLE the pusher takes no device time: when D3D's ISR or DPC releases
// it (acknowledging a software method trap), it runs to the next trap at
// once, and that interrupt ends the thread's run a tick or two later.
// ZSprite rendered that way for 2800 scheduler steps in 12 ms of device
// time, and its animation, driven by the performance counter, stood still.
// run_step charges a release that moved the pusher (DMA_GET) GPU_TRAP_TICKS
// of device time, a stand-in for the GPU's work.
//
// Here a minimal generated XBE spins in its main thread; an ISR on the NV2A
// line (bus level 3) acknowledges the PTIMER alarm, which fires again at the
// next device tick, and moves DMA_GET (and DMA_PUT with it, so the pusher
// has nothing to parse).  Every step must still pass about GPU_TRAP_TICKS.
// No GPU.
// ---------------------------------------------------------------------------
#include <memory>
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
constexpr uint32_t ENTRY = 0x900, ISR = 0xB00;

// The smallest XBE boot_hle takes (headers only, a 64 KB image at 0x10000,
// an empty kernel thunk table), with the main thread's code and the ISR in
// the header page, which is loaded with the image.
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
    const uint8_t isr_code[] = {
        0xC7, 0x05, 0x00, 0x91, 0x00, 0xFD, 0x01, 0x00, 0x00, 0x00,   // mov [PTIMER INTR], 1 (ack)
        0xA1, 0x44, 0x32, 0x00, 0xFD,                                 // mov eax, [CACHE1_DMA_GET]
        0x83, 0xC0, 0x04,                                             // add eax, 4
        0xA3, 0x40, 0x32, 0x00, 0xFD,                                 // mov [CACHE1_DMA_PUT], eax
        0xA3, 0x44, 0x32, 0x00, 0xFD,                                 // mov [CACHE1_DMA_GET], eax
        0xB0, 0x01,                                                   // mov al, 1
        0xC2, 0x08, 0x00,                                             // ret 8
    };
    memcpy(&f[ISR], isr_code, sizeof(isr_code));
    return f;
}

void test_gpu_release_takes_time() {
    std::printf("An ISR that releases the GPU, whose interrupt comes right back: device time advances\n");
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() /
        ("xermu_hle_gpu_time_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "hdd");
    const std::vector<uint8_t> xbe = spin_xbe();
    std::ofstream(dir / "default.xbe", std::ios::binary)
        .write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));
    {
        systems::xbox::BootConfig cfg;
        cfg.xbe_path = (dir / "default.xbe").string();
        cfg.hdd_dir = (dir / "hdd").string();
        // On the heap: MSVC threads get a 1 MB stack and the system is about that big.
        auto sys_p = std::make_unique<systems::xbox::XboxSystem>();
        systems::xbox::XboxSystem& sys = *sys_p;
        const bool ok = systems::xbox::boot_hle(sys, cfg);
        check(ok, "the generated XBE boots (HLE)");
        if (ok) {
            // The title starts once the kernel has loaded its XBE (drive
            // timing; the folder is the title media): its ISR can only be
            // connected from then on.
            for (int i = 0; i < 100000 && sys.hw->device_time < sys.hle_heap.boot_ready_at; ++i) systems::xbox::run_step(sys);
            check(sys.hw->device_time >= sys.hle_heap.boot_ready_at, "the XBE load ends");
            // The ISR as KeConnectInterrupt connects it; the PTIMER interrupt is
            // raised before every step (an alarm fires only when TIME_0 crosses
            // it) and acknowledged by the ISR.
            const uint32_t object = sys.hle_heap.alloc(0x100);
            sys.hle_heap.isrs[3] = {object, BASE + ISR, 0};
            auto& nv = sys.hw->nv2a;
            nv.pmc_regs[systems::xbox::pmc::INTR_EN / 4] = 1;
            nv.ptimer_regs[systems::xbox::ptimer::INTR_EN / 4] = 1;

            constexpr int STEPS = 200;
            auto raise = [&] { nv.ptimer_regs[systems::xbox::ptimer::INTR / 4] |= 1; nv.update_irq(); };
            for (int i = 0; i < 10; ++i) { raise(); systems::xbox::run_step(sys); }   // past the first delivery
            const uint64_t t0 = sys.hw->device_time;
            const uint32_t get0 = nv.pfifo_regs[systems::xbox::pfifo::CACHE1_DMA_GET / 4];
            bool alive = true;
            for (int i = 0; i < STEPS && alive; ++i) { raise(); alive = systems::xbox::run_step(sys); }
            const uint64_t ticks = sys.hw->device_time - t0;
            const uint32_t releases = (nv.pfifo_regs[systems::xbox::pfifo::CACHE1_DMA_GET / 4] - get0) / 4;
            std::printf("  %d steps: %llu device ticks, %u releases\n", STEPS,
                        (unsigned long long)ticks, releases);
            check(alive, "the title keeps running");
            check(releases >= STEPS / 2, "the ISR ran and moved DMA_GET in most steps");
            check(ticks >= uint64_t(releases) * 1000, "each release costs about 1024 device ticks");
        }
        sys.shutdown();
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace

int main() {
    test_gpu_release_takes_time();
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("all checks passed\n");
    return 0;
}
