#pragma once
// ---------------------------------------------------------------------------
// guest_display_filter.hpp — the guest's flicker / soft display filter, as the
// video encoder's registers hold it, for the scanout's FlickerMode::AsGame
// (present_params.hpp).
//
// AvSendTVEncoderOption options 11 (AV_OPTION_FLICKER_FILTER, level 0..5)
// and 14 (AV_OPTION_ENABLE_LUMA_FILTER, on/off) set them; that D3D's
// SetFlickerFilter / SetSoftDisplayFilter use these options is not yet traced
// in a title (untested).  On the Conexant CX25871 the kernels
// (nboxkrnl av.cpp, oxkrnl av_options.cpp, HLE hle_av_encoder_option) write:
//   0xC8 [6] DIS_FFILT (1 = standard flicker filter off), [5:3] F_SELC,
//        [2:0] F_SELY: level 1 -> 1, 2 -> 2, 3 -> 3, 4 and 5 -> 0
//        (nboxkrnl: F_SEL 1..3 select the chip's levels 2..4, 0 its
//        maximum, level 5);
//   0x34 [7] ADPT_FF, the adaptive filter, set for level 5 only;
//   0x96 [5:4] YLPF, 1 = the luma post-flicker low-pass filter LPF1 (soft
//        display filter on), 0 = bypass.
// Known: the option numbers and register writes (from nboxkrnl).  Not known:
// what each chip level does to the picture (no filter coefficients, no
// hardware capture), so a scanout filter built from this is an
// approximation.  Before a game sets them, the registers hold what the kernel
// or the mode tables left: 0 under HLE (power-on), which decodes as level 4.
//
// On the Focus FS454 the 2D flicker filter has two controls (FS453/4
// datasheet, section 2.4, and its register map): SHP (0x24, 16 bits,
// sharpness 0..20) and FLK (0x26, 16 bits, flicker 0..16); the ranges are
// AMD's FS450 driver's (xf86-video-geode tv_fs450.c, config_sharpness /
// config_flicker).  Which values the retail kernel writes for D3D's levels
// is not public, so the kernels write none and `flk` / `shp` are reported
// raw: `valid` is false, `focus` true.
// The Xcalibur is not decoded: its registers have no public meanings
// (Cromwell's xcalibur-regs.h holds bare values).  `valid` is false.
// ---------------------------------------------------------------------------

#include <cstdint>

namespace systems::inline microsoft::xbox {

struct GuestDisplayFilter {
    bool    valid = false;        // decoded from a Conexant encoder
    uint8_t flicker_level = 0;    // 0 = off, 1..5 as D3D's SetFlickerFilter (4 and 5 differ by ADPT_FF only)
    uint8_t chip_level = 0;       // the CX25871's level (nboxkrnl's naming): 0 off, 2..4 for F_SEL 1..3, 5 for F_SEL 0
    bool    unknown_sel = false;  // F_SELY 4..7: no kernel writes them; their level is not known (decoded as off)
    bool    adaptive = false;     // 0x34 ADPT_FF
    bool    luma_lpf = false;     // 0x96 YLPF != 0 (D3D's soft display filter)
    uint8_t f_sely = 0, f_selc = 0, ylpf = 0;   // the raw fields
    bool    focus = false;        // flk / shp read from a Focus encoder
    uint16_t flk = 0, shp = 0;    // the Focus's FLK and SHP registers, raw
};

inline GuestDisplayFilter decode_conexant_display_filter(const uint8_t regs[256]) {
    GuestDisplayFilter f;
    f.valid = true;
    const uint8_t c8 = regs[0xC8];
    f.f_sely = c8 & 7u;
    f.f_selc = (c8 >> 3) & 7u;
    f.adaptive = (regs[0x34] & 0x80u) != 0;
    f.ylpf = (regs[0x96] >> 4) & 3u;
    f.luma_lpf = f.ylpf != 0;
    if (c8 & 0x40u) {
        f.flicker_level = 0;
        f.chip_level = 0;
    } else {
        switch (f.f_sely) {
        case 0:  f.flicker_level = f.adaptive ? 5 : 4; f.chip_level = 5; break;
        case 1:  f.flicker_level = 1; f.chip_level = 2; break;
        case 2:  f.flicker_level = 2; f.chip_level = 3; break;
        case 3:  f.flicker_level = 3; f.chip_level = 4; break;
        default: f.unknown_sel = true; break;
        }
    }
    return f;
}

inline GuestDisplayFilter decode_focus_display_filter(const uint8_t regs[256]) {
    GuestDisplayFilter f;
    f.focus = true;
    f.shp = uint16_t(regs[0x24] | regs[0x25] << 8);
    f.flk = uint16_t(regs[0x26] | regs[0x27] << 8);
    return f;
}

}  // namespace systems::xbox
