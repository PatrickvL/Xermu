// SPDX-License-Identifier: GPL-2.0-or-later
//
// Kernel queues (KQUEUE) and the I/O completion objects built on them.
//
// A queue holds entries and counts the threads associated with it that are
// running (CurrentCount, at most MaximumCount).  KeRemoveQueue takes an
// entry while fewer than MaximumCount of its threads run, and otherwise
// waits on the queue; KeInsertQueue hands a new entry straight to the
// thread that waited last.  A queue's thread that blocks on anything else
// stops counting until its wait ends, which lets another waiter take an
// entry (NT's KiActivateWaiterQueue).  An I/O completion object is a queue
// of completion packets: NtSetIoCompletion / IoSetIoCompletion queue one,
// as does an asynchronous request with an APC context on a file associated
// with the object (FileCompletionInformation); NtRemoveIoCompletion takes
// one.  Semantics as NT's; not checked against a console beyond the Xbox
// kernel test suite's IoCompletionObjectType test.
#include "io/io.hpp"

namespace {

constexpr UCHAR WR_QUEUE = 15;   // KWAIT_REASON WrQueue

struct CompletionPacket {
    LIST_ENTRY ListEntry;
    PVOID KeyContext;
    PVOID ApcContext;
    NTSTATUS Status;
    ULONG_PTR Information;
};

constexpr ULONG PACKET_TAG = 0x706D6F43;   // "Comp"

}  // namespace

extern "C" VOID XBOXAPI xk_delete_io_completion(PVOID object);
extern "C" OBJECT_TYPE IoCompletionObjectType = {ExAllocatePoolWithTag, ExFreePool, nullptr, xk_delete_io_completion,
                                                 nullptr, nullptr, 0x706D6F43 /* "Comp" */};
XK_EXPORT_DATA(IoCompletionObjectType);

// A thread of the queue blocks or leaves it: one fewer runs, so a waiter
// may take a queued entry.  DISPATCH_LEVEL.
void xk_activate_waiter_queue(KQUEUE* q) {
    --q->CurrentCount;
    if (q->CurrentCount < q->MaximumCount && !list_empty(&q->EntryListHead) &&
        !list_empty(&q->Header.WaitListHead)) {
        LIST_ENTRY* e = list_remove_head(&q->EntryListHead);
        e->Flink = nullptr;
        --q->Header.SignalState;
        KWAIT_BLOCK* b = XK_CONTAINING(q->Header.WaitListHead.Blink, KWAIT_BLOCK, WaitListEntry);
        xk_unwait_thread(b->Thread, (LONG)(ULONG)e, 0);   // counts it again
    }
}

// The current thread terminates: it leaves its queue.  DISPATCH_LEVEL.
void xk_queue_thread_exit(XkThread* t) {
    if (auto* q = static_cast<KQUEUE*>(t->Queue)) {
        list_remove(&t->QueueListEntry);
        t->Queue = nullptr;
        xk_activate_waiter_queue(q);
    }
}

namespace {

LONG insert_queue(KQUEUE* q, LIST_ENTRY* entry, bool head) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    const LONG was = q->Header.SignalState;
    XkThread* cur = xk_thread();
    LIST_ENTRY* w = q->Header.WaitListHead.Blink;
    // The last waiter takes it, unless enough of the queue's threads run or
    // the caller is one of them that took its last entry from this queue.
    if (w != &q->Header.WaitListHead && q->CurrentCount < q->MaximumCount &&
        (cur->Queue != q || cur->WaitReason != WR_QUEUE)) {
        XkThread* t = XK_CONTAINING(w, KWAIT_BLOCK, WaitListEntry)->Thread;
        if (KWAIT_BLOCK* b = t->WaitBlockList) {
            do {
                list_remove(&b->WaitListEntry);
                b = b->NextWaitBlock;
            } while (b != t->WaitBlockList);
        }
        t->WaitBlockList = nullptr;
        if (t->Timer.Header.Inserted) xk_remove_timer(&t->Timer);
        t->WaitStatus = (LONG)(ULONG)entry;
        t->WaitReason = 0;
        ++q->CurrentCount;
        xk_ready_thread(t);   // no boost, as NT readies it
    } else {
        ++q->Header.SignalState;
        if (head) list_insert_head(&q->EntryListHead, entry);
        else list_insert_tail(&q->EntryListHead, entry);
    }
    xk_lower_irql(old);
    return was;
}

}  // namespace

// ---- Exports: queues ------------------------------------------------------------------

extern "C" VOID XBOXAPI KeInitializeQueue(KQUEUE* q, ULONG count) {
    q->Header.Type = xboxkrnl::object_type::QUEUE;
    q->Header.Size = sizeof(KQUEUE) / 4;
    q->Header.SignalState = 0;
    list_init(&q->Header.WaitListHead);
    list_init(&q->EntryListHead);
    q->CurrentCount = 0;
    q->MaximumCount = count ? count : 1;   // one processor
    list_init(&q->ThreadListHead);
}
XK_EXPORT(KeInitializeQueue);

// Return the number of entries queued before.
extern "C" LONG XBOXAPI KeInsertQueue(KQUEUE* q, LIST_ENTRY* entry) { return insert_queue(q, entry, false); }
XK_EXPORT(KeInsertQueue);

extern "C" LONG XBOXAPI KeInsertHeadQueue(KQUEUE* q, LIST_ENTRY* entry) { return insert_queue(q, entry, true); }
XK_EXPORT(KeInsertHeadQueue);

// Returns an entry, or STATUS_TIMEOUT / STATUS_USER_APC cast to a pointer.
// The caller becomes one of the queue's threads (leaving another queue).
extern "C" LIST_ENTRY* XBOXAPI KeRemoveQueue(KQUEUE* q, CHAR mode, LARGE_INTEGER* timeout) {
    XkThread* t = xk_thread();
    KIRQL old;
    if (t->WaitNext) {
        t->WaitNext = 0;
        old = t->WaitIrql;
    } else {
        old = xk_raise_irql(DISPATCH_LEVEL);
    }
    auto* prev = static_cast<KQUEUE*>(t->Queue);
    t->Queue = q;
    if (prev != q) {
        if (prev) {
            list_remove(&t->QueueListEntry);
            xk_activate_waiter_queue(prev);
        }
        list_insert_tail(&q->ThreadListHead, &t->QueueListEntry);
    } else {
        --q->CurrentCount;
    }

    ULONGLONG deadline = 0;
    if (timeout) {
        if (timeout->QuadPart <= 0) {
            deadline = xk_interrupt_time() + (ULONGLONG)(-timeout->QuadPart);
        } else {
            LARGE_INTEGER sys;
            KeQuerySystemTime(&sys);
            deadline = xk_interrupt_time() + ((ULONGLONG)timeout->QuadPart > (ULONGLONG)sys.QuadPart
                                                  ? (ULONGLONG)timeout->QuadPart - (ULONGLONG)sys.QuadPart : 0);
        }
    }

    LIST_ENTRY* result;
    for (;;) {
        if (!list_empty(&q->EntryListHead) && q->CurrentCount < q->MaximumCount) {
            --q->Header.SignalState;
            ++q->CurrentCount;
            result = list_remove_head(&q->EntryListHead);
            result->Flink = nullptr;
            break;
        }
        if (t->ApcState.KernelApcPending && old < APC_LEVEL && !t->KernelApcDisable &&
            !t->ApcState.KernelApcInProgress) {
            xk_lower_irql(old);   // runs it
            xk_raise_irql(DISPATCH_LEVEL);
            continue;
        }
        if (mode != 0 && t->ApcState.UserApcPending) {
            ++q->CurrentCount;
            result = reinterpret_cast<LIST_ENTRY*>(X_STATUS_USER_APC);
            break;
        }
        if (timeout && deadline <= xk_interrupt_time()) {
            ++q->CurrentCount;
            result = reinterpret_cast<LIST_ENTRY*>(X_STATUS_TIMEOUT);
            break;
        }
        KWAIT_BLOCK block;
        block.Thread = t;
        block.Object = q;
        block.WaitKey = 0;
        block.WaitType = WaitAny;
        list_insert_tail(&q->Header.WaitListHead, &block.WaitListEntry);
        block.NextWaitBlock = &block;
        if (timeout) {
            KWAIT_BLOCK* b = &t->TimerWaitBlock;
            b->Thread = t;
            b->Object = &t->Timer;
            b->WaitKey = (USHORT)X_STATUS_TIMEOUT;
            b->WaitType = WaitAny;
            t->Timer.Header.SignalState = 0;
            list_insert_tail(&t->Timer.Header.WaitListHead, &b->WaitListEntry);
            block.NextWaitBlock = b;
            b->NextWaitBlock = &block;
            LARGE_INTEGER rel;
            ULONGLONG now = xk_interrupt_time();
            rel.QuadPart = -(LONGLONG)(deadline > now ? deadline - now : 1);
            xk_insert_timer(&t->Timer, rel, 0);
        }
        t->WaitBlockList = &block;
        t->Alertable = 0;
        t->WaitMode = mode;
        t->WaitIrql = old;
        t->WaitStatus = 0;
        t->WaitReason = WR_QUEUE;
        t->State = Waiting;
        xk_swap_thread();
        const LONG status = t->WaitStatus;
        if (status != STATUS_KERNEL_APC) {   // an entry, a timeout or a user APC; counted as running again
            result = reinterpret_cast<LIST_ENTRY*>((ULONG)status);
            break;
        }
        --q->CurrentCount;   // the unwait counted it; deliver the APC (loop top) and wait again
    }
    xk_lower_irql(old);
    return result;
}
XK_EXPORT(KeRemoveQueue);

// Empties the queue: returns its entries as a list without a head (null
// when there were none) and detaches its threads.
extern "C" LIST_ENTRY* XBOXAPI KeRundownQueue(KQUEUE* q) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    LIST_ENTRY* first = nullptr;
    if (!list_empty(&q->EntryListHead)) {
        first = q->EntryListHead.Flink;
        list_remove(&q->EntryListHead);
    }
    while (!list_empty(&q->ThreadListHead)) {
        LIST_ENTRY* e = list_remove_head(&q->ThreadListHead);
        XK_CONTAINING(e, XkThread, QueueListEntry)->Queue = nullptr;
    }
    xk_lower_irql(old);
    return first;
}
XK_EXPORT(KeRundownQueue);

// ---- Exports: I/O completion -------------------------------------------------------------

extern "C" VOID XBOXAPI xk_delete_io_completion(PVOID object) {
    LIST_ENTRY* first = KeRundownQueue(static_cast<KQUEUE*>(object));
    if (!first) return;
    LIST_ENTRY* e = first;
    do {
        LIST_ENTRY* next = e->Flink;
        ExFreePool(XK_CONTAINING(e, CompletionPacket, ListEntry));
        e = next;
    } while (e != first);
}

extern "C" NTSTATUS XBOXAPI IoSetIoCompletion(PVOID completion, PVOID key_context, PVOID apc_context,
                                              NTSTATUS status, ULONG_PTR information) {
    auto* p = static_cast<CompletionPacket*>(ExAllocatePoolWithTag(sizeof(CompletionPacket), PACKET_TAG));
    if (!p) return X_STATUS_INSUFFICIENT_RESOURCES;
    p->KeyContext = key_context;
    p->ApcContext = apc_context;
    p->Status = status;
    p->Information = information;
    KeInsertQueue(static_cast<KQUEUE*>(completion), &p->ListEntry);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(IoSetIoCompletion);

extern "C" NTSTATUS XBOXAPI NtCreateIoCompletion(PHANDLE handle, ACCESS_MASK, POBJECT_ATTRIBUTES attributes,
                                                 ULONG count) {
    PVOID object = nullptr;
    NTSTATUS s = ObCreateObject(&IoCompletionObjectType, attributes, sizeof(KQUEUE), &object);
    if (!NT_SUCCESS(s)) return s;
    KeInitializeQueue(static_cast<KQUEUE*>(object), count);
    HANDLE h = nullptr;
    s = ObInsertObject(object, attributes, 0, &h);
    *handle = h;
    return s;
}
XK_EXPORT(NtCreateIoCompletion);

extern "C" NTSTATUS XBOXAPI NtSetIoCompletion(HANDLE handle, PVOID key_context, PVOID apc_context, NTSTATUS status,
                                              ULONG_PTR information) {
    PVOID object;
    NTSTATUS s = ObReferenceObjectByHandle(handle, &IoCompletionObjectType, &object);
    if (!NT_SUCCESS(s)) return s;
    s = IoSetIoCompletion(object, key_context, apc_context, status, information);
    ObfDereferenceObject(object);
    return s;
}
XK_EXPORT(NtSetIoCompletion);

// Waits as a caller in user mode does (a user APC already pending ends it).
extern "C" NTSTATUS XBOXAPI NtRemoveIoCompletion(HANDLE handle, PVOID* key_context, PVOID* apc_context,
                                                 IO_STATUS_BLOCK* iosb, LARGE_INTEGER* timeout) {
    PVOID object;
    NTSTATUS s = ObReferenceObjectByHandle(handle, &IoCompletionObjectType, &object);
    if (!NT_SUCCESS(s)) return s;
    LIST_ENTRY* e = KeRemoveQueue(static_cast<KQUEUE*>(object), 1 /* UserMode */, timeout);
    if ((ULONG)e == (ULONG)X_STATUS_TIMEOUT || (ULONG)e == (ULONG)X_STATUS_USER_APC) {
        s = (NTSTATUS)(ULONG)e;
        if (s == X_STATUS_USER_APC) xk_deliver_apcs(1);   // as on the return to user mode
    } else {
        auto* p = XK_CONTAINING(e, CompletionPacket, ListEntry);
        *key_context = p->KeyContext;
        *apc_context = p->ApcContext;
        iosb->Status = p->Status;
        iosb->Information = p->Information;
        ExFreePool(p);
        s = X_STATUS_SUCCESS;
    }
    ObfDereferenceObject(object);
    return s;
}
XK_EXPORT(NtRemoveIoCompletion);

// IO_COMPLETION_BASIC_INFORMATION: the number of queued packets.
extern "C" NTSTATUS XBOXAPI NtQueryIoCompletion(HANDLE handle, LONG* depth) {
    PVOID object;
    NTSTATUS s = ObReferenceObjectByHandle(handle, &IoCompletionObjectType, &object);
    if (!NT_SUCCESS(s)) return s;
    *depth = static_cast<KQUEUE*>(object)->Header.SignalState;
    ObfDereferenceObject(object);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtQueryIoCompletion);
