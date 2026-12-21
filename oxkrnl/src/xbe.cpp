// SPDX-License-Identifier: GPL-2.0-or-later
//
// XBE loader: maps the launch image, resolves its kernel thunks against our
// own export directory, sets up TLS for the boot thread and calls the entry
// point.
//
// The XBE comes from the loader (XkBootInfo) or, without one, from the disc
// in the DVD drive: \Device\CdRom0\default.xbe through the I/O manager
// (ATAPI + XDVDFS).  The preload sections are loaded with it; the others
// when the title calls XeLoadSection, from the same source (the image's
// pages are reserved, a section's pages committed while it is loaded).
#include <xboxkrnl/xbe.h>

#include "kernel.h"
#include "ob.h"
#include "ps.h"
#include "io/io.hpp"
#include <string.h>

extern "C" UCHAR XboxSignatureKey[16], XboxLANKey[16], XboxAlternateSignatureKeys[16][16];
extern UCHAR XboxCERTKey[16];
extern "C" UCHAR XboxEEPROMKey[16];

namespace {

// XeImageFileName's buffer.
char g_image_name[256];

// The loader's XkBootInfo.flags (XK_BOOT_TRACE).
ULONG g_boot_flags;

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

namespace {

// Where the launch image's bytes come from: the copy the loader left in RAM,
// or a file on the DVD drive.
struct XbeSource {
    const UCHAR* memory = nullptr;   // the loader's copy, or
    HANDLE file = nullptr;           // a file opened for synchronous reads
    ULONG size = 0;

    // [offset, offset + n) of the file to dst; false if it is not all there.
    bool read(ULONG offset, ULONG n, void* dst) const {
        if (offset > size || n > size - offset) return false;
        if (memory) {
            memcpy(dst, memory + offset, n);
            return true;
        }
        LARGE_INTEGER at;
        at.QuadPart = offset;
        IO_STATUS_BLOCK iosb = {};
        return XK_NT_SUCCESS(NtReadFile(file, nullptr, nullptr, nullptr, &iosb, dst, n, &at)) && iosb.Information == n;
    }
};

// A file opened for synchronous reads; its size in *size.
HANDLE open_xbe_file(const char* path, ULONG* size) {
    ANSI_STRING name = {(USHORT)strlen(path), (USHORT)(strlen(path) + 1), const_cast<char*>(path)};
    OBJECT_ATTRIBUTES attr;
    InitializeObjectAttributes(&attr, &name, OBJ_CASE_INSENSITIVE, nullptr);
    HANDLE h = nullptr;
    IO_STATUS_BLOCK iosb = {};
    constexpr ACCESS_MASK GENERIC_READ_ = 0x80000000u, SYNCHRONIZE_ = 0x00100000u;
    constexpr ULONG FILE_SHARE_READ_ = 1, FILE_SYNCHRONOUS_IO_NONALERT_ = 0x20, FILE_NON_DIRECTORY_FILE_ = 0x40;
    NTSTATUS s = NtOpenFile(&h, GENERIC_READ_ | SYNCHRONIZE_, &attr, &iosb, FILE_SHARE_READ_,
                            FILE_SYNCHRONOUS_IO_NONALERT_ | FILE_NON_DIRECTORY_FILE_);
    if (!XK_NT_SUCCESS(s)) {
        xk_printf("[xe] cannot open %s (%08x)\n", path, s);
        return nullptr;
    }
    // FILE_NETWORK_OPEN_INFORMATION (FATX answers no FileStandardInformation)
    struct { LARGE_INTEGER times[4], allocation, end_of_file; ULONG attributes, pad; } info = {};
    s = NtQueryInformationFile(h, &iosb, &info, sizeof info, FileNetworkOpenInformation);
    if (!XK_NT_SUCCESS(s) || info.end_of_file.u.HighPart) {
        NtClose(h);
        return nullptr;
    }
    *size = info.end_of_file.u.LowPart;
    return h;
}

bool load_xbe(const XbeSource& src, const char* path, XkXbeLaunch* launch);

// Where XeLoadSection reads sections from: the loader's copy (reserved for
// good), else the image's file (XeImageFileName), opened per load.
const UCHAR* g_xbe_memory;
ULONG g_xbe_memory_size;
KEVENT g_section_lock;   // synchronization event, signaled = free

ULONG page_of(ULONG va) { return va & ~(XK_PAGE_SIZE - 1); }

void add_page_refs(const XbeSectionHeader& s, int delta) {
    if (!s.head_shared_refcount_addr || !s.tail_shared_refcount_addr) return;
    *reinterpret_cast<USHORT*>(s.head_shared_refcount_addr) += (USHORT)delta;
    *reinterpret_cast<USHORT*>(s.tail_shared_refcount_addr) += (USHORT)delta;   // twice when they are one counter
}

// Commits a section's pages (those it shares with a loaded neighbour are
// there already), counts them and reads its data; the rest of it is zero.
bool map_section(const XbeSectionHeader& s, const XbeSource& src) {
    if (s.virtual_size) {
        const ULONG head = page_of(s.virtual_address), tail = page_of(s.virtual_address + s.virtual_size - 1);
        if (!xk_map_user_range(head, tail + XK_PAGE_SIZE - head)) return false;
    }
    add_page_refs(s, 1);
    ULONG n = s.raw_size < s.virtual_size ? s.raw_size : s.virtual_size;
    if (s.raw_address + n > src.size) n = s.raw_address < src.size ? src.size - s.raw_address : 0;
    if (n && !src.read(s.raw_address, n, reinterpret_cast<void*>(s.virtual_address))) n = 0;
    memset(reinterpret_cast<void*>(s.virtual_address + n), 0, s.virtual_size - n);
    return true;
}

// Takes the section's pages back, except a head or tail page a loaded
// neighbour still counts.
void unmap_section(const XbeSectionHeader& s) {
    add_page_refs(s, -1);
    if (!s.virtual_size) return;
    const ULONG head = page_of(s.virtual_address), tail = page_of(s.virtual_address + s.virtual_size - 1);
    const bool counted = s.head_shared_refcount_addr && s.tail_shared_refcount_addr;
    for (ULONG p = head; p <= tail; p += XK_PAGE_SIZE) {
        if (counted && p == head && *reinterpret_cast<USHORT*>(s.head_shared_refcount_addr)) continue;
        if (counted && p == tail && *reinterpret_cast<USHORT*>(s.tail_shared_refcount_addr)) continue;
        xk_unmap_user_range(p, XK_PAGE_SIZE);
    }
}

}  // namespace

// The first load commits and reads the section; later ones count.
extern "C" NTSTATUS XBOXAPI XeLoadSection(XbeSectionHeader* section) {
    KeWaitForSingleObject(&g_section_lock, 0, 0, 0, nullptr);
    NTSTATUS s = X_STATUS_SUCCESS;
    if (section->section_name_refcount == 0) {
        XbeSource src;
        if (g_xbe_memory) {
            src.memory = g_xbe_memory;
            src.size = g_xbe_memory_size;
        } else {
            src.file = open_xbe_file(g_image_name, &src.size);
        }
        if ((src.memory || src.file) && map_section(*section, src)) ++section->section_name_refcount;
        else s = X_STATUS_NO_MEMORY;
        if (src.file) NtClose(src.file);
    } else {
        ++section->section_name_refcount;
    }
    KeSetEvent(&g_section_lock, 0, 0);
    return s;
}
XK_EXPORT(XeLoadSection);

// The last unload takes the pages back; an unloaded section is
// STATUS_INVALID_PARAMETER (both as a console does, Xbox kernel test suite).
extern "C" NTSTATUS XBOXAPI XeUnloadSection(XbeSectionHeader* section) {
    KeWaitForSingleObject(&g_section_lock, 0, 0, 0, nullptr);
    NTSTATUS s = X_STATUS_SUCCESS;
    if (section->section_name_refcount == 0) s = X_STATUS_INVALID_PARAMETER;
    else if (--section->section_name_refcount == 0) unmap_section(*section);
    KeSetEvent(&g_section_lock, 0, 0);
    return s;
}
XK_EXPORT(XeUnloadSection);

bool xk_file_exists(const char* path) {
    ULONG size;
    HANDLE h = open_xbe_file(path, &size);
    if (h) NtClose(h);
    return h != nullptr;
}

bool load_launch_xbe(const XkBootInfo* bi, XkXbeLaunch* launch) {
    g_boot_flags = bi ? bi->flags : 0;
    KeInitializeEvent(&g_section_lock, 1, 1);
    g_xbe_memory = nullptr;
    if (bi && bi->xbe_pa && bi->xbe_size >= sizeof(XbeImageHeader)) {
        XbeSource src;
        src.memory = xk_pa_ptr<const UCHAR>(bi->xbe_pa);
        src.size = bi->xbe_size;
        g_xbe_memory = src.memory;
        g_xbe_memory_size = src.size;
        return load_xbe(src, bi->xbe_path, launch);
    }
    // No image handed over: the one named (after a quick reboot, the launch
    // path), else the disc in the DVD drive, as a cold boot does; when that
    // cannot be opened, the dashboard on the system partition (C:), as the
    // console starts it without a disc or a launch path.
    static const char dvd_xbe[] = "\\Device\\CdRom0\\default.xbe";
    const char* path = bi && bi->xbe_path[0] ? bi->xbe_path : dvd_xbe;
    XbeSource src;
    src.file = open_xbe_file(path, &src.size);
    if (!src.file && strcmp(path, XK_DASHBOARD_PATH) != 0) {
        path = XK_DASHBOARD_PATH;
        src.file = open_xbe_file(path, &src.size);
        if (src.file) xk_printf("[xe] starting the dashboard, %s\n", path);
    }
    if (!src.file) return false;
    bool ok = load_xbe(src, path, launch);
    NtClose(src.file);
    return ok;
}

bool xk_load_xbe(const XkBootInfo* bi, XkXbeLaunch* launch) {
    if (!load_launch_xbe(bi, launch)) return false;
    // The loader's code for this XBE (a trainer) runs first, then jumps to its entry.
    if (xk_pre_entry_size(bi) && launch->entry == bi->pre_entry_for) {
        launch->entry = reinterpret_cast<ULONG>(xk_pa_ptr<UCHAR>(bi->pre_entry_pa));
        xk_printf("[xe] the title starts at the loader's pre-entry code, %08x\n", launch->entry);
    }
    return true;
}

namespace {

// The keys a title's certificate names are handed out per console: each is
// HMAC-SHA1 under XboxCERTKey of the certificate's key, its first 16 bytes
// (the LAN key, the signature key and the 16 alternate signature keys at
// certificate offsets 0xB0, 0xC0 and 0xD0), as the original kernel derives
// them at load (save signatures and system link use them).  With no
// XboxCERTKey from the loader that key is zero, so they match no console.
void derive_certificate_keys(const XbeImageHeader* h) {
    if (!h->certificate_addr || !in_image(h->certificate_addr, h)) return;
    xk_derive_certificate_keys(reinterpret_cast<const UCHAR*>(h->certificate_addr));
}

// A title whose game region (certificate offset 0xA0) lacks the
// manufacturing bit runs with XboxEEPROMKey zeroed (measured on the retail
// kernel under LLE; as nboxkrnl does).  The EEPROM was decrypted at boot.
void forget_eeprom_key(const XbeImageHeader* h) {
    constexpr ULONG GAME_REGION_MANUFACTURING = 0x80000000u;
    if (!h->certificate_addr || !in_image(h->certificate_addr, h)) return;
    const ULONG region = *reinterpret_cast<const ULONG*>(h->certificate_addr + 0xA0);
    if (!(region & GAME_REGION_MANUFACTURING)) memset(XboxEEPROMKey, 0, sizeof XboxEEPROMKey);
}

}  // namespace

void xk_derive_certificate_keys(const UCHAR* cert) {
    if (*reinterpret_cast<const ULONG*>(cert) < 0x1D0) return;   // no room for the alternate keys
    UCHAR digest[20];
    auto derive = [&](const UCHAR* key, UCHAR* out) {
        XcHMAC(XboxCERTKey, 16, key, 16, nullptr, 0, digest);
        memcpy(out, digest, 16);
    };
    derive(cert + 0xB0, XboxLANKey);
    derive(cert + 0xC0, XboxSignatureKey);
    for (int i = 0; i < 16; ++i) derive(cert + 0xD0 + 16 * i, XboxAlternateSignatureKeys[i]);
}

namespace {

bool load_xbe(const XbeSource& src, const char* path, XkXbeLaunch* launch) {
    XbeImageHeader fh;
    if (!src.read(0, sizeof fh, &fh)) xk_panic("cannot read the XBE header");
    if (fh.magic != XBE_MAGIC) xk_panic("launch image is not an XBE");
    if (fh.size_of_headers > src.size || fh.size_of_headers < sizeof fh) xk_panic("XBE headers truncated");

    const ULONG base = fh.base_address;
    xk_printf("[xe] loading %s: base %08x, image %08x bytes, %u sections\n", path, base, fh.size_of_image,
              fh.num_sections);
    if (!xk_vm_reserve_image(base, fh.size_of_image) || !xk_map_user_range(base, fh.size_of_headers))
        xk_panic("cannot map the XBE");

    // Headers, then the sections, read straight to their addresses.
    if (!src.read(0, fh.size_of_headers, reinterpret_cast<void*>(base))) xk_panic("cannot read the XBE headers");
    const auto* h = reinterpret_cast<const XbeImageHeader*>(base);
    const auto* sections = reinterpret_cast<const XbeSectionHeader*>(h->section_headers_addr);
    for (ULONG i = 0; i < h->num_sections; ++i) {
        const XbeSectionHeader& s = sections[i];
        if (!in_image(s.virtual_address, h) || s.virtual_address + s.virtual_size > base + h->size_of_image) {
            xk_printf("[xe] section %u outside the image, skipped\n", i);
            continue;
        }
        if (!(s.flags & XBE_SECTION_PRELOAD)) continue;   // XeLoadSection's
        if (!map_section(s, src)) xk_panic("cannot load XBE section %u", i);
        const_cast<XbeSectionHeader&>(s).section_name_refcount = 1;
    }

    derive_certificate_keys(h);
    forget_eeprom_key(h);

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
    const bool trace = g_boot_flags & XK_BOOT_TRACE;
    if (trace) {
        xk_trace_init(g_boot_flags & XK_BOOT_TRACE_ALL);
        xk_start_thread_reports();
    }
    for (auto* t = reinterpret_cast<ULONG*>(thunks); *t; ++t) {
        if (!(*t & 0x80000000u)) continue;   // already an address
        ULONG ordinal = *t & 0x7FFFFFFFu;
        ULONG addr = xk_export_address(ordinal);
        if (addr) {
            *t = trace && xk_trace_enabled() ? xk_trace_thunk(ordinal, addr) : addr;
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
    // (XAPI maps D: to its directory.)
    size_t len = strlen(path);
    if (len >= sizeof g_image_name) len = sizeof g_image_name - 1;
    memcpy(g_image_name, path, len);
    g_image_name[len] = 0;
    XeImageFileName.Buffer = g_image_name;
    XeImageFileName.Length = (USHORT)len;
    XeImageFileName.MaximumLength = (USHORT)sizeof g_image_name;

    return true;
}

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
