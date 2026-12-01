// SPDX-License-Identifier: GPL-2.0-or-later
//
// Dispatcher objects (events, semaphores, mutants; timers and threads are
// signaled elsewhere) and waiting on them.
//
// A waiting thread links one KWAIT_BLOCK per object into the objects'
// wait lists (the blocks live on its stack, or in the caller's array);
// a timeout adds the thread's own timer, whose block's key is
// STATUS_TIMEOUT.  Signaling an object runs the wait test, which satisfies
// and wakes the waiters it can.
#include "ob.h"

namespace {

using namespace xboxkrnl::object_type;

bool signaled(DISPATCHER_HEADER* o, XkThread* t) {
    if (o->Type == MUTANT) return o->SignalState > 0 || reinterpret_cast<KMUTANT*>(o)->OwnerThread == t;
    return o->SignalState > 0;
}

// Take what a satisfied wait takes from the object; returns the extra
// status bits (STATUS_ABANDONED for an abandoned mutant).
LONG consume(DISPATCHER_HEADER* o, XkThread* t) {
    switch (o->Type) {
    case EVENT_SYNCHRONIZATION:
    case TIMER_SYNCHRONIZATION:
        o->SignalState = 0;
        break;
    case SEMAPHORE:
        --o->SignalState;
        break;
    case MUTANT: {
        auto* m = reinterpret_cast<KMUTANT*>(o);
        if (--o->SignalState == 0) {
            m->OwnerThread = t;
            list_insert_head(&t->MutantListHead, &m->MutantListEntry);
        }
        if (m->Abandoned) {
            m->Abandoned = 0;
            return X_STATUS_ABANDONED;
        }
        break;
    }
    default:   // notification events and timers, threads: stay signaled
        break;
    }
    return 0;
}

bool all_signaled(XkThread* t) {
    KWAIT_BLOCK* b = t->WaitBlockList;
    do {
        if (b->Object != &t->Timer && !signaled(static_cast<DISPATCHER_HEADER*>(b->Object), t)) return false;
        b = b->NextWaitBlock;
    } while (b != t->WaitBlockList);
    return true;
}

ULONGLONG interrupt_time() { return xk_interrupt_time(); }

}  // namespace

void xk_unwait_thread(XkThread* t, LONG status, KPRIORITY increment) {
    if (KWAIT_BLOCK* b = t->WaitBlockList) {
        do {
            list_remove(&b->WaitListEntry);
            b = b->NextWaitBlock;
        } while (b != t->WaitBlockList);
    }
    t->WaitBlockList = nullptr;
    if (t->Timer.Header.Inserted) xk_remove_timer(&t->Timer);
    t->WaitStatus = status;
    if (t->Queue) ++static_cast<KQUEUE*>(t->Queue)->CurrentCount;   // runs again
    xk_unwait_priority(t, increment);
    xk_ready_thread(t);
}

void xk_wait_test(DISPATCHER_HEADER* o, KPRIORITY increment) {
restart:
    for (LIST_ENTRY* e = o->WaitListHead.Flink; e != &o->WaitListHead; e = e->Flink) {
        KWAIT_BLOCK* b = XK_CONTAINING(e, KWAIT_BLOCK, WaitListEntry);
        XkThread* t = b->Thread;
        if (!signaled(o, t)) {
            if (o->Type == MUTANT) continue;   // another waiter may own it
            return;
        }
        if (b->WaitType == WaitAny) {
            LONG extra = (b->Object == &t->Timer) ? 0 : consume(o, t);
            xk_unwait_thread(t, (LONG)b->WaitKey | extra, increment);
            goto restart;
        }
        if (all_signaled(t)) {
            KWAIT_BLOCK* w = t->WaitBlockList;
            do {
                if (w->Object != &t->Timer) consume(static_cast<DISPATCHER_HEADER*>(w->Object), t);
                w = w->NextWaitBlock;
            } while (w != t->WaitBlockList);
            xk_unwait_thread(t, X_STATUS_WAIT_0, increment);
            goto restart;
        }
    }
}

LONG xk_wait(ULONG count, void* const* objects, ULONG wait_type, CHAR mode, BOOLEAN alertable,
             const LARGE_INTEGER* timeout, KWAIT_BLOCK* blocks, bool delay, UCHAR reason) {
    XkThread* t = xk_thread();
    KIRQL old;
    if (t->WaitNext) {   // KeSetEvent(..., Wait = TRUE) kept the dispatcher lock
        t->WaitNext = 0;
        old = t->WaitIrql;
    } else {
        old = xk_raise_irql(DISPATCH_LEVEL);
    }

    // Absolute deadline in interrupt time.
    bool has_timeout = timeout != nullptr;
    ULONGLONG deadline = 0;
    if (has_timeout) {
        if (timeout->QuadPart <= 0) {
            deadline = interrupt_time() + (ULONGLONG)(-timeout->QuadPart);
        } else {
            LARGE_INTEGER sys;
            KeQuerySystemTime(&sys);
            ULONGLONG ahead = (ULONGLONG)timeout->QuadPart > (ULONGLONG)sys.QuadPart
                                  ? (ULONGLONG)timeout->QuadPart - (ULONGLONG)sys.QuadPart : 0;
            deadline = interrupt_time() + ahead;
        }
    }

    LONG status;
    bool waited = false;
    for (;;) {
        // A kernel APC first, if the old IRQL lets it in.
        if (t->ApcState.KernelApcPending && old < APC_LEVEL && !t->KernelApcDisable &&
            !t->ApcState.KernelApcInProgress) {
            xk_lower_irql(old);
            xk_raise_irql(DISPATCH_LEVEL);
            continue;
        }
        if (alertable) {
            if (t->Alerted[(int)mode]) {
                t->Alerted[(int)mode] = 0;
                status = X_STATUS_ALERTED;
                break;
            }
            if (mode != 0 && !list_empty(&t->ApcState.ApcListHead[1])) {
                t->ApcState.UserApcPending = 1;
                status = X_STATUS_USER_APC;
                break;
            }
        }
        if (!delay && count) {
            if (wait_type == WaitAny) {
                ULONG i = 0;
                for (; i < count; ++i) {
                    auto* o = static_cast<DISPATCHER_HEADER*>(objects[i]);
                    if (signaled(o, t)) break;
                }
                if (i < count) {
                    status = (LONG)i | consume(static_cast<DISPATCHER_HEADER*>(objects[i]), t);
                    break;
                }
            } else {
                ULONG i = 0;
                for (; i < count; ++i)
                    if (!signaled(static_cast<DISPATCHER_HEADER*>(objects[i]), t)) break;
                if (i == count) {
                    for (i = 0; i < count; ++i) consume(static_cast<DISPATCHER_HEADER*>(objects[i]), t);
                    status = X_STATUS_WAIT_0;
                    break;
                }
            }
        }
        if (has_timeout && deadline <= interrupt_time()) {
            status = delay ? X_STATUS_SUCCESS : X_STATUS_TIMEOUT;
            break;
        }
        if (!has_timeout && (delay || count == 0)) xk_panic("wait on nothing, for ever");

        // Block: link the wait blocks into a ring and into the objects.
        KWAIT_BLOCK* first = nullptr;
        KWAIT_BLOCK* prev = nullptr;
        auto link = [&](KWAIT_BLOCK* b) {
            if (!first) first = b;
            if (prev) prev->NextWaitBlock = b;
            prev = b;
        };
        for (ULONG i = 0; i < count && !delay; ++i) {
            KWAIT_BLOCK* b = &blocks[i];
            b->Thread = t;
            b->Object = objects[i];
            b->WaitKey = (USHORT)i;
            b->WaitType = (UCHAR)wait_type;
            list_insert_tail(&static_cast<DISPATCHER_HEADER*>(objects[i])->WaitListHead, &b->WaitListEntry);
            link(b);
        }
        if (has_timeout) {
            KWAIT_BLOCK* b = &t->TimerWaitBlock;
            b->Thread = t;
            b->Object = &t->Timer;
            b->WaitKey = (USHORT)(delay ? X_STATUS_SUCCESS : X_STATUS_TIMEOUT);
            b->WaitType = WaitAny;
            t->Timer.Header.SignalState = 0;
            list_insert_tail(&t->Timer.Header.WaitListHead, &b->WaitListEntry);
            link(b);
            LARGE_INTEGER rel;
            ULONGLONG now = interrupt_time();
            rel.QuadPart = -(LONGLONG)(deadline > now ? deadline - now : 1);
            xk_insert_timer(&t->Timer, rel, 0);
        }
        prev->NextWaitBlock = first;
        t->WaitBlockList = first;
        t->Alertable = alertable;
        t->WaitMode = mode;
        t->WaitIrql = old;
        t->WaitStatus = 0;
        t->WaitReason = reason;
        t->State = Waiting;
        if (t->Queue) xk_activate_waiter_queue(static_cast<KQUEUE*>(t->Queue));   // one fewer of its threads runs
        xk_swap_thread();
        waited = true;

        status = t->WaitStatus;
        if (status == STATUS_KERNEL_APC) continue;   // deliver it (loop top), then wait again
        if (status == X_STATUS_USER_APC) t->ApcState.UserApcPending = 1;
        break;
    }
    if (!waited) xk_adjust_quantum();
    xk_lower_irql(old);
    if (status == X_STATUS_USER_APC) xk_deliver_apcs(1);
    return status;
}

// ---- Exports: waits --------------------------------------------------------------

extern "C" NTSTATUS XBOXAPI KeWaitForSingleObject(void* object, ULONG reason, CHAR mode, BOOLEAN alertable,
                                                  LARGE_INTEGER* timeout) {
    KWAIT_BLOCK block;
    return xk_wait(1, &object, WaitAny, mode, alertable, timeout, &block, false, (UCHAR)reason);
}
XK_EXPORT(KeWaitForSingleObject);

extern "C" NTSTATUS XBOXAPI KeWaitForMultipleObjects(ULONG count, void** objects, ULONG wait_type,
                                                     ULONG reason, CHAR mode, BOOLEAN alertable,
                                                     LARGE_INTEGER* timeout, KWAIT_BLOCK* blocks) {
    KWAIT_BLOCK local[4];
    if (!blocks) {
        if (count > 4) xk_panic("KeWaitForMultipleObjects: %u objects and no wait blocks", count);
        blocks = local;
    }
    return xk_wait(count, objects, wait_type, mode, alertable, timeout, blocks, false, (UCHAR)reason);
}
XK_EXPORT(KeWaitForMultipleObjects);

extern "C" NTSTATUS XBOXAPI KeDelayExecutionThread(CHAR mode, BOOLEAN alertable, LARGE_INTEGER* interval) {
    return xk_wait(0, nullptr, WaitAny, mode, alertable, interval, nullptr, true, 4 /* DelayExecution */);
}
XK_EXPORT(KeDelayExecutionThread);

// ---- Exports: events --------------------------------------------------------------

extern "C" VOID XBOXAPI KeInitializeEvent(KEVENT* e, ULONG type, BOOLEAN state) {
    e->Header.Type = (UCHAR)type;   // NotificationEvent 0, SynchronizationEvent 1
    e->Header.Size = sizeof(KEVENT) / 4;
    e->Header.SignalState = state;
    list_init(&e->Header.WaitListHead);
}
XK_EXPORT(KeInitializeEvent);

extern "C" LONG XBOXAPI KeSetEvent(KEVENT* e, KPRIORITY increment, BOOLEAN wait) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    LONG was = e->Header.SignalState;
    if (!was) {
        e->Header.SignalState = 1;
        xk_wait_test(&e->Header, increment);
    }
    if (wait) {   // the caller waits next and keeps the lock until then
        XkThread* t = xk_thread();
        t->WaitNext = 1;
        t->WaitIrql = old;
    } else {
        xk_lower_irql(old);
    }
    return was;
}
XK_EXPORT(KeSetEvent);

extern "C" VOID XBOXAPI KeSetEventBoostPriority(KEVENT* e, XkThread** thread) {
    if (thread) *thread = nullptr;
    KeSetEvent(e, 1, 0);
}
XK_EXPORT(KeSetEventBoostPriority);

extern "C" LONG XBOXAPI KeResetEvent(KEVENT* e) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    LONG was = e->Header.SignalState;
    e->Header.SignalState = 0;
    xk_lower_irql(old);
    return was;
}
XK_EXPORT(KeResetEvent);

extern "C" LONG XBOXAPI KePulseEvent(KEVENT* e, KPRIORITY increment, BOOLEAN wait) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    LONG was = e->Header.SignalState;
    if (!was && !list_empty(&e->Header.WaitListHead)) {
        e->Header.SignalState = 1;
        xk_wait_test(&e->Header, increment);
    }
    e->Header.SignalState = 0;
    if (wait) {
        XkThread* t = xk_thread();
        t->WaitNext = 1;
        t->WaitIrql = old;
    } else {
        xk_lower_irql(old);
    }
    return was;
}
XK_EXPORT(KePulseEvent);

// ---- Exports: semaphores and mutants ----------------------------------------------

extern "C" VOID XBOXAPI KeInitializeSemaphore(KSEMAPHORE* s, LONG count, LONG limit) {
    s->Header.Type = SEMAPHORE;
    s->Header.Size = sizeof(KSEMAPHORE) / 4;
    s->Header.SignalState = count;
    list_init(&s->Header.WaitListHead);
    s->Limit = limit;
}
XK_EXPORT(KeInitializeSemaphore);

extern "C" LONG XBOXAPI KeReleaseSemaphore(KSEMAPHORE* s, KPRIORITY increment, LONG adjustment, BOOLEAN wait) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    LONG was = s->Header.SignalState;
    LONG now = was + adjustment;
    if (adjustment <= 0 || now > s->Limit || now < was) {
        xk_lower_irql(old);
        ExRaiseStatus(X_STATUS_SEMAPHORE_LIMIT_EXCEEDED);
        return was;
    }
    s->Header.SignalState = now;
    if (was == 0) xk_wait_test(&s->Header, increment);
    if (wait) {
        XkThread* t = xk_thread();
        t->WaitNext = 1;
        t->WaitIrql = old;
    } else {
        xk_lower_irql(old);
    }
    return was;
}
XK_EXPORT(KeReleaseSemaphore);

extern "C" VOID XBOXAPI KeInitializeMutant(KMUTANT* m, BOOLEAN initial_owner) {
    m->Header.Type = MUTANT;
    m->Header.Size = sizeof(KMUTANT) / 4;
    list_init(&m->Header.WaitListHead);
    m->Abandoned = 0;
    if (initial_owner) {
        XkThread* t = xk_thread();
        m->Header.SignalState = 0;
        m->OwnerThread = t;
        KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
        list_insert_head(&t->MutantListHead, &m->MutantListEntry);
        xk_lower_irql(old);
    } else {
        m->Header.SignalState = 1;
        m->OwnerThread = nullptr;
        list_init(&m->MutantListEntry);
    }
}
XK_EXPORT(KeInitializeMutant);

extern "C" LONG XBOXAPI KeReleaseMutant(KMUTANT* m, KPRIORITY increment, BOOLEAN abandoned, BOOLEAN wait) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    LONG was = m->Header.SignalState;
    if (abandoned) {
        m->Header.SignalState = 1;
        m->Abandoned = 1;
    } else {
        if (m->OwnerThread != xk_thread()) {
            xk_lower_irql(old);
                ExRaiseStatus(m->Abandoned ? X_STATUS_ABANDONED : X_STATUS_MUTANT_NOT_OWNED);
            return was;
        }
        ++m->Header.SignalState;
    }
    if (m->Header.SignalState == 1) {
        if (m->OwnerThread) list_remove(&m->MutantListEntry);
        m->OwnerThread = nullptr;
        xk_wait_test(&m->Header, increment);
    }
    if (wait) {
        XkThread* t = xk_thread();
        t->WaitNext = 1;
        t->WaitIrql = old;
    } else {
        xk_lower_irql(old);
    }
    return was;
}
XK_EXPORT(KeReleaseMutant);

// ---- Exports: alerts ------------------------------------------------------------------

// The Xbox's KeAlertThread and KeAlertResumeThread take a thread handle
// (NtAlertThread's signature).
static BOOLEAN alert(XkThread* t, CHAR mode) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    BOOLEAN was = t->Alerted[(int)mode];
    if (!was) {
        if (t->State == Waiting && t->Alertable && mode <= t->WaitMode)
            xk_unwait_thread(t, X_STATUS_ALERTED, 0);
        else
            t->Alerted[(int)mode] = 1;
    }
    xk_lower_irql(old);
    return was;
}

// Ordinals 92 and 93 take a thread handle (NtAlertThread's semantics).
extern "C" NTSTATUS XBOXAPI KeAlertThread(HANDLE handle) {
    void* t;
    NTSTATUS s = xk_ob_reference_handle(reinterpret_cast<ULONG_PTR>(handle), &PsThreadObjectType, &t);
    if (!XK_NT_SUCCESS(s)) return s;
    alert(static_cast<XkThread*>(t), 1);
    xk_ob_dereference(t);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(KeAlertThread);

extern "C" NTSTATUS XBOXAPI KeAlertResumeThread(HANDLE handle, PULONG previous) {
    void* t;
    NTSTATUS s = xk_ob_reference_handle(reinterpret_cast<ULONG_PTR>(handle), &PsThreadObjectType, &t);
    if (!XK_NT_SUCCESS(s)) return s;
    alert(static_cast<XkThread*>(t), 1);
    ULONG was = KeResumeThread(static_cast<XkThread*>(t));
    if (previous) *previous = was;
    xk_ob_dereference(t);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(KeAlertResumeThread);

extern "C" BOOLEAN XBOXAPI KeTestAlertThread(CHAR mode) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    XkThread* t = xk_thread();
    BOOLEAN was = t->Alerted[(int)mode];
    if (was) t->Alerted[(int)mode] = 0;
    else if (mode != 0 && !list_empty(&t->ApcState.ApcListHead[1])) t->ApcState.UserApcPending = 1;
    xk_lower_irql(old);
    return was;
}
XK_EXPORT(KeTestAlertThread);
