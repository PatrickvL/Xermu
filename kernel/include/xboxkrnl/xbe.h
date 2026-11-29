// SPDX-License-Identifier: GPL-3.0-or-later
//
// XBE (Xbox executable) image layout.  Fixed-size fields only, so the same
// structures describe guest memory from the guest kernel and from host code.
#pragma once

#include <stdint.h>

#define XBE_MAGIC 0x48454258u   // "XBEH"

// Entry point and kernel thunk address are XORed with one of these.
#define XBE_XOR_EP_RETAIL 0xA8FC57ABu
#define XBE_XOR_EP_DEBUG  0x94859D4Bu
#define XBE_XOR_KT_RETAIL 0x5B6D40B6u
#define XBE_XOR_KT_DEBUG  0xEFB1F152u

// XbeSectionHeader.flags
#define XBE_SECTION_WRITABLE   0x1u
#define XBE_SECTION_PRELOAD    0x2u
#define XBE_SECTION_EXECUTABLE 0x4u

#pragma pack(push, 1)

typedef struct XbeImageHeader {
    uint32_t magic;                     // 0x000
    uint8_t  signature[256];            // 0x004
    uint32_t base_address;              // 0x104
    uint32_t size_of_headers;           // 0x108
    uint32_t size_of_image;             // 0x10C
    uint32_t size_of_image_header;      // 0x110
    uint32_t timedate;                  // 0x114
    uint32_t certificate_addr;          // 0x118
    uint32_t num_sections;              // 0x11C
    uint32_t section_headers_addr;      // 0x120
    uint32_t init_flags;                // 0x124
    uint32_t entry_point;               // 0x128 (XORed)
    uint32_t tls_addr;                  // 0x12C
    uint32_t stack_size;                // 0x130
    uint32_t pe_heap_reserve;           // 0x134
    uint32_t pe_heap_commit;            // 0x138
    uint32_t pe_base_address;           // 0x13C
    uint32_t pe_size_of_image;          // 0x140
    uint32_t pe_checksum;               // 0x144
    uint32_t pe_timedate;               // 0x148
    uint32_t debug_pathname_addr;       // 0x14C
    uint32_t debug_filename_addr;       // 0x150
    uint32_t debug_unicode_fname_addr;  // 0x154
    uint32_t kernel_thunk_addr;         // 0x158 (XORed)
    uint32_t non_kernel_import_dir;     // 0x15C
    uint32_t num_library_versions;      // 0x160
    uint32_t library_versions_addr;     // 0x164
    uint32_t kernel_library_version;    // 0x168
    uint32_t xapi_library_version;      // 0x16C
    uint32_t logo_bitmap_addr;          // 0x170
    uint32_t logo_bitmap_size;          // 0x174
} XbeImageHeader;

typedef struct XbeSectionHeader {
    uint32_t flags;
    uint32_t virtual_address;
    uint32_t virtual_size;
    uint32_t raw_address;
    uint32_t raw_size;
    uint32_t section_name_addr;
    uint32_t section_name_refcount;
    uint32_t head_shared_refcount_addr;
    uint32_t tail_shared_refcount_addr;
    uint8_t  section_digest[20];
} XbeSectionHeader;

typedef struct XbeTlsDirectory {
    uint32_t raw_data_start;
    uint32_t raw_data_end;
    uint32_t tls_index_addr;
    uint32_t tls_callback_addr;
    uint32_t size_of_zero_fill;
    uint32_t characteristics;
} XbeTlsDirectory;

#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(XbeImageHeader) == 0x178, "XbeImageHeader layout");
static_assert(sizeof(XbeSectionHeader) == 0x38, "XbeSectionHeader layout");
#endif
