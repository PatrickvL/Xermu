#pragma once
// ---------------------------------------------------------------------------
// audio_sdl.hpp — the frontend's host audio sink: an SDL3 audio stream.
//
// The emulator pushes PCM on its CPU thread (Ac97State, in device time); SDL
// pulls on its audio thread.  Between them is a bounded single-producer /
// single-consumer ring: a push that does not fit is dropped (emulation ahead
// of real time), a pull that finds too little fades to silence and waits
// for some sound before it fades in again (emulation behind: pull()).
// Neither side waits for the other, and nothing of the host's audio timing
// goes back to the guest.  SDL converts rate and channel
// layout to the device's; the device (null: the default) and the ring's
// length are parameters.
//
// The device is opened asking for 48 kHz, the MCPX's rate (said in the log
// when it runs at another: SDL resamples then).  The emulator's clock and
// the device's drift apart by a fraction of a percent even at full speed,
// so the ring is kept around half full by playing up to 0.5% faster or
// slower (AudioDriftControl, through SDL's stream frequency ratio): a host
// rate adjustment only, never seen by the guest.
//
// Host layout: stereo, or 5.1 (`surround`) when the device opens with six
// or more channels (the frontend asks for it only when probe() says the
// device has them).  Every push is converted here to that layout
// (surround_tap.hpp's to_host_layout: stereo to the front pair of 5.1, 5.1
// to stereo by the ITU-R BS.775 downmix), the same every time rather than
// whatever SDL or the platform's mixer would do.
// ---------------------------------------------------------------------------
#include "audio_drift.hpp"
#include "systems/microsoft/xbox/audio_sink.hpp"
#include "systems/microsoft/xbox/surround_tap.hpp"
#include <SDL3/SDL.h>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <string>
#include <vector>

class SdlAudioSink final : public systems::xbox::AudioSink {
public:
    // `ring_ms`: how much audio the ring holds (the most latency it adds).
    explicit SdlAudioSink(SDL_AudioDeviceID device = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, uint32_t ring_ms = 120,
                          bool surround = false)
        : ring_ms_(ring_ms) {
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            xlog::print(xlog::Level::warning, "[audio] SDL audio unavailable: %s\n", SDL_GetError());
            return;
        }
        subsystem_ = true;
        const SDL_AudioSpec spec{SDL_AUDIO_S16LE, (int)channels_, (int)rate_};
        resize_ring();
        // The device at 48 kHz if it can (six channels for 5.1); the stream
        // converts to what it runs at.
        const SDL_AudioSpec ask{SDL_AUDIO_S16LE, surround ? 6 : (int)channels_, (int)rate_};
        device_ = SDL_OpenAudioDevice(device, &ask);
        if (!device_) {
            xlog::print(xlog::Level::warning, "[audio] cannot open the audio device: %s\n", SDL_GetError());
            return;
        }
        SDL_AudioSpec have{};
        int frames = 0;
        if (SDL_GetAudioDeviceFormat(device_, &have, &frames) && have.freq != (int)xbox_rate)
            xlog::print(xlog::Level::warning, "[audio] the device runs at %d Hz, not %u: SDL resamples\n",
                        have.freq, xbox_rate);
        const uint32_t device_channels = have.channels > 0 ? (uint32_t)have.channels : 2;
        host_channels_ = surround && device_channels >= 6 ? 6 : 2;
        if (surround && device_channels < 6)
            xlog::print(xlog::Level::info, "[audio] the device opened with %u channels: stereo, 5.1 is downmixed\n",
                        device_channels);
        stream_ = SDL_CreateAudioStream(&spec, have.freq > 0 ? &have : &spec);
        if (!stream_ || !SDL_SetAudioStreamGetCallback(stream_, &SdlAudioSink::pull, this) ||
            !SDL_BindAudioStream(device_, stream_)) {
            xlog::print(xlog::Level::warning, "[audio] cannot set up the audio stream: %s\n", SDL_GetError());
            if (stream_) SDL_DestroyAudioStream(stream_);
            stream_ = nullptr;
            return;
        }
        SDL_ResumeAudioDevice(device_);
        xlog::print(xlog::Level::info, "[audio] SDL audio open: %u Hz x %u in, device %d Hz x %d, %u ms ring\n",
                    rate_, channels_, have.freq, have.channels, ring_ms_);
    }
    ~SdlAudioSink() override {
        if (stream_) SDL_DestroyAudioStream(stream_);
        if (device_) SDL_CloseAudioDevice(device_);
        if (subsystem_) SDL_QuitSubSystem(SDL_INIT_AUDIO);
        if (dropped_ || underruns_)
            xlog::print(xlog::Level::info, "[audio] %llu sample frames dropped, %llu underruns\n",
                        (unsigned long long)dropped_.load(), (unsigned long long)underruns_.load());
        if (starvations_ || resumes_ || hard_edges_)
            xlog::print(xlog::Level::info, "[audio] output: %llu starvations, %llu resumes, %llu hard edges (> %d)\n",
                        (unsigned long long)starvations_.load(), (unsigned long long)resumes_.load(),
                        (unsigned long long)hard_edges_.load(), kHardEdge);
    }
    SdlAudioSink(const SdlAudioSink&) = delete;
    SdlAudioSink& operator=(const SdlAudioSink&) = delete;

    bool ok() const { return stream_ != nullptr; }
    // The host layout every push is converted to: 2 or 6.
    uint32_t host_channels() const { return host_channels_; }

    // What the playback device named `name` ("" : the default) offers:
    // whether it was found (else the default stands in) and its channel
    // count as the platform reports it, without opening it (0: no device).
    struct Probe { bool found = true; uint32_t channels = 0; };
    static Probe probe(const std::string& name) {
        Probe p;
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return p;
        SDL_AudioDeviceID id = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
        if (!name.empty()) {
            p.found = false;
            int n = 0;
            if (SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n)) {
                for (int i = 0; i < n; ++i)
                    if (const char* d = SDL_GetAudioDeviceName(ids[i]); d && name == d) { id = ids[i]; p.found = true; }
                SDL_free(ids);
            }
        }
        SDL_AudioSpec spec{};
        if (SDL_GetAudioDeviceFormat(id, &spec, nullptr) && spec.channels > 0) p.channels = (uint32_t)spec.channels;
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return p;
    }

    // Host-side gain (volume, mute): not seen by the guest.
    void set_gain(float gain) { if (stream_) SDL_SetAudioStreamGain(stream_, gain); }

    // A new machine: what the last one queued is dropped (ring and SDL's
    // stream), the drift controller and the input format start over.
    // Never concurrent with push (the machine's CPU thread is not running);
    // the stream's lock keeps SDL's pull out meanwhile.
    void reset() override {
        rate_ = xbox_rate;
        channels_ = 2;
        pull_channels_.store(2, std::memory_order_relaxed);
        pull_rate_.store(xbox_rate, std::memory_order_relaxed);
        drift_.reset();
        if (!stream_) {
            head_.store(0, std::memory_order_relaxed);
            tail_.store(0, std::memory_order_relaxed);
            return;
        }
        SDL_LockAudioStream(stream_);
        head_.store(0, std::memory_order_relaxed);
        tail_.store(0, std::memory_order_relaxed);
        starved_ = true;                       // pull is kept out by the stream's lock
        fade_in_left_ = decay_left_ = 0;
        const SDL_AudioSpec spec{SDL_AUDIO_S16LE, (int)channels_, (int)rate_};
        SDL_SetAudioStreamFormat(stream_, &spec, nullptr);
        SDL_ClearAudioStream(stream_);
        ratio_set_ = 1.0;
        SDL_SetAudioStreamFrequencyRatio(stream_, 1.0f);
        SDL_UnlockAudioStream(stream_);
    }

    // The playback device named `name` ("" or not found: the default).
    static SDL_AudioDeviceID find_device(const std::string& name) {
        SDL_AudioDeviceID found = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
        if (name.empty() || !SDL_InitSubSystem(SDL_INIT_AUDIO)) return found;
        int n = 0;
        if (SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n)) {
            for (int i = 0; i < n; ++i)
                if (const char* d = SDL_GetAudioDeviceName(ids[i]); d && name == d) found = ids[i];
            SDL_free(ids);
        }
        if (found == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK)
            xlog::print(xlog::Level::warning, "[audio] no device \"%s\"; using the default\n", name.c_str());
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return found;
    }

    // CPU thread.
    void push(const int16_t* samples, uint32_t frames, uint32_t rate, uint32_t channels) override {
        if (!stream_ || frames == 0) return;
        if (channels != host_channels_) {                     // to the host's layout
            int16_t conv[256 * 6];
            for (uint32_t done = 0; done < frames;) {
                const uint32_t n = frames - done < 256 ? frames - done : 256;
                systems::xbox::to_host_layout(samples + done * channels, channels, conv, host_channels_, n);
                push(conv, n, rate, host_channels_);
                done += n;
            }
            return;
        }
        if (rate != rate_ || channels != channels_) {
            // A new input format (rare): SDL converts from it from now on;
            // what is still in the ring plays in the new format.
            rate_ = rate;
            channels_ = channels;
            pull_channels_.store(channels, std::memory_order_relaxed);
            pull_rate_.store(rate, std::memory_order_relaxed);
            const SDL_AudioSpec spec{SDL_AUDIO_S16LE, (int)channels, (int)rate};
            SDL_SetAudioStreamFormat(stream_, &spec, nullptr);
        }
        const uint32_t n = frames * channels;
        const uint32_t cap = (uint32_t)ring_.size();
        const uint32_t head = head_.load(std::memory_order_relaxed);
        const uint32_t tail = tail_.load(std::memory_order_acquire);
        // At most ring_ms of audio in the current format is queued.
        uint32_t limit = (uint32_t)((uint64_t)rate * ring_ms_ / 1000) * channels;
        if (limit > cap - 1) limit = cap - 1;
        const uint32_t used = (head - tail + cap) % cap;
        const uint32_t space = used < limit ? limit - used : 0;
        uint32_t take = n <= space ? n : space - space % channels;
        if (take < n) dropped_ += (n - take) / channels;
        for (uint32_t i = 0, h = head; i < take; ++i, h = (h + 1) % cap) ring_[h] = samples[i];
        head_.store((head + take) % cap, std::memory_order_release);
        // Drift: the fill after this push steers the playback ratio (set
        // only when it moved: SDL takes its stream lock for it).
        const double ratio = drift_.update(limit ? (double)(used + take) / limit : 0.5);
        if (std::fabs(ratio - ratio_set_) >= 1e-5) {
            ratio_set_ = ratio;
            SDL_SetAudioStreamFrequencyRatio(stream_, (float)ratio);
        }
    }

private:
    // SDL's audio thread: hand the stream what it asks for.  When the ring
    // runs dry (emulation behind real time) the output does not stop dead:
    // the last frame played decays to silence over kFadeMs; it then waits
    // until the ring holds kResumeMs of sound (at most half of it) and comes
    // back with a fade-in over kFadeMs.  Output side only: the guest never
    // sees any of it.
    static void SDLCALL pull(void* user, SDL_AudioStream* stream, int additional, int /*total*/) {
        auto* self = static_cast<SdlAudioSink*>(user);
        int16_t buf[1020];               // whole frames of 1, 2 or 6 channels
        uint32_t want = (uint32_t)additional / 2;
        const uint32_t cap = (uint32_t)self->ring_.size();
        const uint32_t ch = std::clamp<uint32_t>(self->pull_channels_.load(std::memory_order_relaxed), 1, 6);
        const uint32_t rate = std::max<uint32_t>(self->pull_rate_.load(std::memory_order_relaxed), 8000);
        const uint32_t fade = std::max<uint32_t>(rate * kFadeMs / 1000, 1);            // frames
        const uint32_t limit = (uint32_t)((uint64_t)rate * self->ring_ms_ / 1000);     // frames the ring holds
        const uint32_t resume = std::max<uint32_t>(std::min<uint32_t>(rate * kResumeMs / 1000, limit / 2), 1);
        bool short_of = false;
        while (want > 0) {
            const uint32_t head = self->head_.load(std::memory_order_acquire);
            uint32_t tail = self->tail_.load(std::memory_order_relaxed);
            uint32_t avail = (head - tail + cap) % cap / ch;                              // frames
            const uint32_t n = (want < 1020 ? want : 1020) / ch * ch;
            if (n == 0) break;
            for (uint32_t f = 0; f < n / ch; ++f) {
                int16_t* out = buf + f * ch;
                if (self->starved_ && avail >= resume) {                                  // sound again
                    self->starved_ = false;
                    self->fade_in_left_ = fade;
                    ++self->resumes_;
                    self->boundary_ = true;
                }
                if (!self->starved_ && avail > 0) {
                    for (uint32_t c = 0; c < ch; ++c, tail = (tail + 1) % cap) out[c] = self->ring_[tail];
                    --avail;
                    if (self->fade_in_left_) {                                             // fade-in
                        const float g = 1.0f - float(self->fade_in_left_) / float(fade);
                        for (uint32_t c = 0; c < ch; ++c) out[c] = int16_t(out[c] * g);
                        --self->fade_in_left_;
                    }
                    for (uint32_t c = 0; c < ch; ++c) self->decay_from_[c] = out[c];
                } else {
                    if (!self->starved_) {                                                 // out of sound
                        self->starved_ = true;
                        self->decay_left_ = fade;
                        ++self->starvations_;
                        self->boundary_ = true;
                    }
                    short_of = true;
                    if (self->decay_left_) {                                               // fade-out
                        const float g = float(--self->decay_left_) / float(fade);
                        for (uint32_t c = 0; c < ch; ++c) out[c] = int16_t(self->decay_from_[c] * g);
                    } else {
                        for (uint32_t c = 0; c < ch; ++c) out[c] = 0;
                    }
                }
                if (self->boundary_) {                                                     // a click left?
                    for (uint32_t c = 0; c < ch; ++c)
                        if (std::abs(int(out[c]) - int(self->prev_out_[c])) > kHardEdge) { ++self->hard_edges_; break; }
                    self->boundary_ = false;
                }
                for (uint32_t c = 0; c < ch; ++c) self->prev_out_[c] = out[c];
            }
            self->tail_.store(tail, std::memory_order_release);
            SDL_PutAudioStreamData(stream, buf, (int)(n * 2));
            want -= n;
        }
        if (short_of) ++self->underruns_;
    }
    // Hard edge: a step larger than this between two output frames across a
    // sound / silence boundary, on any channel (heard as a click).
    static constexpr int kHardEdge = 2048;
    static constexpr uint32_t kFadeMs = 3;      // fade-out on starvation, fade-in on resume
    static constexpr uint32_t kResumeMs = 30;   // sound buffered before playing again (at most half the ring)
    void resize_ring() {
        // Room for up to 6 channels at 48 kHz (push limits the fill).
        ring_.assign((size_t)48 * ring_ms_ * 6 + 1, 0);
    }

    static constexpr uint32_t xbox_rate = 48000;
    SDL_AudioDeviceID device_ = 0;
    SDL_AudioStream* stream_ = nullptr;
    bool             subsystem_ = false;
    systems::xbox::AudioDriftControl drift_;                     // CPU thread (push)
    double           ratio_set_ = 1.0;
    uint32_t         ring_ms_;
    uint32_t         rate_ = 48000, channels_ = 2;   // the current input format (CPU thread)
    uint32_t         host_channels_ = 2;            // the layout pushes are converted to
    std::vector<int16_t> ring_;
    std::atomic<uint32_t> head_{0}, tail_{0};
    std::atomic<uint64_t> dropped_{0}, underruns_{0};
    std::atomic<uint32_t> pull_channels_{2};          // the ring's layout (pull's frame size)
    std::atomic<uint32_t> pull_rate_{48000};          // the ring's sample rate
    // Audio thread: starvation state, the fades, the last frame output.
    bool             starved_ = true;                  // silent for want of sound (also at the start)
    bool             boundary_ = false;                // the next frame follows a sound / silence change
    uint32_t         fade_in_left_ = 0, decay_left_ = 0;
    int16_t          decay_from_[6] = {};              // the last sound frame (the fade-out starts there)
    int16_t          prev_out_[6] = {};
    std::atomic<uint64_t> starvations_{0}, resumes_{0}, hard_edges_{0};
};
