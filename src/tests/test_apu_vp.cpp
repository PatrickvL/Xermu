// ---------------------------------------------------------------------------
// test_apu_vp.cpp — Unit test for host audio output: the voice processor's
// sample generation (ADPCM decoding, PCM formats, resampling, envelopes,
// volumes and mixbins) and the AC'97 controller's bus-master DMA
// (descriptor walk, CIV/LVI/PICB, status bits and the interrupt) with its
// audio sink.
// ---------------------------------------------------------------------------

#include "systems/microsoft/xbox/chips.hpp"
#include "systems/microsoft/xbox/pci.hpp"
#include "chip/sound/mcpx_apu/mcpx_apu.hpp"
#include "systems/microsoft/xbox/device_clock.hpp"
#include "chip/sound/mcpx_apu/mcpx_apu_vp.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

using namespace systems::xbox;
using namespace chip;

// An APU on the machine's device clock.
static std::unique_ptr<McpxApu> make_apu() {
    auto a = std::make_unique<McpxApu>();
    a->tick_hz = DEVICE_TICKS_PER_SECOND;
    return a;
}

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
        ac.mem = {ram.data(), (uint32_t)ram.size()};
        ac.sink = &sink;
        ac.irq = {[](void* u, unsigned, bool level) {
            auto* r = static_cast<AciRig*>(u);
            if (level && !r->irq) ++r->irq_edges;
            r->irq = level;
        }, this, 0};
    }
    void w8(uint32_t off, uint8_t v) { Ac97State::mmio_write(off, v, 1, &ac); }
    void w16(uint32_t off, uint16_t v) { Ac97State::mmio_write(off, v, 2, &ac); }
    void w32(uint32_t off, uint32_t v) { Ac97State::mmio_write(off, v, 4, &ac); }
    uint32_t r8(uint32_t off) { return Ac97State::mmio_read(off, 1, &ac); }
    uint32_t r16(uint32_t off) { return Ac97State::mmio_read(off, 2, &ac); }
    uint32_t r32(uint32_t off) { return Ac97State::mmio_read(off, 4, &ac); }
    void bd(uint32_t list, uint32_t i, uint32_t addr, uint32_t samples, uint32_t flags) {
        const uint32_t d[2] = {addr, samples | flags};
        memcpy(ram.data() + list + i * 8, d, 8);
    }
    // Device ticks for `frames` sample frames at 48 kHz.
    void run_frames(uint32_t frames) {
        const uint64_t ticks = (uint64_t)frames * DEVICE_TICKS_PER_SECOND / chip::ac97::RATE + 1;
        for (uint64_t t = 0; t < ticks; ++t) ac.device_tick();
    }
};

} // namespace

// Six-channel PCM out (Global Control mode 2): memory in the ICH's order
// FL FR RL RR FC LFE, to the sink as FL FR FC LFE RL RR.
static void test_aci_six_channels() {
    constexpr uint32_t PO = 0x110, BDL = 0x1000, BUF0 = 0x2000;
    AciRig r;
    for (int i = 0; i < 12; ++i) { int16_t v = (int16_t)(100 + i); memcpy(r.ram.data() + BUF0 + i * 2, &v, 2); }
    r.bd(BDL, 0, BUF0, 12, 0);
    r.w32(chip::ac97::GLOB_CNT, r.r32(chip::ac97::GLOB_CNT) | (2u << chip::ac97::CNT_PCM_SHIFT));
    r.w32(PO + chip::ac97::CH_BDBAR, BDL);
    r.w8(PO + chip::ac97::CH_LVI, 0);
    r.w8(PO + chip::ac97::CH_CR, chip::ac97::CR_RPBM);
    r.run_frames(2);
    r.ac.flush();
    static const int16_t want[12] = {100, 101, 104, 105, 102, 103, 106, 107, 110, 111, 108, 109};
    const size_t got = r.sink.samples.size();
    bool same = r.sink.channels == 6 && got >= 12;
    for (int i = 0; same && i < 12; ++i) same = r.sink.samples[i] == want[i];
    CHECK(same, "6 channels reordered to FL FR FC LFE RL RR: %u ch, %zu samples, [2..5] %d %d %d %d",
          r.sink.channels, got, got >= 6 ? r.sink.samples[2] : 0, got >= 6 ? r.sink.samples[3] : 0,
          got >= 6 ? r.sink.samples[4] : 0, got >= 6 ? r.sink.samples[5] : 0);
}

static void test_aci_dma() {
    constexpr uint32_t PO = 0x110, BDL = 0x1000, BUF0 = 0x2000, BUF1 = 0x3000;
    AciRig r;
    // Buffer 0: 64 stereo frames (128 samples), ramp; buffer 1: 32 frames.
    for (int i = 0; i < 128; ++i) { int16_t v = (int16_t)(i * 100); memcpy(r.ram.data() + BUF0 + i * 2, &v, 2); }
    for (int i = 0; i < 64; ++i) { int16_t v = (int16_t)(-i * 100); memcpy(r.ram.data() + BUF1 + i * 2, &v, 2); }
    r.bd(BDL, 0, BUF0, 128, chip::ac97::BD_IOC);
    r.bd(BDL, 1, BUF1, 64, chip::ac97::BD_IOC | chip::ac97::BD_BUP);
    r.w32(PO + chip::ac97::CH_BDBAR, BDL);
    r.w8(PO + chip::ac97::CH_LVI, 1);
    CHECK(r.r16(PO + chip::ac97::CH_SR) == chip::ac97::SR_DCH, "halted before RPBM: SR=%X", r.r16(PO + chip::ac97::CH_SR));
    CHECK((r.r32(chip::ac97::GLOB_STA) & 0x00300100) == 0x00300100, "Global Status: codec ready, 4/6-channel capable: %X",
          r.r32(chip::ac97::GLOB_STA));
    // The FIFO fills at once (64 samples fetched); PIV reads CIV.
    r.w8(PO + chip::ac97::CH_CR, chip::ac97::CR_RPBM | chip::ac97::CR_IOCE | chip::ac97::CR_LVBIE);
    CHECK(r.r8(PO + chip::ac97::CH_CIV) == 0 && r.r16(PO + chip::ac97::CH_PICB) == 64 && r.r8(PO + chip::ac97::CH_PIV) == 0,
          "started on descriptor 0, FIFO filled: CIV %u PICB %u PIV %u", r.r8(PO + chip::ac97::CH_CIV),
          r.r16(PO + chip::ac97::CH_PICB), r.r8(PO + chip::ac97::CH_PIV));

    // A burst of 16 samples each 8 stereo frames played.
    r.run_frames(7);
    CHECK(r.r16(PO + chip::ac97::CH_PICB) == 64 && !r.irq, "7 frames: no burst yet, PICB %u", r.r16(PO + chip::ac97::CH_PICB));
    r.run_frames(1);
    CHECK(r.r16(PO + chip::ac97::CH_PICB) == 48 && !r.irq, "8 frames: one burst, PICB %u", r.r16(PO + chip::ac97::CH_PICB));
    // Buffer 0 is done when its last burst is fetched, 32 frames before
    // it is played out.
    r.run_frames(23);
    CHECK(r.r8(PO + chip::ac97::CH_CIV) == 0 && r.r16(PO + chip::ac97::CH_PICB) == 16 && !r.irq, "31 frames: CIV %u PICB %u",
          r.r8(PO + chip::ac97::CH_CIV), r.r16(PO + chip::ac97::CH_PICB));
    r.run_frames(1);
    CHECK(r.r8(PO + chip::ac97::CH_CIV) == 1 && r.r8(PO + chip::ac97::CH_PIV) == 1 && r.r16(PO + chip::ac97::CH_PICB) == 64 &&
              (r.r16(PO + chip::ac97::CH_SR) & chip::ac97::SR_BCIS) && r.irq,
          "buffer 0 fetched: CIV %u PIV %u PICB %u SR %X irq %d", r.r8(PO + chip::ac97::CH_CIV), r.r8(PO + chip::ac97::CH_PIV),
          r.r16(PO + chip::ac97::CH_PICB), r.r16(PO + chip::ac97::CH_SR), r.irq);
    CHECK(r.r32(chip::ac97::GLOB_STA) & chip::ac97::STA_CH_INT[chip::ac97::CH_PO], "Global Status PCM-out interrupt: %X",
          r.r32(chip::ac97::GLOB_STA));
    r.w16(PO + chip::ac97::CH_SR, chip::ac97::SR_BCIS);   // ack
    CHECK(!r.irq && !(r.r16(PO + chip::ac97::CH_SR) & chip::ac97::SR_BCIS), "BCIS cleared, interrupt off");

    // Buffer 1 is the last valid one: LVBCI + BCIS, and the MCPX goes on
    // from descriptor 0 (no halt, CELV clear).
    r.run_frames(32);
    const uint32_t sr = r.r16(PO + chip::ac97::CH_SR);
    CHECK(sr == (chip::ac97::SR_LVBCI | chip::ac97::SR_BCIS) && r.r8(PO + chip::ac97::CH_CIV) == 0 &&
              r.r8(PO + chip::ac97::CH_PIV) == 0 && r.irq,
          "last valid buffer done, wraps to 0: SR %X CIV %u PIV %u", sr, r.r8(PO + chip::ac97::CH_CIV),
          r.r8(PO + chip::ac97::CH_PIV));
    r.w16(PO + chip::ac97::CH_SR, chip::ac97::SR_LVBCI | chip::ac97::SR_BCIS);
    r.run_frames(32);
    r.ac.flush();
    CHECK(r.sink.samples.size() == 192 && r.sink.rate == 48000 && r.sink.channels == 2,
          "96 frames to the sink at 48 kHz stereo: %zu samples, %u Hz, %u ch", r.sink.samples.size(),
          r.sink.rate, r.sink.channels);
    bool same = r.sink.samples.size() == 192;
    for (int i = 0; same && i < 128; ++i) same = r.sink.samples[i] == i * 100;
    for (int i = 0; same && i < 64; ++i) same = r.sink.samples[128 + i] == -i * 100;
    CHECK(same, "samples as in the buffers, in order");

    // Pause: DCH, no progress; resume where it was.
    r.w8(PO + chip::ac97::CH_CR, chip::ac97::CR_IOCE | chip::ac97::CR_LVBIE);
    const uint32_t picb = r.r16(PO + chip::ac97::CH_PICB);
    r.run_frames(8);
    CHECK((r.r16(PO + chip::ac97::CH_SR) & chip::ac97::SR_DCH) && r.r16(PO + chip::ac97::CH_PICB) == picb && picb == 64,
          "paused: DCH, PICB stays %u", r.r16(PO + chip::ac97::CH_PICB));
    r.w8(PO + chip::ac97::CH_CR, chip::ac97::CR_RPBM | chip::ac97::CR_IOCE | chip::ac97::CR_LVBIE);
    r.run_frames(8);
    CHECK(r.r16(PO + chip::ac97::CH_PICB) == 48, "resumed mid-buffer: PICB %u", r.r16(PO + chip::ac97::CH_PICB));

    // DirectSound's way: reset, CIV and PICB written (start mid-buffer).
    r.w8(PO + chip::ac97::CH_CR, chip::ac97::CR_RR);
    CHECK(r.r16(PO + chip::ac97::CH_SR) == chip::ac97::SR_DCH && r.r8(PO + chip::ac97::CH_CR) == 0 && r.r32(PO) == 0,
          "reset: halted, cleared");
    r.w32(PO + chip::ac97::CH_BDBAR, BDL);
    r.w8(PO + chip::ac97::CH_CIV, 1);
    r.w8(PO + chip::ac97::CH_LVI, 1);
    r.w16(PO + chip::ac97::CH_PICB, 4);             // last 2 frames of buffer 1
    r.sink.samples.clear();
    r.w8(PO + chip::ac97::CH_CR, chip::ac97::CR_RPBM);
    r.run_frames(2);
    r.ac.flush();
    CHECK(r.sink.samples.size() == 4 && r.sink.samples[0] == -6000 && r.sink.samples[3] == -6300,
          "started at CIV 1, 4 samples left: %zu, first %d", r.sink.samples.size(),
          r.sink.samples.empty() ? 0 : r.sink.samples[0]);
    CHECK(r.r8(PO + chip::ac97::CH_CIV) == 0 && !r.irq, "wrapped; no interrupt without enables (SR %X)",
          r.r16(PO + chip::ac97::CH_SR));

    // The codec (a WM9709) has no volume: a write to its master volume
    // register leaves the samples as they were.
    r.w16(0x02, 0x8000);
    r.sink.samples.clear();
    r.run_frames(8);
    r.ac.flush();
    CHECK(r.sink.samples.size() >= 4 && r.sink.samples[2] == 200, "no codec volume: %d",
          r.sink.samples.size() >= 4 ? r.sink.samples[2] : 0);

    // S/PDIF runs too, raising its own Global Status bit (4 on the MCPX);
    // with PCM out idle its PCM goes to the host (no codec volume).
    AciRig s;
    const int16_t pcm[4] = {1000, -1000, 2000, -2000};
    memcpy(s.ram.data() + BUF0, pcm, sizeof(pcm));
    s.bd(BDL, 0, BUF0, 4, chip::ac97::BD_IOC);
    s.w32(0x170 + chip::ac97::CH_BDBAR, BDL);
    s.w8(0x170 + chip::ac97::CH_CR, chip::ac97::CR_RPBM | chip::ac97::CR_IOCE);
    s.run_frames(2);
    s.ac.flush();
    CHECK(s.irq && (s.r32(chip::ac97::GLOB_STA) & 0x10), "S/PDIF buffer done: GLOB_STA %X", s.r32(chip::ac97::GLOB_STA));
    CHECK(s.sink.samples.size() >= 4 && s.sink.samples[0] == 1000 && s.sink.samples[3] == -2000 &&
              s.sink.channels == 2 && s.sink.rate == 48000,
          "S/PDIF PCM to the host while PCM out is idle (%zu samples)", s.sink.samples.size());

    // An AC3 stream (IEC 61937 bursts: Pa F872, Pb 4E1F) is recognised and
    // not played.
    AciRig a3;
    const uint32_t kBurst = 1536 * 2;                 // one AC3 frame of 16-bit stereo
    for (uint32_t i = 0; i < kBurst; i += 2) {
        const uint16_t w[2] = {(uint16_t)(i == 0 ? 0xF872 : 0x1234), (uint16_t)(i == 0 ? 0x4E1F : 0x5678)};
        memcpy(a3.ram.data() + BUF0 + i * 2, w, 4);
    }
    a3.bd(BDL, 0, BUF0, kBurst, 0);
    a3.w32(0x170 + chip::ac97::CH_BDBAR, BDL);
    a3.w8(0x170 + chip::ac97::CH_CR, chip::ac97::CR_RPBM);
    a3.run_frames(1536 * 2);
    a3.ac.flush();
    CHECK(a3.ac.spdif_bursts == 2 && a3.sink.samples.size() <= 2,
          "S/PDIF AC3: %llu bursts recognised, %zu samples to the host",
          (unsigned long long)a3.ac.spdif_bursts, a3.sink.samples.size());
}

// ---- Voice processor primitives --------------------------------------------

// A reference IMA ADPCM nibble decoder, written from the IMA tables
// independently of apu_vp, for the 64 nibbles of one channel.
static void ref_ima(int pred, int index, const uint8_t* nibbles, int16_t* out) {
    static const int steps[89] = {
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
        73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408,
        449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878,
        2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845,
        8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086,
        29794, 32767};
    static const int adj[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
    out[0] = (int16_t)pred;
    for (int i = 0; i < 64; ++i) {
        const int n = nibbles[i], st = steps[index];
        int diff = st >> 3;
        if (n & 4) diff += st;
        if (n & 2) diff += st >> 1;
        if (n & 1) diff += st >> 2;
        pred += (n & 8) ? -diff : diff;
        pred = pred < -32768 ? -32768 : pred > 32767 ? 32767 : pred;
        index += adj[n];
        index = index < 0 ? 0 : index > 88 ? 88 : index;
        out[i + 1] = (int16_t)pred;
    }
}

static void test_adpcm() {
    using namespace apu_vp;
    // Hand-checked start: pred 0, index 0; nibbles 7, 7, F, 0 give
    // 11 (+0+1+3+7), 41 (+2+4+8+16), -22 (-(4+8+17+34)), -13 (+9).
    uint8_t blk[36] = {};
    blk[4] = 0x77;
    blk[5] = 0x0F;
    int16_t out[ADPCM_DECODED * 2];
    CHECK(adpcm_decode_block(blk, 1, out), "decodes");
    CHECK(out[0] == 0 && out[1] == 11 && out[2] == 41 && out[3] == -22 && out[4] == -13,
          "IMA steps: %d %d %d %d %d", out[0], out[1], out[2], out[3], out[4]);

    // Pseudo-random mono and stereo blocks against the reference.
    uint32_t seed = 12345;
    auto rnd = [&] { seed = seed * 1103515245u + 12345u; return (uint8_t)(seed >> 16); };
    for (unsigned channels = 1; channels <= 2; ++channels) {
        uint8_t b[72];
        for (auto& x : b) x = rnd();
        for (unsigned ch = 0; ch < channels; ++ch) {
            b[ch * 4 + 2] = (uint8_t)(rnd() % 89);
            b[ch * 4 + 3] = 0;
        }
        adpcm_decode_block(b, channels, out);
        bool same = true;
        for (unsigned ch = 0; ch < channels; ++ch) {
            uint8_t nib[64];
            for (unsigned g = 0; g < 8; ++g)
                for (unsigned k = 0; k < 8; ++k)
                    nib[g * 8 + k] = (b[4 * channels + (g * channels + ch) * 4 + k / 2] >> ((k & 1) * 4)) & 0xF;
            int16_t ref[65];
            ref_ima((int16_t)(b[ch * 4] | (b[ch * 4 + 1] << 8)), b[ch * 4 + 2], nib, ref);
            for (unsigned i = 0; i < 65; ++i) same &= out[i * channels + ch] == ref[i];
        }
        CHECK(same, "%u-channel block matches the reference IMA decoder", channels);
    }
    blk[2] = 89;                       // corrupt step index
    CHECK(!adpcm_decode_block(blk, 1, out) && out[1] == 0, "corrupt header decodes to silence");

    CHECK(vol_gain(0) == 1.0f && vol_gain(0xFFF) == 0.0f && std::fabs(vol_gain(384) - 0.5012f) < 0.001f,
          "volume: 0 dB, off, -6 dB (%f)", vol_gain(384));
    CHECK(float_to_s24(1.5f) == 0x7FFFFF && float_to_s24(-1.5f) == 0x800000 && float_to_s24(0.5f) == 0x400000,
          "24-bit conversion saturates");
}

static void test_envelope() {
    using namespace apu_vp;
    EnvCfg c;
    c.delay = 0; c.attack = 1; c.hold = 1; c.decay = 1; c.sustain = 0x80; c.release = 1;
    Env e;
    bool off = false;
    CHECK(env_step(e, c, off) == 1.0f && e.level == 0xFF && !off, "off: full level");
    e = Env{ENV_DELAY, 2, 0};
    env_step(e, c, off); env_step(e, c, off);
    CHECK(e.state == ENV_DELAY && e.count == 0, "delay counts down");
    CHECK(env_step(e, c, off) == 0.0f && e.state == ENV_ATTACK, "delay -> attack");
    float prev = -1.0f;
    bool rising = true;
    for (int i = 0; i < 16; ++i) { const float v = env_step(e, c, off); rising &= v > prev; prev = v; }
    CHECK(rising && e.state == ENV_ATTACK && e.count == 16, "attack rises over 16 frames (count %u)", e.count);
    CHECK(env_step(e, c, off) == 1.0f && e.state == ENV_HOLD && e.count == 16, "attack peak -> hold");
    for (int i = 0; i < 17; ++i) env_step(e, c, off);
    CHECK(e.state == ENV_DECAY, "hold -> decay (state %u)", e.state);
    int frames = 0;
    while (e.state == ENV_DECAY && frames < 100) { env_step(e, c, off); ++frames; }
    CHECK(e.state == ENV_SUSTAIN && frames < 20, "decay -> sustain in %d frames", frames);
    CHECK(std::fabs(env_step(e, c, off) - 0x80 / 255.0f) < 1e-6f && e.level == 0x80, "sustain level");
    e.state = ENV_RELEASE;
    e.count = 16;
    prev = 2.0f;
    bool falling = true;
    for (int i = 0; i < 16; ++i) { const float v = env_step(e, c, off); falling &= v < prev; prev = v; }
    CHECK(falling && env_step(e, c, off) == 0.0f && e.state == ENV_FORCE_RELEASE, "release falls to forced release");
    env_step(e, c, off);
    CHECK(off, "forced release ends the voice");
}

// ---- Voice processor in APU frames -------------------------------------------

namespace {
struct VpRig {
    std::unique_ptr<McpxApu> apu = make_apu();
    std::vector<uint8_t> ram = std::vector<uint8_t>(0x200000);
    static constexpr uint32_t kVoices = 0x10000, kSsl = 0x20000, kNotifiers = 0x30000, kSge = 0x40000;
    static constexpr uint32_t kPages = 0x100000;   // buffer pages (the SGE table maps them in order)
    VpRig() {
        apu->mem = {ram.data(), (uint32_t)ram.size()};
        apu->reg(papu::VPVADDR) = kVoices;
        apu->reg(papu::VPSSLADDR) = kSsl;
        apu->reg(papu::VPSGEADDR) = kSge;
        apu->reg(papu::FENADDR) = kNotifiers;
        apu->reg(papu::SECTL) = 0x08;
        for (uint32_t l = 0; l < 3; ++l) apu->reg(papu::TVL2D + l * 0x0C) = pavs::NULL_HANDLE;
        for (uint32_t i = 0; i < 64; ++i) {              // SGE entries through the method
            m(nv1ba0::SET_CURRENT_INBUF_SGE, i);
            m(nv1ba0::SET_CURRENT_INBUF_SGE_OFFSET, kPages + i * 0x1000);
        }
    }
    void m(uint32_t method, uint32_t arg) { apu_fe_method(*apu, method, arg); }
    uint32_t field(uint32_t v, uint32_t off) {
        uint32_t x; memcpy(&x, ram.data() + kVoices + v * pavs::VOICE_SIZE + off, 4); return x;
    }
    // Mixbin `bin`, sample `i` of the last frame the VP mixed (the GP's mix
    // buffer gets it at the next frame), as a 24-bit value.
    float mix(uint32_t bin, uint32_t i) {
        const uint32_t w = apu_vp::float_to_s24(apu->vp_mix[bin][i]);
        return (float)((int32_t)(w << 8) >> 8) / 8388608.0f;
    }
    // A 2D voice (handle >= 64) with format `fmt`, all 8 outputs to bin 0
    // and 1 alternately at volume `vol`, EA off (full level).
    void voice(uint32_t v, uint32_t fmt, uint32_t ebo, uint32_t pitch, uint32_t vol0 = 0, uint32_t vol1 = 0xFFF) {
        m(nv1ba0::SET_CURRENT_VOICE, v);
        m(nv1ba0::SET_VOICE_CFG_VBIN, (0u) | (1u << 5) | (31u << 10) | (31u << 16) | (31u << 21) | (31u << 26));
        m(nv1ba0::SET_VOICE_CFG_FMT, fmt | 31u | (31u << 5));
        m(nv1ba0::SET_VOICE_TAR_VOLA, (vol0 << 4) | (vol1 << 20) | 0xF000F);
        m(nv1ba0::SET_VOICE_TAR_VOLB, 0xFFFFFFFFu);
        m(nv1ba0::SET_VOICE_TAR_VOLC, 0xFFFFFFFFu);
        m(nv1ba0::SET_VOICE_CFG_BUF_BASE, 0);
        m(nv1ba0::SET_VOICE_CFG_BUF_LBO, 0);
        m(nv1ba0::SET_VOICE_CFG_BUF_EBO, ebo);
        m(nv1ba0::SET_VOICE_TAR_PITCH, pitch << 16);
    }
    void on(uint32_t v, uint32_t env = 0) {
        m(nv1ba0::SET_ANTECEDENT_VOICE, 0x10000);
        m(nv1ba0::VOICE_ON, v | env);
    }
};
} // namespace

static void test_vp_frames() {
    using namespace apu_vp;
    // 16-bit mono ramp at half speed (pitch -1 octave): interpolated halves.
    {
        VpRig r;
        for (uint32_t k = 0; k < 256; ++k) {
            const int16_t s = (int16_t)(k * 64);
            memcpy(r.ram.data() + VpRig::kPages + k * 2, &s, 2);
        }
        const uint32_t fmt16 = (fmt::CS_B16 << fmt::CONTAINER_SHIFT) | (fmt::SS_S16 << fmt::SAMPLE_SIZE_SHIFT);
        r.voice(64, fmt16, 255, (uint32_t)(-4096) & 0xFFFF);
        r.on(64);
        apu_frame(*r.apu);
        // (From output 16 the resampler's window lies within the ramp:
        // samples at integer positions, exact midpoints between them.)
        bool ok = true;
        for (uint32_t i = 16; i < 32; ++i) ok &= std::fabs(r.mix(0, i) - i * 32 / 32768.0f) < 2e-6f;
        CHECK(ok, "half-speed ramp interpolated: %f %f %f", r.mix(0, 16), r.mix(0, 17), r.mix(0, 31));
        CHECK((r.field(64, pavs::PAR_OFFSET) & pavs::OFFSET_MASK) == 16 && r.apu->voice_pos[64].frac == 0,
              "position advanced 16 samples");
        CHECK(r.mix(1, 5) == 0.0f, "volume 1 off: nothing in bin 1");
        apu_frame(*r.apu);
        CHECK(std::fabs(r.mix(0, 0) - 16 * 64 / 32768.0f) < 2e-6f, "frame 2 continues at sample 16: %f", r.mix(0, 0));
        // 2^(-1/12 octave)-ish pitch: fraction carried exactly.
        r.m(nv1ba0::SET_CURRENT_VOICE, 64);
        r.m(nv1ba0::SET_VOICE_TAR_PITCH, ((uint32_t)(-341) & 0xFFFF) << 16);
        const uint32_t cbo0 = r.field(64, pavs::PAR_OFFSET) & pavs::OFFSET_MASK, frac0 = r.apu->voice_pos[64].frac;
        apu_frame(*r.apu);
        const uint32_t step = (uint32_t)std::lround(std::exp2(-341 / 4096.0) * 65536.0);
        const uint64_t want = ((uint64_t)cbo0 << 16) + frac0 + 32ull * step;
        const uint64_t got = ((uint64_t)(r.field(64, pavs::PAR_OFFSET) & pavs::OFFSET_MASK) << 16) + r.apu->voice_pos[64].frac;
        CHECK(got == want, "16.16 phase: %llX, want %llX", (unsigned long long)got, (unsigned long long)want);
    }
    // Stereo 8-bit and volume / headroom: -6 dB, headroom 1 halves again.
    {
        VpRig r;
        for (uint32_t k = 0; k < 64; ++k) {
            r.ram[VpRig::kPages + k * 2] = 0xC0;        // left +0.5
            r.ram[VpRig::kPages + k * 2 + 1] = 0x40;    // right -0.5
        }
        const uint32_t fmt8s = (fmt::CS_B8 << fmt::CONTAINER_SHIFT) | (fmt::SS_U8 << fmt::SAMPLE_SIZE_SHIFT) |
                               fmt::STEREO | (1u << fmt::SPB_SHIFT) | pavs::FMT_LOOP;
        r.voice(70, fmt8s, 63, 0, 384, 0);
        r.m(nv1ba0::SET_SUBMIX_HEADROOM + 4 * 1, 1);
        r.on(70);
        apu_frame(*r.apu);
        CHECK(std::fabs(r.mix(0, 7) - 0.5f * 0.5012f) < 1e-3f && std::fabs(r.mix(1, 7) + 0.25f) < 1e-3f,
              "stereo U8: left %f (-6 dB), right %f (headroom 1)", r.mix(0, 7), r.mix(1, 7));
    }
    // ADPCM buffer, one block: the header sample, then the decoded ones.
    {
        VpRig r;
        uint8_t* b = r.ram.data() + VpRig::kPages;
        b[0] = 0x00; b[1] = 0x10;                       // 4096
        b[2] = 0;
        b[4] = 0x77;
        const uint32_t fmta = (fmt::CS_ADPCM << fmt::CONTAINER_SHIFT) | (fmt::SS_S24 << fmt::SAMPLE_SIZE_SHIFT);
        r.voice(64, fmta, 63, 0);
        r.on(64);
        apu_frame(*r.apu);
        CHECK(std::fabs(r.mix(0, 0) - 4096 / 32768.0f) < 1e-5f && std::fabs(r.mix(0, 1) - 4107 / 32768.0f) < 1e-5f &&
              std::fabs(r.mix(0, 2) - 4137 / 32768.0f) < 1e-5f,
              "ADPCM samples: %f %f %f", r.mix(0, 0) * 32768, r.mix(0, 1) * 32768, r.mix(0, 2) * 32768);
    }
    // Envelope in a voice: EA attack from VOICE_ON, level in PAR_OFFSET;
    // release ends the voice (notifier, inactive).
    {
        VpRig r;
        for (uint32_t k = 0; k < 64; ++k) { const int16_t s = 16384; memcpy(r.ram.data() + VpRig::kPages + k * 2, &s, 2); }
        const uint32_t fmt16 = (fmt::CS_B16 << fmt::CONTAINER_SHIFT) | (fmt::SS_S16 << fmt::SAMPLE_SIZE_SHIFT) |
                               pavs::FMT_LOOP;
        r.voice(64, fmt16, 63, 0);
        r.m(nv1ba0::SET_VOICE_CFG_ENV0, 1);             // EA attack 1 (16 frames)
        r.m(nv1ba0::SET_VOICE_CFG_ENVA, (0xFFu << 24) | (0u << 12) | 1);   // sustain full, no hold
        r.m(nv1ba0::SET_VOICE_LFO_ENV, 1);              // EA release 1
        r.on(64, ENV_ATTACK << 28);
        apu_frame(*r.apu);
        const float first = r.mix(0, 31);
        for (int f = 0; f < 8; ++f) apu_frame(*r.apu);
        const uint32_t lvl = r.field(64, pavs::PAR_OFFSET) >> 24;
        CHECK(first < 0.05f && r.mix(0, 31) > 0.2f && lvl > 100 && lvl < 200,
              "attack: %f then %f, EALVL %u", first, r.mix(0, 31), lvl);
        for (int f = 0; f < 20; ++f) apu_frame(*r.apu);
        CHECK(((r.field(64, pavs::PAR_STATE) >> 28) == ENV_SUSTAIN) && std::fabs(r.mix(0, 31) - 0.5f) < 0.01f,
              "sustain at full: state %u, %f", r.field(64, pavs::PAR_STATE) >> 28, r.mix(0, 31));
        r.m(nv1ba0::VOICE_RELEASE, 64);
        CHECK((r.field(64, vf::CUR_ECNT) & 0xFFFF) == 16, "release count 16");
        int frames = 0;
        while ((r.field(64, pavs::PAR_STATE) & pavs::PAR_STATE_ACTIVE) && frames < 40) { apu_frame(*r.apu); ++frames; }
        CHECK(frames >= 17 && frames <= 19 && r.ram[VpRig::kNotifiers + 16 * (2 + 64 * 4) + 15] == 1,
              "release ended the voice after %d frames, notifier written", frames);
    }
    // Stream: two segments across a frame, mixed continuously.
    {
        VpRig r;
        const uint32_t seg0 = 0x60000, seg1 = 0x61000;
        for (uint32_t k = 0; k < 20; ++k) { const int16_t s = (int16_t)(k * 100); memcpy(r.ram.data() + seg0 + k * 2, &s, 2); }
        for (uint32_t k = 0; k < 40; ++k) { const int16_t s = (int16_t)(2000 + k * 100); memcpy(r.ram.data() + seg1 + k * 2, &s, 2); }
        const uint32_t fmt16 = (fmt::CS_B16 << fmt::CONTAINER_SHIFT) | (fmt::SS_S16 << fmt::SAMPLE_SIZE_SHIFT) |
                               pavs::FMT_STREAM | pavs::FMT_PERSIST;
        r.voice(64, fmt16, 0, 0);
        r.m(nv1ba0::SET_CURRENT_SSL, 0);
        r.m(nv1ba0::SET_SSL_SEGMENT_OFFSET, seg0);
        r.m(nv1ba0::SET_SSL_SEGMENT_OFFSET + 4, 20);
        r.m(nv1ba0::SET_SSL_SEGMENT_OFFSET + 8, seg1);
        r.m(nv1ba0::SET_SSL_SEGMENT_OFFSET + 12, 40);
        r.m(nv1ba0::SET_VOICE_SSL_A, (0u << 8) | 2);
        r.on(64);
        apu_frame(*r.apu);
        bool ok = true;
        for (uint32_t i = 0; i < 32; ++i) ok &= std::fabs(r.mix(0, i) * 32768 - i * 100.0f) < 0.1f;
        CHECK(ok, "stream crosses segments seamlessly: %f %f %f", r.mix(0, 19) * 32768, r.mix(0, 20) * 32768,
              r.mix(0, 31) * 32768);
    }
}

// The GP's mix buffer holds the bins the VP mixed in the frame before, so a
// voice turned off (or paused) in frame N still sounds in the buffer of frame
// N + 1 and is gone from N + 2's (Emusyne hardware research, raddad772:
// snd_voice_off, a steady voice into bin 9 stopped at sample 8 or 24).
static void test_mixbuf_frame_behind() {
    using namespace apu_vp;
    for (int pause = 0; pause < 2; ++pause) {
        VpRig r;
        for (uint32_t k = 0; k < 64; ++k) { const int16_t s = 16384; memcpy(r.ram.data() + VpRig::kPages + k * 2, &s, 2); }
        const uint32_t fmt16 = (fmt::CS_B16 << fmt::CONTAINER_SHIFT) | (fmt::SS_S16 << fmt::SAMPLE_SIZE_SHIFT) |
                               pavs::FMT_LOOP;
        r.voice(64, fmt16, 63, 0);
        auto gp_bin0 = [&] { return r.apu->gp.core.xmem[papu::GP_MIXBUF_RAM + 31]; };
        r.on(64);
        apu_frame(*r.apu);
        const uint32_t first = gp_bin0();
        apu_frame(*r.apu);
        const uint32_t on = gp_bin0();
        CHECK(first == 0 && on == 0x400000, "voice on: the GP's bin 0 a frame later (%06X, then %06X)", first, on);
        if (pause) r.m(nv1ba0::VOICE_PAUSE, 64 | nv1ba0::PAUSE_ACTION);
        else r.m(nv1ba0::VOICE_OFF, 64);
        apu_frame(*r.apu);
        const uint32_t next = gp_bin0();
        apu_frame(*r.apu);
        CHECK(next == 0x400000 && gp_bin0() == 0, "%s: the next frame's buffer as before (%06X), then 0 (%06X)",
              pause ? "VOICE_PAUSE" : "VOICE_OFF", next, gp_bin0());
    }
}

// ---- ACI inputs and PCI entry --------------------------------------------------

// PCM in (stereo) and mic (mono) run as from a codec with nothing connected:
// silence written into the guest's buffers, descriptors walked, interrupts.
static void test_aci_inputs() {
    AciRig r;
    const uint32_t kList = 0x1000, kBuf0 = 0x4000, kBuf1 = 0x5000, kMicList = 0x2000, kMic = 0x6000;
    memset(r.ram.data() + kBuf0, 0x55, 0x2000);
    memset(r.ram.data() + kMic, 0x55, 0x100);
    r.bd(kList, 0, kBuf0, 64, chip::ac97::BD_IOC);             // 64 samples = 32 stereo frames
    r.bd(kList, 1, kBuf1, 64, chip::ac97::BD_IOC);
    r.w32(chip::ac97::CHANNEL_BASES[chip::ac97::CH_PI] + chip::ac97::CH_BDBAR, kList);
    r.w8(chip::ac97::CHANNEL_BASES[chip::ac97::CH_PI] + chip::ac97::CH_LVI, 1);
    r.w8(chip::ac97::CHANNEL_BASES[chip::ac97::CH_PI] + chip::ac97::CH_CR, chip::ac97::CR_RPBM | chip::ac97::CR_IOCE);
    r.bd(kMicList, 0, kMic, 16, chip::ac97::BD_IOC);           // 16 mono samples
    r.w32(chip::ac97::CHANNEL_BASES[chip::ac97::CH_MC] + chip::ac97::CH_BDBAR, kMicList);
    r.w8(chip::ac97::CHANNEL_BASES[chip::ac97::CH_MC] + chip::ac97::CH_CR, chip::ac97::CR_RPBM);
    r.run_frames(40);
    const uint8_t* b = r.ram.data();
    bool silent = true;
    for (uint32_t i = 0; i < 128; ++i) silent &= b[kBuf0 + i] == 0;
    for (uint32_t i = 0; i < 32; ++i) silent &= b[kBuf1 + i] == 0;   // 8 frames into buffer 1
    CHECK(silent && b[kBuf1 + 32] == 0x55, "PCM in: silence written, %u bytes into buffer 1", 32u);
    CHECK(r.r8(chip::ac97::CHANNEL_BASES[chip::ac97::CH_PI] + chip::ac97::CH_CIV) == 1 &&
          (r.r16(chip::ac97::CHANNEL_BASES[chip::ac97::CH_PI] + chip::ac97::CH_SR) & chip::ac97::SR_BCIS) && r.irq &&
          (r.r32(chip::ac97::GLOB_STA) & chip::ac97::STA_CH_INT[chip::ac97::CH_PI]),
          "PCM in: buffer 0 done (BCIS, interrupt, Global Status bit 5), CIV 1");
    bool mic_silent = true;
    for (uint32_t i = 0; i < 32; ++i) mic_silent &= b[kMic + i] == 0;
    CHECK(mic_silent && b[kMic + 32] == 0x55 && r.ac.ch[chip::ac97::CH_MC].buffers >= 2,
          "mic: mono silence, 16 samples a buffer (%u buffers)", r.ac.ch[chip::ac97::CH_MC].buffers);
    CHECK(r.sink.samples.empty(), "inputs reach no host sink");

    // The ACI in PCI configuration space (xemu's: 0:6.0, 10DE:01B1).
    auto pci = std::make_unique<PciState>();
    pci->init_xbox_devices();
    pci_io_write_cf8(0xCF8, 0x80000000u | (6u << 11), 4, pci.get());
    const uint32_t id = pci_io_read_cfc(0xCFC, 4, pci.get());
    pci_io_write_cf8(0xCF8, 0x80000000u | (6u << 11) | 0x08, 4, pci.get());
    const uint32_t cls = pci_io_read_cfc(0xCFC, 4, pci.get());
    pci_io_write_cf8(0xCF8, 0x80000000u | (6u << 11) | 0x18, 4, pci.get());
    const uint32_t bar2 = pci_io_read_cfc(0xCFC, 4, pci.get());
    pci_io_write_cf8(0xCF8, 0x80000000u | (6u << 11) | 0x3C, 4, pci.get());
    const uint32_t irq = pci_io_read_cfc(0xCFC, 4, pci.get()) & 0xFFFF;
    CHECK(id == 0x01B110DE && cls == 0x040100B1 && bar2 == ACI_BASE && irq == 0x0106,
          "ACI PCI entry: id %08X class %08X BAR2 %08X irq %04X", id, cls, bar2, irq);
}

// ---- Resampler ------------------------------------------------------------------

namespace {
// A looping 16-bit voice of `n` samples of amplitude 0.5 at `freq` cycles a
// sample (whole periods), at `pitch`; returns the error against the exact
// signal at each output position over `frames` frames after `skip`.
struct ResRun { double max_err = 0, rms_out = 0; };
ResRun res_run(double freq, int32_t pitch, uint32_t n, uint32_t skip, uint32_t frames, bool dc = false) {
    VpRig r;
    for (uint32_t k = 0; k < n; ++k) {
        const double v = dc ? 0.5 : 0.5 * std::sin(2 * 3.14159265358979323846 * freq * k);
        const int16_t s16 = (int16_t)std::lround(v * 32767.0);
        memcpy(r.ram.data() + VpRig::kPages + k * 2, &s16, 2);
    }
    const uint32_t fmt16 = (apu_vp::fmt::CS_B16 << apu_vp::fmt::CONTAINER_SHIFT) |
                           (apu_vp::fmt::SS_S16 << apu_vp::fmt::SAMPLE_SIZE_SHIFT) | pavs::FMT_LOOP;
    r.voice(64, fmt16, n - 1, (uint32_t)pitch & 0xFFFF);
    r.on(64);
    const double step = std::lround(std::exp2(pitch / 4096.0) * 65536.0) / 65536.0;
    ResRun out;
    double sum = 0;
    uint32_t cnt = 0;
    for (uint32_t f = 0; f < skip + frames; ++f) {
        apu_frame(*r.apu);
        if (f < skip) continue;
        for (uint32_t i = 0; i < 32; ++i) {
            const double pos = std::fmod((f * 32.0 + i) * step, (double)n);
            const double want = dc ? std::lround(0.5 * 32767.0) / 32768.0 : 0.5 * 32767 / 32768.0 * std::sin(2 * 3.14159265358979323846 * freq * pos);
            const double got = r.mix(0, i);
            out.max_err = std::fmax(out.max_err, std::fabs(got - want));
            sum += got * got;
            ++cnt;
        }
    }
    out.rms_out = std::sqrt(sum / cnt);
    return out;
}
} // namespace

// res_frame (four output samples at a time) gives res_sample's results bit
// for bit: pitch down, unity, up to 6 times, odd phases, a mono voice's
// channels, silence and full-scale input.
static void test_res_frame() {
    using namespace apu_vp;
    constexpr uint32_t N = 32, LEN = RES_HIST + N * 8 + RES_LOOKAHEAD + 8;
    std::vector<float> b0(LEN), b1(LEN);
    uint64_t rng = 0x9E3779B97F4A7C15ull;
    auto rnd = [&] { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };
    const uint32_t steps[] = {65536, 65535, 32768, 12345, 1, 65537, 70000, 98304, 131072, 200000, 262144, 300000, 400000};
    uint32_t bad = 0, cases = 0;
    for (int round = 0; round < 40; ++round) {
        for (uint32_t i = 0; i < LEN; ++i) {
            const uint64_t r = rnd();
            b0[i] = round == 0 ? 0.0f : round == 1 ? (i & 1 ? 1.0f : -1.0f) : (float)((int32_t)(r & 0xFFFFFF) - 0x800000) / 8388608.0f;
            b1[i] = round & 2 ? b0[i] : (float)((int32_t)((r >> 24) & 0xFFFFFF) - 0x800000) / 8388608.0f;
        }
        for (uint32_t step : steps) {
            const uint64_t phase = round < 4 ? (round & 1) * 0x8000 : rnd() & 0xFFFF;
            const bool mono = (round & 2) != 0;
            float f0[N], f1[N], r0[N], r1[N];
            res_frame(b0.data(), b1.data(), mono, RES_HIST, phase, step, N, f0, f1);
            uint64_t p = phase;
            for (uint32_t i = 0; i < N; ++i, p += step)
                res_sample(b0.data(), b1.data(), RES_HIST + (uint32_t)(p >> 16), (float)(p & 0xFFFF) * (1.0f / 65536.0f),
                           r0[i], r1[i]);
            ++cases;
            if (memcmp(f0, r0, sizeof(f0)) != 0 || memcmp(f1, r1, sizeof(f1)) != 0) ++bad;
        }
    }
    CHECK(bad == 0, "res_frame equals res_sample bit for bit: %u of %u frames differ", bad, cases);
}

static void test_resampler() {
    using namespace apu_vp;
    // The weights: the console's impulse response half a sample away is
    // 1225, -245, 49, -5 2048ths each side; whole positions pass the sample.
    float w[RES_TAPS], z[RES_TAPS];
    res_weights(0.5f, w);
    res_weights(0.0f, z);
    const float h[RES_TAPS] = {-5, 49, -245, 1225, 1225, -245, 49, -5};
    bool half = true, whole = true;
    for (uint32_t j = 0; j < RES_TAPS; ++j) {
        half &= w[j] == h[j] / 2048.0f;
        whole &= z[j] == (j == RES_HIST ? 1.0f : 0.0f);
    }
    CHECK(half && whole, "Lagrange weights at 1/2: %g %g %g %g; at 0: %g", w[0] * 2048, w[1] * 2048, w[2] * 2048,
          w[3] * 2048, z[RES_HIST]);
    // DC passes (to the weights' 65536ths), an octave down and up.
    const ResRun d1 = res_run(0, -4096, 512, 4, 8, true), d2 = res_run(0, 4096, 512, 4, 8, true);
    CHECK(d1.max_err < 1e-4 && d2.max_err < 1e-4, "DC: %g (down), %g (up)", d1.max_err, d2.max_err);
    // A sine at 0.2 of Nyquist at an irrational ratio: close to the exact signal.
    const ResRun q = res_run(0.1, -1000, 3000, 4, 20);
    CHECK(q.max_err < 1e-3, "0.2 Nyquist sine resampled: max error %g", q.max_err);
}

// ---- Best guesses: LFOs, EF cutoff scale, DLS2 channels, ParaEQ -------------------
// (The register layout is from DirectSound's code; the maths is a documented
// guess, doc/design/apu-vp-best-guesses.md.  These pin the guess down so a change
// to it is deliberate.)

static void test_best_guesses() {
    using namespace apu_vp;
    const uint32_t fmt16 = (fmt::CS_B16 << fmt::CONTAINER_SHIFT) | (fmt::SS_S16 << fmt::SAMPLE_SIZE_SHIFT) |
                           pavs::FMT_LOOP;
    // LFO: off for `delay` frames, then a triangle 0, 1, 0, -1 at a quarter
    // period per frame (delta 0x4000).
    {
        Lfo l;
        float v[7];
        for (float& x : v) x = lfo_step(l, true, 2, 0x4000);
        CHECK(v[0] == 0 && v[1] == 0 && v[2] == 0 && v[3] == 1 && v[4] == 0 && v[5] == -1 && v[6] == 0,
              "LFO triangle after a 2-frame delay: %g %g %g %g %g %g %g", v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
        Lfo off;
        CHECK(lfo_step(off, false, 0, 0x4000) == 0 && lfo_step(off, false, 0, 0x4000) == 0, "LFO off: 0");
    }
    // A pitch LFO (enabled in CFG_MISC bit 15, delta in LFO_ENV 31:22, depth
    // in 0x70 31:24 through methods 0x350/0x370) makes frames play faster
    // and slower; a voice without one advances 32 samples a frame.
    {
        VpRig r;
        for (uint32_t k = 0; k < 4096; ++k) { const int16_t s16 = 1000; memcpy(r.ram.data() + VpRig::kPages + k * 2, &s16, 2); }
        r.voice(64, fmt16, 4095, 0);
        r.m(nv1ba0::SET_VOICE_CFG_MISC, guess::CFG_PITCH_LFO);
        r.m(nv1ba0::SET_VOICE_LFO_ENV, 1023u << 22);
        r.m(nv1ba0::SET_VOICE_LFO_DEPTH, (uint32_t)(uint8_t)100 << 24);
        r.on(64);
        uint32_t lo = ~0u, hi = 0, prev = 0;
        for (int f = 0; f < 80; ++f) {
            apu_frame(*r.apu);
            const uint32_t cbo = r.field(64, pavs::PAR_OFFSET) & pavs::OFFSET_MASK;
            const uint32_t adv = (cbo + 4096 - prev) % 4096;
            prev = cbo;
            if (f > 0) { lo = std::min(lo, adv); hi = std::max(hi, adv); }
        }
        CHECK(lo < 26 && hi > 40, "pitch LFO: %u to %u samples a frame", lo, hi);
    }
    // The multi LFO's amplitude depth (0x70 7:0): DC rises and falls.
    {
        VpRig r;
        for (uint32_t k = 0; k < 64; ++k) { const int16_t s16 = 8192; memcpy(r.ram.data() + VpRig::kPages + k * 2, &s16, 2); }
        r.voice(64, fmt16, 63, 0);
        r.m(nv1ba0::SET_VOICE_CFG_MISC, guess::CFG_MULTI_LFO);
        r.m(nv1ba0::SET_VOICE_LFO_ENV, 1023u << 12);
        r.m(nv1ba0::SET_VOICE_LFO_DEPTH, 64);                     // +-50%
        r.on(64);
        float lo = 1, hi = 0;
        for (int f = 0; f < 80; ++f) { apu_frame(*r.apu); lo = std::fmin(lo, r.mix(0, 31)); hi = std::fmax(hi, r.mix(0, 31)); }
        CHECK(lo < 0.14f && lo > 0.11f && hi > 0.36f && hi < 0.38f, "amplitude LFO: %f to %f (0.25 +-50%%)", lo, hi);
    }
    // EF cutoff scale (ENV1 31:24) lowers the DLS2 cutoff with EF at full
    // level; and the right channel of a stereo voice takes FCA too (FCB
    // holds other things).
    {
        auto run = [](int8_t fcscale, uint32_t fcb) {
            VpRig r;
            for (uint32_t k = 0; k < 64; ++k) {     // stereo: the same Nyquist square wave on both sides
                const int16_t s16 = (k & 1) ? -8192 : 8192;
                memcpy(r.ram.data() + VpRig::kPages + k * 4, &s16, 2);
                memcpy(r.ram.data() + VpRig::kPages + k * 4 + 2, &s16, 2);
            }
            r.voice(64, fmt16 | fmt::STEREO | (1u << fmt::SPB_SHIFT), 63, 0, 0, 0);   // outputs 0 and 1 on
            r.m(nv1ba0::SET_VOICE_CFG_MISC, 1u << 16);             // FMODE 1: DLS2
            r.m(nv1ba0::SET_VOICE_TAR_FCA, (0x7FFFu << 16) | 0xF000);   // cutoff 2^-1, Q 1
            r.m(nv1ba0::SET_VOICE_TAR_FCB, fcb);
            r.m(nv1ba0::SET_VOICE_CFG_ENV1, (uint32_t)(uint8_t)fcscale << 24);
            r.m(nv1ba0::SET_VOICE_CFG_ENVF, 0xFFu << 24);           // EF sustain at full
            r.on(64, ENV_SUSTAIN << 24);
            double l = 0, rr = 0;
            for (int f = 0; f < 6; ++f) apu_frame(*r.apu);
            for (uint32_t i = 0; i < 32; ++i) { l += r.mix(0, i) * r.mix(0, i); rr += r.mix(1, i) * r.mix(1, i); }
            return std::pair<double, double>(std::sqrt(l / 32), std::sqrt(rr / 32));
        };
        const auto open = run(0, 0), closed = run(-127, 0), odd_fcb = run(0, 0x8000F000u);
        CHECK(closed.first < open.first * 0.5, "EF cutoff scale -127: %g vs %g", closed.first, open.first);
        CHECK(std::fabs(odd_fcb.first - odd_fcb.second) < 1e-6 && std::fabs(odd_fcb.first - open.first) < 1e-6,
              "DLS2 right channel takes FCA: %g / %g", odd_fcb.first, odd_fcb.second);
    }
    // ParaEQ (2D, FMODE 2): +12 dB at its frequency (0.25 of Nyquist), unity at DC.
    {
        auto run = [](bool dc) {
            VpRig r;
            for (uint32_t k = 0; k < 64; ++k) {
                const double v = dc ? 0.25 : 0.25 * std::sin(2 * 3.14159265358979323846 * 0.125 * k);
                const int16_t s16 = (int16_t)std::lround(v * 32767);
                memcpy(r.ram.data() + VpRig::kPages + k * 2, &s16, 2);
            }
            r.voice(64, (fmt::CS_B16 << fmt::CONTAINER_SHIFT) | (fmt::SS_S16 << fmt::SAMPLE_SIZE_SHIFT) | pavs::FMT_LOOP,
                    63, 0);
            r.m(nv1ba0::SET_VOICE_CFG_MISC, (2u << 16) | (2u << 18));  // FMODE 2, Q index 2 (Q 1)
            r.m(nv1ba0::SET_VOICE_TAR_FCB, (3072u << 16) | 0xE000);   // +12 dB, 2^-2 of Nyquist
            r.on(64);
            float peak = 0;
            for (int f = 0; f < 40; ++f) apu_frame(*r.apu);
            for (uint32_t i = 0; i < 32; ++i) peak = std::fmax(peak, std::fabs(r.mix(0, i)));
            return peak;
        };
        const float boosted = run(false), dc = run(true);
        CHECK(boosted > 0.25f * 3.9f && boosted < 0.25f * 4.05f && std::fabs(dc - 0.25f) < 2e-3f,
              "ParaEQ: sine at f0 %g (x%.2f), DC %g", boosted, boosted / 0.25f, dc);
    }
}

// ---- float_to_s24 --------------------------------------------------------------

// As lrintf on the scaled value (ties to even), clamped to 24 bits.
static void test_float_to_s24() {
    using apu_vp::float_to_s24;
    bool ok = true;
    const float ties[] = {0.5f, 1.5f, 2.5f, -0.5f, -1.5f, -2.5f, 1023.5f, -1023.5f};
    for (float t : ties) {
        const int32_t want = (int32_t)std::lrintf(t);
        ok &= float_to_s24(t / 8388608.0f) == ((uint32_t)want & 0xFFFFFF);
    }
    ok &= float_to_s24(1.0f) == 0x7FFFFF && float_to_s24(-1.0f) == 0x800000 && float_to_s24(2.0f) == 0x7FFFFF;
    uint32_t x = 12345;
    for (int i = 0; i < 100000; ++i) {
        x = x * 1664525u + 1013904223u;
        const float v = ((float)(int32_t)x / 2147483648.0f) * 0.999f;
        ok &= float_to_s24(v) == ((uint32_t)(int32_t)std::lrintf(v * 8388608.0f) & 0xFFFFFF);
    }
    CHECK(ok, "float_to_s24: as lrintf (ties to even), clamped");

    // floats_to_s24 (four at a time): the same as float_to_s24 one by one,
    // edges, ties, infinities and NaN included.
    std::vector<float> in;
    const float edge[] = {0.0f, -0.0f, 1.0f, -1.0f, 2.0f, -2.0f, 8388607.0f / 8388608.0f, 8388606.5f / 8388608.0f,
                          -8388607.5f / 8388608.0f, 2.5f / 8388608.0f, -2.5f / 8388608.0f, INFINITY, -INFINITY, NAN};
    for (float e : edge) in.push_back(e);
    for (int i = 0; i < 4002; ++i) {
        x = x * 1664525u + 1013904223u;
        in.push_back(((float)(int32_t)x / 2147483648.0f) * 1.5f);
    }
    in.resize(in.size() / 4 * 4);
    std::vector<uint32_t> out(in.size());
    apu_vp::floats_to_s24(in.data(), out.data(), (uint32_t)in.size());
    size_t bad = 0;
    for (size_t i = 0; i < in.size(); ++i) bad += out[i] != float_to_s24(in[i]);
    CHECK(bad == 0, "floats_to_s24 as float_to_s24: %zu of %zu differ", bad, in.size());
}

// ---- FE memory fence ------------------------------------------------------------

// Writing FEMEMDATA writes its value to guest memory at FEMEMADDR (what
// DirectSound polls for after its methods); an address outside RAM is
// ignored.
static void test_fe_memory_fence() {
    VpRig r;
    apu_write(papu::FEMEMADDR, 0x5000, 4, r.apu.get());
    apu_write(papu::FEMEMDATA, 0x12345678, 4, r.apu.get());
    uint32_t got;
    memcpy(&got, r.ram.data() + 0x5000, 4);
    CHECK(got == 0x12345678 && apu_read(papu::FEMEMDATA, 4, r.apu.get()) == 0x12345678,
          "FEMEMDATA written to FEMEMADDR: %08X", got);
    apu_write(papu::FEMEMADDR, (uint32_t)r.ram.size() - 2, 4, r.apu.get());
    apu_write(papu::FEMEMDATA, 0xFFFFFFFF, 4, r.apu.get());
    CHECK(r.ram[r.ram.size() - 2] == 0 && r.ram[r.ram.size() - 1] == 0, "FEMEMADDR past the end of RAM: ignored");
}

// DSOUND's synchronise (Ultra Bust-A-Move 0x15A7D0): 0x10C = 0, global
// notifier 0 set IN_PROGRESS, 0x104 = 2, then a poll of that status for
// DONE_SUCCESS.  Best guess: 0x104 completes global notifier 0 (and no voice
// notifier), through the method window like the guest writes it.
static void test_fe_synchronize() {
    VpRig r;
    uint8_t* n = r.ram.data() + VpRig::kNotifiers;
    memset(n, 0xEE, 16 * 6);
    n[15] = 0x80;
    r.apu->reg(papu::ISTS) = 0;
    apu_write(pavs::VP_BASE + nv1ba0::SET_UNKNOWN_10C, 0, 4, r.apu.get());
    CHECK(n[15] == 0x80, "0x10C leaves notifier 0 alone: %02X", n[15]);
    apu_write(pavs::VP_BASE + nv1ba0::FE_SYNCHRONIZE, 2, 4, r.apu.get());
    CHECK(n[15] == 1, "0x104 completes global notifier 0: status %02X", n[15]);
    CHECK(r.apu->reg(papu::ISTS) & papu::ISTS_FENINTSTS, "0x104 sets ISTS FENINTSTS");
    bool rest = n[14] == 0xEE && n[16 + 15] == 0xEE;
    for (uint32_t i = 2; i < 6; ++i) rest = rest && n[16 * i + 15] == 0xEE;
    CHECK(rest, "0x104 writes only notifier 0's status byte");
}

// ---- Frames owed while the front end is stopped --------------------------------

// Frames due while the front end is trapped or halted (DirectSound halts it
// while it takes a trap) are owed and run when the CPU resumes it, up to
// APU_MAX_OWED_FRAMES, so that the sample counter (and the output) keeps up
// with device time; a stopped sample counter owes nothing.
static void test_owed_frames() {
    VpRig r;
    auto w = [&](uint32_t off, uint32_t v) { apu_write(off, v, 4, r.apu.get()); };
    auto trapped = [&] { return (r.apu->reg(papu::FECTL) & papu::FECTL_FEMETHMODE) == papu::FECTL_FEMETHMODE_TRAPPED; };
    w(papu::FETFORCE1, papu::FETFORCE1_SE2FE_IDLE_VOICE);
    // An inactive voice in the 2D list: the SE reports it every frame.
    memset(r.ram.data() + VpRig::kVoices + 64 * pavs::VOICE_SIZE, 0, pavs::VOICE_SIZE);
    uint32_t link = pavs::NULL_HANDLE;
    memcpy(r.ram.data() + VpRig::kVoices + 64 * pavs::VOICE_SIZE + pavs::TAR_PITCH_LINK, &link, 4);
    r.apu->reg(papu::TVL2D) = 64;
    apu_frame(*r.apu);
    CHECK(trapped() && r.apu->reg(papu::XGSCNT) == 32 && (r.apu->reg(papu::FEDECPARAM) & 0xFFFF) == 64,
          "idle voice traps the front end (XGSCNT %u)", r.apu->reg(papu::XGSCNT));
    for (int i = 0; i < 2; ++i) apu_frame(*r.apu);
    w(papu::FECTL, papu::FECTL_FEMETHMODE_HALTED);       // the CPU takes the trap
    apu_frame(*r.apu);
    CHECK(r.apu->reg(papu::XGSCNT) == 32 && r.apu->frames_owed == 3, "trapped, then halted: 3 frames owed, %u",
          r.apu->frames_owed);
    w(papu::FECTL, 0);                   // resumed with the voice still linked
    CHECK(!trapped() && r.apu->frames_owed == 3, "nothing runs within the resume write");
    apu_frames_catch_up(*r.apu);         // the next device tick
    CHECK(trapped() && r.apu->reg(papu::XGSCNT) == 64 && r.apu->frames_owed == 2,
          "the first owed frame runs and traps again: XGSCNT %u, owed %u", r.apu->reg(papu::XGSCNT),
          r.apu->frames_owed);
    r.apu->reg(papu::TVL2D) = pavs::NULL_HANDLE;   // the CPU unlinks it
    w(papu::FECTL, 0);
    apu_frames_catch_up(*r.apu);
    CHECK(!trapped() && r.apu->reg(papu::XGSCNT) == 128 && r.apu->frames_owed == 0,
          "resumed: the owed frames run, XGSCNT %u", r.apu->reg(papu::XGSCNT));
    // Owed frames are bounded; a stopped sample counter drops them.
    r.apu->reg(papu::TVL2D) = 64;
    apu_frame(*r.apu);
    for (uint32_t i = 0; i < APU_MAX_OWED_FRAMES + 10; ++i) apu_frame(*r.apu);
    CHECK(r.apu->frames_owed == APU_MAX_OWED_FRAMES, "owed frames capped: %u", r.apu->frames_owed);
    const uint32_t cnt = r.apu->reg(papu::XGSCNT);
    r.apu->reg(papu::SECTL) = 0;
    r.apu->reg(papu::TVL2D) = pavs::NULL_HANDLE;
    w(papu::FECTL, 0);
    apu_frames_catch_up(*r.apu);
    CHECK(r.apu->frames_owed == 0 && r.apu->reg(papu::XGSCNT) == cnt, "sample counter off: nothing owed");
}

// ---- VOICE_LOCK ----------------------------------------------------------------

// A frame that starts while the CPU has a voice locked (in the middle of an
// update) takes the voice as it was at the frame before; after the unlock,
// the update.
static void test_voice_lock() {
    using namespace apu_vp;
    VpRig r;
    for (uint32_t k = 0; k < 64; ++k) { const int16_t s16 = 16384; memcpy(r.ram.data() + VpRig::kPages + k * 2, &s16, 2); }
    r.voice(64, (fmt::CS_B16 << fmt::CONTAINER_SHIFT) | (fmt::SS_S16 << fmt::SAMPLE_SIZE_SHIFT) | pavs::FMT_LOOP, 63, 0);
    r.on(64);
    apu_frame(*r.apu);
    const float before = r.mix(0, 31);
    r.m(nv1ba0::SET_CURRENT_VOICE, 64);
    r.m(nv1ba0::VOICE_LOCK, 1);
    r.m(nv1ba0::SET_VOICE_TAR_VOLA, 0xFFFFFFFFu);    // all volumes off ...
    apu_frame(*r.apu);
    const float locked = r.mix(0, 31);
    r.m(nv1ba0::VOICE_LOCK, 0);                       // ... from the unlock on
    apu_frame(*r.apu);
    const float after = r.mix(0, 31);
    CHECK(std::fabs(before - 0.5f) < 1e-4f && locked == before && after == 0.0f,
          "VOICE_LOCK: %f, locked %f (the voice before the update), unlocked %f", before, locked, after);
}

// ---- VP output buffers ----------------------------------------------------------

// The outbuf methods keep their state, and leave the voices' input buffer
// table (VPSGEADDR) alone (Galleon: outbuf 0 at 0, 0x2000 bytes, SGE 0 at
// page 0x00AE8000, after setting up voice buffer pages).
static void test_outbuf() {
    VpRig r;
    uint32_t before;
    memcpy(&before, r.ram.data() + VpRig::kSge, 4);
    r.m(nv1ba0::SET_OUTBUF_BA, 0);
    r.m(nv1ba0::SET_OUTBUF_LEN, 0x2000);
    r.m(nv1ba0::SET_OUTBUF_BA + 8 * 3, 0x4100);
    r.m(nv1ba0::SET_CURRENT_OUTBUF_SGE, 0);
    r.m(nv1ba0::SET_CURRENT_OUTBUF_SGE_OFFSET, 0x00AE8000);
    uint32_t after;
    memcpy(&after, r.ram.data() + VpRig::kSge, 4);
    CHECK(r.apu->outbuf_len[0] == 0x2000 && r.apu->outbuf_ba[3] == 0x4100 &&
              r.apu->outbuf_sge_page[0] == 0x00AE8000 && after == before && before == VpRig::kPages,
          "outbuf state kept (len %X, ba3 %X, sge0 %X); voice buffer table untouched (%X)",
          r.apu->outbuf_len[0], r.apu->outbuf_ba[3], r.apu->outbuf_sge_page[0], after);
}

// ---- HRTF ---------------------------------------------------------------------

static void test_hrtf() {
    using namespace apu_vp;
    // Tap bytes: sign-magnitude minifloats.  xbased's reported points, and
    // the two ends of each exponent.
    {
        const struct { uint8_t b; float v; } taps[] = {
            {0x00, 0.0f}, {0x01, 1.0f / 2048}, {0x20, 1.0f / 64}, {0x40, 1.0f / 16}, {0x7F, 31.0f / 32},
            {0x81, -1.0f / 2048}, {0x0F, 15.0f / 2048}, {0x10, 16.0f / 2048}, {0x1F, 31.0f / 2048},
            {0x70, 0.5f}, {0xF0, -0.5f}, {0x80, 0.0f}};
        bool ok = true;
        for (const auto& t : taps) {
            const float v = hrir_tap(t.b);
            if (v != t.v) { ok = false; std::printf("  tap %02X: %g, expected %g\n", t.b, v, t.v); }
        }
        CHECK(ok, "tap bytes decode as sign-magnitude minifloats");
    }
    // The filter: a tap at 3 on the left, a negative one at 0 on the right,
    // ITD +2 samples (left later): an impulse comes out at 5 and 0, at the
    // taps' own gain (no normalisation).
    {
        HrtfEntry e;
        e.hrir[0][3] = 0x70;   // 0.5
        e.hrir[1][0] = 0xF0;   // -0.5
        e.itd = 2 * 512;
        HrtfTarget t;
        hrtf_target_from(t, e);
        CHECK(t.coeff[0][3] == 0.5f && t.coeff[1][0] == -0.5f && t.itd == 2.0f,
              "target at the taps' values: %f %f itd %f", t.coeff[0][3], t.coeff[1][0], t.itd);
        Hrtf h;
        h.set_target(t);
        h.snap();
        float io[2][FRAME] = {};
        io[0][0] = io[1][0] = 0.5f;
        h.process(io);
        bool rest_zero = true;
        for (uint32_t n = 0; n < FRAME; ++n) {
            if (n != 5) rest_zero &= io[0][n] == 0.0f;
            if (n != 0) rest_zero &= io[1][n] == 0.0f;
        }
        CHECK(io[0][5] == 0.25f && io[1][0] == -0.25f && rest_zero, "impulse: left %f at 5, right %f at 0",
              io[0][5], io[1][0]);
        // ITD -0.5 (right later by half a sample): split between 0 and 1.
        e.itd = -256;
        hrtf_target_from(t, e);
        Hrtf g;
        g.set_target(t);
        g.snap();
        float jo[2][FRAME] = {};
        jo[1][0] = 1.0f;
        g.process(jo);
        CHECK(jo[1][0] == -0.25f && jo[1][1] == -0.25f, "fractional ITD: %f %f", jo[1][0], jo[1][1]);
        // A new target is reached gradually (1% a sample), then exactly.
        HrtfEntry e2;
        e2.hrir[0][0] = e2.hrir[1][0] = 0x7F;   // 31/32
        hrtf_target_from(t, e2);
        Hrtf m;
        m.set_target(t);
        float dc[2][FRAME];
        for (auto& c : dc) for (float& x : c) x = 1.0f;
        m.process(dc);
        const float first = dc[0][0], last = dc[0][31];
        for (int f = 0; f < 60; ++f) { for (auto& c : dc) for (float& x : c) x = 1.0f; m.process(dc); }
        CHECK(first < 0.02f && last > 0.2f && last < 0.3f && dc[0][31] == 31.0f / 32 && !m.moving,
              "smoothing: %f, %f after a frame, %f settled", first, last, dc[0][31]);
    }
    // In frames: entry 5 loaded through the methods, voice 0 (3D) takes it;
    // its output goes to the HRTF submixes at the right delays.
    {
        VpRig r;
        const uint32_t fmt16 = (fmt::CS_B16 << fmt::CONTAINER_SHIFT) | (fmt::SS_S16 << fmt::SAMPLE_SIZE_SHIFT);
        const int16_t one = 16384;                       // a single sample of 0.5 at 0
        memcpy(r.ram.data() + VpRig::kPages, &one, 2);
        r.m(nv1ba0::SET_HRTF_SUBMIXES, 10 | (11 << 8) | (12 << 16) | (13 << 24));
        r.m(nv1ba0::SET_CURRENT_HRTF_ENTRY, 5);
        for (uint32_t k = 0; k < 15; ++k) r.m(nv1ba0::SET_HRIR + 4 * k, k == 1 ? 0x7F : 0);   // left tap 2
        r.m(nv1ba0::SET_HRIR_X, (3u * 512) << 16 | 0x7F00);                                   // right tap 30; ITD +3
        r.voice(0, fmt16 | pavs::FMT_LOOP, 199, 0);
        r.m(nv1ba0::SET_VOICE_TAR_VOLA, 0xFFF00000u | 0xF000Fu);   // volume 0 full (bin 0 = submix 10), 1 off
        r.m(nv1ba0::SET_VOICE_TAR_HRTF, 5);
        r.on(0);
        // Settle the taps (smoothing from silence), then the position back
        // to 0: the history is cleared, the taps stay.
        for (int f = 0; f < 80; ++f) apu_frame(*r.apu);
        r.m(nv1ba0::SET_CURRENT_VOICE, 0);
        r.m(nv1ba0::SET_VOICE_BUF_CBO, 0);
        apu_frame(*r.apu);
        CHECK(std::fabs(r.mix(10, 5) - 0.5f * 31 / 32) < 1e-4f && r.mix(10, 4) == 0.0f && r.mix(10, 6) == 0.0f,
              "3D voice through the HRTF: left tap 2 (31/32) + ITD 3 -> sample 5 = %f (4: %f, 6: %f)",
              r.mix(10, 5), r.mix(10, 4), r.mix(10, 6));
        CHECK(r.field(0, vf::CFG_HRTF_TARGET) == 5, "handle in the voice: %X", r.field(0, vf::CFG_HRTF_TARGET));
        // No entry (0xFFFF): bypassed, the sample at 0.
        r.m(nv1ba0::SET_CURRENT_VOICE, 0);
        r.m(nv1ba0::SET_VOICE_TAR_HRTF, 0xFFFF);
        r.m(nv1ba0::SET_VOICE_BUF_CBO, 0);
        apu_frame(*r.apu);
        CHECK(std::fabs(r.mix(10, 0) - 0.5f) < 1e-4f && r.mix(10, 5) == 0.0f, "no HRTF: bypassed (%f, %f)",
              r.mix(10, 0), r.mix(10, 5));
    }
}

// ApuVoiceSource::fill (runs straight from RAM) gives what as many next()
// calls give, sample for sample and in the position it leaves: buffers
// with loops and ends, pages out of order and one outside RAM, every
// container and sample size, ADPCM, blocks wider than the channels, and
// streams with segments to load, empty segments and ended SSLs.
static void test_voice_fill() {
    using namespace apu_vp;
    std::unique_ptr<McpxApu> apu = make_apu();
    std::vector<uint8_t> ram(0x100000);
    uint64_t rng = 0x243F6A8885A308D3ull;
    auto rnd = [&] { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };
    for (auto& b : ram) b = (uint8_t)rnd();
    apu->mem = {ram.data(), (uint32_t)ram.size()};
    constexpr uint32_t kSge = 0x1000, kSsl = 0x2000, kPages = 0x10000;
    for (uint32_t i = 0; i < 64; ++i) {          // pages out of order; entry 13 outside RAM
        const uint32_t pa = i == 13 ? 0xFFFFF000u : kPages + ((i * 37) % 64) * 0x1000;
        memcpy(ram.data() + kSge + i * 4, &pa, 4);
    }
    uint32_t bad = 0, cases = 0;
    for (int round = 0; round < 400; ++round) {
        ApuVoicePos pos;
        const bool stream = round % 3 == 2;
        if (stream) {
            for (uint32_t l = 0; l < 2; ++l) {
                pos.ssl_base[l] = l * 8;
                pos.ssl_count[l] = (round / 3) % 7 == 0 && l == 1 ? 0 : 1 + (uint32_t)(rnd() % 4);
            }
            for (uint32_t e = 0; e < 16; ++e) {    // segments: address, length (some empty, one past RAM)
                const uint32_t seg[2] = {e == 5 ? 0xFFFF0u : kPages + (uint32_t)(rnd() % 0x30000),
                                         rnd() % 9 == 0 ? 0u : 1 + (uint32_t)(rnd() % 300)};
                memcpy(ram.data() + kSsl + e * 8, seg, 8);
            }
        }
        auto make = [&] {
            ApuVoiceSource s(*apu, pos);
            s.vpsgeaddr = kSge;
            s.vpssladdr = kSsl;
            s.stream = stream;
            s.loop = round & 4;
            s.persist = round & 8;
            s.channels = 1 + (round & 1);
            const uint32_t cs = (round / 16) % 4;
            s.adpcm = cs == fmt::CS_ADPCM;
            s.container = cs == fmt::CS_B8 ? 1 : cs == fmt::CS_B16 ? 2 : 4;
            s.sample_size = (round / 64) % 4;
            const uint32_t spb = s.channels + ((round / 256) & 1);
            s.frame_bytes = s.container * spb;
            s.block_bytes = ADPCM_BLOCK_BYTES * spb;
            s.ba = (round * 1237u) % 0x8000;
            s.ebo = 1 + (round * 7919u) % 3000;
            s.lbo = round % 5 == 0 ? s.ebo + 1 : (round * 31u) % (s.ebo + 1);
            s.cbo = round % 11 == 0 ? s.ebo + 3 : (round * 131u) % (s.ebo + 1);
            return s;
        };
        ApuVoiceSource a = make(), b = make();
        constexpr uint32_t N = 2000;
        std::vector<float> a0(N), a1(N), b0(N), b1(N);
        for (uint32_t i = 0; i < N; ++i) { float smp[2]; a.next(smp); a0[i] = smp[0]; a1[i] = smp[1]; }
        for (uint32_t i = 0; i < N;) {
            const uint32_t k = std::min<uint32_t>(N - i, (uint32_t)(rnd() % 100));
            b.fill(&b0[i], &b1[i], k);
            i += k;
        }
        ++cases;
        if (memcmp(a0.data(), b0.data(), N * 4) || memcmp(a1.data(), b1.data(), N * 4) || a.cbo != b.cbo ||
            a.ssl_index != b.ssl_index || a.ssl_seg != b.ssl_seg || a.notify != b.notify || a.off != b.off ||
            a.stopped != b.stopped)
            ++bad;
    }
    CHECK(bad == 0, "voice source: fill equals next(): %u of %u cases differ", bad, cases);
}

// A looping buffer whose LBO is past its EBO loops from its start (Deadly
// Skies (PAL): LBO FFFFFFh, EBO 23590 for its missile alert); one set
// beyond its end starts there too.  Unmeasured, see buffer_end().
static void test_voice_loop_past_end() {
    std::unique_ptr<McpxApu> apu = make_apu();
    std::vector<uint8_t> ram(0x10000);
    apu->mem = {ram.data(), (uint32_t)ram.size()};
    ApuVoicePos pos;
    for (uint32_t start : {0u, 40u}) {
        ApuVoiceSource s(*apu, pos);
        s.loop = true;
        s.lbo = 0xFFFFFF;
        s.ebo = 9;
        s.cbo = start;
        float out[2];
        for (int i = 0; i < 25; ++i) s.next(out);
        CHECK(!s.stopped && s.cbo == 5, "loop past the end from CBO %u: stopped %d CBO %u", start, s.stopped, s.cbo);
    }
}

// Attenuation to gain: the table's points (Emusyne's voice code, console
// measurements) and whole decibels.
static void test_vol_gain() {
    using namespace apu_vp;
    auto q = [](uint32_t v) { return vol_gain(v) * 16384.0f; };
    CHECK(q(0) == 16384 && q(0x40) == 3650 * 4 && q(20 * 64) == 410 * 4 && q(48 * 64) == 64 && q(0xF00) == 12 &&
              q(0xF80) == 4 && q(0xFB0) == 1 && q(0xFBF) == 0 && q(0xFFF) == 0,
          "attenuation gains: %g %g %g %g %g %g %g %g", q(0), q(0x40), q(20 * 64), q(48 * 64), q(0xF00), q(0xF80),
          q(0xFB0), q(0xFBF));
}

int main() {
    test_adpcm();
    test_envelope();
    test_vp_frames();
    test_mixbuf_frame_behind();
    test_hrtf();
    test_resampler();
    test_vol_gain();
    test_res_frame();
    test_voice_fill();
    test_voice_loop_past_end();
    test_best_guesses();
    test_voice_lock();
    test_owed_frames();
    test_fe_memory_fence();
    test_fe_synchronize();
    test_float_to_s24();
    test_outbuf();
    test_aci_dma();
    test_aci_six_channels();
    test_aci_inputs();
    printf("test_apu_vp: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
