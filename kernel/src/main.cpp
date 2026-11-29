// SPDX-License-Identifier: GPL-3.0-or-later
//
// Kernel start-up: from KernelEntry (entry.S) to the launch XBE.
#include "kernel.h"

// ---- System information exports -------------------------------------------------

extern "C" XBOX_KRNL_VERSION XboxKrnlVersion = {1, 0, 5838, 1};
XK_EXPORT_DATA(XboxKrnlVersion);

extern "C" XBOX_HARDWARE_INFO XboxHardwareInfo = {0, 0xA2, 0xD3, 0, 0};   // filled from PCI at boot
XK_EXPORT_DATA(XboxHardwareInfo);

extern "C" UCHAR XboxEEPROMKey[16] = {};
XK_EXPORT_DATA(XboxEEPROMKey);

// The 2BL also patches the certificate key into the kernel image; titles
// never import it, so it has no ordinal.
UCHAR XboxCERTKey[16] = {};

// ---- Rtl memory helpers -----------------------------------------------------------

extern "C" VOID XBOXAPI RtlZeroMemory(void* d, ULONG n) { memset(d, 0, n); }
XK_EXPORT(RtlZeroMemory);
extern "C" VOID XBOXAPI RtlFillMemory(void* d, ULONG n, UCHAR v) { memset(d, v, n); }
XK_EXPORT(RtlFillMemory);
extern "C" VOID XBOXAPI RtlMoveMemory(void* d, const void* s, ULONG n) { memmove(d, s, n); }
XK_EXPORT(RtlMoveMemory);
extern "C" ULONG XBOXAPI RtlCompareMemory(const void* a, const void* b, ULONG n) {
    auto* x = static_cast<const UCHAR*>(a);
    auto* y = static_cast<const UCHAR*>(b);
    ULONG i = 0;
    while (i < n && x[i] == y[i]) ++i;
    return i;
}
XK_EXPORT(RtlCompareMemory);

// ---- Start-up ---------------------------------------------------------------------

namespace {

void fill_hardware_info() {
    // GPU revision: NV2A PMC_BOOT_0's low byte; MCP revision: the LPC
    // bridge's PCI revision ID.
    XboxHardwareInfo.GpuRevision = (UCHAR)*reinterpret_cast<volatile ULONG*>(0xFD000000u);
    XboxHardwareInfo.McpRevision = (UCHAR)xk_pci_read32(0, 1, 0, 8);
}

void wait_for_ticks(ULONG ticks) {
    ULONG start = KeTickCount;
    // Bounded: report a dead clock instead of hanging.
    for (ULONG spins = 0; KeTickCount - start < ticks && spins < 50000000; ++spins) __asm__ volatile("hlt");
}

}  // namespace

extern "C" [[noreturn]] void XKCDECL xk_main(ULONG magic, ULONG boot_info_pa) {
    xk_debug_init();
    const XkBootInfo* bi = nullptr;
    if (magic == XK_BOOT_MAGIC && boot_info_pa) {
        bi = xk_pa_ptr<const XkBootInfo>(boot_info_pa);
        if (bi->magic != XK_BOOT_MAGIC || bi->version != XK_BOOT_VERSION) bi = nullptr;
    }
    xk_printf("\nxboxkrnl: open Xbox kernel %s, debug output on %s\n", XK_VERSION_STRING, xk_debug_channel());
    xk_printf("[boot] boot info: %s\n", bi ? "from the loader" : "none (defaults)");
    if (bi && (bi->flags & XK_BOOT_HAVE_KEYS)) {
        memcpy(XboxEEPROMKey, bi->eeprom_key, 16);
        memcpy(XboxCERTKey, bi->cert_key, 16);
    }

    xk_ki_init();
    xk_printf("[ki] GDT, IDT and TSS loaded\n");

    xk_mm_init(bi);

    xk_hal_init();
    xk_printf("[hal] PIC vectors %02x-%02x, PIT at 1 kHz\n", XK_IRQ_VECTOR_BASE, XK_IRQ_VECTOR_BASE + 15);
    xk_pci_log_devices();
    fill_hardware_info();

    xk_clock_init();
    xk_sti();
    ULONGLONG pc0 = KeQueryPerformanceCounter();
    wait_for_ticks(10);
    ULONGLONG pc1 = KeQueryPerformanceCounter();
    xk_printf("[ke] clock running: KeTickCount=%u, performance counter +%u over 10 ticks\n", KeTickCount,
              (ULONG)(pc1 - pc0));

    xk_run_xbe(bi);
}
