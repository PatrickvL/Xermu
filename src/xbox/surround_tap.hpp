#pragma once
// ---------------------------------------------------------------------------
// surround_tap.hpp — host 5.1 PCM output, tapped from the GP's six output
// rings.
//
// DirectSound's GP program writes its final mix every frame as six 32-sample
// blocks, one per speaker mixbin, from the GP mix buffer (X:$1400 + 32 * bin)
// to rings in the GP's circular scratch; the EP reads them from there to
// downmix (stereo modes) or encode (Dolby Digital).  Seen in Ultra Bust-A-Move,
// Halo and Galleon, in the stereo, surround and Dolby Digital EEPROM modes.
// When the host wants 5.1 and that pattern is seen, the AC'97's PCM-out
// stream to the host sink is replaced by these six channels: the same frame
// count at the same device time, so pacing does not change; the codec's
// volume still applies.  The guest sees nothing of it (presentation only),
// and it is deterministic: the GP frames are taken at their commit on the
// CPU thread, in device time, with or without the APU thread.
//
// Mixbin order (DirectSound: front left, front right, center, LFE, back
// left, back right) is already the WAV / SDL 5.1 order (FL FR FC LFE BL BR).
// Without the pattern (another GP program, the GP stopped for more than a
// few frames) the stereo stream goes out as before.
// ---------------------------------------------------------------------------
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace xbox {

namespace surround {
static constexpr uint32_t CHANNELS = 6;
static constexpr uint32_t FRAME = 32;                 // samples per GP frame
static constexpr uint32_t MIXBUF_X = 0x1400;          // GP mix buffer, bin 0
static constexpr uint32_t ALL_BINS = (1u << CHANNELS) - 1;

// ITU-R BS.775 stereo downmix of one 5.1 frame (FL FR FC LFE BL BR):
// L = FL + 0.7071 FC + 0.7071 BL, R = FR + 0.7071 FC + 0.7071 BR, LFE left
// out; saturated, not normalised (stereo-only content keeps its level).
inline void downmix_frame(const int16_t* in, int16_t* out) {
    constexpr int32_t k = 23170;                      // 0.7071 in Q15
    const int64_t c = (int64_t)in[2] * k;
    const int64_t l = (int64_t)in[0] * 32768 + c + (int64_t)in[4] * k;
    const int64_t r = (int64_t)in[1] * 32768 + c + (int64_t)in[5] * k;
    out[0] = (int16_t)std::clamp<int64_t>((l + (1 << 14)) >> 15, -32768, 32767);
    out[1] = (int16_t)std::clamp<int64_t>((r + (1 << 14)) >> 15, -32768, 32767);
}
inline void downmix(const int16_t* in, int16_t* out, uint32_t frames) {
    for (uint32_t i = 0; i < frames; ++i) downmix_frame(in + i * CHANNELS, out + i * 2);
}
} // namespace surround

// The six channels of one GP frame, as the frame job collects them (APU
// thread): which bins arrived, their 24-bit samples.
struct SurroundFrame {
    uint32_t bins = 0;
    int32_t  s[surround::CHANNELS][surround::FRAME] = {};

    // A GP DMA to guest memory (circular scratch, buf_id 0xE): one of the
    // six bins if it is a 32-word, 24-bit transfer from X:$1400 + 32 * bin.
    void dma(uint32_t buf_id, uint32_t dsp_addr, uint32_t item_size, const uint8_t* buf, uint32_t len) {
        using namespace surround;
        if (buf_id != 0xE || item_size != 4 || len != FRAME * 4) return;
        if (dsp_addr < MIXBUF_X || dsp_addr >= MIXBUF_X + CHANNELS * FRAME || (dsp_addr - MIXBUF_X) % FRAME) return;
        const uint32_t bin = (dsp_addr - MIXBUF_X) / FRAME;
        for (uint32_t i = 0; i < FRAME; ++i) {
            uint32_t u;
            memcpy(&u, buf + i * 4, 4);
            s[bin][i] = (int32_t)(u << 8) >> 8;
        }
        bins |= 1u << bin;
    }
};

// The tapped frames between the APU (commit, CPU thread) and the AC'97
// (its pushes to the host, CPU thread).
struct SurroundTap {
    // The host asks for 5.1 (set when the machine is made; presentation only).
    bool     enabled = false;
    // The six-ring pattern seen: frames with all six bins since the last
    // frame without them (cleared after kMissLimit frames without).
    bool     detected = false;
    uint32_t missing = 0;
    static constexpr uint32_t kMissLimit = 8;
    // Interleaved 16-bit 5.1 frames, oldest first.  Bounded: the AC'97
    // takes as many as it plays; beyond kMaxFrames the oldest are dropped
    // (frames owed by a stalled front end come in a burst).
    static constexpr uint32_t kMaxFrames = 1024;
    int16_t  ring[kMaxFrames * surround::CHANNELS] = {};
    uint32_t head = 0, count = 0;     // oldest frame, frames held
    uint64_t dropped = 0, padded = 0;

    bool active() const { return enabled && detected; }

    // A committed GP frame.
    void frame(const SurroundFrame& f) {
        using namespace surround;
        if (f.bins != ALL_BINS) {
            if (detected && ++missing > kMissLimit) { detected = false; head = count = 0; }
            return;
        }
        missing = 0;
        detected = true;
        for (uint32_t i = 0; i < FRAME; ++i) {
            if (count == kMaxFrames) { head = (head + 1) % kMaxFrames; --count; ++dropped; }
            int16_t* o = ring + ((head + count) % kMaxFrames) * CHANNELS;
            for (uint32_t ch = 0; ch < CHANNELS; ++ch)
                o[ch] = (int16_t)(f.s[ch][i] >> 8);   // 24 -> 16 bits, as the DMA's 16-bit format
            ++count;
        }
    }

    // `frames` 5.1 frames into `out` (silence for what is not there).
    void take(int16_t* out, uint32_t frames) {
        using namespace surround;
        for (uint32_t i = 0; i < frames; ++i, out += CHANNELS) {
            if (count == 0) { memset(out, 0, CHANNELS * sizeof(int16_t)); ++padded; continue; }
            memcpy(out, ring + head * CHANNELS, CHANNELS * sizeof(int16_t));
            head = (head + 1) % kMaxFrames;
            --count;
        }
    }
};

} // namespace xbox
