// SPDX-License-Identifier: GPL-3.0-or-later
//
// NTSTATUS values the Xbox kernel returns.  Values are the standard NT ones.
// Shared by the guest kernel and host-side code.
#pragma once

#define XK_NT_SUCCESS(s) ((int32_t)(s) >= 0)

#define STATUS_SUCCESS                  ((int32_t)0x00000000)
#define STATUS_WAIT_0                   ((int32_t)0x00000000)
#define STATUS_ABANDONED                ((int32_t)0x00000080)
#define STATUS_USER_APC                 ((int32_t)0x000000C0)
#define STATUS_ALERTED                  ((int32_t)0x00000101)
#define STATUS_TIMEOUT                  ((int32_t)0x00000102)
#define STATUS_PENDING                  ((int32_t)0x00000103)
#define STATUS_BUFFER_OVERFLOW          ((int32_t)0x80000005)
#define STATUS_NO_MORE_FILES            ((int32_t)0x80000006)
#define STATUS_UNSUCCESSFUL             ((int32_t)0xC0000001)
#define STATUS_NOT_IMPLEMENTED          ((int32_t)0xC0000002)
#define STATUS_INVALID_HANDLE           ((int32_t)0xC0000008)
#define STATUS_INVALID_PARAMETER        ((int32_t)0xC000000D)
#define STATUS_NO_SUCH_DEVICE           ((int32_t)0xC000000E)
#define STATUS_NO_SUCH_FILE             ((int32_t)0xC000000F)
#define STATUS_END_OF_FILE              ((int32_t)0xC0000011)
#define STATUS_NO_MEMORY                ((int32_t)0xC0000017)
#define STATUS_CONFLICTING_ADDRESSES    ((int32_t)0xC0000018)
#define STATUS_ACCESS_DENIED            ((int32_t)0xC0000022)
#define STATUS_BUFFER_TOO_SMALL         ((int32_t)0xC0000023)
#define STATUS_OBJECT_TYPE_MISMATCH     ((int32_t)0xC0000024)
#define STATUS_OBJECT_NAME_INVALID      ((int32_t)0xC0000033)
#define STATUS_OBJECT_NAME_NOT_FOUND    ((int32_t)0xC0000034)
#define STATUS_OBJECT_NAME_COLLISION    ((int32_t)0xC0000035)
#define STATUS_OBJECT_PATH_NOT_FOUND    ((int32_t)0xC000003A)
#define STATUS_INSUFFICIENT_RESOURCES   ((int32_t)0xC000009A)
#define STATUS_DISK_FULL                ((int32_t)0xC000007F)
#define STATUS_NOT_SUPPORTED            ((int32_t)0xC00000BB)
#define STATUS_IO_DEVICE_ERROR          ((int32_t)0xC0000185)
