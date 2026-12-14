#pragma once
// ---------------------------------------------------------------------------
// present_params.hpp — host-side presentation of the scanned-out frame:
// presets (Faithful / Authentic / Custom, plus Raw for captures and golden
// runs) and the knobs of the scanout pass.
//
// Presentation is host-only: it never changes guest-visible state, so it is
// safe online.  The scanout pass reads these as uniforms / specialization
// constants (at most 2 shader variants).  The preset -> parameter mapping is
// here and nowhere else (present_params_for()).
//
// Cable looks, colour spaces and CRT effects are APPROXIMATIONS (no hardware
// captures of the Xbox video encoder's filters yet); docs must say so.
//
// Status: the header is the contract for the frontend's Display settings.
// The scanout pass applies the geometry (aspect, pixel aspect, overscan,
// scaling: present_rect()) and the scaling filter.  The signal, interlace,
// colour and CRT knobs are not applied yet.
// ---------------------------------------------------------------------------

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace systems::inline microsoft::xbox {

enum class PresentPreset : uint8_t {
    Raw,        // the frame buffer as scanned out: no aspect / PAR / filters (captures, golden runs)
    Faithful,   // default: correct display aspect + PAR, no overscan crop, sharp scaling, guest flicker/soft filter
    Authentic,  // Faithful + the AV pack's cable look, SD colour space + CRT gamma, ~5 % overscan, Consumer CRT TV
    Custom,     // every knob below as the user set it
};

// Generic monitor models (Authentic uses ConsumerCrtNtsc / ConsumerCrtPal by
// video standard; Custom may pick any).  Each one sets the Display knobs.
enum class MonitorPreset : uint8_t {
    ConsumerCrtNtsc,     // Consumer CRT TV (NTSC): slot mask, visible scanlines, soft
    ConsumerCrtPal,      // Consumer CRT TV (PAL, SCART): slot mask, RGB-sharp
    ApertureGrilleTv,    // Aperture-grille TV: vertical stripes, light curvature
    ProfessionalMonitor, // PVM-like: fine aperture grille, strong scanlines, flat, sharp
    EarlyHdCrt,          // Early HD CRT (component): fine mask, weak scanlines
    VgaMonitor,          // VGA monitor: shadow mask, line doubling look, flat
    FlatPanel,           // Flat panel: no CRT effects
};

enum class AspectMode : uint8_t { Auto, Force4x3, Force16x9, Stretch };   // Auto: widescreen flag / mode
enum class ScaleFilter : uint8_t { Integer, SharpBilinear, Smooth };
enum class CableLook : uint8_t { FollowAvPack, Composite, SVideo, Rgb, Component, Vga };
enum class FlickerMode : uint8_t { AsGame, Off, Forced };                  // the guest's D3D flicker/soft filter
enum class InterlaceMode : uint8_t { Progressive, Bob };
enum class ColorSpace : uint8_t { None, SmpteC, Ebu };                     // SD primaries (NTSC / PAL)
enum class MaskType : uint8_t { None, Shadow, ApertureGrille, Slot };

struct PresentParams {
    PresentPreset preset = PresentPreset::Faithful;

    // Geometry
    AspectMode  aspect      = AspectMode::Auto;
    bool        par_correct = true;     // pixel aspect correction (e.g. 640x480 vs 720x480 on a 4:3 display)
    float       overscan    = 0.0f;     // fraction cropped from each edge, 0 .. 0.15
    ScaleFilter scaling     = ScaleFilter::SharpBilinear;

    // Signal
    CableLook   cable          = CableLook::FollowAvPack;
    bool        cable_effects  = false; // apply the cable's softness / bleed at all
    float       luma_bandwidth = 1.0f;  // 1 = full (sharp) .. 0.25 = very soft
    float       chroma_bleed   = 0.0f;  // 0 .. 1
    FlickerMode flicker        = FlickerMode::AsGame;
    uint8_t     flicker_level  = 0;     // FlickerMode::Forced: 0 .. 5 (D3D SetFlickerFilter range)

    // Interlace
    InterlaceMode interlace = InterlaceMode::Progressive;

    // Colour
    ColorSpace color_space  = ColorSpace::None;
    float      gamma        = 2.2f;     // display gamma emulated, 2.2 .. 2.5 (2.2 = pass-through)
    bool       video_levels = false;    // 16-235 studio swing

    // Display (CRT look); all 0 = off
    MonitorPreset monitor          = MonitorPreset::FlatPanel;
    float         scanline_strength = 0.0f;   // 0 .. 1
    float         scanline_gap      = 0.5f;   // 0 .. 1 (fraction of a line that is dark at full strength)
    MaskType      mask              = MaskType::None;
    float         mask_strength     = 0.0f;   // 0 .. 1
    float         bloom             = 0.0f;   // 0 .. 1
    float         curvature         = 0.0f;   // 0 .. 1
    float         vignette          = 0.0f;   // 0 .. 1

    bool operator==(const PresentParams&) const = default;
};

// The Display knobs of a monitor preset, on top of `p` (geometry, signal and
// colour are left as they are).
inline PresentParams apply_monitor(PresentParams p, MonitorPreset m) {
    p.monitor = m;
    p.bloom = p.curvature = p.vignette = 0.0f;
    p.scanline_strength = 0.0f; p.scanline_gap = 0.5f;
    p.mask = MaskType::None; p.mask_strength = 0.0f;
    switch (m) {
    case MonitorPreset::ConsumerCrtNtsc:
        p.scanline_strength = 0.35f; p.mask = MaskType::Slot; p.mask_strength = 0.3f;
        p.bloom = 0.25f; p.curvature = 0.15f; p.vignette = 0.2f; break;
    case MonitorPreset::ConsumerCrtPal:
        p.scanline_strength = 0.3f; p.mask = MaskType::Slot; p.mask_strength = 0.25f;
        p.bloom = 0.2f; p.curvature = 0.15f; p.vignette = 0.2f; break;
    case MonitorPreset::ApertureGrilleTv:
        p.scanline_strength = 0.35f; p.mask = MaskType::ApertureGrille; p.mask_strength = 0.3f;
        p.bloom = 0.2f; p.curvature = 0.08f; p.vignette = 0.15f; break;
    case MonitorPreset::ProfessionalMonitor:
        p.scanline_strength = 0.6f; p.scanline_gap = 0.55f; p.mask = MaskType::ApertureGrille; p.mask_strength = 0.15f;
        p.bloom = 0.1f; break;
    case MonitorPreset::EarlyHdCrt:
        p.scanline_strength = 0.15f; p.mask = MaskType::Shadow; p.mask_strength = 0.15f;
        p.bloom = 0.15f; p.curvature = 0.05f; p.vignette = 0.1f; break;
    case MonitorPreset::VgaMonitor:
        p.scanline_strength = 0.2f; p.scanline_gap = 0.3f; p.mask = MaskType::Shadow; p.mask_strength = 0.2f;
        p.bloom = 0.05f; break;
    case MonitorPreset::FlatPanel:
        break;
    }
    return p;
}

// The parameters of a preset.  `custom`: the user's Custom values (returned
// as they are for PresentPreset::Custom).  `pal`: the video standard is PAL
// (Authentic picks the PAL colour space and monitor).
inline PresentParams present_params_for(PresentPreset preset, const PresentParams& custom = {}, bool pal = false) {
    PresentParams p;
    p.preset = preset;
    switch (preset) {
    case PresentPreset::Raw:
        p.aspect = AspectMode::Stretch; p.par_correct = false; p.scaling = ScaleFilter::Integer;
        p.flicker = FlickerMode::Off;
        break;
    case PresentPreset::Faithful:
        break;   // the defaults above
    case PresentPreset::Authentic:
        p.cable_effects = true;
        p.color_space = pal ? ColorSpace::Ebu : ColorSpace::SmpteC;
        p.gamma = 2.4f;
        p.overscan = 0.05f;
        p.scaling = ScaleFilter::Smooth;
        p = apply_monitor(p, pal ? MonitorPreset::ConsumerCrtPal : MonitorPreset::ConsumerCrtNtsc);
        break;
    case PresentPreset::Custom:
        p = custom;
        p.preset = PresentPreset::Custom;
        break;
    }
    return p;
}

// The scanned-out picture's place in a window: the rectangle (pixels) and
// the fraction cropped from each edge of the frame buffer (overscan).
struct PresentRect {
    int32_t x = 0, y = 0;
    uint32_t w = 0, h = 0;
    float crop = 0.0f;
};

// The display aspect a frame of `src_w` x `src_h` is shown at: Auto is 16:9
// for HD modes (720 lines and more) and when the console is set to
// widescreen, else 4:3.  Without pixel aspect correction, square pixels.
inline float present_aspect(const PresentParams& p, uint32_t src_w, uint32_t src_h, bool widescreen) {
    if (!p.par_correct) return float(src_w) / float(src_h);
    switch (p.aspect) {
    case AspectMode::Force4x3: return 4.0f / 3.0f;
    case AspectMode::Force16x9: return 16.0f / 9.0f;
    default: return src_h >= 720 || widescreen ? 16.0f / 9.0f : 4.0f / 3.0f;
    }
}

// Where scanout draws a `src_w` x `src_h` frame buffer in a `win_w` x
// `win_h` window: Stretch fills it; otherwise the largest rectangle of the
// display aspect that fits, centred, and with Integer scaling the largest
// whole multiple of the (cropped) frame buffer's lines that fits (the fitted
// size when the window is smaller than the frame).
inline PresentRect present_rect(const PresentParams& p, uint32_t src_w, uint32_t src_h,
                                uint32_t win_w, uint32_t win_h, bool widescreen = false) {
    PresentRect r;
    if (src_w == 0) src_w = 640;
    if (src_h == 0) src_h = 480;
    r.crop = std::clamp(p.overscan, 0.0f, 0.15f);
    if (win_w == 0 || win_h == 0) return r;
    if (p.aspect == AspectMode::Stretch) { r.w = win_w; r.h = win_h; return r; }
    const float aspect = present_aspect(p, src_w, src_h, widescreen);
    float h = float(win_h), w = h * aspect;
    if (w > float(win_w)) { w = float(win_w); h = w / aspect; }
    if (p.scaling == ScaleFilter::Integer) {
        const float lines = float(src_h) * (1.0f - 2.0f * r.crop);
        const float k = std::floor(h / lines + 1e-4f);
        if (k >= 1.0f) { h = k * lines; w = h * aspect; }
    }
    r.w = std::min(win_w, uint32_t(std::lround(w)));
    r.h = std::min(win_h, uint32_t(std::lround(h)));
    r.x = int32_t((win_w - r.w) / 2);
    r.y = int32_t((win_h - r.h) / 2);
    return r;
}

// Settings / log names (stable: used in the [display] config section and in capture metadata).
inline const char* present_preset_name(PresentPreset p) {
    switch (p) {
    case PresentPreset::Raw: return "raw";
    case PresentPreset::Faithful: return "faithful";
    case PresentPreset::Authentic: return "authentic";
    case PresentPreset::Custom: return "custom";
    }
    return "faithful";
}
inline const char* monitor_preset_name(MonitorPreset m) {
    switch (m) {
    case MonitorPreset::ConsumerCrtNtsc: return "consumer-crt-ntsc";
    case MonitorPreset::ConsumerCrtPal: return "consumer-crt-pal";
    case MonitorPreset::ApertureGrilleTv: return "aperture-grille-tv";
    case MonitorPreset::ProfessionalMonitor: return "professional-monitor";
    case MonitorPreset::EarlyHdCrt: return "early-hd-crt";
    case MonitorPreset::VgaMonitor: return "vga-monitor";
    case MonitorPreset::FlatPanel: return "flat-panel";
    }
    return "flat-panel";
}

} // namespace systems::xbox
