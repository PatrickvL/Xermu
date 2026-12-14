#pragma once
// ---------------------------------------------------------------------------
// audio_sink.hpp — where the emulated audio output goes on the host.
//
// The AC'97 controller (ac97_controller.hpp) produces PCM in device time and pushes it
// to an AudioSink on the CPU thread.  A sink must never block emulation and
// must never feed host timing back: it buffers (bounded) and drops or
// underruns instead.  Rate, channel count and output device are parameters
// of each push / of the sink, not fixed here.
//
// The process-wide default sink is what the frontend registers
// (audio_sink_set_default); without one, XERMU_AUDIO_WAV=<path> writes a WAV
// file (for headless verification), else the audio is dropped.  It outlives
// the machines: each machine's power-on resets it (AudioSink::reset).
// ---------------------------------------------------------------------------
#include "cpu/log.hpp"
#include "surround_tap.hpp"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>

namespace systems::inline microsoft::xbox {

class AudioSink {
public:
    virtual ~AudioSink() = default;
    // `frames` sample frames of `channels` interleaved signed 16-bit
    // samples at `rate` Hz.  Must not block.
    virtual void push(const int16_t* samples, uint32_t frames, uint32_t rate, uint32_t channels) = 0;
    // A new machine powers on (xbox_setup): drop whatever is still queued
    // for playback and any state adapted to the last machine's stream, so
    // nothing of the previous title is heard.  Called with no push running.
    virtual void reset() {}
};

// The host's speaker layout is 5.1: the frontend's (serviceable) setting,
// else XERMU_AUDIO_SURROUND=1.  The WAV sink reads it once, at its first
// push; the SDL sink takes its own from the device it opened.
inline std::atomic<int>& audio_surround_setting() {
    static std::atomic<int> v{-1};                    // -1: not set (the environment decides)
    return v;
}
inline void audio_set_surround(bool on) { audio_surround_setting().store(on ? 1 : 0); }
inline bool audio_surround_wanted() {
    const int v = audio_surround_setting().load();
    if (v >= 0) return v != 0;
    const char* e = std::getenv("XERMU_AUDIO_SURROUND");
    return e && e[0] == '1';
}

// Drops everything.
class NullAudioSink final : public AudioSink {
public:
    void push(const int16_t*, uint32_t, uint32_t, uint32_t) override {}
};

// Writes a 16-bit PCM WAV file; the header follows each push, so the file
// is valid even if the process ends abruptly.  Channels are the host's
// layout (stereo, or 5.1 with audio_surround_wanted), converted to; the rate
// is the first push's (later pushes at another rate are dropped, with a
// warning).
class WavAudioSink final : public AudioSink {
public:
    explicit WavAudioSink(const char* path) {
        f_ = std::fopen(path, "wb");
        if (!f_) xlog::print(xlog::Level::warning, "[audio] cannot write WAV file %s\n", path);
        else xlog::print(xlog::Level::info, "[audio] writing WAV file %s\n", path);
    }
    ~WavAudioSink() override { if (f_) std::fclose(f_); }
    WavAudioSink(const WavAudioSink&) = delete;
    WavAudioSink& operator=(const WavAudioSink&) = delete;

    void push(const int16_t* samples, uint32_t frames, uint32_t rate, uint32_t channels) override {
        if (!f_ || frames == 0) return;
        if (rate_ == 0) host_channels_ = audio_surround_wanted() ? 6 : 2;
        if (channels != host_channels_) {          // to the host's layout (surround_tap.hpp)
            int16_t conv[256 * 6];
            for (uint32_t done = 0; done < frames;) {
                const uint32_t n = frames - done < 256 ? frames - done : 256;
                to_host_layout(samples + done * channels, channels, conv, host_channels_, n);
                push(conv, n, rate, host_channels_);
                done += n;
            }
            return;
        }
        if (rate_ == 0) {
            rate_ = rate;
            channels_ = channels;
            write_header();
        } else if (rate != rate_ || channels != channels_) {
            if (!warned_) {
                warned_ = true;
                xlog::print(xlog::Level::warning, "[audio] WAV: format changed to %u Hz x %u; dropped\n",
                            rate, channels);
            }
            return;
        }
        std::fwrite(samples, sizeof(int16_t), (size_t)frames * channels, f_);
        bytes_ += frames * channels * 2u;
        write_header();
        std::fseek(f_, 0, SEEK_END);
    }

private:
    void write_header() {
        auto u32 = [](uint8_t* p, uint32_t v) { memcpy(p, &v, 4); };
        auto u16 = [](uint8_t* p, uint16_t v) { memcpy(p, &v, 2); };
        uint8_t h[44];
        memcpy(h, "RIFF", 4);
        u32(h + 4, 36 + bytes_);
        memcpy(h + 8, "WAVEfmt ", 8);
        u32(h + 16, 16);
        u16(h + 20, 1);
        u16(h + 22, (uint16_t)channels_);
        u32(h + 24, rate_);
        u32(h + 28, rate_ * channels_ * 2);
        u16(h + 32, (uint16_t)(channels_ * 2));
        u16(h + 34, 16);
        memcpy(h + 36, "data", 4);
        u32(h + 40, bytes_);
        std::fseek(f_, 0, SEEK_SET);
        std::fwrite(h, 1, sizeof(h), f_);
    }
    std::FILE* f_ = nullptr;
    uint32_t   rate_ = 0, channels_ = 0, bytes_ = 0;
    uint32_t   host_channels_ = 2;              // the host's layout: 2, or 6 (5.1)
    bool       warned_ = false;
};

namespace audio_detail {
inline std::atomic<AudioSink*>& registered() {
    static std::atomic<AudioSink*> s{nullptr};
    return s;
}
} // namespace audio_detail

// Register (or with null, unregister) the process's sink; the caller owns
// it and keeps it alive while emulation runs.
inline void audio_sink_set_default(AudioSink* sink) {
    audio_detail::registered().store(sink, std::memory_order_release);
}

// The registered sink, else a WAV writer for XERMU_AUDIO_WAV, else a sink
// that drops the audio.  Never null.
inline AudioSink* audio_sink_default() {
    if (AudioSink* s = audio_detail::registered().load(std::memory_order_acquire)) return s;
    static std::once_flag once;
    static std::unique_ptr<AudioSink> fallback;
    std::call_once(once, [] {
        const char* wav = std::getenv("XERMU_AUDIO_WAV");
        if (wav && *wav) fallback = std::make_unique<WavAudioSink>(wav);
        else fallback = std::make_unique<NullAudioSink>();
    });
    return fallback.get();
}

} // namespace systems::xbox
