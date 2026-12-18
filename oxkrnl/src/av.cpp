// SPDX-License-Identifier: GPL-2.0-or-later
//
// Av: display modes.  AvSetDisplayMode programs the NV2A's scan-out for a
// frame buffer (the RAMDAC's pixel format, the CRTC's pitch and pixel
// depth, PCRTC_START) and, when the mode changes, its timing and the video
// encoder:
//
//  - The mode comes from the frame buffer's width (its pitch: D3D's front
//    buffers are linear) and the AV settings: the SMC's AV pack, the
//    EEPROM's video standard and refresh, the user's AV_FLAGS (480p, 720p,
//    1080i, widescreen, 60 Hz).  1920 wide is 1080i, 1280 wide 720p;
//    narrower is 480p on an HDTV pack with AV_FLAGS_HDTV_480p and on VGA,
//    else 576i for PAL-B/G/I at 50 Hz and 480i otherwise.  720p and 1080i
//    need the HDTV (component) or VGA pack: on the SD packs (composite,
//    S-video, RF, SCART) AvSetDisplayMode refuses them: the scan-out
//    stays as it was, and it returns 0 all the same (the return value is
//    the next step: D3D calls again, after a vblank, while it is non-zero,
//    so a status there would loop it forever).  What the retail kernel does
//    then is not known.  The height is
//    the standard one for the width (480 for SD), or 576 when the Mode
//    names a 576-line PAL-I mode.
//  - The raster: the standard timing of the mode (BT.601 / SMPTE 296M /
//    274M), with a narrower or shorter frame buffer centred in it.  SD
//    modes feed the encoder progressive frames at the field rate (its
//    flicker filter makes the fields), so their raster is the field's
//    lines doubled at 27 MHz.  The table below is in that form.
//  - The NV2A: the flat-panel timing registers of the PRAMDAC
//    (0x680800-0x680838) and the VGA CRTC (CR00-07, 09, 10-19, 1A, 25, 28,
//    2D through PRMCIO, unlocked with CR1F = 0x57), in the order of
//    Cromwell's SetGPURegister (drivers/video/VideoInitialization.c,
//    GPL-2.0-or-later, https://github.com/XboxDev/cromwell).  The CRTC
//    values are the raster's in the usual VGA units, not Cromwell's
//    heuristics.
//  - The encoder (av_encoder.cpp): Conexant or Focus, probed at boot; the
//    Xcalibur is detected but not programmed.
//
// Not done: the NV2A's interlaced scan-out for 1080i (the raster is
// programmed per frame) and the encoders' widescreen signalling.
#include "av.h"
#include <xboxkrnl/av_mode.hpp>

extern "C" ULONG HalBootSMCVideoMode;

namespace {

// AV standards and flags in the capabilities (AvpQueryAvCapabilities, av_options.cpp).
constexpr ULONG AV_STANDARD_NTSC_J = 0x200, AV_STANDARD_PAL_I = 0x300, AV_STANDARD_PAL_M = 0x400,
                AV_STANDARD_MASK = 0xF00;
constexpr ULONG AV_PACK_MASK = 0xFF;
constexpr ULONG AV_FLAGS_HDTV_480p = 0x80000, AV_FLAGS_60Hz = 0x400000;

ULONG g_av_saved_data;
AvEncoder g_encoder = AvEncoder::None;

}  // namespace

AvEncoder xk_av_encoder() { return g_encoder; }

// At boot, after the SMBus: the memory and video PLLs as a console's
// kernel leaves them (Emusyne hardware research, raddad772: sy_vblank), the
// AV pack and the encoder on the board.
void xk_av_init() {
    *reinterpret_cast<volatile ULONG*>(0xFD680504u) = 0x00007702;   // NV_PRAMDAC_MPLL_COEFF
    *reinterpret_cast<volatile ULONG*>(0xFD680508u) = 0x0003C20D;   // NV_PRAMDAC_VPLL_COEFF
    ULONG v = 0;
    if (XK_NT_SUCCESS(HalReadSMBusValue(0x21, 0x04, false, &v))) HalBootSMCVideoMode = v & 0xFF;
    if (XK_NT_SUCCESS(HalReadSMBusValue(AV_CONEXANT_ADDRESS | 1, 0x00, false, &v))) g_encoder = AvEncoder::Conexant;
    else if (XK_NT_SUCCESS(HalReadSMBusValue(AV_FOCUS_ADDRESS | 1, 0x00, false, &v))) g_encoder = AvEncoder::Focus;
    else if (XK_NT_SUCCESS(HalReadSMBusValue(AV_XCALIBUR_ADDRESS | 1, 0x00, false, &v))) g_encoder = AvEncoder::Xcalibur;
    static const char* const names[] = {"none", "Conexant", "Focus", "Xcalibur (not programmed)"};
    xk_printf("[av] video encoder: %s; AV pack %u (SMC %u)\n", names[(int)g_encoder],
              AvpSMCVideoModeToAVPack(HalBootSMCVideoMode), HalBootSMCVideoMode);
}

namespace {

// The rasters (see above).  SD: per field, 480i 4/3/15 lines and 576i
// 2.5/2.5/19.5 around the active lines, doubled.
const AvRaster& standard_raster(AvKind kind) {
    static const AvRaster r[] = {
        {27000, 720, 19, 62, 57, 480, 8, 6, 31},       // 480i: 858 x 525
        {27000, 720, 12, 63, 69, 576, 4, 6, 39},       // 576i: 864 x 625
        {27000, 720, 16, 62, 60, 480, 9, 6, 30},       // 480p: 858 x 525
        {74250, 1280, 110, 40, 220, 720, 5, 5, 20},    // 720p: 1650 x 750
        {74250, 1920, 88, 44, 148, 1080, 4, 10, 31},   // 1080i: 2200 x 1125 (per field 2/5/15)
    };
    return r[(int)kind];
}

AvMode build_mode(ULONG width, ULONG av_mode) {
    const ULONG caps = AvpQueryAvCapabilities();
    const ULONG pack = caps & AV_PACK_MASK, standard = caps & AV_STANDARD_MASK;
    AvMode m;
    m.pack = pack;
    switch (standard) {
    case AV_STANDARD_NTSC_J: m.tv = AvTv::NTSC_J; break;
    case AV_STANDARD_PAL_M: m.tv = AvTv::PAL_M; break;
    case AV_STANDARD_PAL_I: m.tv = (caps & AV_FLAGS_60Hz) ? AvTv::PAL_60 : AvTv::PAL_I; break;
    default: m.tv = AvTv::NTSC_M; break;
    }
    if (width >= 1920) m.kind = AvKind::I1080;
    else if (width >= 1280) m.kind = AvKind::P720;
    else if (pack == AV_PACK_VGA || (pack == AV_PACK_HDTV && (caps & AV_FLAGS_HDTV_480p))) m.kind = AvKind::P480;
    else if (m.tv == AvTv::PAL_I) m.kind = AvKind::I576;
    else m.kind = AvKind::I480;

    // The frame buffer centred in the raster.
    m.r = standard_raster(m.kind);
    ULONG height = width >= 1920 ? 1080 : width >= 1280 ? 720 : 480;
    // A PAL-I frame buffer of 576 lines: AvSetDisplayMode has no height, but
    // the Mode value D3D passes names it.  Its low byte indexes the TV mode,
    // and these six index values are the 576-line PAL-I modes (640 and 720
    // wide, to composite/S-video/SCART or component, and 640x576 with the
    // full-frame pixel aspect), plain facts of the interface as Cxbx-Reloaded
    // lists the Mode values.  Nothing of the mode tables behind them is used.
    switch (av_mode & 0xFF) {
    case 0x09: case 0x0A: case 0x16: case 0x17: case 0x1C: case 0x1D:
        if (m.kind == AvKind::I576) height = 576;
        break;
    default: break;
    }
    auto fit = [](ULONG& active, ULONG& front, ULONG& back, ULONG size) {
        if (size < active) {
            const ULONG extra = active - size;
            front += extra / 2;
            back += extra - extra / 2;
        }
        active = size;
    };
    fit(m.r.hactive, m.r.hfront, m.r.hback, width);
    fit(m.r.vactive, m.r.vfront, m.r.vback, height);
    return m;
}

// NV_PRAMDAC_GENERAL_CONTROL bits (as named by nouveau).
constexpr ULONG GENERAL_CONTROL_PIXMIX_ON = 3u << 4;
constexpr ULONG GENERAL_CONTROL_ALT_MODE_SEL = 1u << 12;   // 16 bpp: 5:6:5 instead of 1:5:5:5
constexpr ULONG GENERAL_CONTROL_BPC_8BITS = 1u << 20;      // 8-bit DAC components

// Offsets in the NV2A's register space.
constexpr ULONG NV_PCRTC_START_OFF = 0x600800;
constexpr ULONG NV_PRMCIO_CRX = 0x6013D4;   // CRTC index, colour address
constexpr ULONG NV_PRMCIO_CR = 0x6013D5;    // CRTC data
constexpr ULONG NV_PRAMDAC_GENERAL_CONTROL = 0x680600;
// Flat-panel timing (the scan-out the encoder gets).
constexpr ULONG FP_VDISPLAY_END = 0x680800, FP_VTOTAL = 0x680804, FP_VCRTC = 0x680808, FP_VSYNC_START = 0x68080C,
                FP_VSYNC_END = 0x680810, FP_VVALID_START = 0x680814, FP_VVALID_END = 0x680818,
                FP_HDISPLAY_END = 0x680820, FP_HTOTAL = 0x680824, FP_HCRTC = 0x680828, FP_HSYNC_START = 0x68082C,
                FP_HSYNC_END = 0x680830, FP_HVALID_START = 0x680834, FP_HVALID_END = 0x680838;

struct Nv {
    volatile UCHAR* regs;
    volatile ULONG& r32(ULONG off) { return *reinterpret_cast<volatile ULONG*>(regs + off); }
    void cr(UCHAR index, ULONG value) {
        regs[NV_PRMCIO_CRX] = index;
        regs[NV_PRMCIO_CR] = (UCHAR)value;
    }
    UCHAR cr(UCHAR index) {
        regs[NV_PRMCIO_CRX] = index;
        return regs[NV_PRMCIO_CR];
    }
};

// The raster into the PRAMDAC and the CRTC, in SetGPURegister's order:
// horizontal flat-panel timing, the CRTC's horizontal registers, the pitch,
// vertical flat-panel timing, the CRTC's vertical registers, overflows.
void set_timing(Nv& nv, const AvRaster& r, ULONG pitch, UCHAR depth) {
    const ULONG width = r.hactive, height = r.vactive;
    const ULONG hss = width + r.hfront, hse = hss + r.hsync, htotal = r.htotal();
    const ULONG vss = height + r.vfront, vse = vss + r.vsync, vtotal = r.vtotal();

    nv.r32(FP_HDISPLAY_END) = width - 1;
    nv.r32(FP_HTOTAL) = htotal - 1;
    nv.r32(FP_HCRTC) = width - 1;
    nv.r32(FP_HVALID_START) = 0;
    // The flat-panel syncs start a pixel (a line) before the CRTC's: a
    // console's 720p reads 1389-1429 and 724-729 (Emusyne hardware
    // research, raddad772: preamble).
    nv.r32(FP_HSYNC_START) = hss - 1;
    nv.r32(FP_HSYNC_END) = hse - 1;
    nv.r32(FP_HVALID_END) = width - 1;

    // Horizontal, in characters of 8 pixels.
    const ULONG ht = htotal / 8 - 5, hde = width / 8 - 1, hbe = htotal / 8 - 1;
    nv.cr(0x04, hss / 8);                                             // sync start
    nv.cr(0x05, (nv.cr(0x05) & 0xE0) | ((hse / 8) & 0x1F));           // sync end
    nv.cr(0x00, ht);                                                  // total
    nv.cr(0x02, hde);                                                 // blank start
    nv.cr(0x03, (nv.cr(0x03) & 0xE0) | (hbe & 0x1F));                 // blank end
    nv.cr(0x05, (nv.cr(0x05) & 0x7F) | ((hbe & 0x20) << 2));
    nv.cr(0x17, nv.cr(0x17) & 0x7F);                                  // display end, with the CRTC held
    nv.cr(0x01, hde);
    nv.cr(0x02, hde);
    nv.cr(0x17, (nv.cr(0x17) & 0x7F) | 0x80);
    const ULONG offset = pitch / 8;                                   // pitch in 8-byte units
    nv.cr(0x19, (nv.cr(0x19) & 0x1F) | ((offset >> 3) & 0xE0));
    nv.cr(0x13, offset & 0xFF);

    nv.r32(FP_VDISPLAY_END) = height - 1;
    nv.r32(FP_VTOTAL) = vtotal - 1;
    nv.r32(FP_VCRTC) = height - 1;
    nv.r32(FP_VVALID_START) = 0;
    nv.r32(FP_VSYNC_START) = vss - 1;
    nv.r32(FP_VSYNC_END) = vse - 1;
    nv.r32(FP_VVALID_END) = height - 1;

    // Vertical, in lines (VGA: the total less two, the others less one).
    const ULONG vt = vtotal - 2, vrs = vss - 1, vde = height - 1, vbs = height - 1, vbe = vtotal - 1, lc = 0x3FF;
    nv.cr(0x07, ((vt >> 8) & 0x01) | ((vde >> 7) & 0x02) | ((vrs >> 6) & 0x04) | ((vbs >> 5) & 0x08) |
                    ((lc >> 4) & 0x10) | ((vt >> 4) & 0x20) | ((vde >> 3) & 0x40) | ((vrs >> 2) & 0x80));
    nv.cr(0x10, vrs & 0xFF);                                          // sync start
    nv.cr(0x06, vt & 0xFF);                                           // total
    nv.cr(0x16, (nv.cr(0x16) & 0x80) | (vbe & 0x7F));                 // blank end
    nv.cr(0x12, vde & 0xFF);                                          // display end
    nv.cr(0x09, (nv.cr(0x09) & 0x9F) | ((vbs >> 4) & 0x20) | ((lc >> 3) & 0x40));
    nv.cr(0x15, vbs & 0xFF);                                          // blank start
    nv.cr(0x18, lc & 0xFF);                                           // line compare: off
    nv.cr(0x1A, width < 1280 ? 0x04 : 0x00);                          // repaint 1
    // Bit 10 of the vertical values, bit 6 of the blank end, bit 11 of the offset.
    nv.cr(0x25, ((vt >> 10) & 0x01) | ((vde >> 9) & 0x02) | ((vrs >> 8) & 0x04) | ((vbs >> 7) & 0x08) |
                    ((hbe >> 2) & 0x10) | ((offset >> 6) & 0x20));
    nv.cr(0x28, 0x80 | depth);                                        // pixel depth, TV / flat-panel mode
    // Bit 8 of the horizontal total, display end, blank start and sync start.
    nv.cr(0x2D, (nv.cr(0x2D) & 0xE0) | ((ht >> 8) & 0x01) | ((hde >> 7) & 0x02) | ((hde >> 6) & 0x04) |
                    (((hss / 8) >> 5) & 0x08));
}

struct ModeKey {
    AvKind kind;
    AvTv tv;
    ULONG pack, width, height, pitch;
    UCHAR depth;
    AvEncoder encoder;
    bool wide;   // Mode bit 0x10000000: widescreen signalling (the _16x9 modes)
    bool operator==(const ModeKey& o) const {
        return kind == o.kind && tv == o.tv && pack == o.pack && width == o.width && height == o.height && pitch == o.pitch &&
               depth == o.depth && encoder == o.encoder && wide == o.wide;
    }
};
ModeKey g_mode;
bool g_mode_set;
ULONG g_mode_word;   // the mode set last (AV_OPTION_QUERY_MODE)

}  // namespace

ULONG xk_av_mode() { return g_mode_word ? g_mode_word : xboxkrnl::av_boot_mode(AvpQueryAvCapabilities()); }

extern "C" PVOID XBOXAPI AvGetSavedDataAddress() { return reinterpret_cast<PVOID>(g_av_saved_data); }
XK_EXPORT(AvGetSavedDataAddress);

extern "C" VOID XBOXAPI AvSetSavedDataAddress(PVOID address) { g_av_saved_data = reinterpret_cast<ULONG_PTR>(address); }
XK_EXPORT(AvSetSavedDataAddress);


// AvSetDisplayMode(RegisterBase, Step, Mode, Format, Pitch, FrameBuffer).
// AV_MODE_OFF (0) keeps the scan-out as it is; the frame buffer moves.
// Returns the next step, 0 when the mode is set: D3D loops `step =
// AvSetDisplayMode(..., step, ...)` (after a vblank wait) until it gets 0
// (the D3D code of the XDK samples, e.g. Vertices at 0x196B8-0x196D9).
extern "C" ULONG XBOXAPI AvSetDisplayMode(void* register_base, ULONG, ULONG mode, ULONG format, ULONG pitch,
                                          ULONG frame_buffer) {
    Nv nv{static_cast<volatile UCHAR*>(register_base ? register_base : reinterpret_cast<void*>(0xFD000000u))};
    if (mode != 0 && pitch != 0) {
        // D3D formats of a front buffer: 16-bit 1:5:5:5, 16-bit 5:6:5, else 32-bit.
        ULONG bytes = 4, control = GENERAL_CONTROL_BPC_8BITS | GENERAL_CONTROL_PIXMIX_ON;
        UCHAR depth = 3;
        switch (format) {
        case 0x02: case 0x03: case 0x10: case 0x1C:   // (LIN_)A1R5G5B5, (LIN_)X1R5G5B5
            bytes = 2; depth = 2; break;
        case 0x05: case 0x11:                         // (LIN_)R5G6B5
            bytes = 2; depth = 2; control |= GENERAL_CONTROL_ALT_MODE_SEL; break;
        default: break;                               // (LIN_)A8R8G8B8, (LIN_)X8R8G8B8
        }
        const AvMode m = build_mode(pitch / bytes, mode);
        if ((m.kind == AvKind::P720 || m.kind == AvKind::I1080) && m.pack != AV_PACK_HDTV && m.pack != AV_PACK_VGA) {
            // 720p and 1080i need the component (HDTV) or VGA outputs: the SD
            // packs carry 480i/576i only.  The scan-out stays as it is; the
            // return is the next step (0: done), not a status.
            xk_printf("[av] AvSetDisplayMode: %u wide needs an HDTV or VGA pack (pack %u): refused\n", pitch / bytes,
                      m.pack);
            return 0;
        }
        nv.r32(NV_PRAMDAC_GENERAL_CONTROL) = control;
        nv.cr(0x1F, 0x57);                            // unlock the extended CRTC registers
        const ModeKey key{m.kind, m.tv, m.pack, m.r.hactive, m.r.vactive, pitch, depth, g_encoder, (mode & 0x10000000u) != 0};
        if (!g_mode_set || !(key == g_mode)) {
            set_timing(nv, m.r, pitch, depth);
            xk_av_encoder_set_mode(g_encoder, m);
            xk_av_encoder_set_widescreen(g_encoder, key.wide);
            g_mode = key;
            g_mode_set = true;
        }
        g_mode_word = mode;
    }
    nv.r32(NV_PCRTC_START_OFF) = frame_buffer;
    return 0;
}
XK_EXPORT(AvSetDisplayMode);
