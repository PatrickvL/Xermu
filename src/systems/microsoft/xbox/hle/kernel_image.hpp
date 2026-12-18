#pragma once
// ---------------------------------------------------------------------------
// kernel_image.hpp — the HLE kernel image (see KIMAGE_VA in xbe_loader.hpp).
//
// Under HLE the kernel range looks occupied like on hardware: a minimal,
// well-formed xboxkrnl.exe PE image at the retail kernel's base 0x80010000.
//
//   RVA 0x0000  headers   MZ + PE headers, ImageBase 0x80010000, 3 sections
//   RVA 0x1000  .text     the HLE stubs (mov eax, ordinal; int 0x20; ret)
//   RVA 0x2000  .edata    export directory "xboxkrnl.exe", ordinal base 1,
//                         by ordinal only (like the real kernel)
//   RVA 0x3000  .data     the kernel data exports (KDATA)
//
// load_xbe() writes the stubs and the kernel data; write_kernel_image()
// adds the headers and the export directory.  watch_kernel_image() reports
// stores into the headers, code or export directory (kernel patches) once
// per function or page; the stores take effect, and a patched stub runs the
// patched code (SMC).  Stores to the data exports stay silent.
// ---------------------------------------------------------------------------

#include "cpu/executor.hpp"
#include "cpu/log.hpp"
#include "systems/microsoft/xbox/pe_loader.hpp"
#include "systems/microsoft/xbox/hle/hle_kernel.hpp"

#include <cstdint>
#include <cstring>

namespace xbe {

// Write the image's headers and export directory into RAM at KIMAGE_PA (the
// stubs and kernel data are already there, see load_xbe).
inline void write_kernel_image(uint8_t* ram) {
    if (!KIMAGE_PA) return;
    uint8_t* img = ram + KIMAGE_PA;
    memset(img, 0, KIMAGE_OFF_TEXT);
    memset(img + KIMAGE_OFF_EDATA, 0, KIMAGE_OFF_DATA - KIMAGE_OFF_EDATA);

    constexpr uint32_t PE_OFF = 0x80;
    constexpr uint16_t NUM_SECTIONS = 3;
    constexpr uint32_t TIMESTAMP = 0x3D0A4E2Bu;  // a fixed date (2002), like a build stamp

    pe::DosHeader dos {};
    dos.e_magic  = pe::DOS_MAGIC;
    dos.e_lfanew = PE_OFF;
    memcpy(img, &dos, sizeof dos);
    memcpy(img + PE_OFF, &pe::PE_SIG, 4);

    pe::CoffHeader coff {};
    coff.machine            = pe::MACHINE_I386;
    coff.number_of_sections = NUM_SECTIONS;
    coff.time_date_stamp    = TIMESTAMP;
    coff.size_of_optional   = sizeof(pe::OptionalHeader32) + 16 * 8;
    coff.characteristics    = 0x010E;  // executable, no line numbers/symbols, 32-bit
    memcpy(img + PE_OFF + 4, &coff, sizeof coff);

    // The export directory: header, function table, name.
    constexpr uint32_t NUM_FUNCTIONS = MAX_KERNEL_ORDINALS - 1;  // ordinals 1..378
    constexpr uint32_t EAT_RVA  = KIMAGE_OFF_EDATA + sizeof(pe::ExportDirectory);
    constexpr uint32_t NAME_RVA = EAT_RVA + NUM_FUNCTIONS * 4;
    constexpr char     NAME[]   = "xboxkrnl.exe";
    constexpr uint32_t EXPORT_SIZE = NAME_RVA + sizeof NAME - KIMAGE_OFF_EDATA;
    static_assert(KIMAGE_OFF_EDATA + EXPORT_SIZE <= KIMAGE_OFF_DATA, "the export directory fits .edata");

    pe::OptionalHeader32 opt {};
    opt.magic                   = pe::PE32_MAGIC;
    opt.size_of_code            = KIMAGE_OFF_EDATA - KIMAGE_OFF_TEXT;
    opt.size_of_init_data       = KIMAGE_USED - KIMAGE_OFF_EDATA;
    opt.base_of_code            = KIMAGE_OFF_TEXT;
    opt.base_of_data            = KIMAGE_OFF_EDATA;
    opt.image_base              = KIMAGE_VA;
    opt.section_alignment       = 0x1000;
    opt.file_alignment          = 0x1000;   // laid out as in memory
    opt.major_os_version        = HLE_KERNEL_VERSION.major;
    opt.minor_os_version        = HLE_KERNEL_VERSION.minor;
    opt.major_image_version     = HLE_KERNEL_VERSION.major;
    opt.minor_image_version     = HLE_KERNEL_VERSION.minor;
    opt.major_subsys_version    = HLE_KERNEL_VERSION.major;
    opt.minor_subsys_version    = HLE_KERNEL_VERSION.minor;
    opt.size_of_image           = KIMAGE_USED;
    opt.size_of_headers         = KIMAGE_OFF_TEXT;
    opt.subsystem               = 1;        // native
    opt.number_of_rva_and_sizes = 16;
    uint8_t* opt_at = img + PE_OFF + 4 + sizeof coff;
    memcpy(opt_at, &opt, sizeof opt);
    const uint32_t export_dir[2] = { KIMAGE_OFF_EDATA, EXPORT_SIZE };  // data directory 0
    memcpy(opt_at + sizeof opt, export_dir, sizeof export_dir);

    struct Section { const char* name; uint32_t rva, size, flags; };
    const Section sections[NUM_SECTIONS] = {
        { ".text",  KIMAGE_OFF_TEXT,  KIMAGE_OFF_EDATA - KIMAGE_OFF_TEXT,
          pe::IMAGE_SCN_CNT_CODE | pe::IMAGE_SCN_MEM_EXECUTE | pe::IMAGE_SCN_MEM_READ },
        { ".edata", KIMAGE_OFF_EDATA, KIMAGE_OFF_DATA - KIMAGE_OFF_EDATA,
          pe::IMAGE_SCN_CNT_INITIALIZED_DATA | pe::IMAGE_SCN_MEM_READ },
        { ".data",  KIMAGE_OFF_DATA,  KIMAGE_USED - KIMAGE_OFF_DATA,
          pe::IMAGE_SCN_CNT_INITIALIZED_DATA | pe::IMAGE_SCN_MEM_READ | pe::IMAGE_SCN_MEM_WRITE },
    };
    uint8_t* sec_at = opt_at + coff.size_of_optional;
    for (const Section& s : sections) {
        pe::SectionHeader h {};
        memcpy(h.name, s.name, strlen(s.name));
        h.virtual_size        = s.size;
        h.virtual_address     = s.rva;
        h.size_of_raw_data    = s.size;
        h.pointer_to_raw_data = s.rva;
        h.characteristics     = s.flags;
        memcpy(sec_at, &h, sizeof h);
        sec_at += sizeof h;
    }

    pe::ExportDirectory edir {};
    edir.time_date_stamp      = TIMESTAMP;
    edir.name_rva             = NAME_RVA;
    edir.ordinal_base         = 1;
    edir.number_of_functions  = NUM_FUNCTIONS;
    edir.address_of_functions = EAT_RVA;
    memcpy(img + KIMAGE_OFF_EDATA, &edir, sizeof edir);
    for (uint32_t ord = 1; ord <= NUM_FUNCTIONS; ++ord) {
        const uint32_t rva = kernel_export_addr(ord) - KIMAGE_VA;
        memcpy(img + EAT_RVA + (ord - 1) * 4, &rva, 4);
    }
    memcpy(img + NAME_RVA, NAME, sizeof NAME);
}

// Kernel patch detection: what has been reported (once per function, or
// per page outside the stubs).
struct KernelPatchLog {
    bool ordinal_seen[HLE_LAST_STUB + 1] = {};
    bool page_seen[KIMAGE_USED / 0x1000] = {};
};
inline KernelPatchLog g_kernel_patch_log;

inline void on_kernel_patch(Executor&, uint32_t pa, const Executor::WatchSite&, void*) {
    if (!KIMAGE_PA || pa - KIMAGE_PA >= KIMAGE_USED) return;
    const uint32_t off = pa - KIMAGE_PA, va = KIMAGE_VA + off;
    KernelPatchLog& seen = g_kernel_patch_log;
    if (pa - HLE_STUB_BASE < (HLE_LAST_STUB + 1) * HLE_STUB_SIZE) {
        const uint32_t ordinal = (pa - HLE_STUB_BASE) / HLE_STUB_SIZE;
        if (seen.ordinal_seen[ordinal]) return;
        seen.ordinal_seen[ordinal] = true;
        xlog::print(xlog::Level::warning, "[hle] kernel patch at 0x%08X (ordinal %u)\n", va, ordinal);
        return;
    }
    if (seen.page_seen[off / 0x1000]) return;
    seen.page_seen[off / 0x1000] = true;
    const char* what = off < KIMAGE_OFF_TEXT ? "headers" : off < KIMAGE_OFF_EDATA ? "code" : "export directory";
    xlog::print(xlog::Level::warning, "[hle] kernel patch at 0x%08X (%s)\n", va, what);
}

// Report stores into the image's headers, code and export directory.
inline void watch_kernel_image(Executor& exec) {
    if (!KIMAGE_PA) return;
    g_kernel_patch_log = {};
    exec.on_watched_write = on_kernel_patch;
    exec.watch_user       = nullptr;
    for (uint32_t off = 0; off < KIMAGE_OFF_DATA; off += 0x1000)
        if (!exec.watch_page(KIMAGE_PA + off))
            xlog::print(xlog::Level::warning, "[hle] cannot watch the kernel image at 0x%08X\n", KIMAGE_VA + off);
}

} // namespace xbe
