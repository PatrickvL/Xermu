// Guest timing under host stalls.  When the host thread stops (a page fault,
// a shader compile, a descriptor wait, the OS scheduler, a slow disk) the
// guest must see time as the console would: no lost or doubled timer
// alarms, no vblank bursts or missed vblanks, no field-parity flips.
//
//   - The pacer (RealtimePacer) on a fake host clock: after a stall of 5 or
//     50 ms the guest runs unslowed until it is back on time, after 500 ms it
//     starts over; it never skips or repeats device time.
//   - A machine run twice over the same device time, once with host stalls
//     of 5, 50 and 500 ms (real sleeps, the real pacer) and once without:
//     the guest sees the same vblank, field, PTIMER alarm and PIT interrupts
//     at the same device ticks, spaced as the hardware spaces them.
//   - nboxkrnl's clock ports (the kernel's clock interrupt reads its
//     KeInterruptTime increment and KeTickCount from them) follow the
//     device clock, not the host's: a host stall adds nothing.
#include "systems/microsoft/xbox/nboxkrnl_host.hpp"
#include "systems/microsoft/xbox/xbox_system.hpp"
#include "test_executor.hpp"

#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

namespace {

namespace xb = systems::xbox;
using namespace std::chrono;

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("  %-72s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

// ---------------------------------------------------------------------------
// The pacer on a fake host clock: now() moves only when the test says so.
struct FakeHostClock {
    using time_point = steady_clock::time_point;
    static inline nanoseconds t{0};
    static time_point now() { return time_point(duration_cast<steady_clock::duration>(t)); }
    static void sleep_for(nanoseconds d) { t += d; }
};

// The emulation thread paces every HW_PACE_TICKS device ticks; the host
// needs half the guest's time for them (a host twice as fast).  After
// `warm` steps the host stalls for `stall`.  Returns the guest time run
// unslowed after the stall (no sleep at a pace) and the guest's lag
// behind the wall clock at the end (wall less guest since the start).
struct PaceResult { nanoseconds unslowed{0}, lag_end{0}; };
PaceResult run_pacer(milliseconds stall) {
    using Pacer = xb::BasicRealtimePacer<FakeHostClock>;
    constexpr uint64_t STEP = xb::HW_PACE_TICKS;
    const nanoseconds step_ns(int64_t(STEP * 1'000'000'000ull / xb::DEVICE_TICKS_PER_SECOND));
    FakeHostClock::t = nanoseconds(0);
    Pacer p(xb::DEVICE_TICKS_PER_SECOND);
    uint64_t ticks = 0;
    p.reset(ticks);
    PaceResult r;
    bool after = false, caught_up = false;
    for (int i = 0; i < 2000; ++i) {
        if (i == 200) { FakeHostClock::t += stall; after = true; }
        ticks += STEP;
        FakeHostClock::t += step_ns / 2;           // the host's work for the step
        const bool slept = p.pace(ticks) > nanoseconds(0);
        if (after && !caught_up) {
            if (slept) caught_up = true;
            else r.unslowed += step_ns;
        }
    }
    const nanoseconds guest(int64_t(ticks * 1'000'000'000ull / xb::DEVICE_TICKS_PER_SECOND));
    r.lag_end = FakeHostClock::t - guest;
    return r;
}

void test_pacer_stalls() {
    std::printf("pacer after a host stall (fake host clock)\n");
    char what[128];
    const double step_ms = double(xb::HW_PACE_TICKS) * 1e3 / xb::DEVICE_TICKS_PER_SECOND;
    for (int ms : {5, 50}) {
        const PaceResult r = run_pacer(milliseconds(ms));
        const double unslowed = duration<double, std::milli>(r.unslowed).count();
        const double lag = duration<double, std::milli>(r.lag_end).count();
        // At twice the guest's speed the host makes up the stall in twice
        // its length of guest time.
        std::snprintf(what, sizeof what, "%d ms stall: guest unslowed for %.1f ms of its time (~%d), then on time (lag %.2f ms)",
                      ms, unslowed, 2 * ms, lag);
        check(unslowed >= 2 * ms - 2 * step_ms && unslowed <= 2 * ms + 2 * step_ms && lag < step_ms, what);
    }
    const PaceResult r = run_pacer(milliseconds(500));
    const double unslowed = duration<double, std::milli>(r.unslowed).count();
    const double lag = duration<double, std::milli>(r.lag_end).count();
    std::snprintf(what, sizeof what, "500 ms stall: starts over (unslowed %.1f ms, guest %.0f ms behind the wall)", unslowed, lag);
    check(unslowed <= step_ms + 0.01 && lag > 499.0 && lag < 500.0 + step_ms, what);
}

// ---------------------------------------------------------------------------
// A machine's guest-visible interrupts over the same device time, with and
// without host stalls.
struct Event {
    uint64_t tick;
    char kind;       // 'V' vblank, 'A' PTIMER alarm, 'P' PIT IRQ 0
    uint32_t value;  // V: the encoder's field bit; A: TIME_0 at the handler
    bool operator==(const Event& o) const { return tick == o.tick && kind == o.kind && value == o.value; }
};

constexpr uint32_t PTIMER = 0x009000, PCRTC = 0x600000;
constexpr uint32_t ALARM_PERIOD_NS = 16'683'333;   // a title's frame alarm (1001 / 60000 s)
constexpr uint16_t PIT_CH0 = 0x40, PIT_CMD = 0x43, ACPI_GPIO0 = 0x80C0;
constexpr uint8_t PIT_CH0_LOHI_MODE2 = 0x34, GPIO_FIELD = 0x20;
constexpr uint16_t PIT_1MS = 1125;                  // 1.125 MHz

struct Machine {
    std::unique_ptr<Executor> exec = make_test_executor();
    std::unique_ptr<xb::XboxHardware> hw;
    Machine() {
        xb::XboxOptions opts;
        opts.device_threads = false;
        hw.reset(xb::xbox_setup(*exec, opts));
    }
    ~Machine() {
        if (hw) hw->stop_device_threads();
        exec->destroy();
    }
    uint32_t rd(uint32_t off) { return xb::nv2a_read(xb::NV2A_BASE + off, 4, &hw->nv2a); }
    void wr(uint32_t off, uint32_t v) { xb::nv2a_write(xb::NV2A_BASE + off, v, 4, &hw->nv2a); }
};

// Runs `ticks` device ticks as a guest kernel and title would see them:
// the vblank interrupt, a frame alarm re-armed from TIME_0 in its handler,
// a 1 ms PIT.  `stall_at[i]` ticks: the host stops for `stall[i]` there.
std::vector<Event> run_machine(uint64_t ticks, bool paced, const std::vector<uint64_t>& stall_at,
                               const std::vector<milliseconds>& stall) {
    Machine m;
    xb::RealtimePacer pacer(xb::DEVICE_TICKS_PER_SECOND);
    if (paced) { m.hw->realtime = &pacer; pacer.reset(m.hw->device_time); }
    m.exec->io_write(PIT_CMD, PIT_CH0_LOHI_MODE2, 1);
    m.exec->io_write(PIT_CH0, PIT_1MS & 0xFF, 1);
    m.exec->io_write(PIT_CH0, PIT_1MS >> 8, 1);
    m.wr(PCRTC + xb::pcrtc::INTR_EN, 1);
    m.wr(PTIMER + xb::ptimer::INTR_EN, 1);
    m.wr(PTIMER + xb::ptimer::ALARM_0, m.rd(PTIMER + xb::ptimer::TIME_0) + ALARM_PERIOD_NS);
    m.hw->pic.lower_irq(0);
    std::vector<Event> log;
    size_t next_stall = 0;
    for (uint64_t i = 0; i < ticks; ++i) {
        if (next_stall < stall_at.size() && i == stall_at[next_stall]) std::this_thread::sleep_for(stall[next_stall++]);
        xb::hw_tick_callback(m.hw.get());
        const uint64_t t = m.hw->device_time;
        if (m.rd(PCRTC + xb::pcrtc::INTR) & 1) {
            log.push_back({t, 'V', m.exec->io_read(ACPI_GPIO0, 1) & GPIO_FIELD});
            m.wr(PCRTC + xb::pcrtc::INTR, 1);
        }
        if (m.rd(PTIMER + xb::ptimer::INTR) & 1) {
            const uint32_t now = m.rd(PTIMER + xb::ptimer::TIME_0);
            log.push_back({t, 'A', now});
            m.wr(PTIMER + xb::ptimer::INTR, 1);
            m.wr(PTIMER + xb::ptimer::ALARM_0, now + ALARM_PERIOD_NS);
        }
        if (m.hw->pic.master.irr & 1) {
            log.push_back({t, 'P', 0});
            m.hw->pic.lower_irq(0);
        }
    }
    m.hw->realtime = nullptr;
    return log;
}

void test_machine_under_stalls() {
    std::printf("guest interrupts with host stalls of 5, 50 and 500 ms\n");
    constexpr uint64_t TICKS = xb::DEVICE_TICKS_PER_SECOND / 2;   // 500 ms of device time
    const std::vector<Event> ref = run_machine(TICKS, false, {}, {});
    const auto w0 = steady_clock::now();
    const std::vector<Event> stalled =
        run_machine(TICKS, true, {TICKS / 5, 2 * TICKS / 5, 3 * TICKS / 5},
                    {milliseconds(5), milliseconds(50), milliseconds(500)});
    const double wall_ms = duration<double, std::milli>(steady_clock::now() - w0).count();
    char what[128];
    // 500 ms paced, the 5 and 50 ms stalls caught up, the 500 ms one not; less
    // what runs unpaced: up to a pace interval after the 500 ms stall (the
    // pacer starts over at the next pace point) and after the last pace point.
    const double pace_ms = double(xb::HW_PACE_TICKS) * 1e3 / xb::DEVICE_TICKS_PER_SECOND;
    const double min_ms = 1000.0 - 2 * pace_ms;
    std::snprintf(what, sizeof what, "the paced run with stalls took %.1f ms of wall time (>= %.1f)", wall_ms, min_ms);
    check(wall_ms >= min_ms, what);
    std::snprintf(what, sizeof what, "the same %zu interrupts at the same device ticks as without stalls", ref.size());
    check(ref == stalled, what);

    // What the hardware gives over 500 ms, from the run without stalls.
    const uint32_t period = Machine().hw->nv2a.vblank_period();
    uint64_t prev_v = 0, prev_a = 0, prev_tick = 0;
    uint32_t vblanks = 0, alarms = 0, pits = 0, field_flips = 0, prev_field = ~0u;
    bool v_even = true, a_even = true, no_burst = true;
    uint64_t a_min = ~0ull, a_max = 0;
    for (const Event& e : ref) {
        if (e.kind == 'V') {
            if (prev_v) v_even &= e.tick - prev_v == period || e.tick - prev_v == period + 1;
            if (prev_field != ~0u) field_flips += e.value != prev_field;
            prev_field = e.value;
            prev_v = e.tick;
            ++vblanks;
        } else if (e.kind == 'A') {
            if (prev_a) { a_min = std::min(a_min, e.tick - prev_a); a_max = std::max(a_max, e.tick - prev_a); }
            if (prev_a && prev_tick == e.tick) no_burst = false;
            prev_a = e.tick;
            ++alarms;
        } else {
            ++pits;
        }
        prev_tick = e.tick;
    }
    a_even = a_max - a_min <= 1;
    // (Each period 11945 or 11946 ticks, the rest carried: the count from the exact rate.)
    const uint64_t exact = TICKS * 60000 / (uint64_t(xb::DEVICE_TICKS_PER_SECOND) * 1001);
    std::snprintf(what, sizeof what, "%u vblanks in 500 ms (59.94 Hz: %llu), each %u or %u ticks after the last",
                  vblanks, (unsigned long long)exact, period, period + 1);
    check((vblanks == exact || vblanks == exact + 1) && v_even, what);
    std::snprintf(what, sizeof what, "the encoder's field flips at each of the %u vblanks after the first", field_flips);
    check(field_flips + 1 == vblanks, what);
    // Alarm k fires in the tick TIME_0 crosses it: 16.683 ms = 11945.2 ticks, re-armed from the
    // TIME_0 the handler read (a tick late at most), so intervals of 11945 or 11946 ticks.
    std::snprintf(what, sizeof what, "%u frame alarms (29), intervals %llu-%llu ticks (11945-11946), none doubled",
                  alarms, (unsigned long long)a_min, (unsigned long long)a_max);
    check(alarms == 29 && a_even && a_min >= 11945 && a_max <= 11946 && no_burst, what);
    std::snprintf(what, sizeof what, "%u PIT interrupts at 1 kHz (500)", pits);
    check(pits >= 499 && pits <= 500, what);
}

// ---------------------------------------------------------------------------
// nboxkrnl's clock interrupt (HalpClockIsr): IN 0x203, 0x204, 0x205 once a
// millisecond; the increment is added to KeInterruptTime and KeSystemTime,
// 0x205 becomes KeTickCount and expires the kernel's timers.
void test_nboxkrnl_clock_under_stall() {
    std::printf("nboxkrnl clock ports with a host stall\n");
    DeviceTime t = 0;
    nboxkrnl::HostState host;
    host.device_clock = &t;
    host.boot_time = steady_clock::now();
    auto isr = [&](uint64_t& inc, uint32_t& tick_ms) {
        inc = nboxkrnl::nboxkrnl_host_read(nboxkrnl::PORT_CLOCK_INC_LOW, 4, &host);
        inc |= uint64_t(nboxkrnl::nboxkrnl_host_read(nboxkrnl::PORT_CLOCK_INC_HIGH, 4, &host)) << 32;
        tick_ms = nboxkrnl::nboxkrnl_host_read(nboxkrnl::PORT_BOOT_TIME_MS, 4, &host);
    };
    constexpr uint32_t TICKS_PER_MS = xb::DEVICE_TICKS_PER_SECOND / 1000;
    uint64_t interrupt_time = 0, max_inc = 0, inc = 0;
    uint32_t tick_ms = 0;
    bool ticks_follow = true;
    for (uint32_t ms = 1; ms <= 100; ++ms) {
        if (ms == 50) std::this_thread::sleep_for(milliseconds(30));   // the host stalls
        t += TICKS_PER_MS;
        isr(inc, tick_ms);
        interrupt_time += inc;
        max_inc = std::max(max_inc, inc);
        ticks_follow &= tick_ms == ms;
    }
    char what[128];
    std::snprintf(what, sizeof what, "100 guest ms: KeInterruptTime +%llu (1,000,000), largest increment %llu (10,000)",
                  (unsigned long long)interrupt_time, (unsigned long long)max_inc);
    check(interrupt_time == 1'000'000 && max_inc == 10'000, what);
    check(ticks_follow, "KeTickCount (port 0x205) counts guest milliseconds through the stall");
}

} // namespace

int main() {
    test_pacer_stalls();
    test_nboxkrnl_clock_under_stall();
    test_machine_under_stalls();
    std::printf("%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
