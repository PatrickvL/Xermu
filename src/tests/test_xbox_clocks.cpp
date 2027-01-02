// The Xbox timers keep time with the device clock (DEVICE_TICKS_PER_SECOND
// device ticks per second of device time), deterministically:
//   - the ACPI PM timer (port 0x8008) counts 3,375,000 per second, the
//     frequency the Xbox kernel's KeQueryPerformanceFrequency returns;
//   - the PIT counts at 1,125,000 Hz (the Xbox's 8254 clock), so a guest
//     that calibrates the PM timer against a 10 ms PIT period (11,250
//     counts) finds 33,750 ticks.
//   - the video standard: the EEPROM's 0x58 value and checksum, and the
//     vblank rate (59.94 Hz NTSC, 50 Hz PAL-I, then what the Conexant
//     encoder's programmed timing gives).
//   - the TV encoder's field (ACPI GPIO 0x80C0 bit 5) changes with every
//     vblank and holds between them.
// The ticks are driven by hand (hw_tick_callback), as the run loop does.
#include "systems/microsoft/xbox/xbox_system.hpp"
#include "test_executor.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("  %-64s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

struct Machine {
    std::unique_ptr<Executor> exec = make_test_executor();
    std::unique_ptr<systems::xbox::XboxHardware> hw;
    explicit Machine(systems::xbox::VideoStandard vs = systems::xbox::VideoStandard::Auto, bool pal60 = false) {
        systems::xbox::XboxOptions opts;
        opts.device_threads = false;   // deterministic
        opts.video_standard = vs;
        opts.pal60 = pal60;
        hw.reset(systems::xbox::xbox_setup(*exec, opts));
    }
    ~Machine() {
        if (hw) hw->stop_device_threads();
        exec->destroy();
    }
    uint32_t pm_timer() { return exec->io_read(0x8008, 4); }
    void ticks(uint64_t n) { for (uint64_t i = 0; i < n; ++i) systems::xbox::hw_tick_callback(hw.get()); }
};

void test_pm_timer_rate() {
    std::printf("ACPI PM timer\n");
    Machine m;
    const uint32_t t0 = m.pm_timer();
    m.ticks(systems::xbox::DEVICE_TICKS_PER_SECOND);
    const uint32_t one_second = m.pm_timer() - t0;
    char what[96];
    std::snprintf(what, sizeof what, "one second of device time: %u ticks (3,375,000)", one_second);
    check(one_second == 3'375'000, what);
    m.ticks(systems::xbox::DEVICE_TICKS_PER_SECOND / 100);
    const uint32_t ten_ms = m.pm_timer() - t0 - one_second;
    std::snprintf(what, sizeof what, "10 ms of device time: %u ticks (33,750)", ten_ms);
    check(ten_ms == 33'750, what);
}

void test_pit_rate() {
    std::printf("PIT input clock\n");
    const uint64_t ten_ms = systems::xbox::device_time_cycles(systems::xbox::DEVICE_TICKS_PER_SECOND / 100,
                                                     systems::xbox::PitState::PIT_HZ);
    char what[96];
    std::snprintf(what, sizeof what, "10 ms of device time: %llu PIT cycles (11,250)",
                  (unsigned long long)ten_ms);
    check(ten_ms == 11'250, what);
    const uint64_t one_s = systems::xbox::device_time_cycles(systems::xbox::DEVICE_TICKS_PER_SECOND, systems::xbox::PitState::PIT_HZ);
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
    for (uint64_t n = 0; n < systems::xbox::DEVICE_TICKS_PER_SECOND;) { n += next_irq0(); ++periods; }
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
// few milliseconds at every point.  Without a pacer the device clock runs
// as fast as the host ticks.
void test_realtime_pacing() {
    using clock = std::chrono::steady_clock;
    std::printf("Real-time pacing\n");
    Machine m;
    systems::xbox::RealtimePacer pacer(systems::xbox::DEVICE_TICKS_PER_SECOND);
    m.hw->realtime = &pacer;
    const uint64_t t0 = m.hw->device_time;
    // Start the pacer at the test's own baseline: left to its first pace()
    // call, it starts about 1024 ticks (1.4 ms) later and the lead measured
    // here includes that offset.
    pacer.reset(t0);
    const auto w0 = clock::now();
    constexpr uint64_t kTicks = systems::xbox::DEVICE_TICKS_PER_SECOND / 5;   // 200 ms of device time
    double max_lead_ms = -1e9;
    for (uint64_t i = 0; i < kTicks; ++i) {
        systems::xbox::hw_tick_callback(m.hw.get());
        if (i % 256 == 0) {
            const double guest_ms = double(m.hw->device_time - t0) * 1e3 / systems::xbox::DEVICE_TICKS_PER_SECOND;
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

// Vblanks in one second of device time.
uint32_t vblanks_per_second(Machine& m) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < systems::xbox::DEVICE_TICKS_PER_SECOND; ++i) {
        systems::xbox::hw_tick_callback(m.hw.get());
        n += m.hw->nv2a.vblank_counter == 0;
    }
    return n;
}

uint32_t ee32(Machine& m, size_t off) { uint32_t v; std::memcpy(&v, m.hw->smbus.eeprom.data + off, 4); return v; }

// Conexant registers as oxkrnl programs them for a raster of htotal x
// vtotal clocks at the TV line time line_ps over lines2 TV lines.
void program_conexant(Machine& m, uint32_t htotal, uint32_t vtotal, uint64_t line_ps, uint32_t lines2) {
    uint8_t* e = m.hw->smbus.encoder.regs;
    const uint32_t h_clko = (2 * vtotal * htotal + lines2 / 2) / lines2;
    const uint64_t num = 12ull * h_clko * 65536ull * 1000000ull, den = line_ps * 27;
    const uint32_t ratio = uint32_t((num + den / 2) / den);
    e[0x8A] = uint8_t(htotal); e[0x8E] = uint8_t(htotal >> 8 & 7);
    e[0x90] = uint8_t(vtotal); e[0x96] = uint8_t(vtotal >> 8 & 3); e[0x38] = uint8_t((vtotal >> 9) & 2);
    e[0x9C] = uint8_t(ratio); e[0x9E] = uint8_t(ratio >> 8); e[0xA0] = uint8_t(ratio >> 16 & 0x3F);
    systems::xbox::hw_encoder_written(m.hw.get());
}

void test_video_standard() {
    std::printf("video standard\n");
    char what[192];
    {
        Machine m;   // Auto, built-in EEPROM: NTSC-M, unchanged
        check(m.hw->video_standard == systems::xbox::VideoStandard::NtscM && !m.hw->pal60, "default (auto): NTSC-M in effect");
        check(ee32(m, 0x58) == 0x00400100, "default: EEPROM 0x58 = 0x00400100");
        const uint32_t n = vblanks_per_second(m);
        std::snprintf(what, sizeof what, "default: %u vblanks a second (59.94 Hz: 59 or 60)", n);
        check(n == 59 || n == 60, what);
        const uint32_t per = m.hw->nv2a.vblank_period();
        check(per == 11945 || per == 11946, "default: vblank period 11945 or 11946 ticks (716000 x 1001 / 60000 = 11945.03)");
        // The rest of each period carried into the next: over 60000 periods
        // exactly 1001 seconds of device time (716000 x 1001 ticks).
        auto nvp = std::make_unique<systems::xbox::Nv2aState>();
        auto& nv = *nvp;
        nv.device_clock_hz = 716000;
        uint64_t sum = 0, lo = ~0ull, hi = 0;
        for (int i = 0; i < 60000; ++i) {
            nv.vblank_next_period();
            sum += nv.vblank_period();
            lo = std::min<uint64_t>(lo, nv.vblank_period());
            hi = std::max<uint64_t>(hi, nv.vblank_period());
        }
        std::snprintf(what, sizeof what, "60000 vblank periods at 59.94 Hz: %llu ticks (716716000), each %llu-%llu (11945-11946)",
                      (unsigned long long)sum, (unsigned long long)lo, (unsigned long long)hi);
        check(sum == 716716000ull && lo == 11945 && hi == 11946, what);
        nv.set_refresh(50, 1);
        nv.vblank_next_period();
        check(nv.vblank_period() == 14320, "50 Hz: 14320 ticks, no rest");
        nv.set_refresh(100, 2);
        check(nv.vblank_period() == 14320, "the same rate as another fraction: the period kept");
    }
    {
        Machine m(systems::xbox::VideoStandard::PalI);
        systems::xbox::XboxEeprom ee;
        std::memcpy(ee.raw, m.hw->smbus.eeprom.data, 256);
        check(m.hw->video_standard == systems::xbox::VideoStandard::PalI, "PAL-I: in effect");
        check(ee32(m, 0x58) == 0x00800300 && ee.factory_checksum_ok(), "PAL-I: EEPROM 0x58 = 0x00800300, factory checksum ok");
        check(!(ee32(m, 0x94) & 0x00400000), "PAL-I without PAL-60: VideoFlags bit clear");
        const uint32_t n = vblanks_per_second(m);
        std::snprintf(what, sizeof what, "PAL-I: %u vblanks a second (50)", n);
        check(n == 50, what);
        check(m.hw->nv2a.raster_lines == 625, "PAL-I: RASTER counts 625 lines");
        // The encoder programmed for NTSC timing (as a PAL-60 mode): 59.94 Hz.
        program_conexant(m, 780, 525, 63555556, 525);
        const double hz = double(m.hw->nv2a.refresh_num) / double(m.hw->nv2a.refresh_den);
        std::snprintf(what, sizeof what, "Conexant 780 x 525 at NTSC line time: %.3f Hz (59.94)", hz);
        check(hz > 59.93 && hz < 59.95 && m.hw->nv2a.raster_lines == 525, what);
        program_conexant(m, 864, 625, 64000000, 625);
        const double hz50 = double(m.hw->nv2a.refresh_num) / double(m.hw->nv2a.refresh_den);
        std::snprintf(what, sizeof what, "Conexant 864 x 625 at PAL line time: %.3f Hz (50)", hz50);
        check(hz50 > 49.99 && hz50 < 50.01, what);
        // A kernel-programmed CRTC (TV / flat-panel mode, CR28 depth set):
        // RASTER counts its vertical total, 750 for 720p (oxkrnl's vt = 748:
        // CR06 0xEC, CR07 bit 5 for bit 9), whatever the
        // encoder's line count.
        auto& nv = m.hw->nv2a;
        nv.crtc_cr[0x06] = 748 & 0xFF; nv.crtc_cr[0x07] = 0x20; nv.crtc_cr[0x25] = 0; nv.crtc_cr[0x28] = 0x83;
        std::snprintf(what, sizeof what, "CRTC vertical total 748 + 2: RASTER counts %u lines (750)", nv.raster_total());
        check(nv.raster_total() == 750, what);
        nv.crtc_cr[0x06] = (1125 - 2) & 0xFF; nv.crtc_cr[0x07] = 0x00; nv.crtc_cr[0x25] = 0x01;   // 1123 = 0x463
        std::snprintf(what, sizeof what, "CRTC vertical total 1123 + 2 (bit 10 in CR25): %u lines (1125)", nv.raster_total());
        check(nv.raster_total() == 1125, what);
        nv.crtc_cr[0x28] = 0;
        check(nv.raster_total() == 625, "CRTC not in the TV mode: the encoder's 625 lines");
    }
    {
        Machine m(systems::xbox::VideoStandard::PalI, true);
        systems::xbox::XboxEeprom ee;
        std::memcpy(ee.raw, m.hw->smbus.eeprom.data, 256);
        check(m.hw->pal60 && (ee32(m, 0x94) & 0x00400000) && ee.user_checksum_ok(),
              "PAL-I + PAL-60: VideoFlags bit 0x00400000, user checksum ok");
    }
    {
        // PAL-60 only with PAL-I: NTSC-M ignores the request.
        Machine m(systems::xbox::VideoStandard::NtscM, true);
        check(!m.hw->pal60 && !(ee32(m, 0x94) & 0x00400000), "NTSC-M + PAL-60 asked: no bit, pal60 false");
        const uint32_t n = vblanks_per_second(m);
        std::snprintf(what, sizeof what, "NTSC-M + PAL-60 asked: %u vblanks a second (59.94 Hz: 59 or 60)", n);
        check((n == 59 || n == 60) && m.hw->nv2a.vblank_period() >= 11945 && m.hw->nv2a.vblank_period() <= 11946, what);
    }
    {
        // Auto keeps an imported EEPROM's standard; an explicit one overwrites it.
        Machine m;
        uint8_t img[256] = {};
        uint32_t pal = 0x00800300, flags = 0x00400000;
        std::memcpy(img + 0x58, &pal, 4);
        std::memcpy(img + 0x94, &flags, 4);
        systems::xbox::xbox_apply_video_standard(m.hw.get(), img);
        check(m.hw->video_standard == systems::xbox::VideoStandard::PalI && m.hw->pal60 && ee32(m, 0x58) == 0x00800300,
              "auto + imported PAL EEPROM: PAL-I and its PAL-60 bit kept");
        m.hw->video_standard_requested = systems::xbox::VideoStandard::NtscM;
        systems::xbox::xbox_apply_video_standard(m.hw.get(), img);
        uint32_t v; std::memcpy(&v, img + 0x58, 4);
        check(m.hw->video_standard == systems::xbox::VideoStandard::NtscM && !m.hw->pal60 && v == 0x00400100 &&
              ee32(m, 0x58) == 0x00400100, "explicit NTSC-M overwrites an imported PAL EEPROM (both copies)");
    }
    systems::xbox::VideoStandard v{};
    check(systems::xbox::video_standard_from_name("pal-i", v) && v == systems::xbox::VideoStandard::PalI &&
          systems::xbox::video_standard_from_name("auto", v) && v == systems::xbox::VideoStandard::Auto &&
          !systems::xbox::video_standard_from_name("secam", v), "names: pal-i, auto; secam refused");
}

} // namespace

// D3D's vblank handler reads the field at 0x80C0 bit 5; XMV playback waits
// for an even field before its clock starts, so a level stuck at one value
// stalls every movie.
void test_encoder_field() {
    std::printf("encoder field\n");
    Machine m;
    // To the first vblank.
    while (true) { systems::xbox::hw_tick_callback(m.hw.get()); if (m.hw->nv2a.vblank_counter == 0) break; }
    uint32_t prev = m.exec->io_read(0x80C0, 1) & 0x20, changes = 0, steady = 1;
    for (int field = 0; field < 8; ++field) {
        for (int i = 0; i < 1000; ++i) {        // a few reads within the field: the level holds
            systems::xbox::hw_tick_callback(m.hw.get());
            if (m.hw->nv2a.vblank_counter == 0) break;
            steady &= (m.exec->io_read(0x80C0, 1) & 0x20) == prev;
        }
        while (m.hw->nv2a.vblank_counter != 0) systems::xbox::hw_tick_callback(m.hw.get());
        const uint32_t now = m.exec->io_read(0x80C0, 1) & 0x20;
        changes += now != prev;
        prev = now;
    }
    check(changes == 8, "0x80C0 bit 5 changes at each of 8 vblanks");
    check(steady == 1, "0x80C0 bit 5 holds between vblanks");
    m.exec->io_write(0x80C0, 0x01, 1);          // the other bits stay stored
    check((m.exec->io_read(0x80C0, 1) & ~0x20u) == 0x01, "0x80C0's other bits read back");
}

// The guest TSC (RDTSC; the XDK's and nxdk's QueryPerformanceCounter) and
// the frequency a guest derives for it.  nxdk's QueryPerformanceFrequency
// reads EBL_CR_POWERON (MSR 0x2A, the core/bus ratio) and the FSB clock
// register 0x6C of PCI 0:0.3 (byte 0 divider, byte 1 multiplier of the
// 16.667 MHz crystal), and falls back to 733,333,333 when it finds neither.
// With an unmodelled MSR (0: ratio 5.0) and an absent device (all ones) it
// derived 83.3 MHz: a QueryPerformanceCounter delta over 50 ms of guest time
// read 438 ms, 8.8 times too long.
void test_tsc_frequency() {
    std::printf("Guest TSC frequency\n");
#if !defined(__x86_64__) && !defined(_M_X64)
    // The RDMSR below runs guest code; hosts without the x86-64 backend
    // (doc/design/arm64-host.md) cannot.
    std::printf("  [skip] no CPU backend on this host\n");
#else
    Machine m;
    // PCI 0:0.3, register 0x6C, as HalReadWritePCISpace(0, 0x60, 0x6C) reads it.
    m.exec->io_write(0x0CF8, 0x80000000u | (0u << 16) | (0u << 11) | (3u << 8) | 0x6Cu, 4);
    const uint32_t fsbreg = m.exec->io_read(0x0CFC, 4);
    // RDMSR with ECX = 0x2A: mov ecx, 0x2A ; rdmsr ; hlt
    const uint8_t code[] = { 0xB9, 0x2A, 0x00, 0x00, 0x00, 0x0F, 0x32, 0xF4 };
    m.exec->load_guest(0x1000, code, sizeof code);
    m.exec->run(0x1000, 1000);
    const uint64_t poweron = (uint64_t(m.exec->ctx.gp[GP_EDX]) << 32) | m.exec->ctx.gp[GP_EAX];
    // nxdk's tsc_freq_init (lib/winapi/profiling.c), the multiplier of
    // its table's 5.5 entry being the pattern 0b000100.
    const uint64_t pattern = (poweron >> 22) & 0b101111;
    char what[96];
    std::snprintf(what, sizeof what, "EBL_CR_POWERON ratio pattern 0x%02llx: 5.5 (0x04)", (unsigned long long)pattern);
    check(pattern == 0b000100, what);
    const uint64_t div = fsbreg & 0xFF, mul = (fsbreg >> 8) & 0xFF;
    check(div != 0 && mul != 0 && fsbreg != 0xFFFFFFFFu, "PCI 0:0.3 reg 0x6C present, divider and multiplier nonzero");
    const uint64_t fsb = div ? (16'666'666'666ull / div) * mul : 0;   // 0.001 Hz units
    const uint64_t freq = fsb * 55 / 10 / 1000;
    std::snprintf(what, sizeof what, "frequency a guest derives: %llu Hz (733,333,333)", (unsigned long long)freq);
    check(freq == 733'333'333, what);
    check(freq == systems::xbox::XBOX_CPU_HZ, "the same as the TSC's rate (XBOX_CPU_HZ)");

    // Over 50 ms of device time (what a Sleep(50) takes) the TSC, divided by
    // that frequency, and the PM timer, divided by its, both read 50 ms.
    const uint64_t tsc0 = m.exec->read_tsc();
    const uint32_t pm0 = m.pm_timer();
    m.ticks(systems::xbox::DEVICE_TICKS_PER_SECOND / 20);
    const uint64_t tsc = m.exec->read_tsc() - tsc0;
    const uint32_t pm = m.pm_timer() - pm0;
    const double tsc_ms = double(tsc) * 1000.0 / double(freq), pm_ms = double(pm) * 1000.0 / 3'375'000.0;
    std::snprintf(what, sizeof what, "50 ms of device time: TSC %.3f ms, PM timer %.3f ms", tsc_ms, pm_ms);
    check(tsc_ms > 49.99 && tsc_ms < 50.01 && pm_ms > 49.99 && pm_ms < 50.01, what);
#endif
}

// The TSC follows the CPU's steps into the tick: a read that moved on by
// some cycles sees those cycles, not at least TSC_STEP (which ran the
// counter ahead of the device clock in RDTSC-heavy code, and then held it);
// steps past the next tick (a dispatch that overshoots it, cycle time) keep
// counting; a read with no step passed still sees time move.
void test_tsc_reads() {
    std::printf("TSC reads\n");
    Machine m;
    m.exec->tick_counter = 100;
    const uint64_t a = m.exec->read_tsc();
    m.exec->tick_counter = 110;
    const uint64_t b = m.exec->read_tsc();
    check(b - a >= 9 && b - a <= 11, "10 steps later: about 10 cycles on");
    const uint64_t c = m.exec->read_tsc();
    check(c > b, "no step later: still on");
    m.exec->tick_counter = 100 + 3 * systems::xbox::DEVICE_STEPS_PER_TICK;
    const uint64_t d = m.exec->read_tsc();
    check(d - a >= 3 * 1024 - 2 && d - a <= 3 * 1024 + 2, "3 ticks of steps past the tick: about 3072 cycles on");
    m.exec->tick_counter = 0;
}

int main() {
    test_tsc_reads();
    test_tsc_frequency();
    test_pm_timer_rate();
    test_pit_rate();
    test_pm_timer_against_pit();
    test_realtime_pacing();
    test_video_standard();
    test_encoder_field();
    std::printf("%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
