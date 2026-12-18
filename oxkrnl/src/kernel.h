// SPDX-License-Identifier: GPL-2.0-or-later
//
// Internal declarations shared by the kernel's subsystems.
#pragma once

#include <stdarg.h>
#include <xboxkrnl/types.h>
#include <xboxkrnl/xboxkrnl.hpp>
#include <xboxkrnl/bootinfo.h>

#include "exports.h"

extern "C" ULONG XKCDECL DbgPrint(const char* format, ...);

using namespace xboxkrnl::status;   // X_STATUS_*
#define XK_NT_SUCCESS(s) ((LONG)(s) >= 0)

// ---- NT names -----------------------------------------------------------------------
// The NT/xboxkrnl vocabulary the object manager, the I/O manager and the file
// systems are written in (the parts of them ported from nboxkrnl keep it, so they
// stay comparable with upstream; see doc/design/oxkrnl.md for the name mapping).
using PVOID = void*;
using HANDLE = void*;
using PHANDLE = HANDLE*;
using CCHAR = char;
using PCHAR = char*;
using PUCHAR = UCHAR*;
using PBYTE = UCHAR*;
using PWCHAR = WCHAR*;
using PULONG = ULONG*;
using PLONG = LONG*;
using ULONG_PTR = ULONG;
using LONG_PTR = LONG;
using SIZE_T = ULONG;
using PSIZE_T = SIZE_T*;
using QUAD = ULONGLONG;
using BOOL = int;
using PACCESS_MASK = ACCESS_MASK*;
using PLARGE_INTEGER = LARGE_INTEGER*;
using STRING = ANSI_STRING;
using PSTRING = ANSI_STRING*;

#ifndef NULL
#define NULL nullptr
#endif
#define TRUE 1
#define FALSE 0
#define NT_SUCCESS(Status) XK_NT_SUCCESS(Status)
#define NT_WARNING(Status) ((ULONG)(Status) >> 30 == 2)
#define NT_ERROR(Status)   ((ULONG)(Status) >> 30 == 3)
#define CONTAINING_RECORD(address, type, field) \
    reinterpret_cast<type*>(reinterpret_cast<char*>(address) - __builtin_offsetof(type, field))

// NTSTATUS-typed status codes (the X_STATUS_* values of xboxkrnl.hpp).
#define STATUS_SUCCESS                  ((NTSTATUS)X_STATUS_SUCCESS)
#define STATUS_TIMEOUT                  ((NTSTATUS)X_STATUS_TIMEOUT)
#define STATUS_PENDING                  ((NTSTATUS)X_STATUS_PENDING)
#define STATUS_OBJECT_NAME_EXISTS       ((NTSTATUS)X_STATUS_OBJECT_NAME_EXISTS)
#define STATUS_BUFFER_OVERFLOW          ((NTSTATUS)X_STATUS_BUFFER_OVERFLOW)
#define STATUS_NO_MORE_FILES            ((NTSTATUS)X_STATUS_NO_MORE_FILES)
#define STATUS_NO_MORE_ENTRIES          ((NTSTATUS)X_STATUS_NO_MORE_ENTRIES)
#define STATUS_UNSUCCESSFUL             ((NTSTATUS)X_STATUS_UNSUCCESSFUL)
#define STATUS_NOT_IMPLEMENTED          ((NTSTATUS)X_STATUS_NOT_IMPLEMENTED)
#define STATUS_INVALID_INFO_CLASS       ((NTSTATUS)X_STATUS_INVALID_INFO_CLASS)
#define STATUS_INFO_LENGTH_MISMATCH     ((NTSTATUS)X_STATUS_INFO_LENGTH_MISMATCH)
#define STATUS_INVALID_HANDLE           ((NTSTATUS)X_STATUS_INVALID_HANDLE)
#define STATUS_INVALID_PARAMETER        ((NTSTATUS)X_STATUS_INVALID_PARAMETER)
#define STATUS_NO_SUCH_DEVICE           ((NTSTATUS)X_STATUS_NO_SUCH_DEVICE)
#define STATUS_NO_SUCH_FILE             ((NTSTATUS)X_STATUS_NO_SUCH_FILE)
#define STATUS_INVALID_DEVICE_REQUEST   ((NTSTATUS)X_STATUS_INVALID_DEVICE_REQUEST)
#define STATUS_END_OF_FILE              ((NTSTATUS)X_STATUS_END_OF_FILE)
#define STATUS_NO_MEDIA_IN_DEVICE       ((NTSTATUS)X_STATUS_NO_MEDIA_IN_DEVICE)
#define STATUS_UNRECOGNIZED_MEDIA       ((NTSTATUS)X_STATUS_UNRECOGNIZED_MEDIA)
#define STATUS_NONEXISTENT_SECTOR       ((NTSTATUS)X_STATUS_NONEXISTENT_SECTOR)
#define STATUS_MORE_PROCESSING_REQUIRED ((NTSTATUS)X_STATUS_MORE_PROCESSING_REQUIRED)
#define STATUS_NO_MEMORY                ((NTSTATUS)X_STATUS_NO_MEMORY)
#define STATUS_ACCESS_DENIED            ((NTSTATUS)X_STATUS_ACCESS_DENIED)
#define STATUS_BUFFER_TOO_SMALL         ((NTSTATUS)X_STATUS_BUFFER_TOO_SMALL)
#define STATUS_OBJECT_TYPE_MISMATCH     ((NTSTATUS)X_STATUS_OBJECT_TYPE_MISMATCH)
#define STATUS_DISK_CORRUPT_ERROR       ((NTSTATUS)X_STATUS_DISK_CORRUPT_ERROR)
#define STATUS_OBJECT_NAME_INVALID      ((NTSTATUS)X_STATUS_OBJECT_NAME_INVALID)
#define STATUS_OBJECT_NAME_NOT_FOUND    ((NTSTATUS)X_STATUS_OBJECT_NAME_NOT_FOUND)
#define STATUS_OBJECT_NAME_COLLISION    ((NTSTATUS)X_STATUS_OBJECT_NAME_COLLISION)
#define STATUS_OBJECT_PATH_NOT_FOUND    ((NTSTATUS)X_STATUS_OBJECT_PATH_NOT_FOUND)
#define STATUS_DEVICE_DATA_ERROR        ((NTSTATUS)X_STATUS_DEVICE_DATA_ERROR)
#define STATUS_DEVICE_NOT_READY         ((NTSTATUS)X_STATUS_DEVICE_NOT_READY)
#define STATUS_SHARING_VIOLATION        ((NTSTATUS)X_STATUS_SHARING_VIOLATION)
#define STATUS_DELETE_PENDING           ((NTSTATUS)X_STATUS_DELETE_PENDING)
#define STATUS_INSUFFICIENT_RESOURCES   ((NTSTATUS)X_STATUS_INSUFFICIENT_RESOURCES)
#define STATUS_DISK_FULL                ((NTSTATUS)X_STATUS_DISK_FULL)
#define STATUS_FILE_IS_A_DIRECTORY      ((NTSTATUS)X_STATUS_FILE_IS_A_DIRECTORY)
#define STATUS_NOT_SUPPORTED            ((NTSTATUS)X_STATUS_NOT_SUPPORTED)
#define STATUS_IO_DEVICE_ERROR          ((NTSTATUS)X_STATUS_IO_DEVICE_ERROR)
#define STATUS_DIRECTORY_NOT_EMPTY      ((NTSTATUS)X_STATUS_DIRECTORY_NOT_EMPTY)
#define STATUS_NOT_A_DIRECTORY          ((NTSTATUS)X_STATUS_NOT_A_DIRECTORY)
#define STATUS_NOT_SAME_DEVICE          ((NTSTATUS)X_STATUS_NOT_SAME_DEVICE)
#define STATUS_CANNOT_DELETE            ((NTSTATUS)X_STATUS_CANNOT_DELETE)
#define STATUS_FILE_CLOSED              ((NTSTATUS)X_STATUS_FILE_CLOSED)
#define STATUS_UNRECOGNIZED_VOLUME      ((NTSTATUS)X_STATUS_UNRECOGNIZED_VOLUME)
#define STATUS_VOLUME_DISMOUNTED        ((NTSTATUS)X_STATUS_VOLUME_DISMOUNTED)
#define STATUS_VERIFY_REQUIRED          ((NTSTATUS)X_STATUS_VERIFY_REQUIRED)

// The C structures match the shared offsets (xboxkrnl.hpp).
static_assert(sizeof(DISPATCHER_HEADER) == xboxkrnl::dispatcher_header::BYTES);
static_assert(__builtin_offsetof(DISPATCHER_HEADER, SignalState) == xboxkrnl::dispatcher_header::SIGNAL_STATE);
static_assert(__builtin_offsetof(DISPATCHER_HEADER, WaitListHead) == xboxkrnl::dispatcher_header::WAIT_LIST_HEAD);
static_assert(sizeof(KDPC) == xboxkrnl::kdpc::BYTES);
static_assert(__builtin_offsetof(KDPC, DeferredRoutine) == xboxkrnl::kdpc::DEFERRED_ROUTINE);
static_assert(__builtin_offsetof(KDPC, SystemArgument2) == xboxkrnl::kdpc::SYSTEM_ARGUMENT2);
static_assert(sizeof(KTIMER) == xboxkrnl::ktimer::BYTES);
static_assert(__builtin_offsetof(KTIMER, DueTime) == xboxkrnl::ktimer::DUE_TIME);
static_assert(__builtin_offsetof(KTIMER, TimerListEntry) == xboxkrnl::ktimer::TIMER_LIST_ENTRY);
static_assert(__builtin_offsetof(KTIMER, Dpc) == xboxkrnl::ktimer::DPC);
static_assert(__builtin_offsetof(KTIMER, Period) == xboxkrnl::ktimer::PERIOD);

#define XK_VERSION_STRING "0.2"

// ---- Memory layout ---------------------------------------------------------
constexpr ULONG XK_PAGE_SIZE      = 0x1000;
constexpr ULONG XK_CONTIGUOUS_VA  = 0x80000000u;  // RAM mirrored here (the 2BL's layout)
constexpr ULONG XK_WRITE_COMBINED_VA = 0xF0000000u;  // RAM again, write-combined (the NV2A aperture on the console)
constexpr ULONG XK_KERNEL_BASE    = 0x80010000u;  // our image base (as xboxkrnl.exe)

using PVOID_32 = ULONG;   // a guest pointer handed out as a number

inline ULONG xk_pa_to_va(ULONG pa) { return pa | XK_CONTIGUOUS_VA; }
template <class T> inline T* xk_pa_ptr(ULONG pa) { return reinterpret_cast<T*>(xk_pa_to_va(pa)); }

// ---- Port I/O and CPU helpers ---------------------------------------------
inline void outb(USHORT port, UCHAR v) { __asm__ volatile("outb %0, %1" ::"a"(v), "Nd"(port)); }
inline void outw(USHORT port, USHORT v) { __asm__ volatile("outw %0, %1" ::"a"(v), "Nd"(port)); }
inline void outl(USHORT port, ULONG v) { __asm__ volatile("outl %0, %1" ::"a"(v), "Nd"(port)); }
inline UCHAR inb(USHORT port) { UCHAR v; __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port)); return v; }
inline USHORT inw(USHORT port) { USHORT v; __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port)); return v; }
inline ULONG inl(USHORT port) { ULONG v; __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port)); return v; }
// REP INSW / OUTSW: a whole PIO data block in one instruction.
inline void insw(USHORT port, void* buf, ULONG count) {
    __asm__ volatile("cld; rep insw" : "+D"(buf), "+c"(count) : "d"(port) : "memory");
}
inline void outsw(USHORT port, const void* buf, ULONG count) {
    __asm__ volatile("cld; rep outsw" : "+S"(buf), "+c"(count) : "d"(port) : "memory");
}

inline void xk_cli() { __asm__ volatile("cli" ::: "memory"); }
inline void xk_sti() { __asm__ volatile("sti" ::: "memory"); }
inline void xk_hlt() { __asm__ volatile("hlt" ::: "memory"); }
inline ULONG xk_save_flags_cli() {
    ULONG f;
    __asm__ volatile("pushfl; popl %0; cli" : "=r"(f)::"memory");
    return f;
}
inline void xk_restore_flags(ULONG f) { __asm__ volatile("pushl %0; popfl" ::"r"(f) : "memory", "cc"); }
inline ULONG xk_read_cr2() { ULONG v; __asm__ volatile("movl %%cr2, %0" : "=r"(v)); return v; }

[[noreturn]] void xk_halt_forever();

// ---- Freestanding runtime (rt.cpp) ----------------------------------------
extern "C" void* memcpy(void* d, const void* s, size_t n);
extern "C" void* memset(void* d, int c, size_t n);
extern "C" void* memmove(void* d, const void* s, size_t n);
extern "C" int memcmp(const void* a, const void* b, size_t n);
extern "C" size_t strlen(const char* s);
int xk_vsnprintf(char* buf, size_t size, const char* fmt, va_list ap);
int xk_vsnprintf_truncating(char* buf, size_t size, const char* fmt, va_list ap);
int xk_snprintf(char* buf, size_t size, const char* fmt, ...);

// ---- Debug output (debug.cpp) ----------------------------------------------
void xk_debug_init();
const char* xk_debug_channel();
void xk_puts(const char* s);
void xk_printf(const char* fmt, ...);
[[noreturn]] void xk_panic(const char* fmt, ...);

// ---- Ki: descriptor tables, traps (ki.cpp) ---------------------------------
struct XkTrapFrame {
    ULONG edi, esi, ebp, esp_at_pusha, ebx, edx, ecx, eax;
    ULONG vector, error;
    ULONG eip, cs, eflags;
};
void xk_ki_init(ULONG boot_stack_limit, ULONG boot_stack_base);
void xk_dispatch_trap(XkTrapFrame* f);   // seh.cpp: CPU exceptions
void xk_dispatch_irq(ULONG irq);         // interrupt.cpp: PIC lines
using XkIrqHandler = void (*)();         // kernel-internal ISR (the clock)
void xk_set_irq_handler(ULONG irq, XkIrqHandler fn, KIRQL irql);

// ---- Hal: PIC, PIT (hal.cpp) -----------------------------------------------
constexpr ULONG XK_IRQ_VECTOR_BASE = 0x30;   // as the original kernel
void xk_hal_init();
void xk_pic_unmask(ULONG irq);
void xk_pic_eoi(ULONG irq);
ULONG xk_pci_read32(ULONG bus, ULONG dev, ULONG fn, ULONG reg);
void xk_pci_log_devices();
void xk_smbus_init();   // smbus.cpp: reads the EEPROM
void xk_smc_start();    // smbus.cpp: the SMC's events (IRQ 12), once threads run
ULONG xk_current_av_pack();   // smbus.cpp: the SMC's AV_PACK now
void xk_av_init();      // av.cpp: the AV pack and the video encoder (after the SMBus)
void xk_io_init();      // io.cpp: the kernel's symbolic links

// ---- Ke: clock, timers (clock.cpp) -----------------------------------------
void xk_clock_init();
ULONGLONG xk_interrupt_time();

// ---- Mm: physical pages, page tables, pool (mm.cpp) -------------------------
void xk_mm_init(const XkBootInfo* bi);
ULONG xk_ram_size();
ULONG xk_alloc_pages(ULONG count, ULONG lowest_pa, ULONG highest_pa, ULONG align_pages);
ULONG xk_free_pages(ULONG pa);   // returns the pages freed
bool xk_valid_system_protect(ULONG protect);
void xk_set_contiguous_protect(ULONG pa, ULONG size, ULONG protect);
ULONG xk_contiguous_protect(ULONG pa);
void xk_release_reserved_pages(ULONG pa, ULONG size);   // pages still reserved since boot, back to the allocator
void xk_lock_buffer_pages(ULONG va, ULONG size, bool unlock);   // MmLockUnlockBufferPages
void xk_lock_physical_page(ULONG pa, bool unlock);              // MmLockUnlockPhysicalPage
bool xk_map_user_range(ULONG va, ULONG size);   // fresh zeroed pages, read/write
void xk_unmap_user_range(ULONG va, ULONG size); // frees the pages
ULONG xk_user_pages_committed();   // pages committed by xk_map_user_range and not unmapped
bool xk_user_page_present(ULONG va);
ULONG xk_alloc_system_pages(ULONG pages, ULONG protect);   // VA in 0xD0000000-0xEFFFFFFF, guard page below; 0 if none
ULONG xk_free_system_pages(ULONG va);                        // returns the pages freed
bool xk_is_system_va(ULONG va);
void xk_derive_certificate_keys(const UCHAR* certificate);
void xk_set_disk_identity(const USHORT* identify_words);   // misc.cpp: HalDiskModelNumber/SerialNumber   // xbe.cpp: XboxLANKey, XboxSignatureKey, alternates
// Shutdown and must-complete requests (misc.cpp, io/io.cpp).
void xk_begin_shutdown();
bool xk_file_exists(const char* path);   // xbe.cpp: a file that opens for reading
// The dashboard, started when there is no launch path and no disc to boot.
#define XK_DASHBOARD_PATH "\\Device\\Harddisk0\\Partition2\\xboxdash.xbe"
extern "C" BOOLEAN XBOXAPI HalIsResetOrShutdownPending();
LONG xk_must_complete_irps();
LONG xk_wait_must_complete_irps(ULONG ms);
ULONG xk_system_page_protect(ULONG va);
void xk_set_system_protect(ULONG va, ULONG size, ULONG protect);
ULONG xk_map_system_pages(ULONG pa, ULONG pages, ULONG protect);   // system VA mapping pa.., 0 if none
ULONG xk_map_system_page_list(const PVOID* page_vas, ULONG pages);  // system VA mapping the pages under page_vas[]
ULONG xk_system_allocation_size(ULONG va);   // bytes, 0 if va does not start a system allocation
bool xk_contiguous_mapped(ULONG pa);   // the page is in use, so mapped at 0x80000000 + pa
void xk_protect_user_range(ULONG va, ULONG size, ULONG protect);   // the PTEs of committed pages
ULONG xk_contiguous_allocation_size(ULONG pa);
ULONG xk_free_page_count();
bool xk_vm_reserve_image(ULONG base, ULONG size);   // vm.cpp
// Persisted contiguous memory (MmPersistContiguousMemory) and what a quick
// reboot keeps of it: runs of pages, split where allocations start.
struct XkKeptRange {
    ULONG pa, pages;
};
void xk_persist_pages(ULONG pa, ULONG size, bool persist);
ULONG xk_allocation_start(ULONG pa);   // the first page of the allocation holding pa; ~0 if free
ULONG xk_collect_persisted(XkKeptRange* out, ULONG max);   // persisted pages still allocated
void* xk_pool_alloc(ULONG size, ULONG tag);
void xk_pool_free(void* p);

// ---- Xe: XBE loader (xbe.cpp) ----------------------------------------------
ULONG xk_export_address(ULONG ordinal);          // from our own export directory
struct XkXbeLaunch {
    ULONG entry, stack_size, tls_size;
};
bool xk_load_xbe(const XkBootInfo* bi, XkXbeLaunch* launch);   // false: no XBE handed over
bool xk_start_xbe(const XkXbeLaunch& launch);                  // the title's thread
void xk_trace_init(bool all);                        // trace.cpp: XK_BOOT_TRACE
bool xk_trace_enabled();
ULONG xk_trace_thunk(ULONG ordinal, ULONG target);   // a thunk's traced address

// ---- Quick reboot (reboot.cpp) ---------------------------------------------
[[noreturn]] void xk_quick_reboot();                  // HalReturnToFirmware(2)
bool xk_quick_reboot_pending();                       // this boot follows a quick reboot
const XkBootInfo* xk_quick_reboot_boot_info();        // its boot information, or none
ULONG xk_kept_ranges(const XkKeptRange** ranges);     // the memory it keeps (for xk_mm_init)
void xk_quick_reboot_finish();                        // LaunchDataPage and the saved frame buffer
const XkBootInfo* xk_loader_boot_info();              // main.cpp: this boot's boot information
void xk_run_shutdown_notifications();                 // misc.cpp: HalRegisterShutdownNotification's list
struct HAL_SHUTDOWN_REGISTRATION {
    void* NotificationRoutine;   // VOID (stdcall *)(HAL_SHUTDOWN_REGISTRATION*)
    LONG Priority;
    LIST_ENTRY ListEntry;
};
extern "C" VOID XBOXAPI HalRegisterShutdownNotification(HAL_SHUTDOWN_REGISTRATION* r, BOOLEAN register_it);

// ---- Exports used internally ----------------------------------------------
extern "C" void* LaunchDataPage;
extern "C" PVOID XBOXAPI AvGetSavedDataAddress();
extern "C" VOID XBOXAPI AvSetSavedDataAddress(PVOID address);
extern "C" volatile ULONG KeTickCount;
extern "C" ULONGLONG XBOXAPI KeQueryPerformanceCounter();
extern "C" ULONGLONG XBOXAPI KeQueryPerformanceFrequency();
extern "C" VOID XBOXAPI HalReturnToFirmware(ULONG routine);
extern "C" NTSTATUS XBOXAPI HalReadSMBusValue(UCHAR address, UCHAR command, BOOLEAN read_word, ULONG* value);
extern "C" NTSTATUS XBOXAPI HalWriteSMBusValue(UCHAR address, UCHAR command, BOOLEAN write_word, ULONG value);
extern "C" NTSTATUS XBOXAPI ExQueryNonVolatileSetting(ULONG index, ULONG* type, void* value, ULONG length,
                                                      ULONG* result_length);
extern "C" VOID XBOXAPI XcHMAC(const UCHAR* key, ULONG key_length, const UCHAR* data1, ULONG length1,
                               const UCHAR* data2, ULONG length2, UCHAR* digest);
extern "C" VOID XBOXAPI XcRC4Key(UCHAR* key_state, ULONG key_length, UCHAR* key);
extern "C" VOID XBOXAPI XcRC4Crypt(UCHAR* key_state, ULONG length, UCHAR* data);
extern "C" VOID XBOXAPI XcKeyTable(ULONG cipher, PUCHAR key_table, PUCHAR key);
extern "C" VOID XBOXAPI XcBlockCrypt(ULONG cipher, PUCHAR output, PUCHAR input, PUCHAR key_table, ULONG op);
extern "C" VOID XBOXAPI XcBlockCryptCBC(ULONG cipher, ULONG input_length, PUCHAR output, PUCHAR input, PUCHAR key_table,
                                        ULONG op, PUCHAR feedback);
extern "C" ULONG XBOXAPI XcModExp(PULONG result, PULONG base, PULONG exponent, PULONG modulus, ULONG modulus_length);
extern "C" ULONG XBOXAPI XcVerifyPKCS1Signature(PUCHAR signature, PUCHAR public_key, PUCHAR digest);
extern "C" ULONG XBOXAPI XcPKEncPublic(PUCHAR public_key, PUCHAR input, PUCHAR output);
extern "C" ULONG XBOXAPI XcPKDecPrivate(PUCHAR private_key, PUCHAR input, PUCHAR output);
extern "C" ULONG XBOXAPI XcPKGetKeyLen(PUCHAR public_key);
extern "C" ULONG_PTR XBOXAPI MmGetPhysicalAddress(PVOID base_address);
extern "C" PVOID XBOXAPI MmClaimGpuInstanceMemory(SIZE_T bytes, PSIZE_T padding);

