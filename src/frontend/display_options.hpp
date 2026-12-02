#pragma once
// ---------------------------------------------------------------------------
// display_options.hpp — the Display settings' choices (gpu/present_params.hpp):
// a settings-file name and a UI label for each value of the presentation
// enums.  The preset and monitor names are present_params.hpp's own.
// ---------------------------------------------------------------------------

#include "gpu/present_params.hpp"

#include <string_view>

namespace frontend {

template <typename E>
struct DisplayChoice {
    const char* id;      // [display] value
    const char* label;   // UI
    E value;
};

// The presets the UI offers (Raw is for captures; the file accepts it).
inline constexpr DisplayChoice<xbox::PresentPreset> kPresentPresets[] = {
    {"faithful", "Faithful", xbox::PresentPreset::Faithful},
    {"authentic", "Authentic", xbox::PresentPreset::Authentic},
    {"custom", "Custom", xbox::PresentPreset::Custom},
    {"raw", "Raw (frame buffer)", xbox::PresentPreset::Raw},
};
inline constexpr int kPresentPresetsInUi = 3;

inline constexpr DisplayChoice<xbox::MonitorPreset> kMonitorPresets[] = {
    {"consumer-crt-ntsc", "Consumer CRT TV (NTSC)", xbox::MonitorPreset::ConsumerCrtNtsc},
    {"consumer-crt-pal", "Consumer CRT TV (PAL, SCART)", xbox::MonitorPreset::ConsumerCrtPal},
    {"aperture-grille-tv", "Aperture-grille TV", xbox::MonitorPreset::ApertureGrilleTv},
    {"professional-monitor", "Professional monitor", xbox::MonitorPreset::ProfessionalMonitor},
    {"early-hd-crt", "Early HD CRT (component)", xbox::MonitorPreset::EarlyHdCrt},
    {"vga-monitor", "VGA monitor", xbox::MonitorPreset::VgaMonitor},
    {"flat-panel", "Flat panel", xbox::MonitorPreset::FlatPanel},
};
inline constexpr DisplayChoice<xbox::AspectMode> kAspectModes[] = {
    {"auto", "Auto", xbox::AspectMode::Auto},
    {"4:3", "4:3", xbox::AspectMode::Force4x3},
    {"16:9", "16:9", xbox::AspectMode::Force16x9},
    {"stretch", "Stretch", xbox::AspectMode::Stretch},
};
inline constexpr DisplayChoice<xbox::ScaleFilter> kScaleFilters[] = {
    {"integer", "Integer", xbox::ScaleFilter::Integer},
    {"sharp-bilinear", "Sharp bilinear", xbox::ScaleFilter::SharpBilinear},
    {"smooth", "Smooth", xbox::ScaleFilter::Smooth},
};
inline constexpr DisplayChoice<xbox::CableLook> kCableLooks[] = {
    {"av-pack", "Follow the AV pack", xbox::CableLook::FollowAvPack},
    {"composite", "Composite", xbox::CableLook::Composite},
    {"svideo", "S-Video", xbox::CableLook::SVideo},
    {"rgb", "RGB", xbox::CableLook::Rgb},
    {"component", "Component", xbox::CableLook::Component},
    {"vga", "VGA", xbox::CableLook::Vga},
};
inline constexpr DisplayChoice<xbox::FlickerMode> kFlickerModes[] = {
    {"game", "As the game sets it", xbox::FlickerMode::AsGame},
    {"off", "Off", xbox::FlickerMode::Off},
    {"forced", "Forced level", xbox::FlickerMode::Forced},
};
inline constexpr DisplayChoice<xbox::InterlaceMode> kInterlaceModes[] = {
    {"progressive", "Progressive", xbox::InterlaceMode::Progressive},
    {"bob", "Bob", xbox::InterlaceMode::Bob},
};
inline constexpr DisplayChoice<xbox::ColorSpace> kColorSpaces[] = {
    {"none", "None", xbox::ColorSpace::None},
    {"smpte-c", "SMPTE-C (NTSC)", xbox::ColorSpace::SmpteC},
    {"ebu", "EBU (PAL)", xbox::ColorSpace::Ebu},
};
inline constexpr DisplayChoice<xbox::MaskType> kMaskTypes[] = {
    {"none", "None", xbox::MaskType::None},
    {"shadow", "Shadow mask", xbox::MaskType::Shadow},
    {"aperture-grille", "Aperture grille", xbox::MaskType::ApertureGrille},
    {"slot", "Slot mask", xbox::MaskType::Slot},
};

template <typename E, size_t N>
const DisplayChoice<E>* display_choice(const DisplayChoice<E> (&table)[N], E v) {
    for (const auto& c : table)
        if (c.value == v) return &c;
    return &table[0];
}
template <typename E, size_t N>
bool display_choice_from_id(const DisplayChoice<E> (&table)[N], std::string_view id, E& out) {
    for (const auto& c : table)
        if (id == c.id) { out = c.value; return true; }
    return false;
}

} // namespace frontend
