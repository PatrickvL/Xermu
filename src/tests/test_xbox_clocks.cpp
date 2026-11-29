// The Xbox timers keep time with the device clock (DEVICE_TICKS_PER_SECOND
// device ticks per second of device time), deterministically:
//   - the ACPI PM timer (port 0x8008) counts 3,375,000 per second, the
//     frequency the Xbox kernel's KeQueryPerformanceFrequency returns;
//   - the PIT counts at 1,193,182 Hz, so a guest that calibrates the PM
//     timer against a 10 ms PIT period finds 33,750 ticks.
// The ticks are driven by hand (hw_tick_callback), as the run loop does.
#include "xbox/setup.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("  %-64s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

struct Machine {
    std::unique_ptr<Executor> exec = std::make_unique<Executor>();
    std::unique_ptr<xbox::XboxHardware> hw;
    Machine() {
        xbox::XboxOptions opts;
        opts.device_threads = false;   // deterministic
        hw.reset(xbox::xbox_setup(*exec, opts));
    }
    ~Machine() {
        if (hw) hw->stop_device_threads();
        exec->destroy();
    }
    uint32_t pm_timer() { return exec->io_read(0x8008, 4); }
    void ticks(uint64_t n) { for (uint64_t i = 0; i < n; ++i) xbox::hw_tick_callback(hw.get()); }
};

void test_pm_timer_rate() {
    std::printf("ACPI PM timer\n");
    Machine m;
    const uint32_t t0 = m.pm_timer();
    m.ticks(xbox::DEVICE_TICKS_PER_SECOND);
    const uint32_t one_second = m.pm_timer() - t0;
    char what[96];
    std::snprintf(what, sizeof what, "one second of device time: %u ticks (3,375,000)", one_second);
    check(one_second == 3'375'000, what);
    m.ticks(xbox::DEVICE_TICKS_PER_SECOND / 100);
    const uint32_t ten_ms = m.pm_timer() - t0 - one_second;
    std::snprintf(what, sizeof what, "10 ms of device time: %u ticks (33,750)", ten_ms);
    check(ten_ms == 33'750, what);
}

} // namespace

int main() {
    test_pm_timer_rate();
    std::printf("%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
