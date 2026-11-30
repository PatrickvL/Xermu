// SPDX-License-Identifier: GPL-2.0-or-later
//
// The names nboxkrnl's sources use, mapped onto this kernel's, so files
// ported from nboxkrnl (see NOTICE) compile with few changes and stay
// diffable against upstream: they include this header instead of
// nboxkrnl's types.hpp, ke.hpp, ex.hpp, rtl.hpp, nt.hpp and ps.hpp.
// Only such compatibility names belong here (type and status aliases,
// nboxkrnl's macros and helpers); the kernel's own definitions live in
// ke.h, ex.h, rtl.h, nt.h and include/xboxkrnl/, which oxkrnl's own code
// includes directly.
#pragma once

#include "ke.h"
#include "ex.h"
#include "nt.h"
#include "rtl.h"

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

using PLARGE_INTEGER = LARGE_INTEGER*;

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
constexpr CSHORT DeviceQueueObject = XK_DEVICE_QUEUE_OBJECT;   // KOBJECTS

#define MULTIPLE_IRP_COMPLETE_REQUESTS 0x44

// RIP = unrecoverable kernel error, like nboxkrnl's; we panic.
#define RIP_API_MSG(Msg) xk_panic("RIP %s: %s", __func__, Msg)
#define RIP_API_FMT(Msg, ...) xk_panic("RIP %s: " Msg, __func__, __VA_ARGS__)

// Status codes the I/O stack uses (defined in xboxkrnl.hpp).
#define STATUS_MORE_PROCESSING_REQUIRED ((NTSTATUS)X_STATUS_MORE_PROCESSING_REQUIRED)
#define STATUS_SHARING_VIOLATION        ((NTSTATUS)X_STATUS_SHARING_VIOLATION)
#define STATUS_NO_SUCH_DEVICE           ((NTSTATUS)X_STATUS_NO_SUCH_DEVICE)
#define STATUS_UNRECOGNIZED_VOLUME      ((NTSTATUS)X_STATUS_UNRECOGNIZED_VOLUME)
#define STATUS_VOLUME_DISMOUNTED        ((NTSTATUS)X_STATUS_VOLUME_DISMOUNTED)
#define STATUS_DELETE_PENDING           ((NTSTATUS)X_STATUS_DELETE_PENDING)
#define STATUS_CANNOT_DELETE            ((NTSTATUS)X_STATUS_CANNOT_DELETE)
#define STATUS_FILE_CLOSED              ((NTSTATUS)X_STATUS_FILE_CLOSED)
#define STATUS_IO_DEVICE_ERROR          ((NTSTATUS)X_STATUS_IO_DEVICE_ERROR)
#define STATUS_DISK_FULL                ((NTSTATUS)X_STATUS_DISK_FULL)
#define STATUS_FILE_IS_A_DIRECTORY      ((NTSTATUS)X_STATUS_FILE_IS_A_DIRECTORY)
#define STATUS_NOT_A_DIRECTORY          ((NTSTATUS)X_STATUS_NOT_A_DIRECTORY)
#define STATUS_INVALID_INFO_CLASS       ((NTSTATUS)X_STATUS_INVALID_INFO_CLASS)
#define STATUS_INFO_LENGTH_MISMATCH     ((NTSTATUS)X_STATUS_INFO_LENGTH_MISMATCH)
#define STATUS_NO_MORE_FILES            ((NTSTATUS)X_STATUS_NO_MORE_FILES)
#define STATUS_NO_SUCH_FILE             ((NTSTATUS)X_STATUS_NO_SUCH_FILE)
#define STATUS_DIRECTORY_NOT_EMPTY      ((NTSTATUS)X_STATUS_DIRECTORY_NOT_EMPTY)
#define STATUS_NOT_SAME_DEVICE          ((NTSTATUS)X_STATUS_NOT_SAME_DEVICE)
#define STATUS_VERIFY_REQUIRED          ((NTSTATUS)X_STATUS_VERIFY_REQUIRED)
#define STATUS_NO_MEDIA_IN_DEVICE       ((NTSTATUS)X_STATUS_NO_MEDIA_IN_DEVICE)
#define STATUS_UNRECOGNIZED_MEDIA       ((NTSTATUS)X_STATUS_UNRECOGNIZED_MEDIA)
#define STATUS_NONEXISTENT_SECTOR       ((NTSTATUS)X_STATUS_NONEXISTENT_SECTOR)
#define STATUS_DISK_CORRUPT_ERROR       ((NTSTATUS)X_STATUS_DISK_CORRUPT_ERROR)
#define STATUS_DEVICE_DATA_ERROR        ((NTSTATUS)X_STATUS_DEVICE_DATA_ERROR)
#define STATUS_DEVICE_NOT_READY         ((NTSTATUS)X_STATUS_DEVICE_NOT_READY)

using PACCESS_MASK = ACCESS_MASK*;

