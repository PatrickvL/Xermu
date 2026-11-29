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
