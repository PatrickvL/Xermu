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
inline constexpr DisplayChoice<systems::xbox::PresentPreset> kPresentPresets[] = {
    {"faithful", "Faithful", systems::xbox::PresentPreset::Faithful},
    {"authentic", "Authentic", systems::xbox::PresentPreset::Authentic},
    {"custom", "Custom", systems::xbox::PresentPreset::Custom},
    {"raw", "Raw (frame buffer)", systems::xbox::PresentPreset::Raw},
};
inline constexpr int kPresentPresetsInUi = 3;

inline constexpr DisplayChoice<systems::xbox::MonitorPreset> kMonitorPresets[] = {
    {"consumer-crt-ntsc", "Consumer CRT TV (NTSC)", systems::xbox::MonitorPreset::ConsumerCrtNtsc},
    {"consumer-crt-pal", "Consumer CRT TV (PAL, SCART)", systems::xbox::MonitorPreset::ConsumerCrtPal},
    {"aperture-grille-tv", "Aperture-grille TV", systems::xbox::MonitorPreset::ApertureGrilleTv},
    {"professional-monitor", "Professional monitor", systems::xbox::MonitorPreset::ProfessionalMonitor},
    {"early-hd-crt", "Early HD CRT (component)", systems::xbox::MonitorPreset::EarlyHdCrt},
    {"vga-monitor", "VGA monitor", systems::xbox::MonitorPreset::VgaMonitor},
    {"flat-panel", "Flat panel", systems::xbox::MonitorPreset::FlatPanel},
};
inline constexpr DisplayChoice<systems::xbox::AspectMode> kAspectModes[] = {
    {"auto", "Auto", systems::xbox::AspectMode::Auto},
    {"4:3", "4:3", systems::xbox::AspectMode::Force4x3},
    {"16:9", "16:9", systems::xbox::AspectMode::Force16x9},
    {"stretch", "Stretch", systems::xbox::AspectMode::Stretch},
};
inline constexpr DisplayChoice<systems::xbox::ScaleFilter> kScaleFilters[] = {
    {"integer", "Integer", systems::xbox::ScaleFilter::Integer},
    {"sharp-bilinear", "Sharp bilinear", systems::xbox::ScaleFilter::SharpBilinear},
    {"smooth", "Smooth", systems::xbox::ScaleFilter::Smooth},
};
inline constexpr DisplayChoice<systems::xbox::CableLook> kCableLooks[] = {
    {"av-pack", "Follow the AV pack", systems::xbox::CableLook::FollowAvPack},
    {"composite", "Composite", systems::xbox::CableLook::Composite},
    {"svideo", "S-Video", systems::xbox::CableLook::SVideo},
    {"rgb", "RGB", systems::xbox::CableLook::Rgb},
    {"component", "Component", systems::xbox::CableLook::Component},
    {"vga", "VGA", systems::xbox::CableLook::Vga},
};
inline constexpr DisplayChoice<systems::xbox::FlickerMode> kFlickerModes[] = {
    {"game", "As the game sets it", systems::xbox::FlickerMode::AsGame},
    {"off", "Off", systems::xbox::FlickerMode::Off},
    {"forced", "Forced level", systems::xbox::FlickerMode::Forced},
};
inline constexpr DisplayChoice<systems::xbox::InterlaceMode> kInterlaceModes[] = {
    {"progressive", "Progressive", systems::xbox::InterlaceMode::Progressive},
    {"bob", "Bob", systems::xbox::InterlaceMode::Bob},
};
inline constexpr DisplayChoice<systems::xbox::ColorSpace> kColorSpaces[] = {
    {"none", "None", systems::xbox::ColorSpace::None},
    {"smpte-c", "SMPTE-C (NTSC)", systems::xbox::ColorSpace::SmpteC},
    {"ebu", "EBU (PAL)", systems::xbox::ColorSpace::Ebu},
};
inline constexpr DisplayChoice<systems::xbox::MaskType> kMaskTypes[] = {
    {"none", "None", systems::xbox::MaskType::None},
    {"shadow", "Shadow mask", systems::xbox::MaskType::Shadow},
    {"aperture-grille", "Aperture grille", systems::xbox::MaskType::ApertureGrille},
    {"slot", "Slot mask", systems::xbox::MaskType::Slot},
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
