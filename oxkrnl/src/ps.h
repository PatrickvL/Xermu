// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "ke.h"

// The image's TLS data, copied into every new thread's TLS area.
void xk_ps_set_tls_template(ULONG raw_start, ULONG raw_size);

// PsCreateSystemThreadEx with the thread object returned as well.
NTSTATUS xk_create_thread(ULONG* handle, ULONG extension_size, ULONG stack_size, ULONG tls_size, ULONG* thread_id,
                          void* start_routine, void* start_context, bool suspended, void* system_routine,
                          XkThread** out);

extern "C" NTSTATUS XBOXAPI PsCreateSystemThreadEx(PHANDLE handle, ULONG extension_size, ULONG stack_size,
                                                   ULONG tls_size, PHANDLE thread_id, void* start_routine,
                                                   void* start_context, BOOLEAN suspended, BOOLEAN debugger,
                                                   void* system_routine);
extern "C" NTSTATUS XBOXAPI NtResumeThread(HANDLE handle, PULONG previous);
extern "C" NTSTATUS XBOXAPI NtSuspendThread(HANDLE handle, PULONG previous);

// Calls the thread notify routines (PsSetCreateThreadNotifyRoutine).
void xk_notify_thread(XkThread* t, bool create);
