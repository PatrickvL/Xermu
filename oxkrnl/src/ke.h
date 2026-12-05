// SPDX-License-Identifier: GPL-2.0-or-later
//
// Kernel executive core (Ke/Ki): threads, the scheduler, IRQLs, DPCs, APCs,
// dispatcher objects and waits.  Single processor.
//
// Structure layouts are the Xbox kernel's (Cxbx-Reloaded's types.h,
// nboxkrnl): titles allocate these objects and look inside some of them.
//
// Locking: dispatcher state (ready queues, wait lists, signal states,
// timers) is only touched at DISPATCH_LEVEL, never from a hardware ISR;
// raising to DISPATCH_LEVEL is the dispatcher lock.  A hardware ISR only
// queues DPCs.
#pragma once

#include "kernel.h"

// ---- IRQLs --------------------------------------------------------------------
constexpr KIRQL PASSIVE_LEVEL = 0, APC_LEVEL = 1, DISPATCH_LEVEL = 2, PROFILE_LEVEL = 26, CLOCK_LEVEL = 28,
                SYNCH_LEVEL = 28, HIGH_LEVEL = 31;

// ---- Objects ------------------------------------------------------------------------

struct KWAIT_BLOCK {
    LIST_ENTRY WaitListEntry;     // 0x00 in the object's WaitListHead
    struct XkThread* Thread;      // 0x08
    void* Object;                 // 0x0C
    KWAIT_BLOCK* NextWaitBlock;   // 0x10 ring of the thread's blocks
    USHORT WaitKey;               // 0x14 status when this block satisfies the wait
    UCHAR WaitType;               // 0x16 WaitAll (0) or WaitAny (1)
    UCHAR SpareByte;
};
static_assert(sizeof(KWAIT_BLOCK) == 0x18);
enum { WaitAll = 0, WaitAny = 1 };

struct KEVENT {
    DISPATCHER_HEADER Header;
};
struct KSEMAPHORE {
    DISPATCHER_HEADER Header;
    LONG Limit;
};
struct KMUTANT {
    DISPATCHER_HEADER Header;
    LIST_ENTRY MutantListEntry;   // 0x10 in the owner's MutantListHead
    struct XkThread* OwnerThread; // 0x18
    BOOLEAN Abandoned;            // 0x1C
};
static_assert(sizeof(KMUTANT) == 0x20);

struct KAPC {
    USHORT Type;                  // 0x00
    CHAR ApcMode;                 // 0x02 KernelMode (0) or UserMode (1)
    BOOLEAN Inserted;             // 0x03
    struct XkThread* Thread;      // 0x04
    LIST_ENTRY ApcListEntry;      // 0x08
    void* KernelRoutine;          // 0x10
    void* RundownRoutine;         // 0x14
    void* NormalRoutine;          // 0x18
    void* NormalContext;          // 0x1C
    void* SystemArgument1;        // 0x20
    void* SystemArgument2;        // 0x24
};
static_assert(sizeof(KAPC) == 0x28);

struct KAPC_STATE {
    LIST_ENTRY ApcListHead[2];    // kernel, user
    void* Process;
    UCHAR KernelApcInProgress;
    UCHAR KernelApcPending;
    UCHAR UserApcPending;
    UCHAR ApcQueueable;
};
static_assert(sizeof(KAPC_STATE) == 0x18);

// The Xbox KPROCESS: the kernel has two, the system process (every thread
// but the idle thread) and the idle process.
struct XkProcess {
    LIST_ENTRY ReadyListHead;     // 0x00
    LIST_ENTRY ThreadListHead;    // 0x08 the threads, linked by KTHREAD.ThreadListEntry
    ULONG StackCount;             // 0x10
    LONG ThreadQuantum;           // 0x14
    CHAR BasePriority;            // 0x18
    BOOLEAN DisableBoost;         // 0x19
    BOOLEAN DisableQuantum;       // 0x1A
};
static_assert(sizeof(XkProcess) == 0x1C);
extern XkProcess xk_system_process, xk_idle_process;

// KTHREAD followed by the rest of ETHREAD.
enum ThreadState : UCHAR { Initialized, Ready, Running, Standby, Terminated, Waiting, Transition };

struct XkThread {
    DISPATCHER_HEADER Header;     // 0x00
    LIST_ENTRY MutantListHead;    // 0x10
    ULONG KernelTime;             // 0x18
    ULONG StackBase;              // 0x1C
    ULONG StackLimit;             // 0x20
    ULONG KernelStack;            // 0x24 saved ESP while switched out
    void* TlsData;                // 0x28
    UCHAR State;                  // 0x2C
    BOOLEAN Alerted[2];           // 0x2D
    BOOLEAN Alertable;            // 0x2F
    UCHAR NpxState;               // 0x30
    CHAR Saturation;              // 0x31
    CHAR Priority;                // 0x32
    UCHAR Padding;                // 0x33
    KAPC_STATE ApcState;          // 0x34
    ULONG ContextSwitches;        // 0x4C
    LONG WaitStatus;              // 0x50
    KIRQL WaitIrql;               // 0x54
    CHAR WaitMode;                // 0x55
    BOOLEAN WaitNext;             // 0x56
    UCHAR WaitReason;             // 0x57
    KWAIT_BLOCK* WaitBlockList;   // 0x58
    LIST_ENTRY WaitListEntry;     // 0x5C ready queue link
    ULONG WaitTime;               // 0x64
    ULONG KernelApcDisable;       // 0x68
    LONG Quantum;                 // 0x6C
    CHAR BasePriority;            // 0x70
    UCHAR DecrementCount;         // 0x71
    CHAR PriorityDecrement;       // 0x72
    BOOLEAN DisableBoost;         // 0x73
    UCHAR NpxIrql;                // 0x74
    CHAR SuspendCount;            // 0x75
    BOOLEAN Preempted;            // 0x76
    BOOLEAN HasTerminated;        // 0x77
    void* Queue;                  // 0x78
    LIST_ENTRY QueueListEntry;    // 0x7C
    void* NpxArea;                // 0x84 (reserved on the Xbox) our FXSAVE area, 16-byte aligned
    KTIMER Timer;                 // 0x88 wait timeouts
    KWAIT_BLOCK TimerWaitBlock;   // 0xB0
    KAPC SuspendApc;              // 0xC8
    KSEMAPHORE SuspendSemaphore;  // 0xF0
    LIST_ENTRY ThreadListEntry;   // 0x104
    ULONG StackAllocation;        // 0x10C (padding on the Xbox) the stack's system memory (its limit)
    // ETHREAD
    LARGE_INTEGER CreateTime;     // 0x110
    LARGE_INTEGER ExitTime;       // 0x118
    NTSTATUS ExitStatus;          // 0x120
    LIST_ENTRY ReaperLink;        // 0x124
    ULONG UniqueThread;           // 0x12C
    void* StartAddress;           // 0x130
    LIST_ENTRY IrpList;           // 0x134
    void* DebugData;              // 0x13C
};
static_assert(__builtin_offsetof(XkThread, TlsData) == 0x28);
static_assert(__builtin_offsetof(XkThread, ApcState) == 0x34);
static_assert(__builtin_offsetof(XkThread, WaitStatus) == 0x50);
static_assert(__builtin_offsetof(XkThread, WaitListEntry) == 0x5C);
static_assert(__builtin_offsetof(XkThread, BasePriority) == 0x70);
static_assert(__builtin_offsetof(XkThread, Timer) == 0x88);
static_assert(__builtin_offsetof(XkThread, TimerWaitBlock) == 0xB0);
static_assert(__builtin_offsetof(XkThread, SuspendApc) == 0xC8);
static_assert(__builtin_offsetof(XkThread, ThreadListEntry) == 0x104);
static_assert(__builtin_offsetof(XkThread, CreateTime) == 0x110);
static_assert(__builtin_offsetof(XkThread, UniqueThread) == 0x12C);
static_assert(__builtin_offsetof(XkThread, DebugData) == 0x13C);
constexpr ULONG ETHREAD_SIZE = 0x140;   // the title's thread extension follows this
static_assert(sizeof(XkThread) == ETHREAD_SIZE);

// ---- Processor control region (FS:0) ----------------------------------------------
struct XkNtTib {
    ULONG ExceptionList;          // 0x00 head of the SEH chain
    ULONG StackBase;              // 0x04
    ULONG StackLimit;             // 0x08
    ULONG SubSystemTib;           // 0x0C
    ULONG FiberData;              // 0x10
    ULONG ArbitraryUserPointer;   // 0x14
    ULONG Self;                   // 0x18
};
struct XkKprcb {
    XkThread* CurrentThread;      // KPCR+0x28
    XkThread* NextThread;         // KPCR+0x2C
    XkThread* IdleThread;         // KPCR+0x30
    XkThread* NpxThread;          // KPCR+0x34
    ULONG Unknown1[6];
    LIST_ENTRY DpcListHead;       // KPCR+0x50
    ULONG DpcRoutineActive;       // KPCR+0x58
    UCHAR Unknown[0x224];
};
struct XkKpcr {
    XkNtTib NtTib;                // 0x00
    XkKpcr* SelfPcr;              // 0x1C
    XkKprcb* Prcb;                // 0x20
    KIRQL Irql;                   // 0x24
    UCHAR pad[3];
    XkKprcb PrcbData;             // 0x28
};
static_assert(__builtin_offsetof(XkKpcr, PrcbData) == xboxkrnl::kpcr::PRCB_DATA);
static_assert(__builtin_offsetof(XkKpcr, SelfPcr) == xboxkrnl::kpcr::SELF_PCR);
static_assert(__builtin_offsetof(XkKpcr, Prcb) == xboxkrnl::kpcr::PRCB);
static_assert(__builtin_offsetof(XkNtTib, Self) == xboxkrnl::kpcr::NT_TIB_SELF);
static_assert(__builtin_offsetof(XkKpcr, PrcbData.DpcListHead) == 0x50);
static_assert(__builtin_offsetof(XkThread, StackBase) == xboxkrnl::kthread::STACK_BASE);
static_assert(__builtin_offsetof(XkThread, StackLimit) == xboxkrnl::kthread::STACK_LIMIT);
static_assert(__builtin_offsetof(XkThread, TlsData) == xboxkrnl::kthread::TLS_DATA);
extern XkKpcr xk_pcr;

constexpr ULONG XK_NPX_AREA = 0x210;      // FX_SAVE_AREA at the top of every thread stack

// Status a wait returns when a kernel APC interrupted it (internal).
constexpr LONG STATUS_KERNEL_APC = 0x100;

// ---- Lists ------------------------------------------------------------------------
inline void list_init(LIST_ENTRY* h) { h->Flink = h->Blink = h; }
inline bool list_empty(const LIST_ENTRY* h) { return h->Flink == h; }
inline void list_insert_tail(LIST_ENTRY* h, LIST_ENTRY* e) {
    e->Flink = h;
    e->Blink = h->Blink;
    h->Blink->Flink = e;
    h->Blink = e;
}
inline void list_insert_head(LIST_ENTRY* h, LIST_ENTRY* e) {
    e->Flink = h->Flink;
    e->Blink = h;
    h->Flink->Blink = e;
    h->Flink = e;
}
inline void list_remove(LIST_ENTRY* e) {
    e->Blink->Flink = e->Flink;
    e->Flink->Blink = e->Blink;
    e->Flink = e->Blink = e;
}
inline LIST_ENTRY* list_remove_head(LIST_ENTRY* h) {
    LIST_ENTRY* e = h->Flink;
    list_remove(e);
    return e;
}
#define XK_CONTAINING(ptr, type, field) \
    reinterpret_cast<type*>(reinterpret_cast<char*>(ptr) - __builtin_offsetof(type, field))

// The NT names of the list primitives, for the object and I/O managers.
using PLIST_ENTRY = LIST_ENTRY*;
inline VOID InitializeListHead(PLIST_ENTRY Head) { list_init(Head); }
inline BOOLEAN IsListEmpty(const LIST_ENTRY* Head) { return list_empty(Head); }
inline VOID InsertTailList(PLIST_ENTRY Head, PLIST_ENTRY Entry) { list_insert_tail(Head, Entry); }
inline VOID InsertHeadList(PLIST_ENTRY Head, PLIST_ENTRY Entry) { list_insert_head(Head, Entry); }
inline BOOLEAN RemoveEntryList(PLIST_ENTRY Entry) {   // TRUE if the list is now empty
    BOOLEAN empty = (Entry->Flink == Entry->Blink);
    list_remove(Entry);
    return empty;
}
inline PLIST_ENTRY RemoveHeadList(PLIST_ENTRY Head) { return list_remove_head(Head); }

// ---- NT names of Ke types and values ----------------------------------------------
using PKDPC = KDPC*;
using PKAPC = KAPC*;
using PKEVENT = KEVENT*;
using PKSEMAPHORE = KSEMAPHORE*;
using PETHREAD = XkThread*;   // KTHREAD and ETHREAD are one structure here
using KPROCESSOR_MODE = CHAR;
enum { KernelMode = 0, UserMode = 1 };
enum { NotificationEvent = 0, SynchronizationEvent = 1 };        // EVENT_TYPE
enum { Executive = 0, UserRequest = 6, WrExecutive = 7 };        // KWAIT_REASON
constexpr ULONG MULTIPLE_IRP_COMPLETE_REQUESTS = 0x44;           // bug check code

// APC routine pointer types (KAPC itself stores them as void*).
using PKNORMAL_ROUTINE = VOID(XBOXAPI*)(PVOID NormalContext, PVOID SystemArgument1, PVOID SystemArgument2);
using PKKERNEL_ROUTINE = VOID(XBOXAPI*)(PKAPC Apc, PKNORMAL_ROUTINE* NormalRoutine, PVOID* NormalContext,
                                        PVOID* SystemArgument1, PVOID* SystemArgument2);
using PKRUNDOWN_ROUTINE = VOID(XBOXAPI*)(PKAPC Apc);

// ---- IRQL and software interrupts (dispatch.cpp) ----------------------------------
KIRQL xk_irql();
KIRQL xk_raise_irql(KIRQL irql);
void xk_lower_irql(KIRQL irql);
void xk_request_dispatch();             // reschedule at the next drop below DISPATCH_LEVEL
void xk_end_of_interrupt(KIRQL old_irql);   // end of a hardware ISR, interrupts off
extern "C" void FASTCALL KfLowerIrql(KIRQL);
extern "C" KIRQL FASTCALL KfRaiseIrql(KIRQL);

// ---- Threads and the scheduler (thread.cpp) ---------------------------------------
XkThread* xk_thread();                   // the current thread
bool xk_thread_may_wait();               // a thread runs that may block (not boot, not idle)
void xk_sched_init();                    // the boot thread becomes the idle thread
// Fills a thread whose memory is zeroed: stack [stack_limit, stack_base) with
// the FXSAVE area and `tls_size` TLS bytes at its top.  It starts in
// `start(arg1, arg2, arg3)` at PASSIVE_LEVEL with interrupts on.
void xk_init_thread(XkThread* t, ULONG stack_limit, ULONG stack_base, ULONG tls_size, KPRIORITY priority,
                    void (*start)(void*, void*, void*), void* arg1, void* arg2, void* arg3);
NTSTATUS xk_suspend_thread(XkThread* t, ULONG* previous);   // STATUS_SUSPEND_COUNT_EXCEEDED at 127
void xk_ready_thread(XkThread* t);       // at DISPATCH_LEVEL
void xk_swap_thread();                   // block the current thread (state set), run the next; DISPATCH_LEVEL
void xk_reschedule();                    // preempt the current thread if one should run instead; interrupts off
void xk_quantum_tick();                  // clock ISR
void xk_adjust_quantum();                // a wait that did not block, at DISPATCH_LEVEL
void xk_unwait_priority(XkThread* t, KPRIORITY increment);   // boost and wait charge, DISPATCH_LEVEL
[[noreturn]] void xk_terminate_current_thread(NTSTATUS status);
[[noreturn]] void xk_idle_loop();
void xk_start_thread_reports();   // with the trace on: every thread, every 10 s of guest time
void xk_reap_threads();
ULONG xk_live_thread_count();

// ---- Dispatcher objects and waits (wait.cpp) ---------------------------------------
void xk_wait_test(DISPATCHER_HEADER* object, KPRIORITY increment);   // DISPATCH_LEVEL
void xk_unwait_thread(XkThread* t, LONG status, KPRIORITY increment); // DISPATCH_LEVEL
LONG xk_wait(ULONG count, void* const* objects, ULONG wait_type, CHAR mode, BOOLEAN alertable,
             const LARGE_INTEGER* timeout, KWAIT_BLOCK* blocks, bool delay, UCHAR reason = 0 /* Executive */);

// ---- Queues (queue.cpp) ----------------------------------------------------------------
struct KQUEUE {
    DISPATCHER_HEADER Header;     // 0x00 SignalState: the number of entries
    LIST_ENTRY EntryListHead;     // 0x10
    ULONG CurrentCount;           // 0x18 the queue's threads that run
    ULONG MaximumCount;           // 0x1C
    LIST_ENTRY ThreadListHead;    // 0x20
};
static_assert(sizeof(KQUEUE) == 0x28);
extern "C" VOID XBOXAPI KeInitializeQueue(KQUEUE* q, ULONG count);
extern "C" LONG XBOXAPI KeInsertQueue(KQUEUE* q, LIST_ENTRY* entry);
extern "C" LONG XBOXAPI KeInsertHeadQueue(KQUEUE* q, LIST_ENTRY* entry);
extern "C" LIST_ENTRY* XBOXAPI KeRemoveQueue(KQUEUE* q, CHAR mode, LARGE_INTEGER* timeout);
extern "C" LIST_ENTRY* XBOXAPI KeRundownQueue(KQUEUE* q);
void xk_activate_waiter_queue(KQUEUE* q);   // a thread of the queue blocks; DISPATCH_LEVEL
void xk_queue_thread_exit(XkThread* t);     // the thread leaves its queue; DISPATCH_LEVEL

// ---- Timers (clock.cpp) -------------------------------------------------------------
bool xk_insert_timer(KTIMER* t, LARGE_INTEGER due, LONG period);   // DISPATCH_LEVEL; false if already due
void xk_remove_timer(KTIMER* t);

// ---- APCs (apc.cpp) --------------------------------------------------------------------
BOOLEAN xk_remove_queued_apc(KAPC* apc);   // any IRQL up to DISPATCH_LEVEL
void xk_deliver_apcs(CHAR mode);          // APC_LEVEL (kernel) or PASSIVE_LEVEL (user)

// ---- Device queues (io/device_queue.cpp) ------------------------------------------------
struct KDEVICE_QUEUE {
    CSHORT Type;
    UCHAR Size;
    BOOLEAN Busy;
    LIST_ENTRY DeviceListHead;
};
using PKDEVICE_QUEUE = KDEVICE_QUEUE*;

struct KDEVICE_QUEUE_ENTRY {
    LIST_ENTRY DeviceListEntry;
    ULONG SortKey;
    BOOLEAN Inserted;
};
using PKDEVICE_QUEUE_ENTRY = KDEVICE_QUEUE_ENTRY*;

constexpr CSHORT XK_DEVICE_QUEUE_OBJECT = 20;   // KOBJECTS: DeviceQueueObject

extern "C" VOID XBOXAPI KeInitializeDeviceQueue(KDEVICE_QUEUE* queue);
extern "C" BOOLEAN XBOXAPI KeInsertDeviceQueue(KDEVICE_QUEUE* queue, KDEVICE_QUEUE_ENTRY* entry);
extern "C" BOOLEAN XBOXAPI KeInsertByKeyDeviceQueue(KDEVICE_QUEUE* queue, KDEVICE_QUEUE_ENTRY* entry, ULONG sort_key);
extern "C" KDEVICE_QUEUE_ENTRY* XBOXAPI KeRemoveDeviceQueue(KDEVICE_QUEUE* queue);
extern "C" KDEVICE_QUEUE_ENTRY* XBOXAPI KeRemoveByKeyDeviceQueue(KDEVICE_QUEUE* queue, ULONG sort_key);

// ---- DPCs (dispatch.cpp) ---------------------------------------------------------------
extern "C" BOOLEAN XBOXAPI KeInsertQueueDpc(KDPC* dpc, void* arg1, void* arg2);
extern "C" BOOLEAN XBOXAPI KeRemoveQueueDpc(KDPC* dpc);

// ---- Exports used across files --------------------------------------------------------
extern "C" XkThread* XBOXAPI KeGetCurrentThread();
extern "C" KIRQL XBOXAPI KeRaiseIrqlToDpcLevel();
extern "C" KIRQL XBOXAPI KeGetCurrentIrql();
extern "C" VOID XBOXAPI KeEnterCriticalRegion();
extern "C" VOID XBOXAPI KeLeaveCriticalRegion();
extern "C" VOID XBOXAPI KeBugCheckEx(ULONG code, ULONG p1, ULONG p2, ULONG p3, ULONG p4);
extern "C" NTSTATUS XBOXAPI KeDelayExecutionThread(CHAR mode, BOOLEAN alertable, LARGE_INTEGER* interval);
extern "C" VOID XBOXAPI KeInitializeApc(KAPC* apc, XkThread* thread, void* kernel_routine, void* rundown_routine,
                                        void* normal_routine, CHAR mode, void* normal_context);
extern "C" BOOLEAN XBOXAPI KeInsertQueueApc(KAPC* apc, void* arg1, void* arg2, KPRIORITY increment);
extern "C" LONG XBOXAPI KeSetEvent(KEVENT* event, KPRIORITY increment, BOOLEAN wait);
extern "C" VOID XBOXAPI KeInitializeEvent(KEVENT* event, ULONG type, BOOLEAN state);
extern "C" VOID XBOXAPI KeInitializeSemaphore(KSEMAPHORE* semaphore, LONG count, LONG limit);
extern "C" LONG XBOXAPI KeReleaseSemaphore(KSEMAPHORE* semaphore, KPRIORITY increment, LONG adjustment, BOOLEAN wait);
extern "C" VOID XBOXAPI KeQuerySystemTime(LARGE_INTEGER* time);
extern "C" VOID XBOXAPI ExRaiseStatus(NTSTATUS status);
extern "C" ULONG XBOXAPI KeResumeThread(XkThread* t);
extern "C" ULONG XBOXAPI KeSuspendThread(XkThread* t);
extern "C" VOID XBOXAPI PsTerminateSystemThread(NTSTATUS status);
extern "C" VOID XBOXAPI KeInitializeDpc(KDPC* dpc, void* routine, void* context);
extern "C" NTSTATUS XBOXAPI KeWaitForSingleObject(void* object, ULONG reason, CHAR mode, BOOLEAN alertable,
                                                  LARGE_INTEGER* timeout);
extern "C" NTSTATUS XBOXAPI KeWaitForMultipleObjects(ULONG count, void** objects, ULONG wait_type, ULONG reason,
                                                     CHAR mode, BOOLEAN alertable, LARGE_INTEGER* timeout,
                                                     KWAIT_BLOCK* blocks);
extern "C" LONG XBOXAPI KeResetEvent(KEVENT* event);
extern "C" LONG XBOXAPI KePulseEvent(KEVENT* event, KPRIORITY increment, BOOLEAN wait);
extern "C" VOID XBOXAPI KeInitializeMutant(KMUTANT* mutant, BOOLEAN initial_owner);
extern "C" LONG XBOXAPI KeReleaseMutant(KMUTANT* mutant, KPRIORITY increment, BOOLEAN abandoned, BOOLEAN wait);
extern "C" VOID XBOXAPI KeInitializeTimerEx(KTIMER* timer, ULONG type);
extern "C" BOOLEAN XBOXAPI KeSetTimer(KTIMER* timer, LARGE_INTEGER due_time, KDPC* dpc);
extern "C" LONG XBOXAPI KeSetBasePriorityThread(XkThread* t, LONG increment);
extern "C" KPRIORITY XBOXAPI KeSetPriorityThread(XkThread* t, KPRIORITY priority);
extern "C" ULONG XBOXAPI KeSetDisableBoostThread(XkThread* t, ULONG disable);
extern "C" BOOLEAN XBOXAPI KeSetTimerEx(KTIMER* timer, LARGE_INTEGER due_time, LONG period, KDPC* dpc);
extern "C" BOOLEAN XBOXAPI KeCancelTimer(KTIMER* timer);
