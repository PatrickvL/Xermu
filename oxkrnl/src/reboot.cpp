// SPDX-License-Identifier: GPL-2.0-or-later
//
// Quick reboot: HalReturnToFirmware(HalQuickRebootRoutine) restarts the
// kernel in place and starts the image the launch data page names.
//
// What survives, as on the console: the launch data page, the contiguous
// memory a title marked with MmPersistContiguousMemory, and the frame
// buffer it handed to AvSetSavedDataAddress (with its allocation), which
// AvGetSavedDataAddress returns in the next image.  Everything else starts
// over: the kernel's writable sections go back to their state at the first
// entry, and the kernel boots again from KernelEntry.
//
// How:
//   * At the first entry, before anything writes them, KernelEntry copies
//     the initialised part of the image's writable sections into the stash
//     (xk_image_snapshot).  The stash and the hand-over block live in a
//     section of their own, .xkkeep, which is never put back.
//   * HalReturnToFirmware(2) runs the shutdown notifications, stops the
//     devices titles drive themselves (their DMA and interrupts would reach
//     memory and lines the next boot hands out), writes the hand-over block,
//     switches to a page directory and a stack in .xkkeep, puts the writable
//     sections back (xk_image_restore) and enters KernelEntry again with a
//     boot information block that names the image to load from the media.
#include "kernel.h"

namespace {

constexpr ULONG KEEP_MAGIC = 0x504B4B58u;   // "XKKP"
constexpr ULONG STASH_BYTES = 0x2000;       // the initialised writable data of the image
constexpr ULONG MAX_KEPT = 64;

// PE section header (IMAGE_SECTION_HEADER).
struct SectionHeader {
    char name[8];
    ULONG virtual_size, virtual_address, raw_size, raw_pointer, relocs, lines;
    USHORT reloc_count, line_count;
    ULONG characteristics;
};
constexpr ULONG SCN_MEM_WRITE = 0x80000000u;

// The hand-over block: written by the quick reboot, read by the next boot.
struct Keep {
    ULONG magic;            // KEEP_MAGIC once the stash holds the image's data
    ULONG stash_used;
    ULONG pending;          // 1 from the reboot until the next boot took it over
    ULONG reboots;          // quick reboots so far
    ULONG launch_data_pa;   // the launch data page, 0 = none
    ULONG av_saved_data;    // AvSetSavedDataAddress's value
    ULONG kept_count;
    XkKeptRange kept[MAX_KEPT];
    XkBootInfo boot_info;   // the loader's, then the next boot's
};

}  // namespace

// In .xkkeep: neither the snapshot nor the restore touches these.
#define XK_KEEP __attribute__((section(".xkkeep")))
XK_KEEP Keep g_keep;
XK_KEEP UCHAR g_stash[STASH_BYTES];
alignas(4096) XK_KEEP ULONG g_reboot_pd[1024];
extern "C" {
alignas(16) XK_KEEP UCHAR xk_reboot_stack[0x1000];
}

extern "C" [[noreturn]] void XKCDECL xk_restart_kernel(ULONG boot_info_pa, ULONG page_dir_pa);   // entry.S

namespace {

const SectionHeader* sections(ULONG* count) {
    auto* base = reinterpret_cast<const UCHAR*>(XK_KERNEL_BASE);
    ULONG pe = *reinterpret_cast<const ULONG*>(base + 0x3C);
    *count = *reinterpret_cast<const USHORT*>(base + pe + 6);
    USHORT optional_size = *reinterpret_cast<const USHORT*>(base + pe + 20);
    return reinterpret_cast<const SectionHeader*>(base + pe + 24 + optional_size);
}

// A writable section other than .xkkeep.
bool restorable(const SectionHeader& s) {
    if (!(s.characteristics & SCN_MEM_WRITE)) return false;
    if (!memcmp(s.name, ".xkt_", 5)) return false;   // the self-test's: freed after boot (xk_mm_init)
    const ULONG keep = reinterpret_cast<ULONG>(&g_keep) - XK_KERNEL_BASE;
    return !(keep >= s.virtual_address && keep < s.virtual_address + s.virtual_size);
}

ULONG initialised(const SectionHeader& s) { return s.raw_size < s.virtual_size ? s.raw_size : s.virtual_size; }

bool range_kept(const XkKeptRange* r, ULONG count, ULONG pa) {
    for (ULONG i = 0; i < count; ++i)
        if (pa >= r[i].pa && pa < r[i].pa + r[i].pages * XK_PAGE_SIZE) return true;
    return false;
}

ULONG contiguous_pa(ULONG va) {
    if (va >= XK_WRITE_COMBINED_VA) return va - XK_WRITE_COMBINED_VA;
    if (va >= XK_CONTIGUOUS_VA) return va - XK_CONTIGUOUS_VA;
    return MmGetPhysicalAddress(reinterpret_cast<PVOID>(va));
}

}  // namespace

// From KernelEntry, before anything else: at the first entry, keep the
// writable sections' initial data.  Writes nothing outside .xkkeep.
extern "C" void XKCDECL xk_image_snapshot() {
    if (g_keep.magic == KEEP_MAGIC) return;   // a quick reboot: the stash is the first boot's
    ULONG count, used = 0;
    const SectionHeader* s = sections(&count);
    for (ULONG i = 0; i < count; ++i) {
        if (!restorable(s[i])) continue;
        const ULONG n = initialised(s[i]);
        if (used + n > STASH_BYTES) return;   // too small: no quick reboot (xk_quick_reboot says so)
        memcpy(g_stash + used, reinterpret_cast<const void*>(XK_KERNEL_BASE + s[i].virtual_address), n);
        used += n;
    }
    g_keep.stash_used = used;
    g_keep.magic = KEEP_MAGIC;
}

// From xk_restart_kernel, on the reboot stack: the writable sections as
// they were at the first entry, the rest of each zero.
extern "C" void XKCDECL xk_image_restore() {
    ULONG count, used = 0;
    const SectionHeader* s = sections(&count);
    for (ULONG i = 0; i < count; ++i) {
        if (!restorable(s[i])) continue;
        auto* dst = reinterpret_cast<UCHAR*>(XK_KERNEL_BASE + s[i].virtual_address);
        const ULONG n = initialised(s[i]);
        memcpy(dst, g_stash + used, n);
        used += n;
        if (s[i].virtual_size > n) memset(dst + n, 0, s[i].virtual_size - n);
    }
}

// ---- The next boot -----------------------------------------------------------

bool xk_quick_reboot_pending() { return g_keep.magic == KEEP_MAGIC && g_keep.pending; }

const XkBootInfo* xk_quick_reboot_boot_info() { return xk_quick_reboot_pending() ? &g_keep.boot_info : nullptr; }

ULONG xk_kept_ranges(const XkKeptRange** ranges) {
    *ranges = g_keep.kept;
    return xk_quick_reboot_pending() ? g_keep.kept_count : 0;
}

// After the memory manager took the kept ranges over: the launch data page
// and the saved frame buffer for the image to come.
void xk_quick_reboot_finish() {
    if (!xk_quick_reboot_pending()) return;
    g_keep.pending = 0;
    if (g_keep.launch_data_pa) LaunchDataPage = xk_pa_ptr<void>(g_keep.launch_data_pa);
    AvSetSavedDataAddress(reinterpret_cast<PVOID>(g_keep.av_saved_data));
    xk_printf("[hal] quick reboot %u: %u persisted ranges kept, launch data page %08x, saved frame buffer %08x\n",
              g_keep.reboots, g_keep.kept_count, g_keep.launch_data_pa, g_keep.av_saved_data);
}

// ---- The reboot -----------------------------------------------------------------

namespace {

inline void mmio_write32(ULONG pa, ULONG v) { *reinterpret_cast<volatile ULONG*>(pa) = v; }
inline void mmio_write8(ULONG pa, UCHAR v) { *reinterpret_cast<volatile UCHAR*>(pa) = v; }

// Stop what titles drive themselves, so that no DMA or interrupt from the
// last image reaches the next boot; each title's driver sets its device up
// again.  The display keeps scanning out (the saved frame buffer).
void stop_devices() {
    // NV2A: no interrupts; the pusher and the caches off.
    constexpr ULONG NV = 0xFD000000u;
    mmio_write32(NV + 0x000140, 0);            // PMC_INTR_EN_0
    mmio_write32(NV + 0x003220, 0);            // PFIFO_CACHE1_DMA_PUSH
    mmio_write32(NV + 0x003200, 0);            // PFIFO_CACHE1_PUSH0
    mmio_write32(NV + 0x002500, 0);            // PFIFO_CACHES
    mmio_write32(NV + 0x002140, 0);            // PFIFO_INTR_EN_0
    mmio_write32(NV + 0x400140, 0);            // PGRAPH_INTR_EN
    mmio_write32(NV + 0x600140, 0);            // PCRTC_INTR_EN_0
    mmio_write32(NV + 0x600100, 0xFFFFFFFFu);  // PCRTC_INTR_0: acknowledge
    // APU: no interrupts, the sample counter (frame processing) off, both
    // DSPs held in reset.
    constexpr ULONG APU = 0xFE800000u;
    mmio_write32(APU + 0x1004, 0);             // IEN
    mmio_write32(APU + 0x2000, 0);             // SECTL
    mmio_write32(APU + 0x3FFFC, 0);            // GPRST
    mmio_write32(APU + 0x5FFFC, 0);            // EPRST
    mmio_write32(APU + 0x1000, 0xFFFFFFFFu);   // ISTS: acknowledge
    // AC'97: every bus master channel stopped and its registers reset.
    constexpr ULONG ACI = 0xFEC00000u;
    static const ULONG channels[] = {0x100, 0x110, 0x120, 0x170};
    for (ULONG ch : channels) {
        mmio_write8(ACI + ch + 0x0B, 0);
        mmio_write8(ACI + ch + 0x0B, 0x02);   // CR_RR
    }
    // USB: both OHCI controllers to UsbReset, interrupts off.
    static const ULONG controllers[] = {0xFED00000u, 0xFED08000u};
    for (ULONG hc : controllers) {
        mmio_write32(hc + 0x14, 0xC000007Fu);   // HcInterruptDisable: all
        mmio_write32(hc + 0x04, 0);             // HcControl: UsbReset, no lists
    }
    // Network: interrupts off, transmitter and receiver stopped.
    constexpr ULONG NET = 0xFEF00000u;
    mmio_write32(NET + 0x004, 0);   // IRQ mask
    mmio_write32(NET + 0x084, 0);   // transmitter control
    mmio_write32(NET + 0x094, 0);   // receiver control
    // IDE: the bus master of both channels stopped.
    outb(0xFF60, 0);
    outb(0xFF68, 0);
}

// szLaunchPath ("<directory>;<file>", as XAPI writes it) as an object name.
bool launch_path(const UCHAR* page, char* out, ULONG size) {
    const char* p = reinterpret_cast<const char*>(page + 8);   // LAUNCH_DATA_HEADER.szLaunchPath[520]
    ULONG n = 0;
    while (n < 520 && p[n]) ++n;
    if (!n || n >= size) return false;
    ULONG semi = 0;
    while (semi < n && p[semi] != ';') ++semi;
    if (semi == n) {
        memcpy(out, p, n);
        out[n] = 0;
        return true;
    }
    ULONG dir = semi, file = semi + 1;
    while (dir && (p[dir - 1] == '\\' || p[dir - 1] == '/')) --dir;
    while (file < n && (p[file] == '\\' || p[file] == '/')) ++file;
    if (dir + 1 + (n - file) >= size) return false;
    memcpy(out, p, dir);
    out[dir] = '\\';
    memcpy(out + dir + 1, p + file, n - file);
    out[dir + 1 + n - file] = 0;
    return true;
}

}  // namespace

void xk_quick_reboot() {
    char path[sizeof g_keep.boot_info.xbe_path];
    const auto* page = static_cast<const UCHAR*>(LaunchDataPage);
    if (g_keep.magic != KEEP_MAGIC) {
        xk_printf("[hal] HalReturnToFirmware(2): the kernel's data did not fit the stash: halting\n");
        xk_halt_forever();
    }
    if (!page || !launch_path(page, path, sizeof path)) {
        // No launch path: back to the dashboard, as on the console, when
        // the system partition has one.
        if (!xk_file_exists(XK_DASHBOARD_PATH)) {
            xk_printf("[hal] HalReturnToFirmware(2): no launch path and no %s: halting\n", XK_DASHBOARD_PATH);
            xk_halt_forever();
        }
        static_assert(sizeof path >= sizeof XK_DASHBOARD_PATH);
        memcpy(path, XK_DASHBOARD_PATH, sizeof XK_DASHBOARD_PATH);
    }
    xk_printf("[hal] HalReturnToFirmware(2): quick reboot into %s\n", path);
    xk_begin_shutdown();
    xk_run_shutdown_notifications();
    // Requests marked must-complete (IoMarkIrpMustComplete) finish first.
    if (LONG left = xk_wait_must_complete_irps(5000))
        xk_printf("[hal] %d must-complete requests still pending\n", left);

    xk_cli();
    stop_devices();

    // The hand-over: what stays in memory, and what to boot.
    g_keep.launch_data_pa = contiguous_pa(reinterpret_cast<ULONG>(page)) & ~(XK_PAGE_SIZE - 1);
    g_keep.av_saved_data = AvGetSavedDataAddress() ? reinterpret_cast<ULONG>(AvGetSavedDataAddress()) : 0;
    xk_persist_pages(g_keep.launch_data_pa, XK_PAGE_SIZE, true);
    if (g_keep.av_saved_data) {   // its whole allocation, persisted or not
        const ULONG fb = contiguous_pa(g_keep.av_saved_data);
        const ULONG start = xk_allocation_start(fb);
        if (start != ~0u) xk_persist_pages(start, xk_contiguous_allocation_size(start), true);
        else g_keep.av_saved_data = 0;
    }
    g_keep.kept_count = xk_collect_persisted(g_keep.kept, MAX_KEPT);
    if (!g_keep.kept_count || !range_kept(g_keep.kept, g_keep.kept_count, g_keep.launch_data_pa))
        g_keep.launch_data_pa = 0;
    if (g_keep.av_saved_data && !range_kept(g_keep.kept, g_keep.kept_count, contiguous_pa(g_keep.av_saved_data)))
        g_keep.av_saved_data = 0;

    XkBootInfo& bi = g_keep.boot_info;
    const XkBootInfo* loader = xk_loader_boot_info();
    if (loader && loader != &bi) memcpy(&bi, loader, sizeof bi);
    else if (!loader) {
        memset(&bi, 0, sizeof bi);
        bi.magic = XK_BOOT_MAGIC;
        bi.version = XK_BOOT_VERSION;
        bi.size = sizeof bi;
    }
    bi.flags &= ~XK_BOOT_SELFTEST;
    bi.ram_size = xk_ram_size();
    bi.xbe_pa = bi.xbe_size = 0;   // from the media now
    bi.pre_entry_pa = bi.pre_entry_size = bi.pre_entry_for = 0;   // it was for that boot
    memcpy(bi.xbe_path, path, strlen(path) + 1);
    ++g_keep.reboots;
    g_keep.pending = 1;

    // The page directory to restart on: RAM at 0x80000000 and the devices,
    // in 4 MB pages (the 2BL's layout, which KernelEntry expects); it is in
    // the image, so the next boot's allocator does not hand it out.
    memset(g_reboot_pd, 0, sizeof g_reboot_pd);
    for (ULONG pa = 0; pa < xk_ram_size(); pa += 0x400000) g_reboot_pd[(XK_CONTIGUOUS_VA + pa) >> 22] = pa | 0x83;
    for (ULONG va = 0xFD000000u; va != 0; va += 0x400000) g_reboot_pd[va >> 22] = va | 0x9B;
    xk_restart_kernel(reinterpret_cast<ULONG>(&bi) - XK_CONTIGUOUS_VA,
                      reinterpret_cast<ULONG>(g_reboot_pd) - XK_CONTIGUOUS_VA);
}

// ---- MmPersistContiguousMemory ---------------------------------------------------

// Contiguous memory that survives a quick reboot (or no longer does): the
// pages of [base, base + bytes), recorded per page; pages that go back to
// the allocator lose the mark.
extern "C" VOID XBOXAPI MmPersistContiguousMemory(PVOID base_address, ULONG bytes, BOOLEAN persist) {
    const ULONG va = reinterpret_cast<ULONG>(base_address);
    if (!bytes || va < XK_CONTIGUOUS_VA) return;
    const ULONG pa = contiguous_pa(va);
    if (pa >= xk_ram_size()) return;
    const ULONG first = pa & ~(XK_PAGE_SIZE - 1);
    ULONG end = pa + bytes;
    if (end < pa || end > xk_ram_size()) end = xk_ram_size();
    xk_persist_pages(first, end - first, persist != 0);
}
XK_EXPORT(MmPersistContiguousMemory);
