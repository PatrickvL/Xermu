// The Xbox timers keep time with the device clock (DEVICE_TICKS_PER_SECOND
// device ticks per second of device time), deterministically:
//   - the ACPI PM timer (port 0x8008) counts 3,375,000 per second, the
//     frequency the Xbox kernel's KeQueryPerformanceFrequency returns;
//   - the PIT counts at 1,125,000 Hz (the Xbox's 8254 clock), so a guest
//     that calibrates the PM timer against a 10 ms PIT period (11,250
//     counts) finds 33,750 ticks.
// The ticks are driven by hand (hw_tick_callback), as the run loop does.
#include "xbox/setup.hpp"

#include <algorithm>
#include <chrono>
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

void test_pit_rate() {
    std::printf("PIT input clock\n");
    const uint64_t ten_ms = xbox::device_time_cycles(xbox::DEVICE_TICKS_PER_SECOND / 100,
                                                     xbox::PitState::PIT_HZ);
    char what[96];
    std::snprintf(what, sizeof what, "10 ms of device time: %llu PIT cycles (11,250)",
                  (unsigned long long)ten_ms);
    check(ten_ms == 11'250, what);
    const uint64_t one_s = xbox::device_time_cycles(xbox::DEVICE_TICKS_PER_SECOND, xbox::PitState::PIT_HZ);
    std::snprintf(what, sizeof what, "one second of device time: %llu PIT cycles (1,125,000)",
                  (unsigned long long)one_s);
    check(one_s == 1'125'000, what);
}

// The guest kernel's calibration: PIT channel 0 in mode 2 with a 10 ms
// period (11,250 counts at 1.125 MHz), the PM timer read at two successive
// IRQ 0s.
void test_pm_timer_against_pit() {
    std::printf("PM timer against a 10 ms PIT period\n");
    Machine m;
    m.exec->io_write(0x43, 0x34, 1);            // channel 0, lo/hi byte, mode 2
    m.exec->io_write(0x40, 11250 & 0xFF, 1);
    m.exec->io_write(0x40, 11250 >> 8, 1);
    auto next_irq0 = [&] {                      // device ticks to the next IRQ 0
        uint64_t n = 0;
        m.hw->pic.lower_irq(0);
        do { m.ticks(1); ++n; } while (!(m.hw->pic.master.irr & 1) && n < 10'000'000);
        return n;
    };
    next_irq0();
    const uint32_t a = m.pm_timer();
    const uint64_t period = next_irq0();
    const uint32_t b = m.pm_timer();
    int periods = 0;
    for (uint64_t n = 0; n < xbox::DEVICE_TICKS_PER_SECOND;) { n += next_irq0(); ++periods; }
    char what[96];
    std::snprintf(what, sizeof what, "PM ticks per PIT period: %u (33,750; a device tick is ~4.7)", b - a);
    check(b - a >= 33'745 && b - a <= 33'755, what);
    std::snprintf(what, sizeof what, "PIT period: %llu device ticks (7,160 = 10 ms)", (unsigned long long)period);
    check(period >= 7159 && period <= 7161, what);
    std::snprintf(what, sizeof what, "PIT periods in one second of device time: %d (100)", periods);
    check(periods == 100, what);
}

// Real-time pacing (XboxHardware::realtime, as the emulation thread sets
// it): the tick callbacks hold the device clock to the wall clock, within a
// few milliseconds at every point, through instruction ticks and burst ticks
// alike.  Without a pacer the device clock runs as fast as the host ticks.
void test_realtime_pacing() {
    using clock = std::chrono::steady_clock;
    std::printf("Real-time pacing\n");
    Machine m;
    xbox::RealtimePacer pacer(xbox::DEVICE_TICKS_PER_SECOND);
    m.hw->realtime = &pacer;
    const uint64_t t0 = m.hw->device_time;
    // Start the pacer at the test's own baseline: left to its first pace()
    // call, it starts about 1024 ticks (1.4 ms) later and the lead measured
    // here includes that offset.
    pacer.reset(t0);
    const auto w0 = clock::now();
    constexpr uint64_t kTicks = xbox::DEVICE_TICKS_PER_SECOND / 5;   // 200 ms of device time
    double max_lead_ms = -1e9;
    for (uint64_t i = 0; i < kTicks; ++i) {
        if (i % 2) xbox::hw_tick_callback(m.hw.get());
        else xbox::hw_tick_burst_callback(m.hw.get());
        if (i % 256 == 0) {
            const double guest_ms = double(m.hw->device_time - t0) * 1e3 / xbox::DEVICE_TICKS_PER_SECOND;
            const double wall_ms = std::chrono::duration<double, std::milli>(clock::now() - w0).count();
            max_lead_ms = std::max(max_lead_ms, guest_ms - wall_ms);
        }
    }
    const double wall_ms = std::chrono::duration<double, std::milli>(clock::now() - w0).count();
    char what[96];
    std::snprintf(what, sizeof what, "200 ms of device time took %.1f ms (>= 195)", wall_ms);
    check(wall_ms >= 195.0, what);
    std::snprintf(what, sizeof what, "device clock at most %.2f ms ahead of the wall clock (<= 3)", max_lead_ms);
    check(max_lead_ms <= 3.0, what);

    m.hw->realtime = nullptr;   // unpaced (xermu_capture offline)
    const auto w1 = clock::now();
    m.ticks(kTicks);
    const double free_ms = std::chrono::duration<double, std::milli>(clock::now() - w1).count();
    std::snprintf(what, sizeof what, "unpaced: 200 ms of device time took %.1f ms (< 195)", free_ms);
    check(free_ms < 195.0, what);
}

} // namespace

int main() {
    test_pm_timer_rate();
    test_pit_rate();
    test_pm_timer_against_pit();
    test_realtime_pacing();
    std::printf("%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
