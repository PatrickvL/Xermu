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
constexpr ULONG NV_PCRTC_START = 0xFD600800;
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
// points the CRTC at the frame buffer.  The CRTC timings and the encoder
// for each mode come with the mode tables.
extern "C" ULONG XBOXAPI AvSetDisplayMode(void*, ULONG, ULONG, ULONG, ULONG, ULONG frame_buffer) {
    *reinterpret_cast<volatile ULONG*>(NV_PCRTC_START) = frame_buffer;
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
