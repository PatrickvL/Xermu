// SPDX-License-Identifier: GPL-2.0-or-later
//
// Small exports: Av (display), Xe section loading, HAL shutdown
// notifications and the system data exports.
#include "ke.h"
#include <xboxkrnl/xbe.h>

// ---- System data ------------------------------------------------------------------

extern "C" UCHAR XboxHDKey[16] = {};
XK_EXPORT_DATA(XboxHDKey);
extern "C" UCHAR XboxSignatureKey[16] = {};
XK_EXPORT_DATA(XboxSignatureKey);
extern "C" UCHAR XboxLANKey[16] = {};
XK_EXPORT_DATA(XboxLANKey);
extern "C" UCHAR XboxAlternateSignatureKeys[16][16] = {};
XK_EXPORT_DATA(XboxAlternateSignatureKeys);
extern "C" UCHAR XePublicKeyData[284] = {};
XK_EXPORT_DATA(XePublicKeyData);
extern "C" ULONG HalDiskCachePartitionCount = 3;   // X, Y and Z
XK_EXPORT_DATA(HalDiskCachePartitionCount);
extern "C" ULONG HalBootSMCVideoMode = 0;
XK_EXPORT_DATA(HalBootSMCVideoMode);

namespace {
char g_model[] = "XBOX HDD";
char g_serial[] = "0123456789";
ANSI_STRING g_model_string = {sizeof g_model - 1, sizeof g_model, g_model};
ANSI_STRING g_serial_string = {sizeof g_serial - 1, sizeof g_serial, g_serial};
}  // namespace
extern "C" ANSI_STRING* HalDiskModelNumber = &g_model_string;
XK_EXPORT_DATA(HalDiskModelNumber);
extern "C" ANSI_STRING* HalDiskSerialNumber = &g_serial_string;
XK_EXPORT_DATA(HalDiskSerialNumber);

// ---- Av ---------------------------------------------------------------------------

namespace {
ULONG g_av_saved_data;
}  // namespace

extern "C" ULONG XBOXAPI AvGetSavedDataAddress() { return g_av_saved_data; }
XK_EXPORT(AvGetSavedDataAddress);

extern "C" VOID XBOXAPI AvSetSavedDataAddress(ULONG address) { g_av_saved_data = address; }
XK_EXPORT(AvSetSavedDataAddress);

// AvSendTVEncoderOption(RegisterBase, Option, Param, Result*).  The queries
// D3D makes: the AV capabilities (pack and standard), encoder type, mode
// table version.  The factory video standard from the EEPROM comes later.
extern "C" VOID XBOXAPI AvSendTVEncoderOption(void*, ULONG option, ULONG, ULONG* result) {
    ULONG value;
    switch (option) {
    case 6: value = 0x00000001 | 0x00400100; break;   // AV_QUERY_AV_CAPABILITIES: standard pack, NTSC-M, 60 Hz
    case 16: value = 0; break;                        // AV_QUERY_ENCODER_TYPE: Conexant
    case 17: value = 1; break;                        // AV_QUERY_MODE_TABLE_VERSION
    default: return;
    }
    if (result) *result = value;
}
XK_EXPORT(AvSendTVEncoderOption);

// AvSetDisplayMode(RegisterBase, Step, Mode, Format, Pitch, FrameBuffer):
// the scan-out of a frame buffer of the given format and pitch.  The RAMDAC
// takes the pixel format, the CRTC (VGA registers through PRMCIO, the
// extended ones unlocked) the pixel depth, the pitch and the display size,
// PCRTC_START the frame buffer.  The display size follows the pitch (D3D's
// front buffers are linear, pitch = width x bytes per pixel); the height is
// the standard one for that width.  Not yet: the CRTC timings (totals,
// syncs) and the video encoder for each mode, which a real console needs.
namespace {
// NV_PRAMDAC_GENERAL_CONTROL bits (as named by nouveau).
constexpr ULONG GENERAL_CONTROL_PIXMIX_ON = 3u << 4;
constexpr ULONG GENERAL_CONTROL_ALT_MODE_SEL = 1u << 12;   // 16 bpp: 5:6:5 instead of 1:5:5:5
constexpr ULONG GENERAL_CONTROL_BPC_8BITS = 1u << 20;      // 8-bit DAC components

// Offsets in the NV2A's register space.
constexpr ULONG NV_PCRTC_START_OFF = 0x600800;
constexpr ULONG NV_PRMCIO_CRX = 0x6013D4;   // CRTC index, colour address
constexpr ULONG NV_PRMCIO_CR = 0x6013D5;    // CRTC data
constexpr ULONG NV_PRAMDAC_GENERAL_CONTROL = 0x680600;

void crtc_write(volatile UCHAR* regs, UCHAR index, UCHAR value) {
    regs[NV_PRMCIO_CRX] = index;
    regs[NV_PRMCIO_CR] = value;
}
UCHAR crtc_read(volatile UCHAR* regs, UCHAR index) {
    regs[NV_PRMCIO_CRX] = index;
    return regs[NV_PRMCIO_CR];
}
}  // namespace

extern "C" ULONG XBOXAPI AvSetDisplayMode(void* register_base, ULONG, ULONG mode, ULONG format, ULONG pitch,
                                          ULONG frame_buffer) {
    auto* regs = static_cast<volatile UCHAR*>(register_base ? register_base : reinterpret_cast<void*>(0xFD000000u));
    auto reg32 = [&](ULONG off) -> volatile ULONG& { return *reinterpret_cast<volatile ULONG*>(regs + off); };
    if (mode != 0 && pitch != 0) {   // AV_MODE_OFF keeps the CRTC as it is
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
        const ULONG width = pitch / bytes;
        const ULONG height = width >= 1920 ? 1080 : width >= 1280 ? 720 : 480;
        const ULONG offset = pitch / 8;          // CRTC offset: the pitch in 8-byte units
        const ULONG hde = width / 8 - 1;         // horizontal display end, in characters
        const ULONG vde = height - 1;            // vertical display end, in lines

        reg32(NV_PRAMDAC_GENERAL_CONTROL) = control;
        crtc_write(regs, 0x1F, 0x57);            // unlock the extended CRTC registers
        crtc_write(regs, 0x28, (UCHAR)(0x80 | depth));   // pixel depth
        crtc_write(regs, 0x13, (UCHAR)offset);
        crtc_write(regs, 0x19, (UCHAR)((crtc_read(regs, 0x19) & 0x1F) | ((offset >> 3) & 0xE0)));
        crtc_write(regs, 0x01, (UCHAR)hde);
        crtc_write(regs, 0x12, (UCHAR)vde);
        crtc_write(regs, 0x07,
                   (UCHAR)((crtc_read(regs, 0x07) & ~0x42) | ((vde >> 7) & 0x02) | ((vde >> 3) & 0x40)));
        crtc_write(regs, 0x25,
                   (UCHAR)((crtc_read(regs, 0x25) & ~0x22) | ((vde >> 9) & 0x02) | ((offset >> 6) & 0x20)));
    }
    reg32(NV_PCRTC_START_OFF) = frame_buffer;
    return X_STATUS_SUCCESS;
}
XK_EXPORT(AvSetDisplayMode);

// ---- Xe ---------------------------------------------------------------------------
// All sections are loaded with the image; these only count references.

extern "C" NTSTATUS XBOXAPI XeLoadSection(XbeSectionHeader* section) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    ++section->section_name_refcount;
    xk_lower_irql(old);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(XeLoadSection);

extern "C" NTSTATUS XBOXAPI XeUnloadSection(XbeSectionHeader* section) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    NTSTATUS s = X_STATUS_SUCCESS;
    if (section->section_name_refcount == 0) s = X_STATUS_INVALID_PARAMETER;
    else --section->section_name_refcount;
    xk_lower_irql(old);
    return s;
}
XK_EXPORT(XeUnloadSection);

// ---- HAL shutdown -------------------------------------------------------------------

extern "C" VOID XBOXAPI HalReturnToFirmware(ULONG);

struct HAL_SHUTDOWN_REGISTRATION {
    void* NotificationRoutine;   // VOID (stdcall *)(HAL_SHUTDOWN_REGISTRATION*)
    LONG Priority;
    LIST_ENTRY ListEntry;
};

namespace {
LIST_ENTRY g_shutdown_list = {&g_shutdown_list, &g_shutdown_list};
}

extern "C" VOID XBOXAPI HalRegisterShutdownNotification(HAL_SHUTDOWN_REGISTRATION* r, BOOLEAN register_it) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    if (register_it) {
        LIST_ENTRY* e = g_shutdown_list.Flink;   // by descending priority
        while (e != &g_shutdown_list && XK_CONTAINING(e, HAL_SHUTDOWN_REGISTRATION, ListEntry)->Priority >= r->Priority)
            e = e->Flink;
        list_insert_tail(e, &r->ListEntry);
    } else {
        list_remove(&r->ListEntry);
    }
    xk_lower_irql(old);
}
XK_EXPORT(HalRegisterShutdownNotification);

extern "C" BOOLEAN XBOXAPI HalIsResetOrShutdownPending() { return 0; }
XK_EXPORT(HalIsResetOrShutdownPending);

extern "C" NTSTATUS XBOXAPI HalInitiateShutdown() {
    while (!list_empty(&g_shutdown_list)) {
        auto* r = XK_CONTAINING(list_remove_head(&g_shutdown_list), HAL_SHUTDOWN_REGISTRATION, ListEntry);
        reinterpret_cast<void(XBOXAPI*)(HAL_SHUTDOWN_REGISTRATION*)>(r->NotificationRoutine)(r);
    }
    HalReturnToFirmware(0);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(HalInitiateShutdown);

extern "C" VOID XBOXAPI HalEnableSecureTrayEject() {}
XK_EXPORT(HalEnableSecureTrayEject);
