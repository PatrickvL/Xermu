// ---------------------------------------------------------------------------
// test_apu_vp.cpp — Unit test for host audio output: the voice processor's
// sample generation (ADPCM decoding, PCM formats, resampling, envelopes,
// volumes and mixbins) and the AC'97 controller's bus-master DMA
// (descriptor walk, CIV/LVI/PICB, status bits and the interrupt) with its
// audio sink.
// ---------------------------------------------------------------------------

#include "xbox/ac97.hpp"
#include "xbox/apu.hpp"
#include "xbox/apu_vp.hpp"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

using namespace xbox;

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, ...) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
           fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } \
} while (0)

// ---- AC'97 bus master -------------------------------------------------------

namespace {

// Records what reaches the host.
struct CaptureSink final : AudioSink {
    std::vector<int16_t> samples;
    uint32_t rate = 0, channels = 0, pushes = 0;
    void push(const int16_t* s, uint32_t frames, uint32_t r, uint32_t ch) override {
        samples.insert(samples.end(), s, s + frames * ch);
        rate = r;
        channels = ch;
        ++pushes;
    }
};

struct AciRig {
    std::vector<uint8_t> ram = std::vector<uint8_t>(0x100000);
    Ac97State ac;
    CaptureSink sink;
    bool irq = false;
    uint32_t irq_edges = 0;

    AciRig() {
        ac.ram = ram.data();
        ac.ram_size = (uint32_t)ram.size();
        ac.sink = &sink;
        ac.irq_callback = [](void* u, bool level) {
            auto* r = static_cast<AciRig*>(u);
            if (level && !r->irq) ++r->irq_edges;
            r->irq = level;
        };
        ac.irq_user = this;
    }
    void w8(uint32_t off, uint8_t v) { ac97_write(ACI_BASE + off, v, 1, &ac); }
    void w16(uint32_t off, uint16_t v) { ac97_write(ACI_BASE + off, v, 2, &ac); }
    void w32(uint32_t off, uint32_t v) { ac97_write(ACI_BASE + off, v, 4, &ac); }
    uint32_t r8(uint32_t off) { return ac97_read(ACI_BASE + off, 1, &ac); }
    uint32_t r16(uint32_t off) { return ac97_read(ACI_BASE + off, 2, &ac); }
    uint32_t r32(uint32_t off) { return ac97_read(ACI_BASE + off, 4, &ac); }
    void bd(uint32_t list, uint32_t i, uint32_t addr, uint32_t samples, uint32_t flags) {
        const uint32_t d[2] = {addr, samples | flags};
        memcpy(ram.data() + list + i * 8, d, 8);
    }
    // Device ticks for `frames` sample frames at 48 kHz.
    void run_frames(uint32_t frames) {
        const uint64_t ticks = (uint64_t)frames * DEVICE_TICKS_PER_SECOND / ac97::RATE + 1;
        for (uint64_t t = 0; t < ticks; ++t) ac.device_tick();
    }
};

} // namespace

static void test_aci_dma() {
    constexpr uint32_t PO = 0x110, BDL = 0x1000, BUF0 = 0x2000, BUF1 = 0x3000;
    AciRig r;
    // Buffer 0: 8 stereo frames (16 samples), ramp; buffer 1: 4 frames.
    for (int i = 0; i < 16; ++i) { int16_t v = (int16_t)(i * 100); memcpy(r.ram.data() + BUF0 + i * 2, &v, 2); }
    for (int i = 0; i < 8; ++i) { int16_t v = (int16_t)(-i * 100); memcpy(r.ram.data() + BUF1 + i * 2, &v, 2); }
    r.bd(BDL, 0, BUF0, 16, ac97::BD_IOC);
    r.bd(BDL, 1, BUF1, 8, ac97::BD_IOC | ac97::BD_BUP);
    r.w16(ac97::CODEC_MASTER_VOL, 0);       // unmuted, 0 dB
    r.w16(ac97::CODEC_PCM_VOL, 0x0808);
    r.w32(PO + ac97::CH_BDBAR, BDL);
    r.w8(PO + ac97::CH_LVI, 1);
    CHECK(r.r16(PO + ac97::CH_SR) == ac97::SR_DCH, "halted before RPBM: SR=%X", r.r16(PO + ac97::CH_SR));
    r.w8(PO + ac97::CH_CR, ac97::CR_RPBM | ac97::CR_IOCE | ac97::CR_LVBIE);
    CHECK(r.r8(PO + ac97::CH_CIV) == 0 && r.r16(PO + ac97::CH_PICB) == 16 && r.r8(PO + ac97::CH_PIV) == 1,
          "started on descriptor 0: CIV %u PICB %u PIV %u", r.r8(PO + ac97::CH_CIV), r.r16(PO + ac97::CH_PICB),
          r.r8(PO + ac97::CH_PIV));

    r.run_frames(4);
    CHECK(r.r16(PO + ac97::CH_PICB) == 8 && !r.irq, "half of buffer 0: PICB %u", r.r16(PO + ac97::CH_PICB));
    r.run_frames(4);
    CHECK(r.r8(PO + ac97::CH_CIV) == 1 && (r.r16(PO + ac97::CH_SR) & ac97::SR_BCIS) && r.irq,
          "buffer 0 done: CIV %u SR %X irq %d", r.r8(PO + ac97::CH_CIV), r.r16(PO + ac97::CH_SR), r.irq);
    CHECK(r.r32(ac97::GLOB_STA) & ac97::STA_CH_INT[ac97::CH_PO], "Global Status PCM-out interrupt: %X",
          r.r32(ac97::GLOB_STA));
    r.w16(PO + ac97::CH_SR, ac97::SR_BCIS);   // ack
    CHECK(!r.irq && !(r.r16(PO + ac97::CH_SR) & ac97::SR_BCIS), "BCIS cleared, interrupt off");

    // Buffer 1 is the last valid one: LVBCI + BCIS, and the MCPX goes on
    // from descriptor 0 (no halt).
    r.run_frames(4);
    const uint32_t sr = r.r16(PO + ac97::CH_SR);
    CHECK((sr & (ac97::SR_LVBCI | ac97::SR_BCIS | ac97::SR_CELV)) == (ac97::SR_LVBCI | ac97::SR_BCIS | ac97::SR_CELV) &&
          !(sr & ac97::SR_DCH) && r.r8(PO + ac97::CH_CIV) == 0 && r.irq,
          "last valid buffer done, wraps to 0: SR %X CIV %u", sr, r.r8(PO + ac97::CH_CIV));
    r.w16(PO + ac97::CH_SR, ac97::SR_LVBCI | ac97::SR_BCIS);
    r.ac.flush();
    CHECK(r.sink.samples.size() == 24 && r.sink.rate == 48000 && r.sink.channels == 2,
          "12 frames to the sink at 48 kHz stereo: %zu samples, %u Hz, %u ch", r.sink.samples.size(),
          r.sink.rate, r.sink.channels);
    bool same = r.sink.samples.size() == 24;
    for (int i = 0; same && i < 16; ++i) same = r.sink.samples[i] == i * 100;
    for (int i = 0; same && i < 8; ++i) same = r.sink.samples[16 + i] == -i * 100;
    CHECK(same, "samples as in the buffers, in order");

    // Pause: DCH, no progress; resume where it was.
    r.run_frames(2);
    r.w8(PO + ac97::CH_CR, ac97::CR_IOCE | ac97::CR_LVBIE);
    const uint32_t picb = r.r16(PO + ac97::CH_PICB);
    r.run_frames(4);
    CHECK((r.r16(PO + ac97::CH_SR) & ac97::SR_DCH) && r.r16(PO + ac97::CH_PICB) == picb && picb == 12,
          "paused: DCH, PICB stays %u", r.r16(PO + ac97::CH_PICB));
    r.w8(PO + ac97::CH_CR, ac97::CR_RPBM | ac97::CR_IOCE | ac97::CR_LVBIE);
    r.run_frames(1);
    CHECK(r.r16(PO + ac97::CH_PICB) == 10, "resumed mid-buffer: PICB %u", r.r16(PO + ac97::CH_PICB));

    // DirectSound's way: reset, CIV and PICB written (start mid-buffer).
    r.w8(PO + ac97::CH_CR, ac97::CR_RR);
    CHECK(r.r16(PO + ac97::CH_SR) == ac97::SR_DCH && r.r8(PO + ac97::CH_CR) == 0 && r.r32(PO) == 0,
          "reset: halted, cleared");
    r.w32(PO + ac97::CH_BDBAR, BDL);
    r.w8(PO + ac97::CH_CIV, 1);
    r.w8(PO + ac97::CH_LVI, 1);
    r.w16(PO + ac97::CH_PICB, 4);             // last 2 frames of buffer 1
    r.sink.samples.clear();
    r.w8(PO + ac97::CH_CR, ac97::CR_RPBM);
    r.run_frames(2);
    r.ac.flush();
    CHECK(r.sink.samples.size() == 4 && r.sink.samples[0] == -400 && r.sink.samples[3] == -700,
          "started at CIV 1, 4 samples left: %zu, first %d", r.sink.samples.size(),
          r.sink.samples.empty() ? 0 : r.sink.samples[0]);
    CHECK(r.r8(PO + ac97::CH_CIV) == 0 && !r.irq, "wrapped; no interrupt without enables (SR %X)",
          r.r16(PO + ac97::CH_SR));

    // Codec volume: master -6 dB (4 steps of 1.5 dB) halves (about).
    r.w16(ac97::CODEC_MASTER_VOL, 0x0404);
    r.sink.samples.clear();
    r.run_frames(8);
    r.ac.flush();
    CHECK(r.sink.samples.size() >= 4 && r.sink.samples[2] == (int16_t)((200 * 32846) >> 16),
          "codec attenuation: %d", r.sink.samples.size() >= 4 ? r.sink.samples[2] : 0);
    r.w16(ac97::CODEC_MASTER_VOL, 0x8000);    // mute
    r.sink.samples.clear();
    r.run_frames(8);
    r.ac.flush();
    bool silent = !r.sink.samples.empty();
    for (int16_t v : r.sink.samples) silent &= v == 0;
    CHECK(silent, "muted codec: silence (%zu samples)", r.sink.samples.size());

    // S/PDIF runs too, raising its own Global Status bit (4 on the MCPX).
    AciRig s;
    s.bd(BDL, 0, BUF0, 4, ac97::BD_IOC);
    s.w32(0x170 + ac97::CH_BDBAR, BDL);
    s.w8(0x170 + ac97::CH_CR, ac97::CR_RPBM | ac97::CR_IOCE);
    s.run_frames(2);
    CHECK(s.irq && (s.r32(ac97::GLOB_STA) & 0x10) && s.sink.samples.empty(),
          "S/PDIF buffer done: GLOB_STA %X, nothing to the host", s.r32(ac97::GLOB_STA));
}

int main() {
    test_aci_dma();
    printf("test_apu_vp: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
