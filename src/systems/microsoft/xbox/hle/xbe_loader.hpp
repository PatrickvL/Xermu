#pragma once
// ---------------------------------------------------------------------------
// xbe_loader.hpp â€” Xbox Executable (.xbe) file loader.
//
// Parses the XBE header, loads sections into guest RAM, decodes the XOR-
// encoded entry point, and resolves the kernel thunk table to HLE stubs.
// ---------------------------------------------------------------------------

#include "cpu/executor.hpp"
#include "cpu/log.hpp"
#include "ucs2.hpp"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

namespace xbe {

// ============================= XBE Structures ==============================

#pragma pack(push, 1)

struct ImageHeader {
    uint32_t magic;                     // 0x000: 'XBEH' = 0x48454258
    uint8_t  signature[256];            // 0x004: RSA-2048 digital signature
    uint32_t base_address;              // 0x104: load address (usually 0x10000)
    uint32_t size_of_headers;           // 0x108: bytes for all headers
    uint32_t size_of_image;             // 0x10C: total image size
    uint32_t size_of_image_header;      // 0x110: this struct's size (>= 0x178)
    uint32_t timedate;                  // 0x114: UNIX timestamp
    uint32_t certificate_addr;          // 0x118: VA of certificate
    uint32_t num_sections;              // 0x11C: number of section headers
    uint32_t section_headers_addr;      // 0x120: VA of section header array
    uint32_t init_flags;                // 0x124: initialization flags
    uint32_t entry_point;               // 0x128: XOR-encoded entry point
    uint32_t tls_addr;                  // 0x12C: VA of TLS directory
    uint32_t stack_size;                // 0x130: stack reserve
    uint32_t pe_heap_reserve;           // 0x134
    uint32_t pe_heap_commit;            // 0x138
    uint32_t pe_base_address;           // 0x13C
    uint32_t pe_size_of_image;          // 0x140
    uint32_t pe_checksum;               // 0x144
    uint32_t pe_timedate;               // 0x148
    uint32_t debug_pathname_addr;       // 0x14C
    uint32_t debug_filename_addr;       // 0x150
    uint32_t debug_unicode_fname_addr;  // 0x154
    uint32_t kernel_thunk_addr;         // 0x158: XOR-encoded kernel thunk VA
    uint32_t non_kernel_import_dir;     // 0x15C
    uint32_t num_library_versions;      // 0x160
    uint32_t library_versions_addr;     // 0x164
    uint32_t kernel_library_version;    // 0x168
    uint32_t xapi_library_version;      // 0x16C
    uint32_t logo_bitmap_addr;          // 0x170
    uint32_t logo_bitmap_size;          // 0x174
};

struct SectionHeader {
    uint32_t flags;                     // 0x00: section flags
    uint32_t virtual_address;           // 0x04: VA to load at
    uint32_t virtual_size;              // 0x08: size in memory
    uint32_t raw_address;               // 0x0C: file offset
    uint32_t raw_size;                  // 0x10: size in file
    uint32_t section_name_addr;         // 0x14: VA of name string
    uint32_t section_name_refcount;     // 0x18
    uint32_t head_shared_refcount_addr; // 0x1C
    uint32_t tail_shared_refcount_addr; // 0x20
    uint8_t  section_digest[20];        // 0x24: SHA-1 hash
};

struct Certificate {
    uint32_t size;                      // 0x00: struct size
    uint32_t timedate;                  // 0x04: UNIX timestamp
    uint32_t title_id;                  // 0x08: title ID
    uint16_t title_name[40];            // 0x0C: wide-char title (null-terminated)
    uint8_t  alt_title_ids[64];         // 0x5C: alternate title IDs
    uint32_t allowed_media;             // 0x9C: allowed media types
    uint32_t game_region;               // 0xA0: game region
    uint32_t game_ratings;              // 0xA4: game ratings
    uint32_t disk_number;               // 0xA8: disk number
    uint32_t version;                   // 0xAC: version
    uint8_t  lan_key[16];               // 0xB0: LAN key
    uint8_t  signature_key[16];         // 0xC0: signature key
    uint8_t  alt_signature_keys[256];   // 0xD0: alternate signature keys
};

struct TlsDirectory {
    uint32_t raw_data_start;
    uint32_t raw_data_end;
    uint32_t tls_index_addr;
    uint32_t tls_callback_addr;
    uint32_t size_of_zero_fill;
    uint32_t characteristics;
};

#pragma pack(pop)

static constexpr uint32_t XBE_MAGIC = 0x48454258u; // "XBEH"


// XOR keys for entry point / kernel thunk decoding
static constexpr uint32_t XOR_EP_DEBUG  = 0x94859D4Bu;
static constexpr uint32_t XOR_EP_RETAIL = 0xA8FC57ABu;
static constexpr uint32_t XOR_KT_DEBUG  = 0xEFB1F152u;
static constexpr uint32_t XOR_KT_RETAIL = 0x5B6D40B6u;

// Section flags
static constexpr uint32_t SECTION_WRITABLE   = 0x00000001;
static constexpr uint32_t SECTION_PRELOAD    = 0x00000002;
static constexpr uint32_t SECTION_EXECUTABLE = 0x00000004;

// ============================= Kernel HLE ==================================
// Stub kernel exports: each ordinal maps to a small thunk in guest RAM that
// triggers a privileged trap (INT 0x20) followed by the ordinal number.
// The executor interprets INT 0x20 as an HLE kernel call.

static constexpr uint32_t MAX_KERNEL_ORDINALS = 379;  // ordinals 1..378
// Pseudo-ordinal past the kernel's: its stub ends a host-initiated call into
// guest code (ISR, DPC) without the 0xFFFFFFFF sentinel's state dump.
static constexpr uint32_t HLE_CALLBACK_RETURN = MAX_KERNEL_ORDINALS;
// Pseudo-ordinals of structured exception handling (hle_seh.hpp): a
// handler's return to the dispatcher (a stub of its own that keeps EAX: PUSH
// EAX; MOV EAX, ordinal; INT 0x20), the guards around handler calls, and a
// thread stopped by an exception nothing handled.
static constexpr uint32_t HLE_SEH_RETURN        = MAX_KERNEL_ORDINALS + 1;
static constexpr uint32_t HLE_SEH_NESTED        = MAX_KERNEL_ORDINALS + 2;
static constexpr uint32_t HLE_SEH_NESTED_UNWIND = MAX_KERNEL_ORDINALS + 3;
static constexpr uint32_t HLE_THREAD_PARKED     = MAX_KERNEL_ORDINALS + 4;
// Pseudo-ordinals of the driver interface (hle_io.hpp): a completion
// routine's and a dispatch routine's return (stubs that keep EAX), and the
// wait of a synchronous request.
static constexpr uint32_t HLE_IO_COMPLETION_RETURN = MAX_KERNEL_ORDINALS + 5;
static constexpr uint32_t HLE_IO_SYNC_RETURN       = MAX_KERNEL_ORDINALS + 6;
static constexpr uint32_t HLE_IO_SYNC_WAIT         = MAX_KERNEL_ORDINALS + 7;
// A DPC that KeInsertQueueDpc ran at once returned (hle_kernel.hpp).
static constexpr uint32_t HLE_DPC_RETURN           = MAX_KERNEL_ORDINALS + 8;
// KfLowerIrql (native code) lowered the IRQL below a pending interrupt
// (KDATA HleIrqlPending), and a KeSynchronizeExecution routine returned
// (a stub that keeps EAX): hle_kernel.hpp.
static constexpr uint32_t HLE_IRQL_LOWERED         = MAX_KERNEL_ORDINALS + 9;
static constexpr uint32_t HLE_SYNC_RETURN          = MAX_KERNEL_ORDINALS + 10;
// A kernel APC's kernel or normal routine returned (hle_kernel.hpp).
static constexpr uint32_t HLE_APC_RETURN           = MAX_KERNEL_ORDINALS + 11;
// The thread notify routines (PsSetCreateThreadNotifyRoutine) a thread
// creation called returned: [ESP] = the creation's status (hle_kernel.hpp).
static constexpr uint32_t HLE_NOTIFY_RETURN        = MAX_KERNEL_ORDINALS + 12;
// The shutdown notification routines (HalInitiateShutdown) returned.
static constexpr uint32_t HLE_SHUTDOWN_RETURN      = MAX_KERNEL_ORDINALS + 13;
static constexpr uint32_t HLE_LAST_STUB            = HLE_SHUTDOWN_RETURN;
// Stubs that keep the routine's EAX on the stack: PUSH EAX; MOV EAX, ord; INT 0x20.
inline constexpr bool hle_stub_keeps_eax(uint32_t ord) {
    return ord == HLE_SEH_RETURN || ord == HLE_IO_COMPLETION_RETURN || ord == HLE_IO_SYNC_RETURN ||
           ord == HLE_SYNC_RETURN ||
           ord == 265;   // RtlCaptureContext captures the caller's EAX
}
static constexpr uint8_t  HLE_INT_VECTOR      = 0x20; // INT 20h = HLE trap

// Each HLE stub is 8 bytes:   MOV EAX, ordinal (5 bytes) + INT 0x20 (2 bytes) + RET (1 byte)
static constexpr uint32_t HLE_STUB_SIZE  = 8;
// After the stubs: the x86 routines of the native exports (the IRQL
// functions, write_hle_stubs), whose stubs jump there.
static constexpr uint32_t HLE_NATIVE_OFF   = ((HLE_LAST_STUB + 1) * HLE_STUB_SIZE + 15u) & ~15u;
static constexpr uint32_t HLE_NATIVE_SIZE  = 0x100;
static constexpr uint32_t HLE_STUBS_BYTES  = HLE_NATIVE_OFF + HLE_NATIVE_SIZE;
// The KPCR's Irql byte (fs:[0x24]): this kernel keeps the current IRQL there.
static constexpr uint32_t KPCR_IRQL = 0x24;

// RAM (physical) addresses of the HLE stubs and kernel data exports.
// load_xbe() places them in the HLE kernel image (below), or else above the
// XBE image.  The defaults are only used by tests that don't load a full XBE.
inline uint32_t HLE_STUB_BASE  = 0x00080000u;
inline uint32_t KDATA_BASE     = 0x00081000u;

// ============================ HLE kernel image ==============================
// Under HLE the kernel range looks occupied like on hardware: a small
// synthesized xboxkrnl.exe PE image (headers, export directory, the HLE
// stubs as its code and the kernel data exports as its data) lives in RAM
// reserved at the top of RAM, and the unpaged contiguous view shows it at
// the retail kernel's base (Executor::set_unpaged_overlay).  Thunks then
// point into the kernel range, the export directory can be inspected, and
// stores into its code or headers are detected (kernel_image.hpp).
static constexpr uint32_t KIMAGE_VA        = 0x80010000u;  // xboxkrnl.exe ImageBase
static constexpr uint32_t KIMAGE_SIZE      = 0x10000u;     // RAM reserved and mapped (64 KB granule)
static constexpr uint32_t KIMAGE_OFF_TEXT  = 0x1000u;      // .text:  the HLE stubs
static constexpr uint32_t KIMAGE_OFF_EDATA = 0x2000u;      // .edata: the export directory
static constexpr uint32_t KIMAGE_OFF_DATA  = 0x3000u;      // .data:  the kernel data exports
static constexpr uint32_t KIMAGE_USED      = 0x4000u;      // SizeOfImage

// The kernel version the HLE kernel reports (XboxKrnlVersion, the image's
// version fields): a late retail kernel.
struct KernelVersion { uint16_t major, minor, build, qfe; };
static constexpr KernelVersion HLE_KERNEL_VERSION = { 1, 0, 5838, 1 };
// The build XboxKrnlVersion reports in this run: the title's era when the
// board choice set one (choose_board), else HLE_KERNEL_VERSION's.
inline uint16_t hle_kernel_build = HLE_KERNEL_VERSION.build;

// Where the image goes in RAM: its top KIMAGE_SIZE bytes.
inline uint32_t kernel_image_pa(uint32_t ram_size) { return ram_size - KIMAGE_SIZE; }

// RAM address of the HLE kernel image (0: none, the stubs and kernel data
// follow the XBE image and are used at their RAM addresses).
inline uint32_t KIMAGE_PA = 0;

// The address guest code uses for RAM address `pa` of the HLE kernel
// (stubs, kernel data): in the kernel range when there is a kernel image.
inline uint32_t hle_guest_addr(uint32_t pa) {
    if (KIMAGE_PA && pa - KIMAGE_PA < KIMAGE_SIZE) return pa - KIMAGE_PA + KIMAGE_VA;
    return pa;
}
// The other way: the RAM address of an HLE kernel address guest code holds
// (an import such as PsThreadObjectType: in the kernel range when there is
// a kernel image), for comparing with KDATA_BASE + offset.
inline uint32_t hle_ram_addr(uint32_t va) {
    if (KIMAGE_PA && va - KIMAGE_VA < KIMAGE_SIZE) return va - KIMAGE_VA + KIMAGE_PA;
    return va;
}

// Kernel data area layout (offsets from KDATA_BASE)
// The area is 0x1000 bytes (4KB page) to hold all data exports.
static constexpr uint32_t KDATA_SIZE                         = 0x1000;
static constexpr uint32_t KDATA_OFF_KeTickCount              = 0x000; // DWORD
static constexpr uint32_t KDATA_OFF_XboxHardwareInfo         = 0x004; // 8 bytes
static constexpr uint32_t KDATA_OFF_XboxKrnlVersion          = 0x00C; // 8 bytes
static constexpr uint32_t KDATA_OFF_LaunchDataPage           = 0x014; // DWORD ptr
static constexpr uint32_t KDATA_OFF_XeImageFileName          = 0x018; // ANSI_STRING
static constexpr uint32_t KDATA_OFF_XeImageFileNameBuf       = 0x020; // 64 bytes
static constexpr uint32_t KDATA_OFF_HalDiskCachePartCount    = 0x060; // DWORD
static constexpr uint32_t KDATA_OFF_HalDiskModelNumber       = 0x064; // ANSI_STRING
static constexpr uint32_t KDATA_OFF_HalDiskModelNumberBuf    = 0x06C; // 40 bytes
static constexpr uint32_t KDATA_OFF_HalDiskSerialNumber      = 0x094; // ANSI_STRING
static constexpr uint32_t KDATA_OFF_HalDiskSerialNumberBuf   = 0x09C; // 20 bytes
static constexpr uint32_t KDATA_OFF_KdDebuggerEnabled        = 0x0B0; // BOOLEAN
static constexpr uint32_t KDATA_OFF_KdDebuggerNotPresent     = 0x0B1; // BOOLEAN
static constexpr uint32_t KDATA_OFF_KeInterruptTime          = 0x0B4; // 12 bytes
static constexpr uint32_t KDATA_OFF_KeSystemTime             = 0x0C0; // 12 bytes
static constexpr uint32_t KDATA_OFF_KeTimeIncrement          = 0x0CC; // DWORD
static constexpr uint32_t KDATA_OFF_KiBugCheckData           = 0x0D0; // 20 bytes
static constexpr uint32_t KDATA_OFF_HalBootSMCVideoMode      = 0x0E4; // DWORD
static constexpr uint32_t KDATA_OFF_IdexChannelObject        = 0x0E8; // 128 bytes
static constexpr uint32_t KDATA_OFF_MmGlobalData             = 0x168; // 32 bytes
static constexpr uint32_t KDATA_OFF_ExEventObjectType        = 0x188; // 32 bytes
static constexpr uint32_t KDATA_OFF_ExMutantObjectType       = 0x1A8; // 32 bytes
static constexpr uint32_t KDATA_OFF_ExSemaphoreObjectType    = 0x1C8; // 32 bytes
static constexpr uint32_t KDATA_OFF_ExTimerObjectType        = 0x1E8; // 32 bytes
static constexpr uint32_t KDATA_OFF_IoCompletionObjectType   = 0x208; // 32 bytes
static constexpr uint32_t KDATA_OFF_IoDeviceObjectType       = 0x228; // 32 bytes
static constexpr uint32_t KDATA_OFF_IoFileObjectType         = 0x248; // 32 bytes
static constexpr uint32_t KDATA_OFF_ObDirectoryObjectType    = 0x268; // 32 bytes
static constexpr uint32_t KDATA_OFF_ObpObjectHandleTable     = 0x288; // 32 bytes
static constexpr uint32_t KDATA_OFF_ObSymbolicLinkObjectType = 0x2A8; // 32 bytes
static constexpr uint32_t KDATA_OFF_PsThreadObjectType       = 0x2C8; // 32 bytes
static constexpr uint32_t KDATA_OFF_XboxEEPROMKey            = 0x2E8; // 16 bytes
static constexpr uint32_t KDATA_OFF_XboxHDKey                = 0x2F8; // 16 bytes
static constexpr uint32_t KDATA_OFF_XboxSignatureKey         = 0x308; // 16 bytes
static constexpr uint32_t KDATA_OFF_XboxLANKey               = 0x318; // 16 bytes
static constexpr uint32_t KDATA_OFF_XboxAltSigKeys           = 0x328; // 256 bytes
static constexpr uint32_t KDATA_OFF_XePublicKeyData          = 0x428; // 284 bytes
// Not an export: the event the object types without a dispatcher header
// name as their DefaultObject (ObpDefaultObject).
static constexpr uint32_t KDATA_OFF_ObpDefaultObject         = 0x548; // 16 bytes
// Not an export: the interrupts pending at an IRQL that masked them, one bit
// per IRQL (the HAL's software IRR: APC 1, DISPATCH 2, a device interrupt
// at its IRQL).  KfLowerIrql traps to HLE_IRQL_LOWERED when it unmasks one.
static constexpr uint32_t KDATA_OFF_HleIrqlPending           = 0x558; // DWORD
// Not an export: the title's KPROCESS (KTHREAD ApcState.Process):
// ReadyListHead, ThreadListHead, StackCount, ThreadQuantum, BasePriority (0x18).
static constexpr uint32_t KDATA_OFF_KProcess                 = 0x560; // 0x20 bytes
static constexpr uint32_t KDATA_OFF_HalShutdownList          = 0x580; // LIST_ENTRY (HalRegisterShutdownNotification)

// Convenience accessors (use current KDATA_BASE)
inline uint32_t KDATA_KeTickCount()              { return KDATA_BASE + KDATA_OFF_KeTickCount; }
inline uint32_t KDATA_XboxHardwareInfo()         { return KDATA_BASE + KDATA_OFF_XboxHardwareInfo; }
inline uint32_t KDATA_XboxKrnlVersion()          { return KDATA_BASE + KDATA_OFF_XboxKrnlVersion; }
inline uint32_t KDATA_LaunchDataPage()           { return KDATA_BASE + KDATA_OFF_LaunchDataPage; }
inline uint32_t KDATA_XeImageFileName()          { return KDATA_BASE + KDATA_OFF_XeImageFileName; }
inline uint32_t KDATA_XeImageFileNameBuf()       { return KDATA_BASE + KDATA_OFF_XeImageFileNameBuf; }
inline uint32_t KDATA_HalDiskCachePartCount()    { return KDATA_BASE + KDATA_OFF_HalDiskCachePartCount; }
inline uint32_t KDATA_HalDiskModelNumber()       { return KDATA_BASE + KDATA_OFF_HalDiskModelNumber; }
inline uint32_t KDATA_HalDiskModelNumberBuf()    { return KDATA_BASE + KDATA_OFF_HalDiskModelNumberBuf; }
inline uint32_t KDATA_HalDiskSerialNumber()      { return KDATA_BASE + KDATA_OFF_HalDiskSerialNumber; }
inline uint32_t KDATA_HalDiskSerialNumberBuf()   { return KDATA_BASE + KDATA_OFF_HalDiskSerialNumberBuf; }
inline uint32_t KDATA_KdDebuggerEnabled()        { return KDATA_BASE + KDATA_OFF_KdDebuggerEnabled; }
inline uint32_t KDATA_KdDebuggerNotPresent()     { return KDATA_BASE + KDATA_OFF_KdDebuggerNotPresent; }
inline uint32_t KDATA_KeInterruptTime()          { return KDATA_BASE + KDATA_OFF_KeInterruptTime; }
inline uint32_t KDATA_KeSystemTime()             { return KDATA_BASE + KDATA_OFF_KeSystemTime; }
inline uint32_t KDATA_KeTimeIncrement()          { return KDATA_BASE + KDATA_OFF_KeTimeIncrement; }
inline uint32_t KDATA_KiBugCheckData()           { return KDATA_BASE + KDATA_OFF_KiBugCheckData; }
inline uint32_t KDATA_HalBootSMCVideoMode()      { return KDATA_BASE + KDATA_OFF_HalBootSMCVideoMode; }
inline uint32_t KDATA_IdexChannelObject()        { return KDATA_BASE + KDATA_OFF_IdexChannelObject; }
inline uint32_t KDATA_MmGlobalData()             { return KDATA_BASE + KDATA_OFF_MmGlobalData; }
inline uint32_t KDATA_ExEventObjectType()        { return KDATA_BASE + KDATA_OFF_ExEventObjectType; }
inline uint32_t KDATA_ExMutantObjectType()       { return KDATA_BASE + KDATA_OFF_ExMutantObjectType; }
inline uint32_t KDATA_ExSemaphoreObjectType()    { return KDATA_BASE + KDATA_OFF_ExSemaphoreObjectType; }
inline uint32_t KDATA_ExTimerObjectType()        { return KDATA_BASE + KDATA_OFF_ExTimerObjectType; }
inline uint32_t KDATA_IoCompletionObjectType()   { return KDATA_BASE + KDATA_OFF_IoCompletionObjectType; }
inline uint32_t KDATA_IoDeviceObjectType()       { return KDATA_BASE + KDATA_OFF_IoDeviceObjectType; }
inline uint32_t KDATA_IoFileObjectType()         { return KDATA_BASE + KDATA_OFF_IoFileObjectType; }
inline uint32_t KDATA_ObDirectoryObjectType()    { return KDATA_BASE + KDATA_OFF_ObDirectoryObjectType; }
inline uint32_t KDATA_ObpObjectHandleTable()     { return KDATA_BASE + KDATA_OFF_ObpObjectHandleTable; }
inline uint32_t KDATA_ObSymbolicLinkObjectType() { return KDATA_BASE + KDATA_OFF_ObSymbolicLinkObjectType; }
inline uint32_t KDATA_PsThreadObjectType()       { return KDATA_BASE + KDATA_OFF_PsThreadObjectType; }
inline uint32_t KDATA_XboxEEPROMKey()            { return KDATA_BASE + KDATA_OFF_XboxEEPROMKey; }
inline uint32_t KDATA_XboxHDKey()                { return KDATA_BASE + KDATA_OFF_XboxHDKey; }
inline uint32_t KDATA_XboxSignatureKey()         { return KDATA_BASE + KDATA_OFF_XboxSignatureKey; }
inline uint32_t KDATA_XboxLANKey()               { return KDATA_BASE + KDATA_OFF_XboxLANKey; }
inline uint32_t KDATA_XboxAltSigKeys()           { return KDATA_BASE + KDATA_OFF_XboxAltSigKeys; }
inline uint32_t KDATA_XePublicKeyData()          { return KDATA_BASE + KDATA_OFF_XePublicKeyData; }
inline uint32_t KDATA_ObpDefaultObject()         { return KDATA_BASE + KDATA_OFF_ObpDefaultObject; }
inline uint32_t KDATA_HleIrqlPending()           { return KDATA_BASE + KDATA_OFF_HleIrqlPending; }
inline uint32_t KDATA_KProcess()                 { return KDATA_BASE + KDATA_OFF_KProcess; }
inline uint32_t KDATA_HalShutdownList()          { return KDATA_BASE + KDATA_OFF_HalShutdownList; }

// Forward declarations (defined after KernelOrdinal enum below)
inline uint32_t kernel_data_addr(uint32_t ordinal);
inline void init_kernel_data(uint8_t* ram);

// Write kernel HLE stub table into guest RAM at HLE_STUB_BASE.
// Returns the VA of stub for a given ordinal: HLE_STUB_BASE + ordinal * HLE_STUB_SIZE.
inline void write_hle_stubs(uint8_t* ram) {
    for (uint32_t ord = 0; ord <= HLE_LAST_STUB; ++ord) {
        uint8_t* stub = ram + HLE_STUB_BASE + ord * HLE_STUB_SIZE;
        if (hle_stub_keeps_eax(ord)) {     // keeps the routine's EAX on the stack
            stub[0] = 0x50;                // PUSH EAX
            stub[1] = 0xB8;                // MOV EAX, imm32
            memcpy(stub + 2, &ord, 4);
            stub[6] = 0xCD;                // INT imm8
            stub[7] = HLE_INT_VECTOR;
            continue;
        }
        stub[0] = 0xB8;                    // MOV EAX, imm32
        memcpy(stub + 1, &ord, 4);         // ordinal
        stub[5] = 0xCD;                    // INT imm8
        stub[6] = HLE_INT_VECTOR;          // 0x20
        stub[7] = 0xC3;                    // RET
    }
    // The IRQL functions are x86 code, as on a console: titles call them
    // in pairs around every lock, thousands of times a frame (XInputGetState
    // polled in a loop), and they run inside the caller's trace instead of
    // leaving the JIT for the HLE handler.  The current IRQL is the KPCR's
    // Irql byte (fs:[0x24]; each thread has a KPCR of its own here, so it
    // is kept per thread, as a thread switch keeps it on a console).
    // KfLowerIrql traps to HLE_IRQL_LOWERED only when the new IRQL unmasks a
    // pending interrupt (KDATA HleIrqlPending, one bit per IRQL).  Their
    // stubs jump to the routines after the stubs.  SYNCH_LEVEL is 28, as
    // nboxkrnl and Cxbx-Reloaded have it (the exact level is not measured).
    // (default_hle_handler keeps their cases.)
    const uint32_t pending = hle_guest_addr(KDATA_BASE + KDATA_OFF_HleIrqlPending);
    std::vector<uint8_t> code;
    auto emit = [&](std::initializer_list<uint8_t> b) { code.insert(code.end(), b); };
    auto emit32 = [&](uint32_t v) { for (int k = 0; k < 4; ++k) code.push_back((uint8_t)(v >> (8 * k))); };
    auto get_irql = [&] { emit({0x64, 0x0F, 0xB6, 0x05, KPCR_IRQL, 0, 0, 0}); };      // MOVZX EAX, BYTE FS:[24h]
    auto set_irql = [&](uint8_t v) { emit({0x64, 0xC6, 0x05, KPCR_IRQL, 0, 0, 0, v}); };  // MOV BYTE FS:[24h], v
    struct Entry { uint32_t ord, off; };
    std::vector<Entry> entries;
    auto start = [&](uint32_t ord) { entries.push_back({ord, (uint32_t)code.size()}); };
    emit({0xC3});                                                          // a RET first (hle_native_ret_addr)
    start(103); get_irql(); emit({0xC3});                                  // KeGetCurrentIrql()
    start(129); get_irql(); set_irql(2); emit({0xC3});                     // KeRaiseIrqlToDpcLevel()
    start(130); get_irql(); set_irql(28); emit({0xC3});                    // KeRaiseIrqlToSynchLevel()
    start(160); get_irql(); emit({0x64, 0x88, 0x0D, KPCR_IRQL, 0, 0, 0, 0xC3});   // KfRaiseIrql(CL): MOV FS:[24h], CL
    // KfLowerIrql(CL), and KiUnlockDispatcherDatabase(CL) (one CPU: it
    // only lowers the IRQL): MOV FS:[24h], CL; MOV EAX, [pending];
    // SHR EAX, CL; SHR EAX, 1; JNZ trap; RET; trap: MOV EAX, HLE_IRQL_LOWERED; INT 20h; RET
    start(161); emit({0x64, 0x88, 0x0D, KPCR_IRQL, 0, 0, 0, 0xA1}); emit32(pending);
    emit({0xD3, 0xE8, 0xD1, 0xE8, 0x75, 0x01, 0xC3, 0xB8}); emit32(HLE_IRQL_LOWERED);
    emit({0xCD, HLE_INT_VECTOR, 0xC3});
    entries.push_back({163, entries.back().off});
    // RtlEnterCriticalSection / RtlLeaveCriticalSection: as the kernel's,
    // x86 code (WMV decoders call them around every packet, millions of
    // times a second).  The layout is the one the HLE handler keeps (its
    // cases stay for the rest): LockCount (+0x10, -1 when free),
    // RecursionCount (+0x14), OwningThread (+0x18, the KPCR's current
    // thread).  Each step is one instruction, so a thread switch between
    // them leaves a state the others handle.  An enter that finds another
    // owner traps to the HLE's (it counts itself in and waits on the event);
    // the last leave with a thread waiting sets the event (KeSetEvent).
    auto rel_to = [&](uint32_t stub_off) {   // CALL rel32's operand, the call's 5 bytes just emitted
        emit32(stub_off - (HLE_NATIVE_OFF + (uint32_t)code.size() + 4));
    };
    constexpr uint8_t KPCR_THREAD = 0x28;
    auto get_thread = [&] { emit({0x64, 0xA1, KPCR_THREAD, 0, 0, 0}); };   // MOV EAX, FS:[28h]
    start(277);
    emit({0x8B, 0x4C, 0x24, 0x04,                          // MOV ECX, [ESP+4]
          0x83, 0xC8, 0xFF, 0x31, 0xD2,                    // OR EAX, -1; XOR EDX, EDX
          0xF0, 0x0F, 0xB1, 0x51, 0x10,                    // LOCK CMPXCHG [ECX+10h], EDX: free -> 0
          0x75, 0x13});                                    // JNZ busy
    get_thread();
    emit({0x89, 0x41, 0x18,                                // MOV [ECX+18h], EAX
          0xC7, 0x41, 0x14, 1, 0, 0, 0,                    // MOV DWORD [ECX+14h], 1
          0xC2, 0x04, 0x00});                              // RET 4
    get_thread();                                          // busy:
    emit({0x39, 0x41, 0x18, 0x75, 0x09,                    // CMP [ECX+18h], EAX; JNZ trap
          0xFF, 0x41, 0x10, 0xFF, 0x41, 0x14,              // INC [ECX+10h]; INC [ECX+14h]
          0xC2, 0x04, 0x00,                                // RET 4
          0xB8, 0x15, 0x01, 0x00, 0x00, 0xCD, HLE_INT_VECTOR, 0xC3});  // trap: MOV EAX, 277; INT 20h; RET
    start(294);
    emit({0x8B, 0x4C, 0x24, 0x04,                          // MOV ECX, [ESP+4]
          0xFF, 0x49, 0x14, 0x75, 0x1C,                    // DEC [ECX+14h]; JNZ rec
          0xC7, 0x41, 0x18, 0, 0, 0, 0,                    // MOV DWORD [ECX+18h], 0
          0xFF, 0x49, 0x10, 0x7D, 0x03,                    // DEC [ECX+10h]; JGE waiters
          0xC2, 0x04, 0x00,                                // RET 4
          0x6A, 0x00, 0x6A, 0x01, 0x51,                    // waiters: PUSH 0; PUSH 1; PUSH ECX
          0xE8});                                          // CALL KeSetEvent
    rel_to(145 * HLE_STUB_SIZE);
    emit({0xC2, 0x04, 0x00,                                // RET 4
          0xFF, 0x49, 0x10, 0xC2, 0x04, 0x00});            // rec: DEC [ECX+10h]; RET 4
    // KeQuerySystemTime(PLARGE_INTEGER): as the kernel's, a copy of
    // KeSystemTime, which the device clock refreshes once a millisecond
    // (hw_put_kernel_time; WMV decoders call it millions of times a
    // second).  High1Time, LowPart, then High2Time until both highs agree.
    const uint32_t systime = hle_guest_addr(KDATA_BASE + KDATA_OFF_KeSystemTime);
    start(128);
    emit({0x8B, 0x0D}); emit32(systime + 4);              // again: MOV ECX, [High1Time]
    emit({0xA1}); emit32(systime);                         // MOV EAX, [LowPart]
    emit({0x3B, 0x0D}); emit32(systime + 8);              // CMP ECX, [High2Time]
    emit({0x75, 0xED,                                      // JNZ again
          0x8B, 0x54, 0x24, 0x04,                          // MOV EDX, [ESP+4]
          0x89, 0x02, 0x89, 0x4A, 0x04,                    // MOV [EDX], EAX; MOV [EDX+4], ECX
          0xC2, 0x04, 0x00});                              // RET 4
    if (code.size() > HLE_NATIVE_SIZE) std::abort();
    uint8_t* native = ram + HLE_STUB_BASE + HLE_NATIVE_OFF;
    memset(native, 0xCC, HLE_NATIVE_SIZE);
    memcpy(native, code.data(), code.size());
    for (const Entry& e : entries) {
        uint8_t* stub = ram + HLE_STUB_BASE + e.ord * HLE_STUB_SIZE;
        const uint32_t rel = (HLE_NATIVE_OFF + e.off) - (e.ord * HLE_STUB_SIZE + 5);
        memset(stub, 0xCC, HLE_STUB_SIZE);   // INT3 after the jump
        stub[0] = 0xE9;                      // JMP rel32
        memcpy(stub + 1, &rel, 4);
    }
}

// Guest address of a RET in the kernel image (the first native byte).
inline uint32_t hle_native_ret_addr() { return hle_guest_addr(HLE_STUB_BASE + HLE_NATIVE_OFF); }

// Guest address of the stub for `ordinal` (what EIP is in it).
inline uint32_t hle_stub_addr(uint32_t ordinal) {
    return hle_guest_addr(HLE_STUB_BASE + ordinal * HLE_STUB_SIZE);
}

// Guest address a kernel import of `ordinal` resolves to: the data of a
// data export, else the function's stub.
inline uint32_t kernel_export_addr(uint32_t ordinal) {
    const uint32_t data = kernel_data_addr(ordinal);
    return data ? hle_guest_addr(data) : hle_stub_addr(ordinal);
}

// Place the HLE stubs and kernel data exports, and write them: in the HLE
// kernel image at RAM `kernel_image_pa` (whose headers write_kernel_image()
// adds), or with 0 for none, above the XBE image ending at `image_end`.
inline void install_hle_kernel(uint8_t* ram, uint32_t ram_size, uint32_t kernel_image_pa, uint32_t image_end) {
    static_assert(HLE_STUBS_BYTES <= KIMAGE_OFF_EDATA - KIMAGE_OFF_TEXT,
                  "the HLE stubs fit the kernel image's .text");
    static_assert(KDATA_SIZE <= KIMAGE_USED - KIMAGE_OFF_DATA, "KDATA fits the kernel image's .data");
    KIMAGE_PA = kernel_image_pa;
    uint32_t stubs_needed = HLE_STUBS_BYTES;                     // ~3 KB
    uint32_t hle_base = (image_end + 0xFFFu) & ~0xFFFu;         // page-align
    if (KIMAGE_PA) {
        HLE_STUB_BASE = KIMAGE_PA + KIMAGE_OFF_TEXT;
        KDATA_BASE    = KIMAGE_PA + KIMAGE_OFF_DATA;
    } else if (hle_base + stubs_needed + 0x1000 < ram_size) {
        HLE_STUB_BASE = hle_base;
        KDATA_BASE    = (hle_base + stubs_needed + 0xFFFu) & ~0xFFFu;
    }
    xlog::print(xlog::Level::info, "[xbe] HLE stubs at 0x%08X  KDATA at 0x%08X\n",
                hle_guest_addr(HLE_STUB_BASE), hle_guest_addr(KDATA_BASE));
    write_hle_stubs(ram);
    init_kernel_data(ram);
}

// ============================= XBE Loader ==================================

struct XbeInfo {
    uint32_t entry_point;       // decoded entry point VA
    uint32_t base_address;      // image base
    uint32_t image_size;        // from header (size_of_image)
    uint32_t stack_size;        // from header
    uint32_t kernel_thunk_va;   // decoded kernel thunk VA
    uint32_t num_sections;
    uint32_t tls_addr;          // VA of TLS directory (0 if none)
    uint32_t init_flags;        // XBE header initialization flags (XBE_INIT_*)
    uint32_t hle_stub_base;     // where HLE stubs were placed (RAM address)
    uint32_t kdata_base;        // where kernel data exports were placed (RAM address)
    bool     valid;
    std::string title;          // software title from certificate (UTF-8)
    uint32_t title_id = 0;      // title ID from certificate (0: none)
};

// Decode an XOR-encoded value. Try retail key first, fall back to debug.
inline uint32_t decode_xor(uint32_t encoded, uint32_t retail_key, uint32_t debug_key,
                           uint32_t base, uint32_t image_end) {
    uint32_t val = encoded ^ retail_key;
    if (val >= base && val < image_end) return val;
    val = encoded ^ debug_key;
    if (val >= base && val < image_end) return val;
    // Fallback: return retail decode
    return encoded ^ retail_key;
}

// The decoded entry point of an XBE file (0 if it is too short).
inline uint32_t xbe_entry_point(const uint8_t* file_data, size_t file_size) {
    if (file_size < sizeof(ImageHeader)) return 0;
    ImageHeader h;
    memcpy(&h, file_data, sizeof h);
    return decode_xor(h.entry_point, XOR_EP_RETAIL, XOR_EP_DEBUG, h.base_address, h.base_address + h.size_of_image);
}

// Load an XBE file into guest RAM and resolve kernel imports.
// `file_data` points to the entire .xbe file contents, `file_size` is its length.
// `ram` is the guest RAM pointer (`ram_size` bytes).
// `kernel_image_pa`: RAM of the HLE kernel image to put the stubs and kernel
// data in (see KIMAGE_VA; the caller maps it and writes its headers), 0 for
// none.
// Returns XbeInfo with decoded entry point and metadata.
inline XbeInfo load_xbe(uint8_t* ram, uint32_t ram_size, const uint8_t* file_data, size_t file_size,
                        uint32_t kernel_image_pa = 0) {
    XbeInfo info {};

    // Validate minimum size
    if (file_size < sizeof(ImageHeader)) {
        xlog::print(xlog::Level::error, "[xbe] File too small (%zu bytes)\n", file_size);
        return info;
    }

    const auto* hdr = reinterpret_cast<const ImageHeader*>(file_data);

    // Check magic
    if (hdr->magic != XBE_MAGIC) {
        xlog::print(xlog::Level::error, "[xbe] Bad magic: 0x%08X (expected 0x%08X)\n",
                hdr->magic, XBE_MAGIC);
        return info;
    }

    uint32_t base = hdr->base_address;
    uint32_t image_end = base + hdr->size_of_image;

    xlog::print(xlog::Level::info, "[xbe] Base=0x%08X  ImageSize=0x%08X  Sections=%u\n",
           base, hdr->size_of_image, hdr->num_sections);

    // Decode entry point
    info.entry_point = decode_xor(hdr->entry_point,
                                   XOR_EP_RETAIL, XOR_EP_DEBUG,
                                   base, image_end);
    // Decode kernel thunk address
    info.kernel_thunk_va = decode_xor(hdr->kernel_thunk_addr,
                                       XOR_KT_RETAIL, XOR_KT_DEBUG,
                                       base, image_end);
    info.base_address  = base;
    info.image_size    = hdr->size_of_image;
    info.stack_size    = hdr->stack_size;
    info.num_sections  = hdr->num_sections;
    info.tls_addr      = hdr->tls_addr;
    info.init_flags    = hdr->init_flags;

    // Extract title from certificate (if present)
    if (hdr->certificate_addr) {
        uint32_t cert_off = hdr->certificate_addr - base;
        if (cert_off + sizeof(Certificate) <= file_size) {
            const auto* cert = reinterpret_cast<const Certificate*>(file_data + cert_off);
            info.title = ucs2_to_utf8(cert->title_name, 40);
            info.title_id = cert->title_id;
        }
    }

    xlog::print(xlog::Level::info, "[xbe] EntryPoint=0x%08X  KernelThunk=0x%08X  TLS=0x%08X\n",
           info.entry_point, info.kernel_thunk_va, info.tls_addr);

    // Copy headers into guest RAM at base address
    if (base + hdr->size_of_headers > ram_size) {
        xlog::print(xlog::Level::error, "[xbe] Headers don't fit in RAM\n");
        return info;
    }
    uint32_t hdr_copy = hdr->size_of_headers;
    if (hdr_copy > file_size) hdr_copy = (uint32_t)file_size;
    memcpy(ram + base, file_data, hdr_copy);

    // Load sections
    uint32_t sec_hdr_offset = hdr->section_headers_addr - base;
    if (sec_hdr_offset + hdr->num_sections * sizeof(SectionHeader) > file_size) {
        xlog::print(xlog::Level::error, "[xbe] Section headers out of bounds\n");
        return info;
    }

    const auto* sections = reinterpret_cast<const SectionHeader*>(
        file_data + sec_hdr_offset);

    for (uint32_t i = 0; i < hdr->num_sections; ++i) {
        const auto& sec = sections[i];
        uint32_t va   = sec.virtual_address;
        uint32_t vsz  = sec.virtual_size;
        uint32_t roff = sec.raw_address;
        uint32_t rsz  = sec.raw_size;

        // Bounds check: section must fit in guest RAM
        if (va + vsz > ram_size) {
            xlog::print(xlog::Level::error, "[xbe] Section %u: VA 0x%08X+0x%08X exceeds RAM\n",
                    i, va, vsz);
            continue;
        }

        // Zero-fill entire virtual range first
        memset(ram + va, 0, vsz);

        // Copy raw data from file
        uint32_t copy_size = rsz;
        if (roff + copy_size > file_size) {
            xlog::print(xlog::Level::error, "[xbe] Section %u: raw data truncated\n", i);
            copy_size = (uint32_t)(file_size > roff ? file_size - roff : 0);
        }
        if (copy_size > vsz) copy_size = vsz;
        if (copy_size > 0) {
            memcpy(ram + va, file_data + roff, copy_size);
        }

        xlog::print(xlog::Level::info, "[xbe] Section %u: VA=0x%08X  VSize=0x%08X  RawOff=0x%08X  RawSz=0x%08X  Flags=0x%X\n",
               i, va, vsz, roff, rsz, sec.flags);

        // A preloaded section counts as loaded once, as the kernel's loader
        // leaves it (XeLoadSection), in the header copy at `base`: its
        // reference count and its head and tail page counts.
        if (sec.flags & SECTION_PRELOAD) {
            const uint32_t hdr_at = hdr->section_headers_addr + i * (uint32_t)sizeof(SectionHeader);
            if (hdr_at + sizeof(SectionHeader) <= ram_size) {
                uint32_t one = 1;
                memcpy(ram + hdr_at + 0x18, &one, 4);
            }
            for (uint32_t at : { sec.head_shared_refcount_addr, sec.tail_shared_refcount_addr }) {
                if (at < base || at + 2 > ram_size) continue;
                uint16_t c;
                memcpy(&c, ram + at, 2);
                ++c;
                memcpy(ram + at, &c, 2);
            }
        }
    }

    install_hle_kernel(ram, ram_size, kernel_image_pa, image_end);
    info.hle_stub_base = HLE_STUB_BASE;
    info.kdata_base    = KDATA_BASE;

    // Resolve kernel thunk table
    uint32_t thunk_offset = info.kernel_thunk_va;
    if (thunk_offset + 4 <= ram_size) {
        uint32_t resolved = 0;
        for (uint32_t off = thunk_offset; off + 4 <= ram_size; off += 4) {
            uint32_t entry;
            memcpy(&entry, ram + off, 4);
            if (entry == 0) break; // end of table

            if (entry & 0x80000000u) {
                uint32_t ordinal = entry & 0x7FFFFFFFu;
                // Data exports get the address of the actual data;
                // function exports get the address of the HLE stub.
                uint32_t resolved_va = kernel_export_addr(ordinal);
                memcpy(ram + off, &resolved_va, 4);
                ++resolved;
            }
        }
        xlog::print(xlog::Level::info, "[xbe] Resolved %u kernel thunk entries\n", resolved);
    }

    // Handle TLS directory
    if (info.tls_addr != 0 && info.tls_addr + sizeof(TlsDirectory) <= ram_size) {
        TlsDirectory tls;
        memcpy(&tls, ram + info.tls_addr, sizeof(tls));
        xlog::print(xlog::Level::info, "[xbe] TLS: data=[0x%08X..0x%08X] index=0x%08X callbacks=0x%08X\n",
               tls.raw_data_start, tls.raw_data_end,
               tls.tls_index_addr, tls.tls_callback_addr);

        // Write TLS index = 0 (single-threaded for now)
        if (tls.tls_index_addr >= base && tls.tls_index_addr + 4 <= ram_size) {
            uint32_t zero = 0;
            memcpy(ram + tls.tls_index_addr, &zero, 4);
        }
    }

    info.valid = true;
    return info;
}

// Read just the software title from an XBE file on disk.
// Useful when load_xbe isn't called (e.g. nboxkrnl mode).
inline std::string read_xbe_title(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return {};

    ImageHeader hdr;
    if (fread(&hdr, 1, sizeof(hdr), f) != sizeof(hdr) || hdr.magic != XBE_MAGIC) {
        fclose(f);
        return {};
    }

    if (!hdr.certificate_addr) { fclose(f); return {}; }

    uint32_t cert_off = hdr.certificate_addr - hdr.base_address;
    if (fseek(f, (long)cert_off, SEEK_SET) != 0) { fclose(f); return {}; }

    Certificate cert;
    if (fread(&cert, 1, sizeof(cert), f) != sizeof(cert)) { fclose(f); return {}; }
    fclose(f);

    return ucs2_to_utf8(cert.title_name, 40);
}


} // namespace xbe
