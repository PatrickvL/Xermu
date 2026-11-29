// SPDX-License-Identifier: GPL-2.0-or-later
//
// XBE loader: maps the launch image, resolves its kernel thunks against our
// own export directory, sets up TLS for the boot thread and calls the entry
// point.
//
// Phase 1 takes the XBE from the loader (XkBootInfo); reading it from the
// DVD drive (ATAPI + XDVDFS) comes with the I/O manager.  All sections are
// loaded, not only the preload ones.
#include <xboxkrnl/xbe.h>

#include "kernel.h"
#include "ps.h"

namespace {

// XeImageFileName's buffer.
char g_image_name[256];

bool in_image(ULONG va, const XbeImageHeader* h) {
    return va >= h->base_address && va < h->base_address + h->size_of_image;
}

}  // namespace

extern "C" ANSI_STRING XeImageFileName = {0, 0, nullptr};
XK_EXPORT_DATA(XeImageFileName);

// LaunchDataPage: set by XLaunchNewImage before a relaunch; none on a cold boot.
extern "C" void* LaunchDataPage = nullptr;
XK_EXPORT_DATA(LaunchDataPage);

ULONG xk_export_address(ULONG ordinal) {
    auto* base = reinterpret_cast<const UCHAR*>(XK_KERNEL_BASE);
    ULONG pe = *reinterpret_cast<const ULONG*>(base + 0x3C);
    const UCHAR* opt = base + pe + 4 + 20;
    ULONG export_rva = *reinterpret_cast<const ULONG*>(opt + 96);   // DataDirectory[0]
    if (!export_rva) return 0;
    const ULONG* dir = reinterpret_cast<const ULONG*>(base + export_rva);
    ULONG ordinal_base = dir[4], count = dir[5], functions_rva = dir[7];
    if (ordinal < ordinal_base || ordinal - ordinal_base >= count) return 0;
    ULONG rva = reinterpret_cast<const ULONG*>(base + functions_rva)[ordinal - ordinal_base];
    return rva ? XK_KERNEL_BASE + rva : 0;
}

bool xk_load_xbe(const XkBootInfo* bi, XkXbeLaunch* launch) {
    if (!bi || !bi->xbe_pa || bi->xbe_size < sizeof(XbeImageHeader))
        return false;

    const auto* file = xk_pa_ptr<const UCHAR>(bi->xbe_pa);
    const auto* fh = reinterpret_cast<const XbeImageHeader*>(file);
    if (fh->magic != XBE_MAGIC) xk_panic("launch image is not an XBE");
    if (fh->size_of_headers > bi->xbe_size) xk_panic("XBE headers truncated");

    const ULONG base = fh->base_address;
    xk_printf("[xe] loading %s: base %08x, image %08x bytes, %u sections\n", bi->xbe_path, base, fh->size_of_image,
              fh->num_sections);
    if (!xk_vm_reserve_image(base, fh->size_of_image) || !xk_map_user_range(base, fh->size_of_image))
        xk_panic("cannot map the XBE");

    // Headers, then the sections.
    memcpy(reinterpret_cast<void*>(base), file, fh->size_of_headers);
    const auto* h = reinterpret_cast<const XbeImageHeader*>(base);
    const auto* sections = reinterpret_cast<const XbeSectionHeader*>(h->section_headers_addr);
    for (ULONG i = 0; i < h->num_sections; ++i) {
        const XbeSectionHeader& s = sections[i];
        if (!in_image(s.virtual_address, h) || s.virtual_address + s.virtual_size > base + h->size_of_image) {
            xk_printf("[xe] section %u outside the image, skipped\n", i);
            continue;
        }
        ULONG n = s.raw_size < s.virtual_size ? s.raw_size : s.virtual_size;
        if (s.raw_address + n > bi->xbe_size) n = s.raw_address < bi->xbe_size ? bi->xbe_size - s.raw_address : 0;
        memcpy(reinterpret_cast<void*>(s.virtual_address), file + s.raw_address, n);
    }

    // Entry point and thunk table: retail or debug XOR keys.
    ULONG entry = h->entry_point ^ XBE_XOR_EP_RETAIL;
    ULONG thunks = h->kernel_thunk_addr ^ XBE_XOR_KT_RETAIL;
    const char* kind = "retail";
    if (!in_image(entry, h)) {
        entry = h->entry_point ^ XBE_XOR_EP_DEBUG;
        thunks = h->kernel_thunk_addr ^ XBE_XOR_KT_DEBUG;
        kind = "debug";
    }
    if (!in_image(entry, h) || !in_image(thunks, h)) xk_panic("XBE entry point or thunk table outside the image");

    ULONG resolved = 0, missing = 0;
    for (auto* t = reinterpret_cast<ULONG*>(thunks); *t; ++t) {
        if (!(*t & 0x80000000u)) continue;   // already an address
        ULONG ordinal = *t & 0x7FFFFFFFu;
        ULONG addr = xk_export_address(ordinal);
        if (addr) {
            *t = addr;
            ++resolved;
        } else {
            xk_printf("[xe] thunk for unknown ordinal %u\n", ordinal);
            ++missing;
        }
    }
    xk_printf("[xe] %s XBE: entry %08x, %u kernel thunks resolved, %u unknown\n", kind, entry, resolved, missing);

    // TLS: every thread gets [pointer to the data][the TLS data][zeros];
    // the main thread's size comes from the directory.
    launch->tls_size = 0;
    if (h->tls_addr && in_image(h->tls_addr, h)) {
        const auto* tls = reinterpret_cast<const XbeTlsDirectory*>(h->tls_addr);
        ULONG raw = tls->raw_data_end > tls->raw_data_start ? tls->raw_data_end - tls->raw_data_start : 0;
        xk_ps_set_tls_template(tls->raw_data_start, raw);
        launch->tls_size = raw + tls->size_of_zero_fill + 4;
        if (tls->tls_index_addr && in_image(tls->tls_index_addr, h)) *reinterpret_cast<ULONG*>(tls->tls_index_addr) = 0;
    }
    launch->entry = entry;
    launch->stack_size = h->stack_size < 0x10000 ? 0x10000 : h->stack_size;

    // XeImageFileName names the running image.
    size_t len = strlen(bi->xbe_path);
    if (len >= sizeof g_image_name) len = sizeof g_image_name - 1;
    memcpy(g_image_name, bi->xbe_path, len);
    g_image_name[len] = 0;
    XeImageFileName.Buffer = g_image_name;
    XeImageFileName.Length = (USHORT)len;
    XeImageFileName.MaximumLength = (USHORT)sizeof g_image_name;

    return true;
}

namespace {
void XBOXAPI xbe_main(void* entry, void*) {
    xk_printf("[xe] calling XBE entry point %08x\n", (ULONG)entry);
    reinterpret_cast<void(XBOXAPI*)()>(entry)();
    xk_printf("[xe] XBE entry point returned\n");
}
}  // namespace

bool xk_start_xbe(const XkXbeLaunch& launch) {
    NTSTATUS s = xk_create_thread(nullptr, 0, launch.stack_size, launch.tls_size, nullptr,
                                  reinterpret_cast<void*>(launch.entry), nullptr, false,
                                  reinterpret_cast<void*>(xbe_main), nullptr);
    if (!XK_NT_SUCCESS(s)) xk_printf("[xe] cannot create the title's thread (%08x)\n", s);
    return XK_NT_SUCCESS(s);
}
