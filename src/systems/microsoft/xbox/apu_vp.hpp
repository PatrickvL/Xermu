#pragma once
// ---------------------------------------------------------------------------
// apu_vp.hpp — MCPX APU voice processor: sample generation primitives.
//
// What the voice processor does to one voice per 32-sample frame, apart
// from the register file (apu.hpp drives it from the frame job):
//
//   - sample formats: PCM 8 (unsigned), 16, 24 (in 32-bit containers) and
//     32-bit, mono or stereo, and Xbox ADPCM (IMA-derived 4-bit blocks of 36
//     bytes per channel, 64 samples per block: the header sample and the
//     first 63 decoded ones, as xemu);
//   - the envelope generators (amplitude EA and filter/pitch EF): delay,
//     attack, hold, decay, sustain, release and forced release, stepped
//     once per frame with counts in frames (xemu: vp.c voice_step_envelope,
//     whose rules these follow);
//   - volumes (12-bit attenuation in 1/64 dB, 0xFFF = off) and headroom;
//   - resampling to the voice's pitch with a windowed-sinc interpolator
//     (how the MCPX interpolates is not documented; xemu uses a sinc
//     resampler too, saying it may be linear on the hardware: the
//     highest-fidelity choice, see res_sample);
//   - the DLS2 low-pass filter (a state-variable filter, as xemu);
//   - HRTF filtering of 3D voices: per ear a 31-tap HRIR and an interaural
//     time difference (a fractional delay), from the entries the front end
//     loads (the model of xemu's hrtf.h, written anew).
//
// Sample values are floats in [-1, 1): the mixbins are converted to the GP
// DSP's 24-bit words at the end of the frame.  Nothing here touches guest
// state; the envelope results go back to voice memory when the frame is
// committed (CPU thread).
// ---------------------------------------------------------------------------
#include <cmath>
#include <cstdint>
#include <cstring>
#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace systems::inline microsoft::xbox {
namespace apu_vp {

static constexpr uint32_t MIXBINS            = 32;
static constexpr uint32_t FRAME              = 32;    // samples per frame
static constexpr uint32_t MAX_3D_VOICES      = 64;    // voices 0-63 take the HRTF submixes
static constexpr uint32_t ADPCM_BLOCK_BYTES  = 36;    // per channel
static constexpr uint32_t ADPCM_BLOCK_SAMPLES = 64;   // samples the VP plays per block
static constexpr uint32_t ADPCM_DECODED      = 65;    // samples a block decodes to

// Voice memory fields (NV_PAVS_VOICE_*) used for sample generation.
namespace vf {
static constexpr uint32_t CFG_VBIN   = 0x00;  // V0BIN 4:0, V1BIN 9:5, V2BIN 14:10, V3BIN 20:16, V4BIN 25:21, V5BIN 30:26
static constexpr uint32_t CFG_FMT    = 0x04;
static constexpr uint32_t CFG_ENV0   = 0x08;  // EA attack 11:0, EA delay 23:12, EF pitch scale 31:24
static constexpr uint32_t CFG_ENVA   = 0x0C;  // EA decay 11:0, EA hold 23:12, EA sustain 31:24
static constexpr uint32_t CFG_ENV1   = 0x10;  // EF attack 11:0, EF delay 23:12, EF cutoff scale 31:24
static constexpr uint32_t CFG_ENVF   = 0x14;  // EF decay 11:0, EF hold 23:12, EF sustain 31:24
static constexpr uint32_t CFG_MISC   = 0x18;  // EF release 11:0, FMODE 17:16
static constexpr uint32_t CFG_HRTF_TARGET = 0x1C;  // HRTF entry handle 15:0 (0xFFFF: none)
static constexpr uint32_t LFO_DELAY  = 0x50;  // multi LFO delay 14:0, pitch LFO delay 30:16 (method 0x350)
static constexpr uint32_t LFO_DEPTH  = 0x70;  // multi LFO: amplitude 7:0, pitch 15:8, cutoff 23:16; pitch LFO 31:24 (0x370)
static constexpr uint32_t CUR_PSL_START = 0x20;
static constexpr uint32_t CUR_PSH_SAMPLE = 0x24;
static constexpr uint32_t CUR_ECNT   = 0x34;  // EA count 15:0, EF count 31:16
static constexpr uint32_t PAR_STATE  = 0x54;
static constexpr uint32_t PAR_OFFSET = 0x58;  // CBO 23:0, EA level 31:24
static constexpr uint32_t PAR_NEXT   = 0x5C;  // EBO 23:0, EF level 31:24
static constexpr uint32_t TAR_VOLA   = 0x60;
static constexpr uint32_t TAR_VOLB   = 0x64;
static constexpr uint32_t TAR_VOLC   = 0x68;
static constexpr uint32_t TAR_LFO_ENV = 0x6C; // EA release 11:0
static constexpr uint32_t TAR_FCA    = 0x74;
static constexpr uint32_t TAR_FCB    = 0x78;
static constexpr uint32_t TAR_PITCH_LINK = 0x7C;
} // namespace vf

// CFG_FMT fields.
namespace fmt {
static constexpr uint32_t V6BIN_SHIFT = 0, V7BIN_SHIFT = 5;
static constexpr uint32_t SPB_SHIFT   = 16;          // samples per block - 1 (5 bits)
static constexpr uint32_t MP_BIN_SHIFT = 16;         // multipass source bin (same field)
static constexpr uint32_t MULTIPASS   = 1u << 21;
static constexpr uint32_t CLEAR_MIX   = 1u << 26;
static constexpr uint32_t STEREO      = 1u << 27;
static constexpr uint32_t SAMPLE_SIZE_SHIFT = 28;    // U8, S16, S24, S32
static constexpr uint32_t CONTAINER_SHIFT   = 30;    // B8, B16, ADPCM, B32
enum : uint32_t { SS_U8 = 0, SS_S16, SS_S24, SS_S32 };
enum : uint32_t { CS_B8 = 0, CS_B16, CS_ADPCM, CS_B32 };
} // namespace fmt

// Envelope states (PAR_STATE EACUR 31:28, EFCUR 27:24).
enum EnvState : uint32_t {
    ENV_OFF = 0, ENV_DELAY, ENV_ATTACK, ENV_HOLD, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE, ENV_FORCE_RELEASE,
};

// ---- Sample conversion ----------------------------------------------------

inline float u8_to_float(uint8_t v)   { return ((int)v - 0x80) * (1.0f / 128.0f); }
inline float s16_to_float(int16_t v)  { return v * (1.0f / 32768.0f); }
inline float s32_to_float(int32_t v)  { return (float)v * (1.0f / 2147483648.0f); }
inline float s24_to_float(uint32_t v) { return s32_to_float((int32_t)(v << 8)); }

// A float sample as the DSP's 24-bit word (saturated).
// float_to_s24 of `n` values (n a multiple of 4).  SSE2: the same steps
// four at a time (the clamps as min/max, a NaN passing through to the
// conversion, which rounds to nearest even as cvtss2si does).
inline uint32_t float_to_s24(float v);
inline void floats_to_s24(const float* in, uint32_t* out, uint32_t n) {
#if defined(__x86_64__) || defined(_M_X64)
    const __m128 scale = _mm_set1_ps(8388608.0f), hi = _mm_set1_ps(8388607.0f), lo = _mm_set1_ps(-8388608.0f);
    const __m128i mask = _mm_set1_epi32(0xFFFFFF);
    for (uint32_t k = 0; k < n; k += 4) {
        __m128 s = _mm_mul_ps(_mm_loadu_ps(in + k), scale);
        s = _mm_min_ps(hi, s);          // (MINPS returns its second operand for a NaN)
        s = _mm_max_ps(lo, s);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out + k), _mm_and_si128(_mm_cvtps_epi32(s), mask));
    }
#else
    for (uint32_t k = 0; k < n; ++k) out[k] = float_to_s24(in[k]);
#endif
}

inline uint32_t float_to_s24(float v) {
    const float s = v * 8388608.0f;
    int32_t i;
    if (s >= 8388607.0f) i = 0x7FFFFF;
    else if (s <= -8388608.0f) i = -0x800000;
#if defined(__x86_64__) || defined(_M_X64)
    else i = _mm_cvtss_si32(_mm_set_ss(s));   // lrintf without the call (rounding: MXCSR's, nearest)
#else
    else i = (int32_t)std::lrintf(s);
#endif
    return (uint32_t)i & 0xFFFFFF;
}

// ---- Xbox ADPCM -------------------------------------------------------------

// One block: per channel a 4-byte header (16-bit sample, step index, a
// reserved byte), then 8 groups of 4 bytes per channel, interleaved by
// channel, 8 nibbles (low first) each.  Decodes ADPCM_DECODED samples per
// channel into `out` (interleaved); a corrupt header (index > 88) decodes
// to silence.  Returns false then.
inline bool adpcm_decode_block(const uint8_t* in, unsigned channels, int16_t* out) {
    static constexpr int16_t kStep[89] = {
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
        73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408,
        449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878,
        2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845,
        8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086,
        29794, 32767};
    static constexpr int kIndex[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
    int32_t pred[2];
    int index[2];
    bool ok = true;
    for (unsigned ch = 0; ch < channels; ++ch) {
        const uint8_t* h = in + 4 * ch;
        pred[ch] = (int16_t)(h[0] | (h[1] << 8));
        index[ch] = h[2];
        if (index[ch] > 88) { index[ch] = 88; ok = false; }
        out[ch] = (int16_t)pred[ch];
    }
    if (!ok) {
        memset(out, 0, sizeof(int16_t) * ADPCM_DECODED * channels);
        return false;
    }
    const uint8_t* data = in + 4 * channels;
    for (unsigned group = 0; group < 8; ++group) {
        for (unsigned ch = 0; ch < channels; ++ch) {
            const uint8_t* g = data + (group * channels + ch) * 4;
            for (unsigned n = 0; n < 8; ++n) {
                const unsigned nib = (g[n >> 1] >> ((n & 1) * 4)) & 0xF;
                const int step = kStep[index[ch]];
                int delta = step >> 3;
                if (nib & 1) delta += step >> 2;
                if (nib & 2) delta += step >> 1;
                if (nib & 4) delta += step;
                if (nib & 8) delta = -delta;
                int32_t p = pred[ch] + delta;
                pred[ch] = p > 32767 ? 32767 : p < -32768 ? -32768 : p;
                int i = index[ch] + kIndex[nib & 7];
                index[ch] = i < 0 ? 0 : i > 88 ? 88 : i;
                out[(1 + group * 8 + n) * channels + ch] = (int16_t)pred[ch];
            }
        }
    }
    return true;
}

// ---- Resampling -----------------------------------------------------------------

// A Kaiser-windowed sinc (beta 8: side lobes near -80 dB), RES_HALF taps
// each side.  Pitching up widens it by the step (cutoff at the output's
// Nyquist frequency, so no aliasing) up to RES_MAX_SCALE; weights are
// normalised, so DC passes exactly; at integer positions (pitch 0) samples
// pass through unchanged.  The voice keeps RES_HIST source samples from
// before its position (VoiceHist) and the frame reads RES look-ahead
// samples past it without moving it.
static constexpr uint32_t RES_HALF      = 8;
static constexpr uint32_t RES_MAX_SCALE = 4;
static constexpr uint32_t RES_HIST      = RES_HALF * RES_MAX_SCALE;
static constexpr uint32_t RES_LOOKAHEAD = RES_HALF * RES_MAX_SCALE + 1;

static constexpr uint32_t RES_TABLE_PER = 512;   // kernel table points per unit

// The kernel at 0, 1/PER, 2/PER .. RES_HALF (and one point past it).
inline const float* res_table() {
    constexpr uint32_t PER = RES_TABLE_PER;
    struct Table {
        float k[RES_HALF * PER + 2];
        Table() {
            auto i0 = [](double x) {                  // modified Bessel function of order 0
                double sum = 1.0, term = 1.0;
                for (int n = 1; n < 40; ++n) { term *= (x / (2 * n)) * (x / (2 * n)); sum += term; }
                return sum;
            };
            const double beta = 8.0, norm = i0(beta), pi = 3.14159265358979323846;
            for (uint32_t i = 0; i < RES_HALF * PER + 2; ++i) {
                const double t = (double)i / PER;
                if (t >= RES_HALF) { k[i] = 0.0f; continue; }
                const double r = t / RES_HALF;
                const double win = i0(beta * std::sqrt(1.0 - r * r)) / norm;
                const double sinc = t == 0.0 ? 1.0 : std::sin(pi * t) / (pi * t);
                k[i] = (float)(sinc * win);
            }
        }
    };
    static const Table tab;
    return tab.k;
}

// The kernel as pairs {k[i], k[i + 1] - k[i]} (the interpolation's two
// terms, the difference rounded as res_kernel rounds it).
struct ResPair { float k, d; };
inline const ResPair* res_pairs() {
    struct Pairs {
        ResPair p[RES_HALF * RES_TABLE_PER + 1];
        Pairs() {
            const float* k = res_table();
            for (uint32_t i = 0; i < RES_HALF * RES_TABLE_PER + 1; ++i) p[i] = {k[i], k[i + 1] - k[i]};
        }
    };
    static const Pairs tab;
    return tab.p;
}

inline float res_kernel(float t) {
    constexpr uint32_t PER = RES_TABLE_PER;
    const float* k = res_table();
    const float a = std::fabs(t) * PER;
    if (a >= (float)(RES_HALF * PER)) return 0.0f;
    const uint32_t i = (uint32_t)a;
    const float f = a - (float)i;
    return k[i] + (k[i + 1] - k[i]) * f;
}

// Both channels at position `idx` + `frac` of `b0` / `b1` (which hold
// RES_HIST samples of history before the voice's position and enough
// after it), for a step of `scale` source samples per output sample
// (>= 1: the kernel's width).
inline void res_sample(const float* b0, const float* b1, uint32_t idx, float frac, float scale,
                       float& o0, float& o1) {
    if (frac == 0.0f && scale == 1.0f) { o0 = b0[idx]; o1 = b1[idx]; return; }
    const float inv = 1.0f / scale;
    const int32_t reach = (int32_t)std::ceil(RES_HALF * scale);
    float a0 = 0.0f, a1 = 0.0f, wsum = 0.0f;
    for (int32_t n = -reach + 1; n <= reach; ++n) {
        const float w = res_kernel(((float)n - frac) * inv);
        a0 += w * b0[idx + n];
        a1 += w * b1[idx + n];
        wsum += w;
    }
    o0 = a0 / wsum;
    o1 = a1 / wsum;
}

// A frame of `n` output samples (n a multiple of 4) for both channels,
// the first at position `idx0` + `phase` / 65536 of `b0` / `b1`, each
// next one `step` / 65536 further on: res_sample for each, with the same
// results bit for bit.  `mono`: b1 holds the same samples as b0 (o1 is
// then o0).  On x86-64 four output samples at a time, each lane summing
// its taps in res_sample's order (the compiler contracts nothing into
// FMA there, so the scalar code rounds the same way).
inline void res_frame(const float* b0, const float* b1, bool mono, uint32_t idx0, uint64_t phase, uint32_t step,
                      float scale, uint32_t n, float* o0, float* o1) {
#if defined(__x86_64__) || defined(_M_X64)
    const ResPair* kp = res_pairs();
    const float inv = 1.0f / scale;
    const int32_t reach = (int32_t)std::ceil(RES_HALF * scale);
    const __m128 vinv = _mm_set1_ps(inv), vper = _mm_set1_ps((float)RES_TABLE_PER);
    const __m128 vlim = _mm_set1_ps((float)(RES_HALF * RES_TABLE_PER));
    const __m128 vabs = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    const __m128i vimax = _mm_set1_epi32((int32_t)(RES_HALF * RES_TABLE_PER));
    for (uint32_t i = 0; i < n; i += 4) {
        alignas(16) float frac[4];
        uint32_t idx[4];
        for (uint32_t l = 0; l < 4; ++l, phase += step) {
            idx[l] = idx0 + (uint32_t)(phase >> 16);
            frac[l] = (float)(phase & 0xFFFF) * (1.0f / 65536.0f);
        }
        const __m128 vfrac = _mm_load_ps(frac);
        __m128 a0 = _mm_setzero_ps(), a1 = _mm_setzero_ps(), ws = _mm_setzero_ps();
        for (int32_t t = -reach + 1; t <= reach; ++t) {
            const __m128 x = _mm_mul_ps(_mm_sub_ps(_mm_set1_ps((float)t), vfrac), vinv);
            const __m128 a = _mm_mul_ps(_mm_and_ps(x, vabs), vper);
            const __m128 inside = _mm_cmplt_ps(a, vlim);
            __m128i ii = _mm_cvttps_epi32(a);
            // (lanes outside the kernel: any index in the table, zeroed below)
            ii = _mm_or_si128(_mm_and_si128(_mm_castps_si128(inside), ii), _mm_andnot_si128(_mm_castps_si128(inside), vimax));
            alignas(16) int32_t ix[4];
            _mm_store_si128(reinterpret_cast<__m128i*>(ix), ii);
            // {k, d} of each lane: two pairs per register, then k0 = the four k, kd = the four d
            const __m128 p01 = _mm_unpacklo_ps(_mm_castpd_ps(_mm_load_sd(reinterpret_cast<const double*>(kp + ix[0]))),
                                               _mm_castpd_ps(_mm_load_sd(reinterpret_cast<const double*>(kp + ix[1]))));
            const __m128 p23 = _mm_unpacklo_ps(_mm_castpd_ps(_mm_load_sd(reinterpret_cast<const double*>(kp + ix[2]))),
                                               _mm_castpd_ps(_mm_load_sd(reinterpret_cast<const double*>(kp + ix[3]))));
            const __m128 k0 = _mm_movelh_ps(p01, p23);
            const __m128 kd = _mm_movehl_ps(p23, p01);
            const __m128 f = _mm_sub_ps(a, _mm_cvtepi32_ps(ii));
            const __m128 w = _mm_and_ps(inside, _mm_add_ps(k0, _mm_mul_ps(kd, f)));
            const __m128 s0 = _mm_setr_ps(b0[idx[0] + t], b0[idx[1] + t], b0[idx[2] + t], b0[idx[3] + t]);
            a0 = _mm_add_ps(a0, _mm_mul_ps(w, s0));
            if (!mono) {
                const __m128 s1 = _mm_setr_ps(b1[idx[0] + t], b1[idx[1] + t], b1[idx[2] + t], b1[idx[3] + t]);
                a1 = _mm_add_ps(a1, _mm_mul_ps(w, s1));
            }
            ws = _mm_add_ps(ws, w);
        }
        alignas(16) float r0[4], r1[4];
        _mm_store_ps(r0, _mm_div_ps(a0, ws));
        _mm_store_ps(r1, _mm_div_ps(a1, ws));
        for (uint32_t l = 0; l < 4; ++l) {
            if (frac[l] == 0.0f && scale == 1.0f) { o0[i + l] = b0[idx[l]]; o1[i + l] = mono ? b0[idx[l]] : b1[idx[l]]; }
            else { o0[i + l] = r0[l]; o1[i + l] = mono ? r0[l] : r1[l]; }
        }
    }
#else
    (void)mono;
    for (uint32_t i = 0; i < n; ++i, phase += step)
        res_sample(b0, b1, idx0 + (uint32_t)(phase >> 16), (float)(phase & 0xFFFF) * (1.0f / 65536.0f), scale,
                   o0[i], o1[i]);
#endif
}

// ---- Best guesses: LFOs, the EF cutoff scale, ParaEQ ---------------------------
//
// BEST GUESS (see doc/design/apu-vp-best-guesses.md).  The register layout is
// from DirectSound's own code (SetLFO, SetEG, SetFilter as linked into the
// titles); what the voice processor does with the values is not documented
// anywhere we have.  The rates, units and curves below are named so they
// can be replaced when documentation turns up.
//
//   CFG_MISC:  14 multi LFO on, 15 pitch LFO on (DirectSound: when its
//              delay is not 0), 17:16 FMODE, 20:18 ParaEQ Q (0-7)
//   0x50:      multi LFO delay 14:0, pitch LFO delay 30:16
//   0x6C:      EA release 11:0, multi LFO delta 21:12, pitch LFO delta 31:22
//   0x70:      multi LFO depths: amplitude 7:0, pitch 15:8, cutoff 23:16;
//              pitch LFO depth 31:24 (all signed 8-bit)
//   ENV1 31:24 EF cutoff scale (signed 8-bit; ENV0 31:24 is the pitch scale)
//   FCA:       DLS2 cutoff 15:0 and resonance 31:16 (both channels)
//   FCB:       2D voices: ParaEQ frequency 15:0, gain 31:16; 3D voices: the
//              I3DL2 values DirectSound computes (not applied: unknown)
namespace guess {
static constexpr uint32_t CFG_MULTI_LFO = 1u << 14, CFG_PITCH_LFO = 1u << 15;
// LFO: a triangle in [-1, 1] on a 16-bit phase that moves by `delta` each
// frame (so 0.023 Hz per unit, up to 23 Hz) once `delay` frames have passed
// since the voice started.
static constexpr float LFO_PHASE_UNITS = 65536.0f;
// Pitch and cutoff move by depth x 32 in their 4.12 log2 units at the
// LFO's peak (as the EF pitch scale does: 127 is almost an octave).
static constexpr float LFO_LOG2_PER_DEPTH = 32.0f;
// Amplitude: gain x (1 + depth / 128 x lfo), not below 0.
static constexpr float LFO_AMP_PER_DEPTH = 1.0f / 128.0f;
// EF cutoff scale: cutoff + scale x 32 x EF (4.12 log2), as the pitch scale.
static constexpr float EF_CUTOFF_PER_SCALE = 32.0f;
// ParaEQ: a peaking biquad (RBJ cookbook) at the frequency the DLS2 cutoff
// encoding gives (2^(fc/4096) of the half sample rate), gain in 1/256 dB,
// Q = 2^(q - 2) (0.25-32).
static constexpr float PEQ_DB_PER_UNIT = 1.0f / 256.0f;
} // namespace guess

struct Lfo {
    uint32_t frames = 0;          // frames since the voice started
    uint16_t phase = 0;
};
// One frame of an LFO; its value (0 while off or delayed).
inline float lfo_step(Lfo& l, bool on, uint32_t delay, uint32_t delta) {
    const uint32_t f = l.frames++;
    if (!on || f < delay) return 0.0f;
    const uint16_t ph = l.phase;
    l.phase = (uint16_t)(l.phase + delta);
    // Triangle: 0 -> 1 -> 0 -> -1 -> 0 over the phase.
    const float x = (float)ph / guess::LFO_PHASE_UNITS;
    return x < 0.25f ? 4.0f * x : x < 0.75f ? 2.0f - 4.0f * x : 4.0f * x - 4.0f;
}

// Peaking EQ biquad (transposed direct form II).
struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    float run(float x) {
        const float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};
inline void peq_params(Biquad& q, uint32_t fcb, uint32_t qsel) {
    float f = (float)std::exp2((int16_t)(fcb & 0xFFFF) / 4096.0);
    f = f < 0.001f ? 0.001f : f > 0.999f ? 0.999f : f;
    const float db = (float)(int16_t)(fcb >> 16) * guess::PEQ_DB_PER_UNIT;
    const float Q = (float)std::exp2((int)(qsel & 7) - 2);
    const float A = (float)std::pow(10.0, db / 40.0);
    const float w0 = 3.14159265f * f;                       // f of the half sample rate
    const float alpha = std::sin(w0) / (2.0f * Q);
    const float a0 = 1.0f + alpha / A;
    q.b0 = (1.0f + alpha * A) / a0;
    q.b1 = -2.0f * std::cos(w0) / a0;
    q.b2 = (1.0f - alpha * A) / a0;
    q.a1 = q.b1;
    q.a2 = (1.0f - alpha / A) / a0;
}

// ---- Volume -----------------------------------------------------------------

// Gain of a 12-bit attenuation (1/64 dB steps; 0xFFF is off).
inline float vol_gain(uint32_t vol) {
    struct Table {
        float g[4096];
        Table() {
            for (uint32_t i = 0; i < 4096; ++i) g[i] = (float)std::pow(10.0, i / (64.0 * -20.0));
            g[4095] = 0.0f;
        }
    };
    static const Table t;
    return t.g[vol & 0xFFF];
}

// ---- Envelopes -----------------------------------------------------------------

// One envelope's configuration, from voice memory.
struct EnvCfg {
    uint32_t delay = 0, attack = 0, hold = 0, decay = 0, sustain = 0, release = 0;
};

// One envelope's state: PAR_STATE's nibble, its count in CUR_ECNT and its
// level (EALVL / EFLVL, 0-255).
struct Env {
    uint32_t state = ENV_OFF;
    uint32_t count = 0;
    uint32_t level = 0;
};

// Step an envelope by one frame; returns its value (0-1).  `force_off` is
// set in the forced-release state (the amplitude envelope ends the voice
// there).  The rules and curves are xemu's.
inline float env_step(Env& e, const EnvCfg& c, bool& force_off) {
    force_off = false;
    switch (e.state) {
    case ENV_OFF:
        e.count = 0;
        e.level = 0xFF;
        return 1.0f;
    case ENV_DELAY:
        e.level = 0;
        if (e.count == 0) e.state = ENV_ATTACK;
        else --e.count;
        return 0.0f;
    case ENV_ATTACK: {
        float value;
        const uint32_t span = c.attack * 16;
        if (c.attack == 0 || e.count > span) value = 255.0f;
        else value = (float)((e.count * 0xFF) / span);
        e.level = (uint32_t)value;
        if (e.count == span) {
            e.state = ENV_HOLD;
            e.count = c.hold * 16;
        } else {
            e.count = (e.count + 1) & 0xFFFF;
        }
        return value / 255.0f;
    }
    case ENV_HOLD:
        e.level = 0xFF;
        if (e.count == 0) {
            e.state = ENV_DECAY;
            e.count = c.decay * 16;
        } else {
            --e.count;
        }
        return 1.0f;
    case ENV_DECAY: {
        float value = 0.0f;
        if (c.decay != 0)
            value = 255.0f * std::pow(0.99988799f, (float)((int32_t)(c.decay * 16) - (int32_t)e.count) *
                                                       4096.0f / (float)c.decay);
        if (value <= (float)c.sustain + 0.2f || value > 255.0f) {
            e.state = ENV_SUSTAIN;
        } else {
            e.count = (e.count - 1) & 0xFFFF;
            e.level = (uint32_t)value;
        }
        return value / 255.0f;
    }
    case ENV_SUSTAIN:
        e.count = 0;
        e.level = c.sustain;
        return c.sustain / 255.0f;
    case ENV_RELEASE: {
        if (c.release == 0) e.count = 0;
        if (e.count == 0) {
            e.state = ENV_FORCE_RELEASE;
            return 0.0f;
        }
        float pos = 1.0f - (float)e.count / (c.release * 16.0f);
        pos = pos < 0.0f ? 0.0f : pos > 1.0f ? 1.0f : pos;
        const float value = std::exp(-6.91f * pos) * (float)e.level;
        --e.count;
        return value / 255.0f;
    }
    case ENV_FORCE_RELEASE:
        force_off = true;
        return 0.0f;
    default:                    // states 8-15: not defined; silent
        return 0.0f;
    }
}

// ---- DLS2 low-pass filter ---------------------------------------------------------

// A state-variable filter (xemu svf.h): cutoff `f` and damping `q` as the
// voice's FCA/FCB give them (4.12 log2 cutoff, Q in 1.15).
struct Svf {
    float b = 0, l = 0;
};
inline float flush_denormal(float v) { return std::fabs(v) < 1e-15f ? 0.0f : v; }
// `fc_offset`: added to the cutoff (4.12 log2), the EF cutoff scale and the
// multi LFO (best guess, see above).
inline void svf_params(uint32_t fc_reg, float& f, float& q, float& qnrm, float fc_offset = 0.0f) {
    const float fc = (float)(int16_t)(fc_reg & 0xFFFF) + fc_offset;
    f = (float)std::exp2(fc / 4096.0);
    f = f < 0.003906f ? 0.003906f : f > 1.0f ? 1.0f : f;
    q = (float)((fc_reg >> 16) & 0xFFFF) / 32768.0f;
    q = q < 0.079407f ? 0.079407f : q > 1.0f ? 1.0f : q;
    qnrm = std::sqrt(q / 2.0f + 0.01f);
}
inline float svf_lowpass(Svf& s, float f, float q, float qnrm, float in) {
    in *= qnrm;
    s.b = flush_denormal(s.b - s.b * s.b * s.b * 0.001f);
    const float h = flush_denormal(in - s.l - q * s.b);
    s.b = s.b + f * h;
    s.l = flush_denormal(s.l + f * s.b);
    const float out = s.l;
    return out < -1.0f ? -1.0f : out > 1.0f ? 1.0f : out;
}

// Whether a voice's FMODE runs the low-pass filter: for 3D voices mode 1
// (DLS2 + I3DL2); for 2D voices mode 1, and mode 3 when mono (xemu).
inline bool fmode_lowpass(uint32_t v, uint32_t misc, bool stereo) {
    const uint32_t fmode = (misc >> 16) & 3;
    if (v < MAX_3D_VOICES) return fmode == 1;
    return stereo ? fmode == 1 : (fmode & 1) != 0;
}
// Whether it runs the ParaEQ (best guess): 2D voices in mode 2, and mode 3
// when mono (xemu's table: 2 ParaEQ, 3 mono DLS2 + ParaEQ).  3D voices'
// FCB holds the I3DL2 values instead: no ParaEQ for them here.
inline bool fmode_paraeq(uint32_t v, uint32_t misc, bool stereo) {
    const uint32_t fmode = (misc >> 16) & 3;
    if (v < MAX_3D_VOICES) return false;
    return fmode == 2 || (fmode == 3 && !stereo);
}

// ---- HRTF (3D voices) ---------------------------------------------------------------

static constexpr uint32_t HRTF_TAPS      = 31;
static constexpr uint32_t HRTF_ENTRIES   = 128;
static constexpr uint32_t HRTF_NULL      = 0xFFFF;
static constexpr uint32_t HRTF_MAX_DELAY = 42;     // samples of interaural delay
static constexpr uint32_t HRTF_BUFLEN    = HRTF_TAPS + HRTF_MAX_DELAY;

// An entry as the front end loads it (SET_HRIR / SET_HRIR_X): per ear the
// taps as bytes (hrir_tap), and the interaural time difference in samples
// as s6.9 (positive: the left ear hears later).
struct HrtfEntry {
    uint8_t hrir[2][HRTF_TAPS] = {};
    int16_t itd = 0;
};

// A tap byte: sign and magnitude, a minifloat.  Bit 7 the sign, bits 6-4 an
// exponent e, bits 3-0 a mantissa m: magnitude m / 2048 for e = 0, else
// (16 + m) << (e - 1) / 2048, so 1/2048 .. 31/32.  The format is xbased's
// (an emulator that reports it measured on a retail console; its points:
// 01h = 1/2048, 20h = 1/64, 40h = 1/16, 7Fh = 31/32, 81h = -1/2048).  Our own
// check: the HRIRs DirectSound loads in Zapper and Halo read as decaying
// impulse responses only this way (125 of 126 ears peak at tap 0-2, on
// average 88-93 % of the energy in taps 0-9, exponents 0-5 only); as int8
// the peaks spread over taps 1-27 and taps 0-9 hold about a third of it.
inline float hrir_tap(uint8_t b) {
    const uint32_t e = (b >> 4) & 7, m = b & 15;
    const float mag = float(e ? (16u + m) << (e - 1) : m) / 2048.0f;
    return (b & 0x80) ? -mag : mag;
}

// A voice's target, taken from an entry when SET_VOICE_TAR_HRTF names it:
// each ear's taps (their own gain: absolute sums 0.33-0.96 in the titles
// checked) and the ITD in samples.  `seq` tells the frame job a new target
// arrived.
struct HrtfTarget {
    float    coeff[2][HRTF_TAPS] = {};
    float    itd = 0.0f;
    uint32_t seq = 0;
};
inline void hrtf_target_from(HrtfTarget& t, const HrtfEntry& e) {
    for (uint32_t ch = 0; ch < 2; ++ch)
        for (uint32_t k = 0; k < HRTF_TAPS; ++k) t.coeff[ch][k] = hrir_tap(e.hrir[ch][k]);
    const float itd = e.itd / 512.0f;
    t.itd = itd > (float)HRTF_MAX_DELAY ? (float)HRTF_MAX_DELAY : itd < -(float)HRTF_MAX_DELAY ? -(float)HRTF_MAX_DELAY : itd;
}

// A 3D voice's HRTF filter: each output sample, the taps and the ITD move
// 1% of the way to the target (xemu's smoothing; how the hardware moves
// between HRIRs is not known), then each ear convolves its delayed input
// with its taps (a fractional delay interpolates linearly).
struct Hrtf {
    float    buf[2][HRTF_BUFLEN] = {};
    uint32_t pos = 0;
    float    cur[2][HRTF_TAPS] = {}, tar[2][HRTF_TAPS] = {};
    float    itd_cur = 0.0f, itd_tar = 0.0f;
    bool     moving = false;      // still smoothing towards the target
    uint32_t seq = 0;             // the target's seq

    void clear_history() { memset(buf, 0, sizeof(buf)); pos = 0; }
    void set_target(const HrtfTarget& t) {
        memcpy(tar, t.coeff, sizeof(tar));
        itd_tar = t.itd;
        seq = t.seq;
        moving = true;
    }
    void snap() { memcpy(cur, tar, sizeof(cur)); itd_cur = itd_tar; moving = false; }
    // In place, a frame of both channels.
    void process(float io[2][FRAME]) {
        constexpr float kAlpha = 0.01f;
        for (uint32_t n = 0; n < FRAME; ++n) {
            if (moving) {
                // Until a step changes nothing (float steps stall a few ulps
                // short of the target): then exactly the target.
                bool changed = false;
                auto step = [&](float& c, float t) {
                    const float n = c + kAlpha * (t - c);
                    changed |= n != c;
                    c = n;
                };
                step(itd_cur, itd_tar);
                for (uint32_t ch = 0; ch < 2; ++ch)
                    for (uint32_t k = 0; k < HRTF_TAPS; ++k) step(cur[ch][k], tar[ch][k]);
                if (!changed) snap();
            }
            for (uint32_t ch = 0; ch < 2; ++ch) buf[ch][pos] = io[ch][n];
            for (uint32_t ch = 0; ch < 2; ++ch) {
                float d = ch == 0 ? itd_cur : -itd_cur;          // the later ear's delay
                if (d < 0.0f) d = 0.0f;
                const uint32_t di = (uint32_t)d;
                const float frac = d - (float)di;
                const float* b = buf[ch];
                float acc = 0.0f;
                for (uint32_t k = 0; k < HRTF_TAPS; ++k) {
                    const uint32_t i1 = (pos + 2 * HRTF_BUFLEN - di - k) % HRTF_BUFLEN;
                    float x = b[i1];
                    if (frac > 0.0f) x = x * (1.0f - frac) + b[(i1 + HRTF_BUFLEN - 1) % HRTF_BUFLEN] * frac;
                    acc += cur[ch][k] * x;
                }
                io[ch][n] = acc;
            }
            pos = (pos + 1) % HRTF_BUFLEN;
        }
    }
};

// The frame job's own state for one voice (not guest-visible): the gains
// of the last frame per output (volumes ramp from them across a frame) and
// the filters.  Starts over when the voice's generation changes.
struct VoiceHist {
    uint32_t gen = ~0u;
    bool     valid = false;
    float    gain[8] = {};
    Svf      svf[2];
    float    src_hist[2][RES_HIST] = {};   // source samples before the position (resampler)
    Lfo      lfo_multi, lfo_pitch;         // (best guess)
    Biquad   peq[2];
};

} // namespace apu_vp
} // namespace systems::xbox
