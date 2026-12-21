// SPDX-License-Identifier: GPL-2.0-or-later
//
// Boot hand-off from a loader to the kernel.
//
// The loader (the 2BL, a chainloader on a modded console, or an emulator)
// enters KernelEntry in 32-bit protected mode with paging on and RAM mapped
// at 0x80000000 (the 2BL's layout).  If it also passes
//     EAX = XK_BOOT_MAGIC, EBX = physical address of an XkBootInfo,
// the kernel takes the keys, the RAM size and an already loaded XBE from
// it.  Without it the kernel uses defaults and (later) loads the launch XBE
// from the DVD drive itself.  This is the only loader interface; there are
// no emulator-specific I/O ports.
#pragma once

#include <stdint.h>

#define XK_BOOT_MAGIC   0x49424B58u   // "XKBI"
#define XK_BOOT_VERSION 1u
// The kernel build oxkrnl reports by default (XboxKrnlVersion): a late retail kernel.
#define XK_KERNEL_BUILD 5838u

// XkBootInfo.flags
#define XK_BOOT_HAVE_KEYS 0x1u        // eeprom_key/cert_key are valid
#define XK_BOOT_SELFTEST  0x2u        // run the kernel self-test instead of the XBE
#define XK_BOOT_TRACE     0x4u        // log the title's kernel calls (the first ones of each export)
#define XK_BOOT_TRACE_ALL 0x8u        // with XK_BOOT_TRACE: log every call
#define XK_BOOT_HAVE_PUBKEY 0x10u     // public_key is valid (from the user's own BIOS)

typedef struct XkBootInfo {
    uint32_t magic;          // XK_BOOT_MAGIC
    uint32_t version;        // XK_BOOT_VERSION
    uint32_t size;           // sizeof(XkBootInfo)
    uint32_t flags;          // XK_BOOT_*
    uint32_t ram_size;       // bytes of RAM (64 or 128 MB); 0 = probe
    uint32_t xbe_pa;         // physical address of the raw XBE file; 0 = none
    uint32_t xbe_size;       // its size in bytes
    uint16_t kernel_build;   // the build XboxKrnlVersion reports (a title's era); 0 = the kernel's own
    uint16_t reserved;
    uint8_t  eeprom_key[16]; // what the 2BL passes on a real boot
    uint8_t  cert_key[16];
    char     xbe_path[256];  // NT path of the XBE, e.g. \Device\CdRom0\default.xbe
    // The XBE signing public key for XePublicKeyData (284-byte RSAPUBKEY
    // blob), when the loader has one; a loader that passes a smaller
    // `size` has none.
    uint8_t  public_key[284];
    uint8_t  reserved2[4];
    // Code to start the launch XBE's main thread at instead of its entry
    // point, which it jumps to when done (a trainer's loader), for the XBE
    // whose entry point is `pre_entry_for` (handed over or read from the
    // disc); the kernel keeps its pages for good.  A loader that passes a
    // smaller `size` has none.
    uint32_t pre_entry_pa;   // physical address; 0 = none
    uint32_t pre_entry_size;
    uint32_t pre_entry_for;
    uint32_t reserved3;
} XkBootInfo;

// The size of the loader's pre-entry code, 0 for none.
static inline uint32_t xk_pre_entry_size(const XkBootInfo* bi) {
    return bi && bi->size >= sizeof(XkBootInfo) && bi->pre_entry_pa ? bi->pre_entry_size : 0;
}

#ifdef __cplusplus
static_assert(sizeof(XkBootInfo) == 0x270, "XkBootInfo layout");
#else
_Static_assert(sizeof(XkBootInfo) == 0x270, "XkBootInfo layout");
#endif
