// SPDX-License-Identifier: GPL-3.0-or-later
//
// Basic Xbox kernel types.  Freestanding: needs only <stdint.h>/<stddef.h>.
//
// This header is shared: the guest kernel (kernel/) and host-side code (an
// HLE kernel, tools) may both include it.  Structures that describe guest
// memory use XK_GUEST_PTR(T) for their pointer fields, which is T* when
// compiled for the guest (i386) and a 32-bit integer everywhere else, so the
// layout is the guest's on a 64-bit host too.
#pragma once

#include <stddef.h>
#include <stdint.h>

#if defined(__i386__) || defined(_M_IX86)
#define XK_GUEST 1
#define XK_GUEST_PTR(T) T*
#define XBOXAPI  __stdcall
#define FASTCALL __fastcall
#define XKCDECL  __cdecl
#else
#define XK_GUEST 0
#define XK_GUEST_PTR(T) uint32_t
#define XBOXAPI
#define FASTCALL
#define XKCDECL
#endif

#ifdef __cplusplus
#define XK_EXTERN_C extern "C"
#define XK_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define XK_EXTERN_C
#define XK_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

typedef void     VOID;
typedef uint8_t  UCHAR, BYTE, BOOLEAN, KIRQL;
typedef char     CHAR;
typedef int16_t  SHORT, CSHORT;
typedef uint16_t USHORT, WORD, WCHAR;
typedef int32_t  LONG, NTSTATUS, KPRIORITY;
typedef uint32_t ULONG, DWORD, SIZE_T_32, ACCESS_MASK;
typedef int64_t  LONGLONG;
typedef uint64_t ULONGLONG;
typedef uint32_t PHYSICAL_ADDRESS_32;

typedef union _LARGE_INTEGER {
    struct { ULONG LowPart; LONG HighPart; } u;
    LONGLONG QuadPart;
} LARGE_INTEGER;

typedef union _ULARGE_INTEGER {
    struct { ULONG LowPart; ULONG HighPart; } u;
    ULONGLONG QuadPart;
} ULARGE_INTEGER;

typedef struct _LIST_ENTRY {
    XK_GUEST_PTR(struct _LIST_ENTRY) Flink;
    XK_GUEST_PTR(struct _LIST_ENTRY) Blink;
} LIST_ENTRY;

// Time as the clock interrupt updates it: readers retry until High1Time
// and High2Time agree.
typedef struct _KSYSTEM_TIME {
    ULONG LowTime;
    LONG  High1Time;
    LONG  High2Time;
} KSYSTEM_TIME;

typedef struct _DISPATCHER_HEADER {
    UCHAR Type;
    UCHAR Absolute;
    UCHAR Size;
    UCHAR Inserted;
    LONG  SignalState;
    LIST_ENTRY WaitListHead;
} DISPATCHER_HEADER;

typedef struct _KDPC {
    CSHORT  Type;
    BOOLEAN Inserted;
    UCHAR   Padding;
    LIST_ENTRY DpcListEntry;
    XK_GUEST_PTR(void) DeferredRoutine;
    XK_GUEST_PTR(void) DeferredContext;
    XK_GUEST_PTR(void) SystemArgument1;
    XK_GUEST_PTR(void) SystemArgument2;
} KDPC;

typedef struct _KTIMER {
    DISPATCHER_HEADER Header;
    ULARGE_INTEGER    DueTime;
    LIST_ENTRY        TimerListEntry;
    XK_GUEST_PTR(KDPC) Dpc;
    LONG              Period;
} KTIMER;

typedef struct _XBOX_KRNL_VERSION {
    USHORT Major, Minor, Build, Qfe;
} XBOX_KRNL_VERSION;

typedef struct _XBOX_HARDWARE_INFO {
    ULONG Flags;
    UCHAR GpuRevision;
    UCHAR McpRevision;
    UCHAR Unknown3;
    UCHAR Unknown4;
} XBOX_HARDWARE_INFO;

typedef struct _ANSI_STRING {
    USHORT Length;
    USHORT MaximumLength;
    XK_GUEST_PTR(CHAR) Buffer;
} ANSI_STRING;

// Dispatcher object types (DISPATCHER_HEADER.Type).
enum {
    XK_EventNotificationObject    = 0,
    XK_EventSynchronizationObject = 1,
    XK_MutantObject               = 2,
    XK_ProcessObject              = 3,
    XK_QueueObject                = 4,
    XK_SemaphoreObject            = 5,
    XK_ThreadObject               = 6,
    XK_TimerNotificationObject    = 8,
    XK_TimerSynchronizationObject = 9,
    XK_DpcObject                  = 19,
};

XK_STATIC_ASSERT(sizeof(LIST_ENTRY) == 8, "LIST_ENTRY layout");
XK_STATIC_ASSERT(sizeof(DISPATCHER_HEADER) == 0x10, "DISPATCHER_HEADER layout");
XK_STATIC_ASSERT(sizeof(KDPC) == 0x1C, "KDPC layout");
XK_STATIC_ASSERT(sizeof(KTIMER) == 0x28, "KTIMER layout");
