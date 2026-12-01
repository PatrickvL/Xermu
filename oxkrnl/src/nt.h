// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// Nt object services used across the kernel (ob/nt_objects.cpp, nt.cpp, ob.cpp).
#pragma once

#include "ke.h"

struct OBJECT_ATTRIBUTES;

extern "C" {
NTSTATUS XBOXAPI NtClose(void* handle);
NTSTATUS XBOXAPI NtDuplicateObject(void* source_handle, void** target_handle, ULONG options);
NTSTATUS XBOXAPI NtCreateDirectoryObject(void** handle, OBJECT_ATTRIBUTES* attributes);
NTSTATUS XBOXAPI NtOpenDirectoryObject(void** handle, OBJECT_ATTRIBUTES* attributes);
NTSTATUS XBOXAPI NtQueryDirectoryObject(void* handle, void* buffer, ULONG length, BOOLEAN restart_scan, ULONG* context, ULONG* return_length);
NTSTATUS XBOXAPI NtWaitForSingleObjectEx(void* handle, CHAR mode, BOOLEAN alertable, LARGE_INTEGER* timeout);
NTSTATUS XBOXAPI NtWaitForSingleObject(void* handle, BOOLEAN alertable, LARGE_INTEGER* timeout);
NTSTATUS XBOXAPI NtOpenSymbolicLinkObject(void** handle, OBJECT_ATTRIBUTES* attributes);
NTSTATUS XBOXAPI NtQuerySymbolicLinkObject(void* handle, ANSI_STRING* target, ULONG* returned_length);
}
