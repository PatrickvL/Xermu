#pragma once
// ---------------------------------------------------------------------------
// surround_tap.hpp — the console's 5.1 mix for the host, tapped from the
// GP's six output rings; host channel layouts; audio notices.
//
// DirectSound's GP program writes its final mix every frame as six 32-sample
// blocks, one per speaker mixbin, from the GP mix buffer (X:$1400 + 32 * bin)
// to rings in the GP's circular scratch; the EP reads them from there to
// downmix (stereo modes) or encode (Dolby Digital).  Seen in Ultra Bust-A-Move,
// Halo and Galleon, in the stereo, surround and Dolby Digital EEPROM modes.
// When the tap is in use (SurroundTap::use: console audio mode surround or
// Dolby Digital, or the guest's own output silent while the rings carry
// sound), the AC'97's stream to the host sink is replaced by these six
// channels: the same frame count at the same device time, so pacing does
// not change; the codec's volume still applies.  The sink then converts to
// the host's layout (to_host_layout: 5.1, or the ITU stereo downmix).  The
// guest sees nothing of it (presentation only), and it is deterministic:
// the GP frames are taken at their commit on the CPU thread, in device
// time, with or without the APU thread.
//
// Mixbin order (DirectSound: front left, front right, center, LFE, back
// left, back right) is already the WAV / SDL 5.1 order (FL FR FC LFE BL BR).
// Without the pattern (another GP program, the GP stopped for more than a
// few frames) the guest's stream goes out as before.
// ---------------------------------------------------------------------------
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace systems::inline microsoft::xbox {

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

// Notices for the frontend (process-wide, one machine at a time): bits
// posted by the machine (CPU thread), taken by the frontend's loop.
namespace audio_notice {
static constexpr uint32_t kTapSurround = 1u << 0;  // console mode surround: the rings play
static constexpr uint32_t kTapDolby    = 1u << 1;  // console mode Dolby Digital: the rings play
static constexpr uint32_t kTapSilent   = 1u << 2;  // the console's output silent, the rings carry sound
static constexpr uint32_t kSpdifAc3    = 1u << 3;  // AC-3 on S/PDIF, not decoded
inline std::atomic<uint32_t>& pending() {
    static std::atomic<uint32_t> v{0};
    return v;
}
inline void post(uint32_t bits) { pending().fetch_or(bits, std::memory_order_relaxed); }
inline uint32_t take() { return pending().exchange(0, std::memory_order_relaxed); }
} // namespace audio_notice

// The guest's console audio mode, from the EEPROM's AudioFlags (user
// section + 0x38; XDK: low word 0 stereo, 1 mono, 2 surround; 0x10000 AC-3,
// 0x20000 DTS): whether it asks for more than stereo.
inline bool audio_flags_multichannel(uint32_t flags) { return (flags & 0xFFFF) == 2 || (flags & 0x30000); }

// Channel layouts between the guest's streams and the host's: `in_ch` 2,
// 4 (FL FR BL BR) or 6 (FL FR FC LFE BL BR) to `out_ch` 2 or 6.  Stereo to
// 5.1 goes to the front pair, the rest silent (no upmix); 5.1 to stereo is
// the ITU downmix; 4 channels go through 5.1.  Equal counts copy.
inline void to_host_layout(const int16_t* in, uint32_t in_ch, int16_t* out, uint32_t out_ch, uint32_t frames) {
    using namespace surround;
    for (uint32_t i = 0; i < frames; ++i, in += in_ch, out += out_ch) {
        if (in_ch == out_ch) { memcpy(out, in, in_ch * sizeof(int16_t)); continue; }
        int16_t six[CHANNELS] = {};
        if (in_ch == 6) memcpy(six, in, sizeof six);
        else if (in_ch == 4) { six[0] = in[0]; six[1] = in[1]; six[4] = in[2]; six[5] = in[3]; }
        else { six[0] = in[0]; six[1] = in_ch > 1 ? in[1] : in[0]; }
        if (out_ch == 6) memcpy(out, six, sizeof six);
        else downmix_frame(six, out);
    }
}

// The tapped frames between the APU (commit, CPU thread) and the AC'97
// (its pushes to the host, CPU thread), and the choice between them and
// the guest's own output.
//
// The host gets the guest's own stream (PCM out, else S/PDIF PCM) unless
// the tap is in use: the six-ring pattern is seen and either the console
// audio mode is surround / Dolby Digital (whose EP programs need ROM data
// Xermu does not have: doc/design/apu.md) or the guest's stream has stayed silent
// for kUnheardLimit GP frames with sound in the rings (the guest's output
// path is unusable).  The host's own layout (stereo or 5.1) is the sink's
// business (to_host_layout).  All of it is presentation: nothing here is
// guest-visible.
struct SurroundTap {
    // The SMBus EEPROM (256 bytes), for the console audio mode; null: stereo.
    const uint8_t* eeprom = nullptr;
    // The six-ring pattern seen: frames with all six bins since the last
    // frame without them (cleared after kMissLimit frames without).
    bool     detected = false;
    uint32_t missing = 0;
    static constexpr uint32_t kMissLimit = 8;
    // Interleaved 16-bit 5.1 frames, oldest first.  Bounded: the AC'97
    // takes (or skips) as many as it plays; beyond kMaxFrames the oldest
    // are dropped (frames owed by a stalled front end come in a burst).
    static constexpr uint32_t kMaxFrames = 1024;
    int16_t  ring[kMaxFrames * surround::CHANNELS] = {};
    uint32_t head = 0, count = 0;     // oldest frame, frames held
    uint64_t dropped = 0, padded = 0;
    // Incompatibility detection: GP frames with sound in the rings since
    // the guest's stream last carried sound; at kUnheardLimit (1 s) the
    // guest's output counts as silent until it carries sound again.
    static constexpr uint32_t kUnheardLimit = 1500;
    static constexpr int32_t  kSignal = 4 << 8;       // 24-bit: above 4 LSB at 16 bits
    uint32_t unheard = 0;
    bool     silent_out = false;
    // Events not yet reported (the AC'97 logs them and posts notices).
    static constexpr uint32_t kEvSilent = 1u << 0;    // silent_out latched
    static constexpr uint32_t kEvUseMode = 1u << 1;   // first use for the console mode
    static constexpr uint32_t kEvUseSilent = 1u << 2; // first use for silent_out
    uint32_t events = 0, reported = 0;
    // The EP has its data ROM (a dump given at run time, apu_ep_yrom_load):
    // its surround and Dolby Digital output is then the guest's own, and
    // the console mode alone no longer selects the rings.
    bool ep_rom = false;

    uint32_t audio_flags() const {
        uint32_t f = 0;
        if (eeprom) memcpy(&f, eeprom + 0x98, 4);
        return f;
    }
    bool mode_multichannel() const { return audio_flags_multichannel(audio_flags()); }

    // Whether the host plays the tap now instead of the guest's stream.
    bool use() {
        if (!detected) return false;
        const bool mode = mode_multichannel() && !ep_rom;
        if (!mode && !silent_out) return false;
        raise(mode ? kEvUseMode : kEvUseSilent);
        return true;
    }
    void raise(uint32_t ev) { if (!(reported & ev)) { reported |= ev; events |= ev; } }

    // A committed GP frame.
    void frame(const SurroundFrame& f) {
        using namespace surround;
        if (f.bins != ALL_BINS) {
            if (detected && ++missing > kMissLimit) { detected = false; head = count = 0; }
            return;
        }
        missing = 0;
        detected = true;
        bool sound = false;
        for (uint32_t i = 0; i < FRAME; ++i) {
            if (count == kMaxFrames) { head = (head + 1) % kMaxFrames; --count; ++dropped; }
            int16_t* o = ring + ((head + count) % kMaxFrames) * CHANNELS;
            for (uint32_t ch = 0; ch < CHANNELS; ++ch) {
                o[ch] = (int16_t)(f.s[ch][i] >> 8);   // 24 -> 16 bits, as the DMA's 16-bit format
                sound |= f.s[ch][i] > kSignal || f.s[ch][i] < -kSignal;
            }
            ++count;
        }
        if (sound && !silent_out && ++unheard >= kUnheardLimit) {
            silent_out = true;
            raise(kEvSilent);
        }
    }

    // The guest's stream carried sound.
    void heard() { unheard = 0; silent_out = false; }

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
    // The guest's stream played `frames` frames instead: the tap's go too.
    void skip(uint32_t frames) {
        const uint32_t n = frames < count ? frames : count;
        head = (head + n) % kMaxFrames;
        count -= n;
    }
};

} // namespace systems::xbox
