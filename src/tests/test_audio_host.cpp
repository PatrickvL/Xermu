// ---------------------------------------------------------------------------
// test_audio_host.cpp — host-side audio: the drift controller (audio_drift.hpp).
//
// A simulated producer (the emulator, at 48 kHz times 1 + d) and consumer
// (the host device at 48 kHz times the controller's ratio) share a 120 ms
// ring; the controller must settle the fill near half and the ratio near
// 1 + d for drifts within its range, saturate beyond it, and not wind up
// while the producer stalls.
// ---------------------------------------------------------------------------
#include "audio_drift.hpp"
#include <cmath>
#include <cstdint>
#include <cstdio>

using namespace xbox;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, ...) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
           fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } \
} while (0)

namespace {

struct Sim {
    static constexpr double kRate = 48000, kRing = 0.120 * 48000, kStep = 256;   // frames
    AudioDriftControl ctl;
    double fill = kRing / 2;   // frames
    double ratio = 1.0;
    double max_dev = 0;        // largest |ratio - 1| seen
    uint64_t dropped = 0, underrun = 0;

    // `seconds` of audio with producer drift `d` (the producer pushes kStep
    // frames per update; producing = false: it stalls).
    void run(double seconds, double d, bool producing = true) {
        const double dt = kStep / kRate;
        for (double t = 0; t < seconds; t += dt) {
            if (producing) fill += kStep * (1 + d);
            fill -= kStep * ratio;
            if (fill > kRing) { dropped++; fill = kRing; }
            if (fill < 0) { underrun++; fill = 0; }
            ratio = ctl.update(fill / kRing);
            max_dev = std::fmax(max_dev, std::fabs(ratio - 1));
        }
    }
};

} // namespace

int main() {
    for (double d : {0.001, -0.001, 0.003, -0.003, 0.0045}) {
        Sim s;
        s.run(120, d);
        const double f = s.fill / Sim::kRing;
        CHECK(std::fabs(f - 0.5) < 0.05, "drift %+.2f%%: fill settles at half: %.3f", d * 100, f);
        CHECK(std::fabs(s.ratio - (1 + d)) < 0.0003, "drift %+.2f%%: ratio %.5f", d * 100, s.ratio);
        CHECK(s.dropped == 0 && s.underrun == 0, "drift %+.2f%%: no drops (%llu) or underruns (%llu)", d * 100,
              (unsigned long long)s.dropped, (unsigned long long)s.underrun);
        CHECK(s.max_dev <= 0.005 + 1e-12, "drift %+.2f%%: ratio within 0.5%%: %.5f", d * 100, s.max_dev);
    }
    // Beyond the range: the ratio saturates, the ring fills (and drops).
    {
        Sim s;
        s.run(60, 0.02);
        CHECK(std::fabs(s.ratio - 1.005) < 1e-9 && s.dropped > 0, "2%% drift saturates: ratio %.5f", s.ratio);
    }
    // A stall (emulation behind): the ratio goes to its floor, then recovers
    // within seconds once audio flows again, without overshooting into drops.
    {
        Sim s;
        s.run(30, 0.0, false);
        CHECK(std::fabs(s.ratio - 0.995) < 1e-9 && s.underrun > 0, "stall: ratio at its floor %.5f", s.ratio);
        s.dropped = 0;
        s.run(60, 0.0);
        const double f = s.fill / Sim::kRing;
        CHECK(std::fabs(f - 0.5) < 0.05 && std::fabs(s.ratio - 1) < 0.0003 && s.dropped == 0,
              "after a stall: fill %.3f ratio %.5f dropped %llu", f, s.ratio, (unsigned long long)s.dropped);
    }
    printf("test_audio_host: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
