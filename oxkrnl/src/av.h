// SPDX-License-Identifier: GPL-2.0-or-later
//
// Av: the display modes (av.cpp) and the video encoders (av_encoder.cpp).
#pragma once

#include "kernel.h"

// The video encoder on the SMBus, probed at boot.
enum class AvEncoder : UCHAR { None, Conexant, Focus, Xcalibur };
constexpr UCHAR AV_CONEXANT_ADDRESS = 0x8A, AV_FOCUS_ADDRESS = 0xD4, AV_XCALIBUR_ADDRESS = 0xE0;   // 8-bit, write

// AV packs (the kernel's AV_PACK_* values, as AvSendTVEncoderOption reports them).
constexpr ULONG AV_PACK_NONE = 0, AV_PACK_STANDARD = 1, AV_PACK_RFU = 2, AV_PACK_SCART = 3, AV_PACK_HDTV = 4,
                AV_PACK_VGA = 5, AV_PACK_SVIDEO = 6;

// The scan-out the encoder is fed: an NV2A raster of pixels and lines.
enum class AvKind : UCHAR { I480, I576, P480, P720, I1080 };
// The TV standard of an SD mode (the encoder's colour and line timing).
enum class AvTv : UCHAR { NTSC_M, NTSC_J, PAL_I, PAL_M, PAL_60 };

struct AvRaster {
    ULONG clock_khz;                       // pixel clock
    ULONG hactive, hfront, hsync, hback;   // pixels
    ULONG vactive, vfront, vsync, vback;   // lines
    ULONG htotal() const { return hactive + hfront + hsync + hback; }
    ULONG vtotal() const { return vactive + vfront + vsync + vback; }
};

struct AvMode {
    AvKind kind;
    AvTv tv;
    ULONG pack;      // AV_PACK_*
    AvRaster r;      // the frame buffer's size is r.hactive x r.vactive
};

AvEncoder xk_av_encoder();
// av_options.cpp (from nboxkrnl): the AV pack of an SMC video mode, and
// AV_QUERY_AV_CAPABILITIES (pack, standard, refresh, the user's AV_FLAGS).
ULONG AvpSMCVideoModeToAVPack(ULONG VideoMode);
ULONG AvpQueryAvCapabilities();
// AV_OPTION_QUERY_MODE: the mode AvSetDisplayMode set last, else the boot's (xboxkrnl/av_mode.hpp).
ULONG xk_av_mode();
// Programs the encoder for `mode` (nothing for the Xcalibur or none).
void xk_av_encoder_set_mode(AvEncoder encoder, const AvMode& mode);
void xk_av_encoder_set_widescreen(AvEncoder encoder, bool wide);   // WSS 16:9 on SD outputs (Conexant)

extern "C" ULONG XBOXAPI AvSetDisplayMode(void* register_base, ULONG step, ULONG mode, ULONG format, ULONG pitch,
                                          ULONG frame_buffer);
