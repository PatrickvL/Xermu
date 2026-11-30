// SPDX-License-Identifier: GPL-2.0-or-later
//
// Threads and the scheduler: 32 priorities, round robin within a priority
// with a quantum, preemption by higher priorities, an idle thread (the boot
// thread once start-up is done), suspension through the thread's suspend
// APC and semaphore, and a reaper for terminated threads.
#include "ke.h"

namespace {

constexpr LONG QUANTUM_TICKS = 20;            // clock ticks per time slice
constexpr USHORT DEFAULT_MXCSR = 0x1F80;

LIST_ENTRY g_ready[32];
ULONG g_ready_summary;                        // bit n: g_ready[n] not empty
LIST_ENTRY g_reaper;                          // terminated threads to free
XkThread g_idle;
alignas(16) UCHAR g_idle_npx[512];
alignas(16) UCHAR g_npx_template[512];        // FXSAVE image of a fresh FPU

extern "C" void xk_swap_context(XkThread* old, XkThread* nw);
extern "C" void xk_thread_trampoline();

int highest_ready() { return g_ready_summary ? 31 - __builtin_clz(g_ready_summary) : -1; }

void insert_ready(XkThread* t, bool head) {
    t->State = Ready;
    if (head) list_insert_head(&g_ready[(int)t->Priority], &t->WaitListEntry);
    else list_insert_tail(&g_ready[(int)t->Priority], &t->WaitListEntry);
    g_ready_summary |= 1u << t->Priority;
}

XkThread* remove_highest() {
    int p = highest_ready();
    if (p < 0) return nullptr;
    LIST_ENTRY* e = list_remove_head(&g_ready[p]);
    if (list_empty(&g_ready[p])) g_ready_summary &= ~(1u << p);
    return XK_CONTAINING(e, XkThread, WaitListEntry);
}

void remove_ready(XkThread* t) {
    list_remove(&t->WaitListEntry);
    if (list_empty(&g_ready[(int)t->Priority])) g_ready_summary &= ~(1u << t->Priority);
}

// Interrupts off.
void switch_to(XkThread* next) {
    XkThread* cur = xk_pcr.PrcbData.CurrentThread;
    next->State = Running;
    if (next == cur) return;
    if (cur->NpxArea) __asm__ volatile("fxsave (%0)" ::"r"(cur->NpxArea) : "memory");
    xk_pcr.PrcbData.CurrentThread = next;
    xk_pcr.NtTib.StackBase = next->StackBase - XK_NPX_AREA;
    xk_pcr.NtTib.StackLimit = next->StackLimit;
    ++next->ContextSwitches;
    if (next->NpxArea) __asm__ volatile("fxrstor (%0)" ::"r"(next->NpxArea) : "memory");
    xk_swap_context(cur, next);
}

// The suspend APC: a normal kernel APC whose routine waits on the
// thread's suspend semaphore until KeResumeThread releases it.
void XBOXAPI suspend_kernel_routine(KAPC*, void**, void**, void**, void**) {}
void XBOXAPI suspend_normal_routine(void*, void*, void*) {
    XkThread* t = xk_thread();
    KeWaitForSingleObject(&t->SuspendSemaphore, 2 /* Suspended */, 0, 0, nullptr);
}

}  // namespace

extern "C" VOID XBOXAPI KeInitializeApc(KAPC* apc, XkThread* thread, void* kernel_routine, void* rundown_routine,
                                         void* normal_routine, CHAR mode, void* normal_context);
extern "C" BOOLEAN XBOXAPI KeInsertQueueApc(KAPC* apc, void* arg1, void* arg2, KPRIORITY increment);
extern "C" VOID XBOXAPI KeInitializeSemaphore(KSEMAPHORE* s, LONG count, LONG limit);
extern "C" LONG XBOXAPI KeReleaseSemaphore(KSEMAPHORE* s, KPRIORITY increment, LONG adjustment, BOOLEAN wait);
void xk_ob_dereference(void* object);

XkThread* xk_thread() { return xk_pcr.PrcbData.CurrentThread; }

void xk_sched_init() {
    for (auto& q : g_ready) list_init(&q);
    list_init(&g_reaper);
    // A fresh FPU image for new threads.
    USHORT cw = 0x027F;
    ULONG mxcsr = DEFAULT_MXCSR;
    __asm__ volatile("fninit; fldcw %0; ldmxcsr %1; fxsave (%2)" ::"m"(cw), "m"(mxcsr), "r"(g_npx_template)
                     : "memory");
    // The boot thread is the idle thread from now on.
    XkThread* t = &g_idle;
    t->Header.Type = xboxkrnl::object_type::THREAD;
    t->Header.Size = sizeof(XkThread) / 4;
    list_init(&t->Header.WaitListHead);
    list_init(&t->MutantListHead);
    list_init(&t->ApcState.ApcListHead[0]);
    list_init(&t->ApcState.ApcListHead[1]);
    list_init(&t->WaitListEntry);
    list_init(&t->IrpList);
    t->StackBase = xk_pcr.NtTib.StackBase + XK_NPX_AREA;
    t->StackLimit = xk_pcr.NtTib.StackLimit;
    t->State = Running;
    t->Priority = t->BasePriority = 0;
    t->NpxArea = g_idle_npx;
    t->UniqueThread = 0;
    xk_pcr.PrcbData.CurrentThread = t;
    xk_pcr.PrcbData.IdleThread = t;
}

void xk_init_thread(XkThread* t, ULONG stack_limit, ULONG stack_base, ULONG tls_size, KPRIORITY priority,
                    void (*start)(void*, void*, void*), void* arg1, void* arg2, void* arg3) {
    t->Header.Type = xboxkrnl::object_type::THREAD;
    t->Header.Size = sizeof(XkThread) / 4;
    list_init(&t->Header.WaitListHead);
    list_init(&t->MutantListHead);
    list_init(&t->ApcState.ApcListHead[0]);
    list_init(&t->ApcState.ApcListHead[1]);
    list_init(&t->WaitListEntry);
    list_init(&t->QueueListEntry);
    list_init(&t->ThreadListEntry);
    list_init(&t->ReaperLink);
    list_init(&t->IrpList);
    list_init(&t->TimerWaitBlock.WaitListEntry);
    t->ApcState.ApcQueueable = 1;
    t->StackBase = stack_base;
    t->StackLimit = stack_limit;
    t->Priority = t->BasePriority = (CHAR)priority;
    t->Quantum = QUANTUM_TICKS;
    t->State = Initialized;
    KeInitializeSemaphore(&t->SuspendSemaphore, 0, 2);
    KeInitializeApc(&t->SuspendApc, t, reinterpret_cast<void*>(suspend_kernel_routine), nullptr,
                    reinterpret_cast<void*>(suspend_normal_routine), 0, nullptr);
    t->Timer.Header.Type = xboxkrnl::object_type::TIMER_NOTIFICATION;
    list_init(&t->Timer.Header.WaitListHead);
    list_init(&t->Timer.TimerListEntry);

    // Top of the stack: the FXSAVE area, right below it the TLS data, as the
    // Xbox kernel lays them out.  KPCR.NtTib.StackBase (the FXSAVE area's
    // start) is then just above TlsData: compiled TLS accesses read
    // [StackBase + index * 4] with the negative index XAPI computes from the
    // TLS size, so no padding may sit in between.
    ULONG npx = stack_base - XK_NPX_AREA;
    t->NpxArea = reinterpret_cast<void*>((npx + 15) & ~15u);
    memcpy(t->NpxArea, g_npx_template, 512);
    ULONG sp = npx;
    if (tls_size) {
        sp -= (tls_size + 3) & ~3u;
        t->TlsData = reinterpret_cast<void*>(sp);
        sp &= ~15u;
    }

    // The frame xk_swap_context pops: FS:[0], EDI, ESI, EBX, EBP, return.
    auto* frame = reinterpret_cast<ULONG*>(sp) - 6;
    frame[0] = 0xFFFFFFFF;                   // empty SEH chain
    frame[1] = (ULONG)arg3;                  // EDI
    frame[2] = (ULONG)arg2;                  // ESI
    frame[3] = (ULONG)arg1;                  // EBX
    frame[4] = (ULONG)start;                 // EBP
    frame[5] = (ULONG)xk_thread_trampoline;
    t->KernelStack = (ULONG)frame;
}

// First code of every new thread: we arrive at DISPATCH_LEVEL with
// interrupts off, from a context switch.
extern "C" [[noreturn]] void XKCDECL xk_thread_startup(void (*start)(void*, void*, void*), void* a1, void* a2,
                                                        void* a3) {
    xk_lower_irql(PASSIVE_LEVEL);
    xk_sti();
    start(a1, a2, a3);
    xk_terminate_current_thread(X_STATUS_SUCCESS);
}

void xk_ready_thread(XkThread* t) {
    XkThread* cur = xk_pcr.PrcbData.CurrentThread;
    insert_ready(t, false);
    if (cur == &g_idle || t->Priority > cur->Priority) xk_request_dispatch();
}

void xk_swap_thread() {
    ULONG flags = xk_save_flags_cli();
    XkThread* next = remove_highest();
    switch_to(next ? next : &g_idle);
    xk_restore_flags(flags);
}

void xk_reschedule() {
    XkThread* cur = xk_pcr.PrcbData.CurrentThread;
    int best = highest_ready();
    if (best < 0) return;
    bool quantum_end = cur->Quantum <= 0;
    if (cur != &g_idle && cur->State == Running && best < cur->Priority) return;
    if (cur != &g_idle && cur->State == Running && best == cur->Priority && !quantum_end) return;
    XkThread* next = remove_highest();
    if (cur != &g_idle && cur->State == Running) {
        if (quantum_end) cur->Quantum = QUANTUM_TICKS;
        insert_ready(cur, !quantum_end);
    }
    switch_to(next);
}

void xk_quantum_tick() {
    XkThread* cur = xk_pcr.PrcbData.CurrentThread;
    ++cur->KernelTime;
    if (cur == &g_idle) return;
    if (--cur->Quantum <= 0 && highest_ready() >= cur->Priority) xk_request_dispatch();
}

void xk_terminate_current_thread(NTSTATUS status) {
    xk_raise_irql(DISPATCH_LEVEL);
    XkThread* t = xk_pcr.PrcbData.CurrentThread;
    if (t == &g_idle) xk_panic("the idle thread terminated");
    t->ExitStatus = status;
    t->HasTerminated = 1;
    t->ApcState.ApcQueueable = 0;
    // Owned mutants are abandoned.
    while (!list_empty(&t->MutantListHead)) {
        KMUTANT* m = XK_CONTAINING(list_remove_head(&t->MutantListHead), KMUTANT, MutantListEntry);
        m->Header.SignalState = 1;
        m->Abandoned = 1;
        m->OwnerThread = nullptr;
        xk_wait_test(&m->Header, 0);
    }
    t->Header.SignalState = 1;
    xk_wait_test(&t->Header, 0);
    t->State = Terminated;
    list_insert_tail(&g_reaper, &t->ReaperLink);
    xk_swap_thread();
    xk_panic("a terminated thread ran again");
}

void xk_reap_threads() {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    while (!list_empty(&g_reaper)) {
        XkThread* t = XK_CONTAINING(list_remove_head(&g_reaper), XkThread, ReaperLink);
        if (t->StackAllocation) xk_free_pages(t->StackAllocation);
        t->StackAllocation = 0;
        t->NpxArea = nullptr;
        xk_ob_dereference(t);   // the reference the running thread held
    }
    xk_lower_irql(old);
}

void xk_idle_loop() {
    xk_lower_irql(PASSIVE_LEVEL);
    for (;;) {
        xk_reap_threads();
        __asm__ volatile("sti; hlt" ::: "memory");
    }
}

// ---- Exports ------------------------------------------------------------------

extern "C" LONG XBOXAPI KeQueryBasePriorityThread(XkThread* t) { return t->BasePriority; }
XK_EXPORT(KeQueryBasePriorityThread);

static void set_priority(XkThread* t, KPRIORITY p) {
    if (p < 0) p = 0;
    if (p > 31) p = 31;
    if (t->Priority == p) return;
    if (t->State == Ready) {
        remove_ready(t);
        t->Priority = (CHAR)p;
        insert_ready(t, false);
        if (t->Priority > xk_thread()->Priority) xk_request_dispatch();
    } else {
        t->Priority = (CHAR)p;
        if (t == xk_thread() && highest_ready() > p) xk_request_dispatch();
    }
}

extern "C" KPRIORITY XBOXAPI KeSetPriorityThread(XkThread* t, KPRIORITY priority) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    KPRIORITY was = t->Priority;
    set_priority(t, priority);
    xk_lower_irql(old);
    return was;
}
XK_EXPORT(KeSetPriorityThread);

// Base priority increments are relative to the normal priority (8), as
// the title-side thread priorities are.  Returns the old increment.
extern "C" LONG XBOXAPI KeSetBasePriorityThread(XkThread* t, LONG increment) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    LONG was = t->BasePriority - 8;
    LONG base = 8 + increment;
    if (increment >= 16) base = 31;        // "time critical"
    if (increment <= -16) base = 1;        // "idle"
    if (base < 1) base = 1;
    if (base > 31) base = 31;
    t->BasePriority = (CHAR)base;
    set_priority(t, base);
    xk_lower_irql(old);
    return was;
}
XK_EXPORT(KeSetBasePriorityThread);

extern "C" BOOLEAN XBOXAPI KeSetDisableBoostThread(XkThread* t, BOOLEAN disable) {
    BOOLEAN was = t->DisableBoost;
    t->DisableBoost = disable;
    return was;
}
XK_EXPORT(KeSetDisableBoostThread);

extern "C" ULONG XBOXAPI KeSuspendThread(XkThread* t) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    ULONG was = (ULONG)t->SuspendCount;
    if (t->ApcState.ApcQueueable && was < 127) {
        ++t->SuspendCount;
        // The suspend APC still queued from an earlier suspend has a resume's
        // count waiting for it in the semaphore: take that back instead (as
        // NT does), or suspend/resume cycles before the thread runs overrun
        // the semaphore's limit (Kabuki Warriors, Gunvalkyrie).
        if (was == 0) {
            if (!t->SuspendApc.Inserted) KeInsertQueueApc(&t->SuspendApc, nullptr, nullptr, 0);
            else if (t->SuspendSemaphore.Header.SignalState > 0) --t->SuspendSemaphore.Header.SignalState;
        }
    }
    xk_lower_irql(old);
    return was;
}
XK_EXPORT(KeSuspendThread);

extern "C" ULONG XBOXAPI KeResumeThread(XkThread* t) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    ULONG was = (ULONG)t->SuspendCount;
    if (was) {
        if (--t->SuspendCount == 0) KeReleaseSemaphore(&t->SuspendSemaphore, 0, 1, 0);
    }
    xk_lower_irql(old);
    return was;
}
XK_EXPORT(KeResumeThread);

extern "C" NTSTATUS XBOXAPI NtYieldExecution() {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    XkThread* t = xk_thread();
    NTSTATUS status = 0x40000024;   // STATUS_NO_YIELD_PERFORMED
    if (highest_ready() >= t->Priority) {
        t->Quantum = 0;
        xk_request_dispatch();
        status = X_STATUS_SUCCESS;
    }
    xk_lower_irql(old);
    return status;
}
XK_EXPORT(NtYieldExecution);
