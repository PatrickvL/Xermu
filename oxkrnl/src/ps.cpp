// SPDX-License-Identifier: GPL-2.0-or-later
//
// Process structure: system threads.  Every thread on the Xbox, the
// title's too, is a kernel thread with one stack (KernelStackSize) that
// carries the FXSAVE area and the thread's TLS data at its top.
#include "ob.h"
#include "ps.h"

// swap.S: SystemRoutine(StartRoutine, StartContext), else
// StartRoutine(StartContext), with EBP = 0 as the frame walk's end.
extern "C" void XKCDECL xk_call_thread_routine(void* system_routine, void* start_routine, void* start_context);

namespace {

constexpr KPRIORITY NORMAL_PRIORITY = 8;
constexpr ULONG MIN_STACK = 0x3000;
ULONG g_next_thread_id = 1;

struct TlsTemplate {
    ULONG raw_start, raw_size;
} g_tls;

void ps_thread_start(void* start_routine, void* start_context, void* system_routine) {
    xk_call_thread_routine(system_routine, start_routine, start_context);
    PsTerminateSystemThread(X_STATUS_SUCCESS);
}

}  // namespace

void xk_ps_set_tls_template(ULONG raw_start, ULONG raw_size) {
    g_tls.raw_start = raw_start;
    g_tls.raw_size = raw_size;
}

NTSTATUS xk_create_thread(ULONG* handle, ULONG extension_size, ULONG stack_size, ULONG tls_size, ULONG* thread_id,
                          void* start_routine, void* start_context, bool suspended, void* system_routine,
                          XkThread** out) {
    auto* t = static_cast<XkThread*>(xk_ob_create(&PsThreadObjectType, ETHREAD_SIZE + extension_size));
    if (!t) return X_STATUS_INSUFFICIENT_RESOURCES;

    // Stack pages: the stack, then the TLS data and the FXSAVE area on top, in
    // system memory (0xD0000000 up, where a console's kernel stacks are) above
    // an unmapped guard page, so that an overflow faults instead of writing
    // over other memory.
    stack_size = (stack_size < MIN_STACK ? MIN_STACK : stack_size + 0xFFF) & ~0xFFFu;
    ULONG tls = (tls_size + 15) & ~15u;
    ULONG total = (stack_size + tls + XK_NPX_AREA + 0xFFF) & ~0xFFFu;
    ULONG limit = xk_alloc_system_pages(total / XK_PAGE_SIZE, 0x04 /* PAGE_READWRITE */);
    if (!limit) {
        xk_ob_dereference(t);
        return X_STATUS_NO_MEMORY;
    }
    ULONG base = limit + total;
    xk_init_thread(t, base - total, base, tls_size, NORMAL_PRIORITY, ps_thread_start, start_routine, start_context,
                   system_routine);
    t->StackAllocation = limit;
    t->StartAddress = start_routine;
    KeQuerySystemTime(&t->CreateTime);

    // TLS: [pointer to the data][the image's TLS data][zeros].
    if (tls_size >= 4) {
        auto* area = static_cast<UCHAR*>(t->TlsData);
        memset(area, 0, (tls_size + 3) & ~3u);
        *reinterpret_cast<ULONG*>(area) = (ULONG)(area + 4);
        ULONG raw = g_tls.raw_size < tls_size - 4 ? g_tls.raw_size : tls_size - 4;
        if (raw) memcpy(area + 4, reinterpret_cast<const void*>(g_tls.raw_start), raw);
    }

    xk_ob_reference(t);   // the running thread's own reference, dropped by the reaper
    t->UniqueThread = __atomic_fetch_add(&g_next_thread_id, 1, __ATOMIC_SEQ_CST);
    if (thread_id) *thread_id = t->UniqueThread;
    if (handle) {
        NTSTATUS s = xk_ob_insert(t, handle);
        if (!XK_NT_SUCCESS(s)) return s;   // the thread is not started; its stack leaks with it
    } else {
        xk_ob_dereference(t);   // nobody holds a handle
    }
    if (out) *out = t;
    xk_notify_thread(t, true);

    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    if (suspended) {
        KeSuspendThread(t);
    }
    xk_ready_thread(t);
    xk_lower_irql(old);
    return X_STATUS_SUCCESS;
}

// Thread notify routines: a fixed table of 8, no way to remove one (as in
// nboxkrnl and Cxbx-Reloaded).  Called with the new thread before it runs,
// in its creator, and with the exiting thread at PASSIVE_LEVEL in that thread.
namespace {
using ThreadNotifyRoutine = void(XBOXAPI*)(XkThread* thread, HANDLE thread_id, BOOLEAN create);
constexpr ULONG MAX_THREAD_NOTIFY = 8;
ThreadNotifyRoutine g_thread_notify[MAX_THREAD_NOTIFY];
}  // namespace

void xk_notify_thread(XkThread* t, bool create) {
    for (ThreadNotifyRoutine r : g_thread_notify)
        if (r) r(t, reinterpret_cast<HANDLE>(t->UniqueThread), create);
}

// ---- Exports ------------------------------------------------------------------

extern "C" NTSTATUS XBOXAPI PsSetCreateThreadNotifyRoutine(ThreadNotifyRoutine routine) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    NTSTATUS s = X_STATUS_INSUFFICIENT_RESOURCES;
    for (ThreadNotifyRoutine& r : g_thread_notify) {
        if (!r) {
            r = routine;
            s = X_STATUS_SUCCESS;
            break;
        }
    }
    xk_lower_irql(old);
    return s;
}
XK_EXPORT(PsSetCreateThreadNotifyRoutine);

extern "C" NTSTATUS XBOXAPI PsCreateSystemThreadEx(PHANDLE handle, ULONG extension_size, ULONG stack_size,
                                                   ULONG tls_size, PHANDLE thread_id, void* start_routine,
                                                   void* start_context, BOOLEAN suspended, BOOLEAN /*debugger*/,
                                                   void* system_routine) {
    ULONG h = 0, id = 0;
    NTSTATUS s = xk_create_thread(handle ? &h : nullptr, extension_size, stack_size, tls_size, thread_id ? &id : nullptr,
                                  start_routine, start_context, suspended, system_routine, nullptr);
    if (XK_NT_SUCCESS(s)) {
        if (handle) *handle = reinterpret_cast<HANDLE>(h);
        if (thread_id) *thread_id = reinterpret_cast<HANDLE>(id);
    }
    return s;
}
XK_EXPORT(PsCreateSystemThreadEx);

extern "C" NTSTATUS XBOXAPI PsCreateSystemThread(PHANDLE handle, PHANDLE thread_id, void* start_routine,
                                                 void* start_context, BOOLEAN debugger) {
    return PsCreateSystemThreadEx(handle, 0, 0x3000, 0, thread_id, start_routine, start_context, 0, debugger,
                                  nullptr);
}
XK_EXPORT(PsCreateSystemThread);

extern "C" VOID XBOXAPI PsTerminateSystemThread(NTSTATUS status) { xk_terminate_current_thread(status); }
XK_EXPORT(PsTerminateSystemThread);

struct PS_STATISTICS {
    ULONG Length, ThreadCount, HandleCount;
};

extern "C" NTSTATUS XBOXAPI PsQueryStatistics(PS_STATISTICS* stats) {
    if (stats->Length != sizeof(PS_STATISTICS)) return X_STATUS_INVALID_PARAMETER;
    stats->ThreadCount = xk_live_thread_count();
    stats->HandleCount = (ULONG)ObpObjectHandleTable.HandleCount;
    return X_STATUS_SUCCESS;
}
XK_EXPORT(PsQueryStatistics);

extern "C" NTSTATUS XBOXAPI NtResumeThread(HANDLE handle, PULONG previous) {
    void* t;
    NTSTATUS s = xk_ob_reference_handle(reinterpret_cast<ULONG_PTR>(handle), &PsThreadObjectType, &t);
    if (!XK_NT_SUCCESS(s)) return s;
    ULONG was = KeResumeThread(static_cast<XkThread*>(t));
    if (previous) *previous = was;
    xk_ob_dereference(t);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtResumeThread);

extern "C" NTSTATUS XBOXAPI NtSuspendThread(HANDLE handle, PULONG previous) {
    void* t;
    NTSTATUS s = xk_ob_reference_handle(reinterpret_cast<ULONG_PTR>(handle), &PsThreadObjectType, &t);
    if (!XK_NT_SUCCESS(s)) return s;
    ULONG was;
    s = xk_suspend_thread(static_cast<XkThread*>(t), &was);
    if (XK_NT_SUCCESS(s) && previous) *previous = was;
    xk_ob_dereference(t);
    return s;
}
XK_EXPORT(NtSuspendThread);
