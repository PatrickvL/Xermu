// SPDX-License-Identifier: GPL-2.0-or-later
//
// Small exports: Xe section loading, HAL shutdown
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
// The XBE signing key blob: the 20-byte header every known key has ("RSA1",
// blob size 0x108, 2048 bits, max data length 255, exponent 65537), then the
// 256-byte modulus.  oxkrnl carries no key: the modulus stays zero unless
// the loader passes the key (XK_BOOT_HAVE_PUBKEY, from the user's BIOS).
extern "C" UCHAR XePublicKeyData[284] = {
    'R', 'S', 'A', '1', 0x08, 0x01, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00,
    0xFF, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00,
};
XK_EXPORT_DATA(XePublicKeyData);
extern "C" ULONG HalDiskCachePartitionCount = 3;   // X, Y and Z
XK_EXPORT_DATA(HalDiskCachePartitionCount);
extern "C" ULONG HalBootSMCVideoMode = 0;
XK_EXPORT_DATA(HalBootSMCVideoMode);

namespace {
// Filled from the drive's IDENTIFY data at boot (xk_set_disk_identity);
// these stand in when it does not answer.
char g_model[41] = "XBOX HDD";
char g_serial[21] = "0123456789";
}  // namespace
// The exports are the strings themselves (the Xbox kernel test suite reads
// Length and MaximumLength at the export's address).
extern "C" ANSI_STRING HalDiskModelNumber = {8, sizeof g_model, g_model};
XK_EXPORT_DATA(HalDiskModelNumber);
extern "C" ANSI_STRING HalDiskSerialNumber = {10, sizeof g_serial, g_serial};
XK_EXPORT_DATA(HalDiskSerialNumber);
namespace {

// An IDENTIFY string: two characters per word, high byte first, padded with
// spaces (dropped here, as is leading padding).
void identify_string(const USHORT* words, ULONG count, char* out, ANSI_STRING* s) {
    ULONG n = 0;
    for (ULONG i = 0; i < count; ++i) {
        out[n++] = (char)(words[i] >> 8);
        out[n++] = (char)(words[i] & 0xFF);
    }
    ULONG start = 0;
    while (start < n && out[start] == ' ') ++start;
    while (n > start && (out[n - 1] == ' ' || out[n - 1] == 0)) --n;
    if (start) memmove(out, out + start, n - start);
    n -= start;
    out[n] = 0;
    s->Length = (USHORT)n;
}
}  // namespace

// Words 10-19 are the serial number, 27-46 the model.
void xk_set_disk_identity(const USHORT* words) {
    identify_string(words + 27, 20, g_model, &HalDiskModelNumber);
    identify_string(words + 10, 10, g_serial, &HalDiskSerialNumber);
}

// ---- HAL shutdown -------------------------------------------------------------------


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

// Set once a quick reboot or shutdown has begun (IoMarkIrpMustComplete then
// refuses new requests).
static volatile BOOLEAN g_shutdown_pending;
void xk_begin_shutdown() { g_shutdown_pending = 1; }
extern "C" BOOLEAN XBOXAPI HalIsResetOrShutdownPending() { return g_shutdown_pending; }
XK_EXPORT(HalIsResetOrShutdownPending);

// Each registered routine once, highest priority first (before a shutdown
// or a quick reboot).
void xk_run_shutdown_notifications() {
    while (!list_empty(&g_shutdown_list)) {
        auto* r = XK_CONTAINING(list_remove_head(&g_shutdown_list), HAL_SHUTDOWN_REGISTRATION, ListEntry);
        reinterpret_cast<void(XBOXAPI*)(HAL_SHUTDOWN_REGISTRATION*)>(r->NotificationRoutine)(r);
    }
}

extern "C" NTSTATUS XBOXAPI HalInitiateShutdown() {
    xk_run_shutdown_notifications();
    HalReturnToFirmware(0);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(HalInitiateShutdown);

extern "C" VOID XBOXAPI HalEnableSecureTrayEject() {}
XK_EXPORT(HalEnableSecureTrayEject);
