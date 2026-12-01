// SPDX-License-Identifier: GPL-2.0-or-later
//
// Asynchronous procedure calls.  Kernel APCs run when the target thread's
// IRQL drops below APC_LEVEL (a waiting thread is woken for them and waits
// again); user APCs run when the thread waits alertably in user mode, and
// the wait returns STATUS_USER_APC.  Everything is ring 0 on the Xbox, so
// a user APC is a plain call at the end of the wait.
#include "ke.h"

using KernelRoutine = void(XBOXAPI*)(KAPC*, void**, void**, void**, void**);
using NormalRoutine = void(XBOXAPI*)(void*, void*, void*);

extern "C" VOID XBOXAPI KeInitializeApc(KAPC* apc, XkThread* thread, void* kernel_routine, void* rundown_routine,
                                         void* normal_routine, CHAR mode, void* normal_context) {
    apc->Type = xboxkrnl::object_type::APC;
    apc->Thread = thread;
    apc->KernelRoutine = kernel_routine;
    apc->RundownRoutine = rundown_routine;
    apc->NormalRoutine = normal_routine;
    apc->Inserted = 0;
    if (normal_routine) {
        apc->ApcMode = mode;
        apc->NormalContext = normal_context;
    } else {   // a special kernel APC
        apc->ApcMode = 0;
        apc->NormalContext = nullptr;
    }
}
XK_EXPORT(KeInitializeApc);

extern "C" BOOLEAN XBOXAPI KeInsertQueueApc(KAPC* apc, void* arg1, void* arg2, KPRIORITY increment) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    XkThread* t = apc->Thread;
    if (apc->Inserted || !t->ApcState.ApcQueueable) {
        xk_lower_irql(old);
        return 0;
    }
    apc->Inserted = 1;
    apc->SystemArgument1 = arg1;
    apc->SystemArgument2 = arg2;
    int mode = apc->ApcMode ? 1 : 0;
    LIST_ENTRY* head = &t->ApcState.ApcListHead[mode];
    if (mode == 0 && !apc->NormalRoutine) {
        // Special kernel APCs go before the normal ones.
        LIST_ENTRY* e = head->Flink;
        while (e != head && !XK_CONTAINING(e, KAPC, ApcListEntry)->NormalRoutine) e = e->Flink;
        list_insert_tail(e, &apc->ApcListEntry);
    } else {
        list_insert_tail(head, &apc->ApcListEntry);
    }
    if (mode == 0) {
        t->ApcState.KernelApcPending = 1;
        if (t->State == Waiting && t->WaitIrql == PASSIVE_LEVEL &&
            (!apc->NormalRoutine || (!t->KernelApcDisable && !t->ApcState.KernelApcInProgress)))
            xk_unwait_thread(t, STATUS_KERNEL_APC, increment);
    } else if (t->State == Waiting && t->WaitMode != 0 && t->Alertable) {
        t->ApcState.UserApcPending = 1;
        xk_unwait_thread(t, X_STATUS_USER_APC, increment);
    }
    xk_lower_irql(old);
    return 1;
}
XK_EXPORT(KeInsertQueueApc);

// Takes a queued APC off its thread's queue (an object that holds it is
// being deleted).  Returns whether it was queued.
BOOLEAN xk_remove_queued_apc(KAPC* apc) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    const BOOLEAN was = apc->Inserted;
    if (was) {
        list_remove(&apc->ApcListEntry);
        apc->Inserted = 0;
    }
    xk_lower_irql(old);
    return was;
}

// Kernel APCs at APC_LEVEL (mode 0) or user APCs at PASSIVE_LEVEL (mode 1),
// for the current thread.
void xk_deliver_apcs(CHAR mode) {
    XkThread* t = xk_thread();
    for (;;) {
        KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
        LIST_ENTRY* head = &t->ApcState.ApcListHead[mode ? 1 : 0];
        if (list_empty(head)) {
            if (mode) t->ApcState.UserApcPending = 0;
            else t->ApcState.KernelApcPending = 0;
            xk_lower_irql(old);
            return;
        }
        KAPC* apc = XK_CONTAINING(head->Flink, KAPC, ApcListEntry);
        if (!mode && apc->NormalRoutine && (t->KernelApcDisable || t->ApcState.KernelApcInProgress)) {
            // Only special APCs may run now; none are left in front.
            t->ApcState.KernelApcPending = 0;
            xk_lower_irql(old);
            return;
        }
        list_remove(&apc->ApcListEntry);
        apc->Inserted = 0;
        void* normal = apc->NormalRoutine;
        void* context = apc->NormalContext;
        void* a1 = apc->SystemArgument1;
        void* a2 = apc->SystemArgument2;
        auto kernel = reinterpret_cast<KernelRoutine>(apc->KernelRoutine);
        xk_lower_irql(old);
        if (kernel) kernel(apc, &normal, &context, &a1, &a2);   // may free the APC
        if (normal) {
            if (!mode) {   // a normal kernel APC runs at PASSIVE_LEVEL
                t->ApcState.KernelApcInProgress = 1;
                KIRQL apc_irql = xk_pcr.Irql;
                xk_pcr.Irql = PASSIVE_LEVEL;
                reinterpret_cast<NormalRoutine>(normal)(context, a1, a2);
                xk_pcr.Irql = apc_irql;
                t->ApcState.KernelApcInProgress = 0;
            } else {
                reinterpret_cast<NormalRoutine>(normal)(context, a1, a2);
            }
        }
    }
}
