// SPDX-License-Identifier: GPL-2.0-or-later
//
// Kernel start-up: from KernelEntry (entry.S) to the launch XBE.
#include "ob.h"
#include "ps.h"

#include <xboxkrnl/hardware_info.hpp>

// ---- System information exports -------------------------------------------------

extern "C" XBOX_KRNL_VERSION XboxKrnlVersion = {1, 0, XK_KERNEL_BUILD, 1};
XK_EXPORT_DATA(XboxKrnlVersion);

extern "C" XBOX_HARDWARE_INFO XboxHardwareInfo = {0, 0xA2, 0xD3, 0, 0};   // filled from PCI at boot
XK_EXPORT_DATA(XboxHardwareInfo);

extern "C" UCHAR XboxEEPROMKey[16] = {};
XK_EXPORT_DATA(XboxEEPROMKey);

// The 2BL also patches the certificate key into the kernel image; titles
// never import it, so it has no ordinal.
UCHAR XboxCERTKey[16] = {};
extern "C" UCHAR XePublicKeyData[284];   // misc.cpp

// ---- Start-up ---------------------------------------------------------------------

extern "C" unsigned char xk_boot_stack[];
void xk_start_selftest();

namespace {

const XkBootInfo* g_boot_info;   // the loader's, or the quick reboot's

void fill_hardware_info() {
    // GPU revision: NV2A PMC_BOOT_0's low byte; MCP revision: the LPC
    // bridge's PCI revision ID; flags from it, the flash's BIOS version byte,
    // a GPIO port and the PEXTDEV straps.
    XboxHardwareInfo.GpuRevision = (UCHAR)*reinterpret_cast<volatile ULONG*>(0xFD000000u);
    XboxHardwareInfo.McpRevision = (UCHAR)xk_pci_read32(0, 1, 0, 8);
    XboxHardwareInfo.Flags = xboxkrnl::hardware_flags(
        XboxKrnlVersion.Build, *reinterpret_cast<volatile UCHAR*>(0xFFF00000u + xboxkrnl::BIOS_VERSION_OFFSET),
        inb(xboxkrnl::GPIO_CE_PORT), XboxHardwareInfo.McpRevision, *reinterpret_cast<volatile ULONG*>(0xFD101000u));
}

void wait_for_ticks(ULONG ticks) {
    ULONG start = KeTickCount;
    // Bounded: report a dead clock instead of hanging.
    for (ULONG spins = 0; KeTickCount - start < ticks && spins < 50000000; ++spins) __asm__ volatile("hlt");
}

// The launch thread: load the XBE (handed over, or the disc's default.xbe)
// and start the title's thread.
void XBOXAPI launch_main(void* boot_info) {
    XkXbeLaunch launch;
    if (xk_load_xbe(static_cast<const XkBootInfo*>(boot_info), &launch)) xk_start_xbe(launch);
    else xk_printf("[xe] no XBE to launch: none handed over, none on a disc\n");
}

}  // namespace

const XkBootInfo* xk_loader_boot_info() { return g_boot_info; }

extern "C" [[noreturn]] void XKCDECL xk_main(ULONG magic, ULONG boot_info_pa) {
    xk_debug_init();
    const XkBootInfo* bi = nullptr;
    if (magic == XK_BOOT_MAGIC && boot_info_pa) {
        bi = xk_pa_ptr<const XkBootInfo>(boot_info_pa);
        if (bi->magic != XK_BOOT_MAGIC || bi->version != XK_BOOT_VERSION) bi = nullptr;
    }
    if (xk_quick_reboot_pending()) bi = xk_quick_reboot_boot_info();
    g_boot_info = bi;
    xk_printf("\nxboxkrnl: open Xbox kernel %s, debug output on %s\n", XK_VERSION_STRING, xk_debug_channel());
    xk_printf("[boot] boot info: %s\n", xk_quick_reboot_pending() ? "from the quick reboot"
                                         : bi                       ? "from the loader"
                                                                    : "none (defaults)");
    // The kernel build the title's era asks for (the loader's board choice).
    if (bi && bi->kernel_build) XboxKrnlVersion.Build = bi->kernel_build;
    if (bi && (bi->flags & XK_BOOT_HAVE_KEYS)) {
        memcpy(XboxEEPROMKey, bi->eeprom_key, 16);
        memcpy(XboxCERTKey, bi->cert_key, 16);
    }
    if (bi && (bi->flags & XK_BOOT_HAVE_PUBKEY) && bi->size >= __builtin_offsetof(XkBootInfo, public_key) + sizeof bi->public_key) {
        memcpy(XePublicKeyData, bi->public_key, sizeof bi->public_key);
        xk_printf("[boot] XePublicKeyData from the loader\n");
    }

    xk_ki_init((ULONG)xk_boot_stack, (ULONG)xk_boot_stack + 0x8000 - XK_NPX_AREA);
    xk_sched_init();   // the boot thread is a thread (the idle thread later)
    xk_printf("[ki] GDT, IDT and TSS loaded\n");

    xk_mm_init(bi);
    xk_quick_reboot_finish();
    if (!ObInitSystem()) xk_panic("object manager initialisation failed");

    xk_hal_init();
    xk_printf("[hal] PIC vectors %02x-%02x, PIT at 1 kHz\n", XK_IRQ_VECTOR_BASE, XK_IRQ_VECTOR_BASE + 15);
    xk_pci_log_devices();
    fill_hardware_info();
    xk_smbus_init();
    xk_av_init();
    xk_io_init();

    xk_clock_init();
    xk_sti();
    ULONGLONG pc0 = KeQueryPerformanceCounter();
    wait_for_ticks(10);
    ULONGLONG pc1 = KeQueryPerformanceCounter();
    xk_printf("[ke] clock running: KeTickCount=%u, performance counter +%u over 10 ticks\n", KeTickCount,
              (ULONG)(pc1 - pc0));

    xk_smc_start();
    if (bi && (bi->flags & XK_BOOT_SELFTEST)) {
        xk_start_selftest();
    } else {
        // Loading may read the disc and wait, which the idle thread must not.
        if (!XK_NT_SUCCESS(xk_create_thread(nullptr, 0, 0x8000, 0, nullptr, reinterpret_cast<void*>(launch_main),
                                            const_cast<XkBootInfo*>(bi), false, nullptr, nullptr)))
            xk_panic("cannot start the launch thread");
    }
    xk_idle_loop();   // the boot thread becomes the idle thread
}
