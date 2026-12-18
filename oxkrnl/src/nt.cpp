// SPDX-License-Identifier: GPL-2.0-or-later
//
// Nt services over the dispatcher objects: events, semaphores, mutants,
// timers (with their APCs), APCs to threads, signal-and-wait.  Named
// objects live in the object manager's name space (OBJ_OPENIF opens an
// existing one).
#include "ob.h"


namespace {

template <class T>
NTSTATUS create(OBJECT_ATTRIBUTES* attributes, OBJECT_TYPE* type, T** out) {
    void* o = nullptr;
    NTSTATUS s = ObCreateObject(type, attributes, sizeof(T), &o);
    if (!NT_SUCCESS(s)) return s;
    memset(o, 0, sizeof(T));
    *out = static_cast<T*>(o);
    return X_STATUS_SUCCESS;
}

// Insert, by name if there is one; OBJ_OPENIF may hand out an existing
// object of the name (STATUS_OBJECT_NAME_EXISTS) and drop the new one.
NTSTATUS insert(void* object, OBJECT_ATTRIBUTES* attributes, PHANDLE handle) {
    HANDLE h = nullptr;
    NTSTATUS s = ObInsertObject(object, attributes, 0, &h);
    *handle = h;
    return s;
}

template <class T>
NTSTATUS reference(HANDLE handle, OBJECT_TYPE* type, T** out) {
    void* o;
    NTSTATUS s = xk_ob_reference_handle(reinterpret_cast<ULONG_PTR>(handle), type, &o);
    if (XK_NT_SUCCESS(s)) *out = static_cast<T*>(o);
    return s;
}

// The executive timer: a KTIMER whose expiry may queue an APC to the
// thread that set it.
struct ETIMER {
    KTIMER KeTimer;
    KAPC TimerApc;
    KDPC TimerDpc;
    BOOLEAN ApcAssociated;
};

void XBOXAPI timer_apc_kernel(KAPC*, void**, void**, void**, void**) {}

void XBOXAPI timer_dpc(KDPC*, void* context, void* due_lo, void* due_hi) {
    auto* t = static_cast<ETIMER*>(context);
    if (t->ApcAssociated) KeInsertQueueApc(&t->TimerApc, due_lo, due_hi, 0);
}

}  // namespace

// Delete procedures (the last reference is gone).  A mutant still owned is
// released as abandoned, so its owner's mutant list no longer holds it; a
// timer is cancelled, and its DPC and APC are taken off their queues, so
// none of them points into freed memory.
extern "C" VOID XBOXAPI xk_delete_mutant(PVOID object) {
    KeReleaseMutant(static_cast<KMUTANT*>(object), 1, 1, 0);
}

extern "C" VOID XBOXAPI xk_delete_timer(PVOID object) {
    auto* t = static_cast<ETIMER*>(object);
    KeCancelTimer(&t->KeTimer);
    KeRemoveQueueDpc(&t->TimerDpc);
    if (t->ApcAssociated) xk_remove_queued_apc(&t->TimerApc);
}

// ---- Events ------------------------------------------------------------------------

extern "C" NTSTATUS XBOXAPI NtCreateEvent(PHANDLE handle, OBJECT_ATTRIBUTES* attributes, ULONG type, BOOLEAN state) {
    if (type > 1) return X_STATUS_INVALID_PARAMETER;
    KEVENT* e;
    NTSTATUS s = create(attributes, &ExEventObjectType, &e);
    if (!XK_NT_SUCCESS(s)) return s;
    KeInitializeEvent(e, type, state);
    return insert(e, attributes, handle);
}
XK_EXPORT(NtCreateEvent);

extern "C" NTSTATUS XBOXAPI NtSetEvent(HANDLE handle, LONG* previous) {
    KEVENT* e;
    NTSTATUS s = reference(handle, &ExEventObjectType, &e);
    if (!XK_NT_SUCCESS(s)) return s;
    LONG was = KeSetEvent(e, 1, 0);
    if (previous) *previous = was;
    xk_ob_dereference(e);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtSetEvent);

extern "C" NTSTATUS XBOXAPI NtClearEvent(HANDLE handle) {
    KEVENT* e;
    NTSTATUS s = reference(handle, &ExEventObjectType, &e);
    if (!XK_NT_SUCCESS(s)) return s;
    KeResetEvent(e);
    xk_ob_dereference(e);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtClearEvent);

extern "C" NTSTATUS XBOXAPI NtPulseEvent(HANDLE handle, LONG* previous) {
    KEVENT* e;
    NTSTATUS s = reference(handle, &ExEventObjectType, &e);
    if (!XK_NT_SUCCESS(s)) return s;
    LONG was = KePulseEvent(e, 1, 0);
    if (previous) *previous = was;
    xk_ob_dereference(e);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtPulseEvent);

// ---- Semaphores and mutants ------------------------------------------------------------

extern "C" NTSTATUS XBOXAPI NtCreateSemaphore(PHANDLE handle, OBJECT_ATTRIBUTES* attributes, LONG initial, LONG maximum) {
    if (maximum <= 0 || initial < 0 || initial > maximum) return X_STATUS_INVALID_PARAMETER;
    KSEMAPHORE* sem;
    NTSTATUS s = create(attributes, &ExSemaphoreObjectType, &sem);
    if (!XK_NT_SUCCESS(s)) return s;
    KeInitializeSemaphore(sem, initial, maximum);
    return insert(sem, attributes, handle);
}
XK_EXPORT(NtCreateSemaphore);

extern "C" NTSTATUS XBOXAPI NtReleaseSemaphore(HANDLE handle, LONG count, LONG* previous) {
    if (count <= 0) return X_STATUS_INVALID_PARAMETER;
    KSEMAPHORE* sem;
    NTSTATUS s = reference(handle, &ExSemaphoreObjectType, &sem);
    if (!XK_NT_SUCCESS(s)) return s;
    if (sem->Header.SignalState + count > sem->Limit) {
        xk_ob_dereference(sem);
        return X_STATUS_SEMAPHORE_LIMIT_EXCEEDED;
    }
    LONG was = KeReleaseSemaphore(sem, 1, count, 0);
    if (previous) *previous = was;
    xk_ob_dereference(sem);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtReleaseSemaphore);

struct SEMAPHORE_BASIC_INFORMATION {
    LONG CurrentCount;
    LONG MaximumCount;
};
struct MUTANT_BASIC_INFORMATION {
    LONG CurrentCount;
    BOOLEAN OwnedByCaller;
    BOOLEAN AbandonedState;
};

extern "C" NTSTATUS XBOXAPI NtQuerySemaphore(HANDLE handle, SEMAPHORE_BASIC_INFORMATION* info) {
    KSEMAPHORE* sem;
    NTSTATUS s = reference(handle, &ExSemaphoreObjectType, &sem);
    if (!XK_NT_SUCCESS(s)) return s;
    info->CurrentCount = sem->Header.SignalState;
    info->MaximumCount = sem->Limit;
    xk_ob_dereference(sem);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtQuerySemaphore);

extern "C" NTSTATUS XBOXAPI NtCreateMutant(PHANDLE handle, OBJECT_ATTRIBUTES* attributes, BOOLEAN initial_owner) {
    KMUTANT* m;
    NTSTATUS s = create(attributes, &ExMutantObjectType, &m);
    if (!XK_NT_SUCCESS(s)) return s;
    KeInitializeMutant(m, initial_owner);
    return insert(m, attributes, handle);
}
XK_EXPORT(NtCreateMutant);

extern "C" NTSTATUS XBOXAPI NtReleaseMutant(HANDLE handle, LONG* previous) {
    KMUTANT* m;
    NTSTATUS s = reference(handle, &ExMutantObjectType, &m);
    if (!XK_NT_SUCCESS(s)) return s;
    if (m->OwnerThread != xk_thread()) {
        xk_ob_dereference(m);
        return X_STATUS_MUTANT_NOT_OWNED;
    }
    LONG was = KeReleaseMutant(m, 1, 0, 0);
    if (previous) *previous = was;
    xk_ob_dereference(m);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtReleaseMutant);

extern "C" NTSTATUS XBOXAPI NtQueryMutant(HANDLE handle, MUTANT_BASIC_INFORMATION* info) {
    KMUTANT* m;
    NTSTATUS s = reference(handle, &ExMutantObjectType, &m);
    if (!XK_NT_SUCCESS(s)) return s;
    info->CurrentCount = m->Header.SignalState;
    info->OwnedByCaller = m->OwnerThread == xk_thread();
    info->AbandonedState = m->Abandoned;
    xk_ob_dereference(m);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtQueryMutant);

// EVENT_BASIC_INFORMATION: the type (notification 0, synchronization 1) and state.
struct EVENT_BASIC_INFORMATION {
    ULONG EventType;
    LONG EventState;
};

extern "C" NTSTATUS XBOXAPI NtQueryEvent(HANDLE handle, EVENT_BASIC_INFORMATION* info) {
    KEVENT* e;
    NTSTATUS s = reference(handle, &ExEventObjectType, &e);
    if (!XK_NT_SUCCESS(s)) return s;
    info->EventType = e->Header.Type;
    info->EventState = e->Header.SignalState;
    xk_ob_dereference(e);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtQueryEvent);

// ---- Timers ------------------------------------------------------------------------------

// TIMER_BASIC_INFORMATION: the time to the due time (100 ns, 0 when not
// set or past) and whether the timer is signaled.
struct TIMER_BASIC_INFORMATION {
    LARGE_INTEGER RemainingTime;
    BOOLEAN TimerState;
};

extern "C" NTSTATUS XBOXAPI NtQueryTimer(HANDLE handle, TIMER_BASIC_INFORMATION* info);

extern "C" NTSTATUS XBOXAPI NtCreateTimer(PHANDLE handle, OBJECT_ATTRIBUTES* attributes, ULONG type) {
    if (type > 1) return X_STATUS_INVALID_PARAMETER;
    ETIMER* t;
    NTSTATUS s = create(attributes, &ExTimerObjectType, &t);
    if (!XK_NT_SUCCESS(s)) return s;
    KeInitializeTimerEx(&t->KeTimer, type);
    KeInitializeDpc(&t->TimerDpc, reinterpret_cast<void*>(timer_dpc), t);
    return insert(t, attributes, handle);
}
XK_EXPORT(NtCreateTimer);

// NtSetTimerEx(Handle, DueTime*, ApcRoutine, ApcMode, ApcContext, Resume, Period, PreviousState*)
extern "C" NTSTATUS XBOXAPI NtSetTimerEx(HANDLE handle, LARGE_INTEGER* due, void* apc_routine, KPROCESSOR_MODE apc_mode,
                                         void* apc_context, BOOLEAN, LONG period, BOOLEAN* previous) {
    if (period < 0) return X_STATUS_INVALID_PARAMETER;
    ETIMER* t;
    NTSTATUS s = reference(handle, &ExTimerObjectType, &t);
    if (!XK_NT_SUCCESS(s)) return s;
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    t->ApcAssociated = 0;
    BOOLEAN was = t->KeTimer.Header.SignalState != 0;
    if (apc_routine) {
        KeInitializeApc(&t->TimerApc, xk_thread(), reinterpret_cast<void*>(timer_apc_kernel), nullptr, apc_routine,
                        apc_mode, apc_context);
        t->ApcAssociated = 1;
    }
    KeSetTimerEx(&t->KeTimer, *due, period, &t->TimerDpc);
    xk_lower_irql(old);
    if (previous) *previous = was;
    xk_ob_dereference(t);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtSetTimerEx);

extern "C" NTSTATUS XBOXAPI NtCancelTimer(HANDLE handle, BOOLEAN* current_state) {
    ETIMER* t;
    NTSTATUS s = reference(handle, &ExTimerObjectType, &t);
    if (!XK_NT_SUCCESS(s)) return s;
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    KeCancelTimer(&t->KeTimer);
    t->ApcAssociated = 0;
    BOOLEAN state = t->KeTimer.Header.SignalState != 0;
    xk_lower_irql(old);
    if (current_state) *current_state = state;
    xk_ob_dereference(t);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtCancelTimer);

// ---- APCs and signal-and-wait -----------------------------------------------------------

namespace {
void XBOXAPI user_apc_kernel(KAPC* apc, void**, void**, void**, void**) { xk_pool_free(apc); }
}

// NtQueueApcThread(Thread, ApcRoutine, ApcContext, IoStatusBlock, Reserved):
// a user APC calling ApcRoutine(ApcContext, IoStatusBlock, Reserved).
extern "C" NTSTATUS XBOXAPI NtQueueApcThread(HANDLE handle, void* routine, void* context, void* arg1, void* arg2) {
    XkThread* t;
    NTSTATUS s = reference(handle, &PsThreadObjectType, &t);
    if (!XK_NT_SUCCESS(s)) return s;
    auto* apc = static_cast<KAPC*>(xk_pool_alloc(sizeof(KAPC), 0x20637041 /* "Apc " */));
    if (!apc) {
        xk_ob_dereference(t);
        return X_STATUS_NO_MEMORY;
    }
    KeInitializeApc(apc, t, reinterpret_cast<void*>(user_apc_kernel), nullptr, routine, 1, context);
    if (!KeInsertQueueApc(apc, arg1, arg2, 0)) {
        xk_pool_free(apc);
        s = X_STATUS_UNSUCCESSFUL;
    }
    xk_ob_dereference(t);
    return s;
}
XK_EXPORT(NtQueueApcThread);

extern "C" NTSTATUS XBOXAPI NtSignalAndWaitForSingleObjectEx(HANDLE signal_handle, HANDLE wait_handle, KPROCESSOR_MODE mode,
                                                             BOOLEAN alertable, LARGE_INTEGER* timeout) {
    void* sig;
    void* wait;
    NTSTATUS s = xk_ob_reference_handle(reinterpret_cast<ULONG_PTR>(signal_handle), nullptr, &sig);
    if (!XK_NT_SUCCESS(s)) return s;
    s = xk_ob_reference_handle(reinterpret_cast<ULONG_PTR>(wait_handle), nullptr, &wait);
    if (!XK_NT_SUCCESS(s)) {
        xk_ob_dereference(sig);
        return s;
    }
    OBJECT_TYPE* type = xk_ob_header(sig)->Type;
    // Signal, keeping the dispatcher lock into the wait.
    if (type == &ExEventObjectType) KeSetEvent(static_cast<KEVENT*>(sig), 1, 1);
    else if (type == &ExSemaphoreObjectType) KeReleaseSemaphore(static_cast<KSEMAPHORE*>(sig), 1, 1, 1);
    else if (type == &ExMutantObjectType) KeReleaseMutant(static_cast<KMUTANT*>(sig), 1, 0, 1);
    else s = X_STATUS_OBJECT_TYPE_MISMATCH;
    if (XK_NT_SUCCESS(s)) s = KeWaitForSingleObject(wait, 6, mode, alertable, timeout);
    xk_ob_dereference(wait);
    xk_ob_dereference(sig);
    return s;
}
XK_EXPORT(NtSignalAndWaitForSingleObjectEx);

// ---- Small things ------------------------------------------------------------------------

extern "C" VOID XBOXAPI DbgBreakPoint() { __asm__ volatile("int3"); }
XK_EXPORT(DbgBreakPoint);

extern "C" VOID XBOXAPI DbgBreakPointWithStatus(ULONG) { __asm__ volatile("int3"); }
XK_EXPORT(DbgBreakPointWithStatus);


// The FPU belongs to the thread already (saved on every switch).  The x87
// environment (28 bytes) goes to the caller's 32-byte block and the FPU is
// left in its initial state, control word 0x27F; the restore loads it back
// (kernel test suite on the retail kernel: the control word).
extern "C" NTSTATUS XBOXAPI KeSaveFloatingPointState(void* save) {
    static const USHORT initial_cw = 0x27F;
    __asm__ volatile("fnstenv %0; fninit; fldcw %1" : "=m"(*static_cast<UCHAR(*)[28]>(save)) : "m"(initial_cw));
    return X_STATUS_SUCCESS;
}
XK_EXPORT(KeSaveFloatingPointState);

extern "C" NTSTATUS XBOXAPI KeRestoreFloatingPointState(void* save) {
    __asm__ volatile("fldenv %0" : : "m"(*static_cast<const UCHAR(*)[28]>(save)));
    return X_STATUS_SUCCESS;
}
XK_EXPORT(KeRestoreFloatingPointState);

extern "C" NTSTATUS XBOXAPI NtQueryTimer(HANDLE handle, TIMER_BASIC_INFORMATION* info) {
    ETIMER* t;
    NTSTATUS s = reference(handle, &ExTimerObjectType, &t);
    if (!XK_NT_SUCCESS(s)) return s;
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    const ULONGLONG now = xk_interrupt_time();
    const ULONGLONG due = (ULONGLONG)t->KeTimer.DueTime.QuadPart;
    info->RemainingTime.QuadPart = t->KeTimer.Header.Inserted && due > now ? (LONGLONG)(due - now) : 0;
    info->TimerState = t->KeTimer.Header.SignalState != 0;
    xk_lower_irql(old);
    xk_ob_dereference(t);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtQueryTimer);
