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
void xk_io_init();      // io.cpp: the kernel's symbolic links

// ---- Ke: clock, timers (clock.cpp) -----------------------------------------
void xk_clock_init();
ULONGLONG xk_interrupt_time();

// ---- Mm: physical pages, page tables, pool (mm.cpp) -------------------------
void xk_mm_init(const XkBootInfo* bi);
ULONG xk_ram_size();
ULONG xk_alloc_pages(ULONG count, ULONG lowest_pa, ULONG highest_pa, ULONG align_pages);
void xk_free_pages(ULONG pa);
bool xk_valid_system_protect(ULONG protect);
void xk_set_contiguous_protect(ULONG pa, ULONG size, ULONG protect);
ULONG xk_contiguous_protect(ULONG pa);
void xk_release_reserved_pages(ULONG pa, ULONG size);   // pages reserved at boot back to the allocator
bool xk_map_user_range(ULONG va, ULONG size);   // fresh zeroed pages, read/write
void xk_unmap_user_range(ULONG va, ULONG size); // frees the pages
bool xk_user_page_present(ULONG va);
ULONG xk_contiguous_allocation_size(ULONG pa);
ULONG xk_free_page_count();
bool xk_vm_reserve_image(ULONG base, ULONG size);   // vm.cpp
void* xk_pool_alloc(ULONG size, ULONG tag);
void xk_pool_free(void* p);

// ---- Xe: XBE loader (xbe.cpp) ----------------------------------------------
ULONG xk_export_address(ULONG ordinal);          // from our own export directory
struct XkXbeLaunch {
    ULONG entry, stack_size, tls_size;
};
bool xk_load_xbe(const XkBootInfo* bi, XkXbeLaunch* launch);   // false: no XBE handed over
bool xk_start_xbe(const XkXbeLaunch& launch);                  // the title's thread

// ---- Exports used internally ----------------------------------------------
extern "C" volatile ULONG KeTickCount;
extern "C" ULONGLONG XBOXAPI KeQueryPerformanceCounter();

