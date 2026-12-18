#pragma once
// ---------------------------------------------------------------------------
// av_mode.hpp — the display mode AvSendTVEncoderOption(AV_OPTION_QUERY_MODE)
// reports while no title has set one: the boot's 640x480 mode for the pack,
// standard and refresh in the AV capabilities.  Measured on the Complex 4627
// kernel: HDTV NTSC-M 0x0801010D, composite NTSC-M 0x04010101, SCART PAL-I
// 50 Hz 0x60030307; the other words follow the same mode table (unmeasured).
// Shared by the HLE kernel and oxkrnl (freestanding: no library calls).
// ---------------------------------------------------------------------------
#include <stdint.h>

namespace xboxkrnl {
// caps: AV_QUERY_AV_CAPABILITIES (pack in bits 0-7, standard in 8-11, 50 Hz 0x00800000).
constexpr uint32_t av_boot_mode(uint32_t caps) {
    const uint32_t pack = caps & 0xFF, standard = (caps >> 8) & 0xF;
    const bool hdtv = pack == 4;
    if (pack == 5) return 0xC0060601u;                                   // VGA
    const uint32_t kind = hdtv ? 0x08u : pack == 3 ? 0x20u : 0x04u;      // HDTV, SCART, the SD packs
    if (caps & 0x00800000u) return (kind | 0x40u) << 24 | 0x0303u << 8 | (hdtv ? 0x14u : 0x07u);
    const uint32_t index = standard == 3 ? (hdtv ? 0x19u : 0x0Bu)      // PAL-I 60 Hz
                         : standard == 2 && !hdtv ? 0x03u               // NTSC-J
                         : hdtv ? 0x0Du : 0x01u;                        // NTSC-M
    return kind << 24 | 0x0101u << 8 | index;
}
static_assert(av_boot_mode(0x400104) == 0x0801010Du && av_boot_mode(0x400101) == 0x04010101u &&
              av_boot_mode(0x800303) == 0x60030307u, "the measured boot modes");
}  // namespace xboxkrnl
