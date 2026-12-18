// SPDX-License-Identifier: GPL-2.0-or-later
//
// Threads and the scheduler: 32 priorities, round robin within a priority
// with a quantum, preemption by higher priorities, an idle thread (the boot
// thread once start-up is done), suspension through the thread's suspend
// APC and semaphore, and a reaper for terminated threads.
#include "ke.h"
#include "ps.h"

namespace {

// A time slice in quantum units: a clock tick (1 ms) takes 3, a wait 10, so
// 20 ms or 6 waits (a new thread's KTHREAD Quantum reads 60; kernel test
// suite 234 on the retail kernel: 6 zero-timeout polls end it).
constexpr LONG QUANTUM_TICKS = 60;
constexpr LONG CLOCK_QUANTUM_TICKS = 3;
constexpr LONG WAIT_QUANTUM_TICKS = 10;
constexpr CHAR LOW_REALTIME_PRIORITY = 16;
constexpr ULONG MAXIMUM_SUSPEND_COUNT = 127;
constexpr CHAR TIME_CRITICAL_BASE_PRIORITY = 14;
constexpr USHORT DEFAULT_MXCSR = 0x1F80;

LIST_ENTRY g_ready[32];
bool g_quantum_ended;                         // the running thread goes behind its priority's ready threads
ULONG g_ready_summary;                        // bit n: g_ready[n] not empty
LIST_ENTRY g_reaper;                          // terminated threads to free
LIST_ENTRY& g_threads = xk_system_process.ThreadListHead;   // every thread but the idle thread, until reaped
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

void xk_ob_dereference(void* object);

// The system process holds every thread but the idle thread.
XkProcess xk_system_process, xk_idle_process;

XkThread* xk_thread() { return xk_pcr.PrcbData.CurrentThread; }

// Before the scheduler starts there is no thread, and the idle thread never
// blocks: neither may wait on an object.
bool xk_thread_may_wait() {
    XkThread* t = xk_thread();
    return t && t != &g_idle;
}

void xk_sched_init() {
    for (auto& q : g_ready) list_init(&q);
    list_init(&g_reaper);
    XkProcess* processes[] = {&xk_system_process, &xk_idle_process};
    for (XkProcess* p : processes) {
        list_init(&p->ReadyListHead);
        list_init(&p->ThreadListHead);
        p->ThreadQuantum = QUANTUM_TICKS;
    }
    xk_system_process.BasePriority = 8;   // NORMAL_BASE_PRIORITY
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
    t->ApcState.Process = &xk_idle_process;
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
    t->ApcState.Process = &xk_system_process;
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
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    list_insert_tail(&g_threads, &t->ThreadListEntry);
    xk_lower_irql(old);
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
    const bool quantum_end = g_quantum_ended;
    g_quantum_ended = false;
    int best = highest_ready();
    if (best < 0) return;
    if (cur != &g_idle && cur->State == Running && best < cur->Priority) return;
    if (cur != &g_idle && cur->State == Running && best == cur->Priority && !quantum_end) return;
    XkThread* next = remove_highest();
    if (cur != &g_idle && cur->State == Running) insert_ready(cur, !quantum_end);
    switch_to(next);
}

// End of the running thread's quantum, as NT's KiQuantumEnd: a fresh
// quantum, a boosted priority one step back towards the base, and another
// thread of at least that priority gets the processor.
static void quantum_end(XkThread* cur) {
    cur->Quantum = QUANTUM_TICKS;
    if (cur->Priority < LOW_REALTIME_PRIORITY && cur->Priority > cur->BasePriority) --cur->Priority;
    if (highest_ready() >= cur->Priority) {
        g_quantum_ended = true;
        xk_request_dispatch();
    }
}

void xk_quantum_tick() {
    XkThread* cur = xk_pcr.PrcbData.CurrentThread;
    ++cur->KernelTime;
    if (cur == &g_idle) return;
    cur->Quantum -= CLOCK_QUANTUM_TICKS;
    if (cur->Quantum <= 0) quantum_end(cur);
}

// A wait that did not block charges the waiter as NT's KiAdjustQuantumThread
// does (below the real-time priorities, unless time critical).
void xk_adjust_quantum() {
    XkThread* cur = xk_pcr.PrcbData.CurrentThread;
    if (cur == &g_idle || cur->Priority >= LOW_REALTIME_PRIORITY || cur->BasePriority >= TIME_CRITICAL_BASE_PRIORITY)
        return;
    cur->Quantum -= WAIT_QUANTUM_TICKS;
    if (cur->Quantum <= 0) quantum_end(cur);
}

// A thread whose wait is satisfied, as NT's KiUnwaitThread treats it below
// the real-time priorities: boosted to base + increment (up to 15) unless
// boosts are disabled, charged for the wait, and on a spent quantum given a
// fresh one and one step of the boost back.  Real-time threads get a fresh
// quantum.
void xk_unwait_priority(XkThread* t, KPRIORITY increment) {
    if (t->Priority >= LOW_REALTIME_PRIORITY) {
        t->Quantum = QUANTUM_TICKS;
        return;
    }
    if (!t->DisableBoost) {
        LONG boosted = t->BasePriority + increment;
        if (boosted > t->Priority) t->Priority = (CHAR)(boosted >= LOW_REALTIME_PRIORITY ? LOW_REALTIME_PRIORITY - 1 : boosted);
    }
    if (t->BasePriority >= TIME_CRITICAL_BASE_PRIORITY) {
        t->Quantum = QUANTUM_TICKS;
        return;
    }
    t->Quantum -= WAIT_QUANTUM_TICKS;
    if (t->Quantum <= 0) {
        t->Quantum = QUANTUM_TICKS;
        if (t->Priority > t->BasePriority) --t->Priority;
    }
}

void xk_terminate_current_thread(NTSTATUS status) {
    XkThread* t = xk_pcr.PrcbData.CurrentThread;
    if (t == &g_idle) xk_panic("the idle thread terminated");
    if (t->UniqueThread) {   // the notify routines run at PASSIVE_LEVEL, as in NT's PsTerminateSystemThread
        xk_lower_irql(PASSIVE_LEVEL);
        xk_notify_thread(t, false);
    }
    xk_raise_irql(DISPATCH_LEVEL);
    t->ExitStatus = status;
    t->HasTerminated = 1;
    t->ApcState.ApcQueueable = 0;
    xk_queue_thread_exit(t);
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

// Threads that exist and have not terminated (the idle thread not counted).
ULONG xk_live_thread_count() {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    ULONG n = 0;
    for (LIST_ENTRY* e = g_threads.Flink; e != &g_threads; e = e->Flink)
        n += XK_CONTAINING(e, XkThread, ThreadListEntry)->State != Terminated;
    xk_lower_irql(old);
    return n;
}

void xk_reap_threads() {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    while (!list_empty(&g_reaper)) {
        XkThread* t = XK_CONTAINING(list_remove_head(&g_reaper), XkThread, ReaperLink);
        list_remove(&t->ThreadListEntry);
        list_init(&t->ThreadListEntry);
        if (t->StackAllocation) xk_free_system_pages(t->StackAllocation);
        t->StackAllocation = 0;
        t->NpxArea = nullptr;
        xk_ob_dereference(t);   // the reference the running thread held
    }
    xk_lower_irql(old);
}

// ---- Stall report ---------------------------------------------------------------
// With the export trace on, the idle thread reports every thread once the
// processor has idled for STALL_TICKS straight (no thread ran): each one's
// state, what it waits on and the return addresses on its stack, so a
// title that waits forever shows what for.

namespace {

constexpr ULONG STALL_TICKS = 5000;   // 5 s of guest time

const char* state_name(UCHAR s) {
    static const char* const names[] = {"init", "ready", "running", "standby", "terminated", "waiting", "transition"};
    return s < 7 ? names[s] : "?";
}

const char* object_name(UCHAR type) {
    switch (type) {
    case xboxkrnl::object_type::EVENT_NOTIFICATION: return "notification event";
    case xboxkrnl::object_type::EVENT_SYNCHRONIZATION: return "synchronization event";
    case xboxkrnl::object_type::MUTANT: return "mutant";
    case xboxkrnl::object_type::SEMAPHORE: return "semaphore";
    case xboxkrnl::object_type::THREAD: return "thread";
    case xboxkrnl::object_type::TIMER_NOTIFICATION: return "notification timer";
    case xboxkrnl::object_type::TIMER_SYNCHRONIZATION: return "synchronization timer";
    default: return "object";
    }
}

bool stack_word(const XkThread* t, ULONG va, ULONG* out) {
    if (va < t->StackLimit || va + 4 > t->StackBase || (va & 3)) return false;
    *out = *reinterpret_cast<const ULONG*>(va);
    return true;
}

void report_thread(const XkThread* t) {
    xk_printf("xboxkrnl: thread %p id %u start %p: %s, priority %d, suspend %d, wait reason %u\n", t,
              t->UniqueThread, t->StartAddress, state_name(t->State), t->Priority, t->SuspendCount, t->WaitReason);
    if (t->State == Waiting && t->WaitBlockList) {
        const KWAIT_BLOCK* b = t->WaitBlockList;
        for (int n = 0; n < 8; ++n) {
            const auto* h = static_cast<const DISPATCHER_HEADER*>(b->Object);
            xk_printf("xboxkrnl:   waits (%s) on %s %p, signal state %d\n", b->WaitType == WaitAny ? "any" : "all",
                      object_name(h->Type), h, h->SignalState);
            b = b->NextWaitBlock;
            if (!b || b == t->WaitBlockList) break;
        }
    }
    // Saved frame: FS:[0], EDI, ESI, EBX, EBP, return; then the EBP chain.
    ULONG ebp = 0, ret = 0;
    if (!stack_word(t, t->KernelStack + 16, &ebp) || !stack_word(t, t->KernelStack + 20, &ret)) return;
    xk_printf("xboxkrnl:   stack: %p", (void*)ret);
    for (int n = 0; n < 12; ++n) {
        ULONG next = 0;
        if (!stack_word(t, ebp + 4, &ret) || !stack_word(t, ebp, &next)) break;
        xk_printf(" %p", (void*)ret);
        if (next <= ebp) break;
        ebp = next;
    }
    xk_printf("\n");
}

void report_all_threads() {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    for (LIST_ENTRY* e = g_threads.Flink; e != &g_threads; e = e->Flink)
        report_thread(XK_CONTAINING(e, XkThread, ThreadListEntry));
    xk_lower_irql(old);
}

void report_threads(ULONG idle_ms) {
    xk_printf("xboxkrnl: idle for %u ms with every thread blocked:\n", idle_ms);
    report_all_threads();
}

// A thread that polls with Sleep(0) or spins keeps the idle thread from
// ever running, so with the trace on a timer also reports every thread
// every REPORT_PERIOD_MS of guest time (the running thread's stack is
// where it last switched out).
constexpr LONG REPORT_PERIOD_MS = 10000;
KTIMER g_report_timer;
KDPC g_report_dpc;

void XBOXAPI report_dpc(KDPC*, void*, void*, void*) {
    xk_printf("xboxkrnl: threads at tick %u:\n", KeTickCount);
    report_all_threads();
}

}  // namespace

void xk_start_thread_reports() {
    KeInitializeTimerEx(&g_report_timer, 0 /*NotificationTimer*/);
    KeInitializeDpc(&g_report_dpc, reinterpret_cast<void*>(report_dpc), nullptr);
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)REPORT_PERIOD_MS * 10000;   // relative, 100 ns units
    KeSetTimerEx(&g_report_timer, due, REPORT_PERIOD_MS, &g_report_dpc);
}

void xk_idle_loop() {
    xk_lower_irql(PASSIVE_LEVEL);
    ULONG switches = g_idle.ContextSwitches, since = KeTickCount;
    bool reported = false;
    for (;;) {
        xk_reap_threads();
        __asm__ volatile("sti; hlt" ::: "memory");
        if (!xk_trace_enabled()) continue;
        if (g_idle.ContextSwitches != switches) {   // a thread ran since
            switches = g_idle.ContextSwitches;
            since = KeTickCount;
            reported = false;
        }
        else if (!reported && KeTickCount - since >= STALL_TICKS) {
            report_threads(KeTickCount - since);
            reported = true;
        }
    }
}

// ---- Exports ------------------------------------------------------------------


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

// NT's KeBoostPriorityThread: a thread below the real-time priorities rises
// to its base + increment (at most 15) with a fresh quantum, if that is
// higher than where it is.
extern "C" NTSTATUS XBOXAPI KeBoostPriorityThread(XkThread* t, KPRIORITY increment) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    if (t->Priority < LOW_REALTIME_PRIORITY) {
        LONG boosted = t->BasePriority + increment;
        if (boosted >= LOW_REALTIME_PRIORITY) boosted = LOW_REALTIME_PRIORITY - 1;
        if (boosted > t->Priority) {
            t->Quantum = QUANTUM_TICKS;
            set_priority(t, boosted);
        }
    }
    xk_lower_irql(old);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(KeBoostPriorityThread);

// KPROCESS.BasePriority: the old value back, the new one recorded.  Threads
// keep their priorities (NT moves them with the process base; not done
// here, untested against a console).
extern "C" KPRIORITY XBOXAPI KeSetPriorityProcess(XkProcess* process, KPRIORITY priority) {
    if (!process) return 8;
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    const KPRIORITY was = process->BasePriority;
    process->BasePriority = (CHAR)priority;
    xk_lower_irql(old);
    return was;
}
XK_EXPORT(KeSetPriorityProcess);

// Base priority increments are relative to the process's base priority (8,
// the normal priority), as NT keeps them: an increment of 16 or more
// (XAPI's THREAD_PRIORITY_TIME_CRITICAL / IDLE pass +-16) saturates the
// thread, which then reports +-16 as its increment, and in a process of
// the variable class (below 16) the base stays within 1-15.  Returns the
// old increment.  The current priority keeps its distance from the base
// (an unwait boost survives a base change), as NT's does.  This follows
// NT's documented rule; real hardware has not been compared.
constexpr LONG PROCESS_BASE_PRIORITY = 8;
constexpr LONG SATURATION_INCREMENT = 16;   // (HIGH_PRIORITY + 1) / 2

static LONG base_increment(const XkThread* t) {
    if (t->Saturation) return SATURATION_INCREMENT * t->Saturation;
    return t->BasePriority - PROCESS_BASE_PRIORITY;
}

extern "C" LONG XBOXAPI KeQueryBasePriorityThread(XkThread* t) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    LONG increment = base_increment(t);
    xk_lower_irql(old);
    return increment;
}
XK_EXPORT(KeQueryBasePriorityThread);

extern "C" LONG XBOXAPI KeSetBasePriorityThread(XkThread* t, LONG increment) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    LONG was = base_increment(t);
    t->Saturation = 0;
    if (increment >= SATURATION_INCREMENT) t->Saturation = 1;
    else if (increment <= -SATURATION_INCREMENT) t->Saturation = -1;
    LONG base = PROCESS_BASE_PRIORITY + increment;
    if (base >= LOW_REALTIME_PRIORITY) base = LOW_REALTIME_PRIORITY - 1;
    else if (base <= 0) base = 1;
    // The priority moves with the base, so a boost above the old base stays
    // above the new one; a saturated thread runs at its base (15 or 1); the
    // result stays in the variable class (1-15).  A new priority gets a
    // fresh quantum.
    LONG priority = t->Saturation ? base : t->Priority + (base - t->BasePriority);
    if (priority >= LOW_REALTIME_PRIORITY) priority = LOW_REALTIME_PRIORITY - 1;
    else if (priority < 1) priority = 1;
    t->BasePriority = (CHAR)base;
    if (priority != t->Priority) t->Quantum = QUANTUM_TICKS;
    set_priority(t, priority);
    xk_lower_irql(old);
    return was;
}
XK_EXPORT(KeSetBasePriorityThread);

// Returns a LOGICAL (32-bit), the previous DisableBoost, as NT's does (Xbox
// kernel test suite 144 saw stale upper bits with a BOOLEAN return).
extern "C" ULONG XBOXAPI KeSetDisableBoostThread(XkThread* t, ULONG disable) {
    ULONG was = t->DisableBoost;
    t->DisableBoost = disable;
    return was;
}
XK_EXPORT(KeSetDisableBoostThread);

// Suspends `t` once more; false (count unchanged) at the limit of 127.
static bool suspend_thread(XkThread* t, ULONG* previous) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    ULONG was = (ULONG)t->SuspendCount;
    *previous = was;
    if (was == MAXIMUM_SUSPEND_COUNT) {
        xk_lower_irql(old);
        return false;
    }
    if (t->ApcState.ApcQueueable) {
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
    return true;
}

// At the limit it raises STATUS_SUSPEND_COUNT_EXCEEDED, as NT does and an
// NTSC console does in the Xbox kernel test suite (127 suspends succeed).
extern "C" ULONG XBOXAPI KeSuspendThread(XkThread* t) {
    ULONG was;
    if (!suspend_thread(t, &was)) ExRaiseStatus(X_STATUS_SUSPEND_COUNT_EXCEEDED);
    return was;
}

NTSTATUS xk_suspend_thread(XkThread* t, ULONG* previous) {
    return suspend_thread(t, previous) ? X_STATUS_SUCCESS : X_STATUS_SUSPEND_COUNT_EXCEEDED;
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
    // With a thread ready: a fresh quantum and one step of a priority above
    // the base back, as at a quantum's end; nothing ready leaves both alone
    // (kernel test suite 238 on the retail kernel).
    if (highest_ready() >= 0) {
        t->Quantum = QUANTUM_TICKS;
        if (t->Priority < LOW_REALTIME_PRIORITY && t->Priority > t->BasePriority) --t->Priority;
    }
    if (highest_ready() >= t->Priority) {
        g_quantum_ended = true;
        xk_request_dispatch();
        status = X_STATUS_SUCCESS;
    }
    xk_lower_irql(old);
    return status;
}
XK_EXPORT(NtYieldExecution);
