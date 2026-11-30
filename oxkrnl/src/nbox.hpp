// SPDX-License-Identifier: GPL-2.0-or-later
//
// The names nboxkrnl's sources use, mapped onto this kernel's, so files
// ported from nboxkrnl (see NOTICE) compile with few changes: they include
// this header instead of nboxkrnl's types.hpp, ke.hpp, ex.hpp, rtl.hpp,
// nt.hpp and ps.hpp.
#pragma once

#include "ke.h"

// ---- types.hpp ------------------------------------------------------------------
using PVOID = void*;
using HANDLE = void*;
using PHANDLE = HANDLE*;
using CHAR = char;
using PCHAR = char*;
using PUCHAR = UCHAR*;
using PULONG = ULONG*;
using PLONG = LONG*;
using ULONG_PTR = ULONG;
using LONG_PTR = LONG;
using SIZE_T = ULONG;
using QUAD = ULONGLONG;
using STRING = ANSI_STRING;
using PSTRING = ANSI_STRING*;
using PKEVENT = KEVENT*;
using PETHREAD = XkThread*;
using PKTHREAD = XkThread*;
using KPROCESSOR_MODE = CHAR;

#ifndef NULL
#define NULL nullptr
#endif
#define TRUE 1
#define FALSE 0
#define EXPORTNUM(n)
#define DLLEXPORT
#define CDECL XKCDECL
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define CONTAINING_RECORD(address, type, field) XK_CONTAINING(address, type, field)

#define STATUS_SUCCESS ((NTSTATUS)X_STATUS_SUCCESS)
#define STATUS_TIMEOUT ((NTSTATUS)X_STATUS_TIMEOUT)
#define STATUS_PENDING ((NTSTATUS)X_STATUS_PENDING)
#define STATUS_BUFFER_OVERFLOW ((NTSTATUS)X_STATUS_BUFFER_OVERFLOW)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)X_STATUS_UNSUCCESSFUL)
#define STATUS_NOT_IMPLEMENTED ((NTSTATUS)X_STATUS_NOT_IMPLEMENTED)
#define STATUS_INVALID_HANDLE ((NTSTATUS)X_STATUS_INVALID_HANDLE)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)X_STATUS_INVALID_PARAMETER)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)X_STATUS_INVALID_DEVICE_REQUEST)
#define STATUS_END_OF_FILE ((NTSTATUS)X_STATUS_END_OF_FILE)
#define STATUS_NO_MEMORY ((NTSTATUS)X_STATUS_NO_MEMORY)
#define STATUS_ACCESS_DENIED ((NTSTATUS)X_STATUS_ACCESS_DENIED)
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)X_STATUS_BUFFER_TOO_SMALL)
#define STATUS_OBJECT_TYPE_MISMATCH ((NTSTATUS)X_STATUS_OBJECT_TYPE_MISMATCH)
#define STATUS_OBJECT_NAME_INVALID ((NTSTATUS)X_STATUS_OBJECT_NAME_INVALID)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)X_STATUS_OBJECT_NAME_NOT_FOUND)
#define STATUS_OBJECT_NAME_COLLISION ((NTSTATUS)X_STATUS_OBJECT_NAME_COLLISION)
#define STATUS_OBJECT_NAME_EXISTS ((NTSTATUS)0x40000000)
#define STATUS_OBJECT_PATH_NOT_FOUND ((NTSTATUS)X_STATUS_OBJECT_PATH_NOT_FOUND)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)X_STATUS_INSUFFICIENT_RESOURCES)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)X_STATUS_NOT_SUPPORTED)

// ---- ke.hpp ---------------------------------------------------------------------
enum { NotificationEvent = 0, SynchronizationEvent = 1 };
enum { Executive = 0, UserRequest = 6, WrExecutive = 7 };
enum { KernelMode = 0, UserMode = 1 };

#define INITIALIZE_GLOBAL_KEVENT(Event, Type, State)                    \
    KEVENT Event = {{Type, FALSE, sizeof(KEVENT) / sizeof(LONG), FALSE, \
                     State,                                             \
                     {&Event.Header.WaitListHead, &Event.Header.WaitListHead}}}

#define UNREACHABLE_CODE_REACHED 10
[[noreturn]] inline void KeBugCheckLogEip(ULONG code) {
    xk_panic("bug check %u at %08x", code, (ULONG)__builtin_return_address(0));
}
#define RIP_UNIMPLEMENTED() xk_panic("unimplemented: %s", __func__)

extern "C" XkThread* XBOXAPI KeGetCurrentThread();
extern "C" KIRQL XBOXAPI KeRaiseIrqlToDpcLevel();

using PLARGE_INTEGER = LARGE_INTEGER*;

// ---- ex.hpp, rtl.hpp, nt.hpp --------------------------------------------------------
extern "C" LONG FASTCALL InterlockedIncrement(volatile LONG* addend);
extern "C" LONG FASTCALL InterlockedDecrement(volatile LONG* addend);
extern "C" void* XBOXAPI ExAllocatePoolWithTag(ULONG bytes, ULONG tag);
extern "C" VOID XBOXAPI ExFreePool(void* p);
extern "C" BOOLEAN XBOXAPI RtlEqualString(const ANSI_STRING* a, const ANSI_STRING* b, BOOLEAN case_insensitive);
extern "C" NTSTATUS XBOXAPI NtClose(HANDLE handle);
struct OBJECT_ATTRIBUTES;
extern "C" NTSTATUS XBOXAPI NtCreateDirectoryObject(PHANDLE handle, OBJECT_ATTRIBUTES* attributes);
extern "C" NTSTATUS XBOXAPI NtWaitForSingleObjectEx(HANDLE handle, KPROCESSOR_MODE mode, BOOLEAN alertable,
                                                    PLARGE_INTEGER timeout);
extern "C" NTSTATUS XBOXAPI NtWaitForSingleObject(HANDLE handle, BOOLEAN alertable, PLARGE_INTEGER timeout);
extern "C" NTSTATUS XBOXAPI NtOpenSymbolicLinkObject(PHANDLE handle, OBJECT_ATTRIBUTES* attributes);
extern "C" NTSTATUS XBOXAPI NtQuerySymbolicLinkObject(HANDLE handle, PSTRING target, PULONG returned_length);

// ---- More nboxkrnl name mappings, for the ported I/O manager and drivers --------
// (io/, nt/file.cpp, fatx and the ATA HDD driver).

using CCHAR = char;
using BOOL = int;
using PBYTE = UCHAR*;
using PWCHAR = WCHAR*;
using PLIST_ENTRY = LIST_ENTRY*;
using DWORD_PTR = ULONG;
using PKDPC = KDPC*;
using PKAPC = KAPC*;
using PKEVENT = KEVENT*;
using PKSEMAPHORE = KSEMAPHORE*;

struct UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWCHAR Buffer;
};
using PUNICODE_STRING = UNICODE_STRING*;

struct KDEVICE_QUEUE {
    CSHORT Type;
    UCHAR Size;
    BOOLEAN Busy;
    LIST_ENTRY DeviceListHead;
};
using PKDEVICE_QUEUE = KDEVICE_QUEUE*;

struct KDEVICE_QUEUE_ENTRY {
    LIST_ENTRY DeviceListEntry;
    ULONG SortKey;
    BOOLEAN Inserted;
};
using PKDEVICE_QUEUE_ENTRY = KDEVICE_QUEUE_ENTRY*;

// APC routine pointer types (our KAPC lives in ke.h).
using PKNORMAL_ROUTINE = VOID(XBOXAPI*)(PVOID NormalContext, PVOID SystemArgument1, PVOID SystemArgument2);
using PKKERNEL_ROUTINE = VOID(XBOXAPI*)(PKAPC Apc, PKNORMAL_ROUTINE* NormalRoutine, PVOID* NormalContext,
                                        PVOID* SystemArgument1, PVOID* SystemArgument2);
using PKRUNDOWN_ROUTINE = VOID(XBOXAPI*)(PKAPC Apc);

// NT doubly linked list helpers, on top of ke.h's list_* primitives.
inline VOID InitializeListHead(PLIST_ENTRY Head) { list_init(Head); }
inline BOOLEAN IsListEmpty(const LIST_ENTRY* Head) { return list_empty(Head); }
inline VOID InsertTailList(PLIST_ENTRY Head, PLIST_ENTRY Entry) { list_insert_tail(Head, Entry); }
inline VOID InsertHeadList(PLIST_ENTRY Head, PLIST_ENTRY Entry) { list_insert_head(Head, Entry); }
inline BOOLEAN RemoveEntryList(PLIST_ENTRY Entry) {
    BOOLEAN empty = (Entry->Flink == Entry->Blink);
    list_remove(Entry);
    return empty;
}
inline PLIST_ENTRY RemoveHeadList(PLIST_ENTRY Head) { return list_remove_head(Head); }

static inline UCHAR bit_scan_forward(ULONG* Index, ULONG Mask) {
    if (Mask == 0) return 0;
    *Index = (ULONG)__builtin_ctz(Mask);
    return 1;
}

#define NT_WARNING(Status) ((ULONG)(Status) >> 30 == 2)
#define NT_ERROR(Status)   ((ULONG)(Status) >> 30 == 3)

#define PAGE_SHIFT 12
#define PAGE_SIZE  (1u << PAGE_SHIFT)
#define PAGE_MASK  (PAGE_SIZE - 1)
#define BYTE_OFFSET(Va) ((ULONG)((ULONG_PTR)(Va) & (PAGE_SIZE - 1)))

#define PRIORITY_BOOST_IO 0
constexpr CSHORT DeviceQueueObject = 20;   // KOBJECTS

#define MULTIPLE_IRP_COMPLETE_REQUESTS 0x44

// RIP = unrecoverable kernel error, like nboxkrnl's; we panic.
#define RIP_API_MSG(Msg) xk_panic("RIP %s: %s", __func__, Msg)
#define RIP_API_FMT(Msg, ...) xk_panic("RIP %s: " Msg, __func__, __VA_ARGS__)

// Status codes used by the I/O stack that are not in xboxkrnl.hpp.
#define STATUS_MORE_PROCESSING_REQUIRED ((NTSTATUS)0xC0000016)
#define STATUS_SHARING_VIOLATION        ((NTSTATUS)0xC0000043)
#define STATUS_NO_SUCH_DEVICE           ((NTSTATUS)0xC000000E)
#define STATUS_UNRECOGNIZED_VOLUME      ((NTSTATUS)0xC000014F)
#define STATUS_VOLUME_DISMOUNTED        ((NTSTATUS)0xC000026E)
#define STATUS_DELETE_PENDING           ((NTSTATUS)0xC0000056)
#define STATUS_CANNOT_DELETE            ((NTSTATUS)0xC0000121)
#define STATUS_FILE_CLOSED              ((NTSTATUS)0xC0000128)
#define STATUS_IO_DEVICE_ERROR          ((NTSTATUS)0xC0000185)
#define STATUS_DISK_FULL                ((NTSTATUS)X_STATUS_DISK_FULL)
#define STATUS_FILE_IS_A_DIRECTORY      ((NTSTATUS)X_STATUS_FILE_IS_A_DIRECTORY)
#define STATUS_NOT_A_DIRECTORY          ((NTSTATUS)X_STATUS_NOT_A_DIRECTORY)
#define STATUS_INVALID_INFO_CLASS       ((NTSTATUS)X_STATUS_INVALID_INFO_CLASS)
#define STATUS_INFO_LENGTH_MISMATCH     ((NTSTATUS)X_STATUS_INFO_LENGTH_MISMATCH)
#define STATUS_NO_MORE_FILES            ((NTSTATUS)0x80000006)
#define STATUS_NO_SUCH_FILE             ((NTSTATUS)0xC000000F)
#define STATUS_DIRECTORY_NOT_EMPTY      ((NTSTATUS)0xC0000101)
#define STATUS_NOT_SAME_DEVICE          ((NTSTATUS)0xC00000D4)
#define STATUS_VERIFY_REQUIRED          ((NTSTATUS)0x80000016)
#define STATUS_NO_MEDIA_IN_DEVICE       ((NTSTATUS)0xC0000013)
#define STATUS_UNRECOGNIZED_MEDIA       ((NTSTATUS)0xC0000014)
#define STATUS_NONEXISTENT_SECTOR       ((NTSTATUS)0xC0000015)
#define STATUS_DISK_CORRUPT_ERROR       ((NTSTATUS)0xC0000032)
#define STATUS_DEVICE_DATA_ERROR        ((NTSTATUS)0xC000009C)
#define STATUS_DEVICE_NOT_READY         ((NTSTATUS)0xC00000A3)

// TIME_FIELDS, for FATX timestamps (RtlTime* implemented in rtl.cpp).
struct TIME_FIELDS {
    SHORT Year, Month, Day, Hour, Minute, Second, Millisecond, Weekday;
};
using PTIME_FIELDS = TIME_FIELDS*;

// Read/write lock (ex_rwlock.cpp), used by the file-system drivers.
struct ERWLOCK {
    LONG LockCount;
    ULONG WritersWaitingCount;
    ULONG ReadersWaitingCount;
    ULONG ReadersEntryCount;
    KEVENT WriterEvent;
    KSEMAPHORE ReaderSemaphore;
};
using PERWLOCK = ERWLOCK*;

using PACCESS_MASK = ACCESS_MASK*;

// ---- Ke/Ex/Rtl/Dbg entry points the ported code calls -------------------------------
extern "C" {
VOID XBOXAPI KeInitializeApc(PKAPC Apc, XkThread* Thread, PVOID KernelRoutine, PVOID RundownRoutine,
                             PVOID NormalRoutine, CHAR ApcMode, PVOID NormalContext);
BOOLEAN XBOXAPI KeInsertQueueApc(PKAPC Apc, PVOID SystemArgument1, PVOID SystemArgument2, KPRIORITY Increment);
LONG XBOXAPI KeSetEvent(KEVENT* Event, KPRIORITY Increment, BOOLEAN Wait);
VOID XBOXAPI KeInitializeEvent(KEVENT* Event, ULONG Type, BOOLEAN State);
NTSTATUS XBOXAPI KeWaitForSingleObject(PVOID Object, ULONG WaitReason, CHAR WaitMode, BOOLEAN Alertable,
                                       LARGE_INTEGER* Timeout);
VOID XBOXAPI KeQuerySystemTime(LARGE_INTEGER* CurrentTime);
NTSTATUS XBOXAPI KeDelayExecutionThread(CHAR WaitMode, BOOLEAN Alertable, LARGE_INTEGER* Interval);
KIRQL XBOXAPI KeGetCurrentIrql();
VOID XBOXAPI KeEnterCriticalRegion();
VOID XBOXAPI KeLeaveCriticalRegion();
KIRQL FASTCALL KfRaiseIrql(KIRQL NewIrql);
VOID FASTCALL KfLowerIrql(KIRQL NewIrql);
VOID XBOXAPI KeBugCheckEx(ULONG Code, ULONG P1, ULONG P2, ULONG P3, ULONG P4);
VOID XBOXAPI KeInitializeDeviceQueue(struct KDEVICE_QUEUE* DeviceQueue);
VOID XBOXAPI ExAcquireReadWriteLockExclusive(PERWLOCK Lock);
VOID XBOXAPI ExAcquireReadWriteLockShared(PERWLOCK Lock);
VOID XBOXAPI ExReleaseReadWriteLock(PERWLOCK Lock);
VOID XBOXAPI ExInitializeReadWriteLock(PERWLOCK Lock);
VOID XBOXAPI RtlMapGenericMask(PACCESS_MASK AccessMask, struct GENERIC_MAPPING* GenericMapping);
VOID XBOXAPI RtlTimeToTimeFields(LARGE_INTEGER* Time, PTIME_FIELDS TimeFields);
BOOLEAN XBOXAPI RtlTimeFieldsToTime(PTIME_FIELDS TimeFields, LARGE_INTEGER* Time);
ULONG XKCDECL DbgPrint(const char* Format, ...);
}
