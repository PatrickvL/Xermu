// ---------------------------------------------------------------------------
// test_audio_host.cpp — host-side audio: the drift controller (audio_drift.hpp).
//
// A simulated producer (the emulator, at 48 kHz times 1 + d) and consumer
// (the host device at 48 kHz times the controller's ratio) share a 120 ms
// ring; the controller must settle the fill near half and the ratio near
// 1 + d for drifts within its range, saturate beyond it, and not wind up
// while the producer stalls.
//
// Host 5.1 (xbox/surround_tap.hpp): GP ring blocks to channels by mixbin,
// the 5.1 frames' order and conversion, the pattern's detection and loss,
// and the stereo downmix for devices without six channels.
// ---------------------------------------------------------------------------
#include "audio_drift.hpp"
#include "xbox/surround_tap.hpp"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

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

// A GP DMA block of 32 24-bit words: value base + i (two's complement, 24 bits).
static void block(SurroundFrame& f, uint32_t dsp_addr, int32_t base, uint32_t buf_id = 0xE, uint32_t words = 32) {
    uint8_t buf[64 * 4];
    for (uint32_t i = 0; i < words; ++i) {
        const uint32_t u = (uint32_t)(base + (int32_t)i * 256) & 0xFFFFFF;
        memcpy(buf + i * 4, &u, 4);
    }
    f.dma(buf_id, dsp_addr, 4, buf, words * 4);
}

static void test_surround() {
    using namespace surround;
    // Mixbins by DSP address (X:$1400 + 32 * bin), whatever the order the
    // GP writes them in; other transfers are not taken.
    SurroundFrame f;
    const uint32_t order[6] = {0, 2, 1, 4, 5, 3};          // (the ring order DirectSound's GP uses)
    for (uint32_t k = 0; k < 6; ++k) block(f, MIXBUF_X + 32 * order[k], (int32_t)(order[k] + 1) * 0x10000);
    block(f, MIXBUF_X + 16, 0x7F0000);                     // not a bin's start
    block(f, MIXBUF_X + 32 * 6, 0x7F0000);                 // past the six bins
    block(f, MIXBUF_X, 0x7F0000, 0xF);                     // plain scratch, not circular
    block(f, MIXBUF_X, 0x7F0000, 0xE, 16);                 // not a whole frame
    CHECK(f.bins == ALL_BINS, "all six bins: %02X", f.bins);
    CHECK(f.s[0][0] == 0x10000 && f.s[3][0] == 0x40000 && f.s[5][31] == 0x60000 + 31 * 256,
          "bin samples kept by bin");
    SurroundTap tap;
    tap.enabled = true;
    CHECK(!tap.active(), "not active before the pattern");
    tap.frame(f);
    CHECK(tap.active() && tap.count == FRAME, "active after a frame with six bins (%u frames)", tap.count);
    int16_t out[40 * CHANNELS];
    tap.take(out, 40);
    bool order_ok = true;
    for (uint32_t i = 0; i < 32; ++i)
        for (uint32_t ch = 0; ch < CHANNELS; ++ch)
            order_ok &= out[i * CHANNELS + ch] == (int16_t)(((int32_t)(ch + 1) * 0x10000 + (int32_t)i * 256) >> 8);
    CHECK(order_ok, "5.1 frames in mixbin order FL FR FC LFE BL BR, 24 -> 16 bits");
    bool pad_ok = true;
    for (uint32_t i = 32 * CHANNELS; i < 40 * CHANNELS; ++i) pad_ok &= out[i] == 0;
    CHECK(pad_ok && tap.padded == 8, "silence when the tap runs short (%llu)", (unsigned long long)tap.padded);
    // Negative samples: arithmetic shift.
    SurroundFrame g;
    for (uint32_t b = 0; b < 6; ++b) block(g, MIXBUF_X + 32 * b, -0x800000);
    tap.frame(g);
    tap.take(out, 1);
    CHECK(out[0] == -32768 && out[5] == -32768, "full scale negative: %d", out[0]);
    // Bounded: the oldest frames go.
    for (int k = 0; k < 40; ++k) tap.frame(g);
    CHECK(tap.count == SurroundTap::kMaxFrames && tap.dropped > 0, "bounded at %u frames", tap.count);
    // Frames without the pattern: still active for a few, then not (and emptied).
    SurroundFrame none;
    for (uint32_t k = 0; k < SurroundTap::kMissLimit; ++k) tap.frame(none);
    CHECK(tap.active(), "a few frames without the pattern keep it");
    tap.frame(none);
    CHECK(!tap.active() && tap.count == 0, "then stereo again");
    // Not wanted by the host: never active.
    SurroundTap off;
    off.frame(f);
    CHECK(!off.active(), "host setting off: not active");

    // Downmix: L = FL + 0.7071 (FC + BL), R = FR + 0.7071 (FC + BR), no LFE, saturated.
    const int16_t in[3 * 6] = {
        1000, -2000, 0, 30000, 0, 0,          // front only: unchanged, LFE dropped
        0, 0, 10000, 0, 4000, -4000,          // center and backs
        32767, 32767, 32767, 0, 32767, 32767, // full scale everywhere: clamps
    };
    int16_t two[3 * 2];
    downmix(in, two, 3);
    CHECK(two[0] == 1000 && two[1] == -2000, "front only: %d %d", two[0], two[1]);
    CHECK(two[2] == 9899 && two[3] == 4243, "center + backs: %d %d", two[2], two[3]);
    CHECK(two[4] == 32767 && two[5] == 32767, "saturates: %d %d", two[4], two[5]);
}

} // namespace

int main() {
    test_surround();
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
