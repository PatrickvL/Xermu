// SPDX-License-Identifier: GPL-2.0-or-later
//
// Kernel self-test, run instead of a title when the loader sets
// XK_BOOT_SELFTEST: threads, the scheduler, waits, timers, DPCs, APCs,
// critical sections and exception dispatch, through the exported APIs as
// a title uses them.  Prints "[selftest] <name>: ok" per test and
// "[selftest] done: N passed, M failed" at the end.
#include "ob.h"
#include "ps.h"
#include "rtl.h"
#include "av.h"

bool xk_selftest_claim_keeps_allocations();   // mm.cpp

// The self-test's code and data in sections of their own (.xkt_*):
// xk_mm_init gives their pages back to the allocator unless the self-test
// runs.  (Its string literals stay in .rdata.)  Only this file's own
// definitions follow, so no shared inline code lands there.
#pragma code_seg(".xkt_t")
#pragma data_seg(".xkt_d")
#pragma bss_seg(".xkt_b")
#pragma const_seg(".xkt_r")

// The critical section and exception exports with their arguments as a
// title passes them (raw layouts the tests build themselves).
extern "C" VOID XBOXAPI RtlInitializeCriticalSection(void*);
extern "C" VOID XBOXAPI RtlEnterCriticalSection(void*);
extern "C" VOID XBOXAPI RtlLeaveCriticalSection(void*);
extern "C" VOID XBOXAPI RtlRaiseException(void*);
extern "C" ULONG XBOXAPI RtlUnwind(void*, void*, void*, PVOID);
extern "C" VOID FASTCALL HalRequestSoftwareInterrupt(KIRQL);

namespace {

int g_passed, g_failed;

void check(const char* name, bool ok) {
    xk_printf("[selftest] %s: %s\n", name, ok ? "ok" : "FAILED");
    ++(ok ? g_passed : g_failed);
}

LARGE_INTEGER ms(LONG n) {
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)n * 10000;
    return t;
}

HANDLE spawn(void* routine, void* context, bool suspended = false) {
    HANDLE h = nullptr;
    if (!XK_NT_SUCCESS(PsCreateSystemThreadEx(&h, 0, 0x4000, 0, nullptr, routine, context, suspended, 0, nullptr)))
        return nullptr;
    return h;
}

// ---- Threads ------------------------------------------------------------------------

void XBOXAPI set_flag(void* p) { *static_cast<volatile LONG*>(p) = 1; }

void test_thread_runs() {
    volatile LONG flag = 0;
    HANDLE h = spawn(reinterpret_cast<void*>(set_flag), (void*)&flag);
    NTSTATUS s = h ? NtWaitForSingleObject((HANDLE)h, 0, nullptr) : -1;
    check("a thread runs and its handle signals on exit", h && s == X_STATUS_SUCCESS && flag == 1);
    if (h) NtClose((HANDLE)h);
}

// ---- Events: ping-pong ----------------------------------------------------------------

struct PingPong {
    KEVENT ping, pong;
    volatile LONG count;
};

void XBOXAPI ponger(void* p) {
    auto* pp = static_cast<PingPong*>(p);
    for (int i = 0; i < 50; ++i) {
        KeWaitForSingleObject(&pp->ping, 0, 0, 0, nullptr);
        ++pp->count;
        KeSetEvent(&pp->pong, 0, 0);
    }
}

void test_events() {
    PingPong pp;
    KeInitializeEvent(&pp.ping, 1, 0);
    KeInitializeEvent(&pp.pong, 1, 0);
    pp.count = 0;
    HANDLE h = spawn(reinterpret_cast<void*>(ponger), &pp);
    bool ok = h != 0;
    for (int i = 0; i < 50 && ok; ++i) {
        KeSetEvent(&pp.ping, 0, 0);
        LARGE_INTEGER t = ms(1000);
        ok = KeWaitForSingleObject(&pp.pong, 0, 0, 0, &t) == X_STATUS_SUCCESS && pp.count == i + 1;
    }
    if (h) {
        NtWaitForSingleObject((HANDLE)h, 0, nullptr);
        NtClose((HANDLE)h);
    }
    check("synchronization events ping-pong between threads", ok);
}

// ---- Timeouts, delays and timers --------------------------------------------------------

void test_timeouts() {
    KEVENT e;
    KeInitializeEvent(&e, 0, 0);
    ULONG t0 = KeTickCount;
    LARGE_INTEGER t = ms(20);
    NTSTATUS s = KeWaitForSingleObject(&e, 0, 0, 0, &t);
    ULONG waited = KeTickCount - t0;
    check("a wait times out after its timeout", s == X_STATUS_TIMEOUT && waited >= 19 && waited < 200);

    t0 = KeTickCount;
    t = ms(15);
    s = KeDelayExecutionThread(0, 0, &t);
    waited = KeTickCount - t0;
    check("KeDelayExecutionThread sleeps", s == X_STATUS_SUCCESS && waited >= 14 && waited < 200);

    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    check("a zero timeout polls", KeWaitForSingleObject(&e, 0, 0, 0, &zero) == X_STATUS_TIMEOUT);
}

volatile LONG g_dpc_ran;
void XBOXAPI count_dpc(KDPC*, void* context, void*, void*) {
    g_dpc_ran += (LONG)(ULONG)context;
}

KDPC g_chained_dpc;
void XBOXAPI chain_dpc(KDPC*, void*, void*, void*) {
    g_dpc_ran += 100;
    KeInsertQueueDpc(&g_chained_dpc, nullptr, nullptr);
}

void test_timer_dpc() {
    KTIMER timer;
    KDPC dpc;
    KeInitializeTimerEx(&timer, 0);
    KeInitializeDpc(&dpc, reinterpret_cast<void*>(count_dpc), (void*)1);
    g_dpc_ran = 0;
    KeSetTimer(&timer, ms(10), &dpc);
    LARGE_INTEGER t = ms(1000);
    NTSTATUS s = KeWaitForSingleObject(&timer, 0, 0, 0, &t);
    LARGE_INTEGER d = ms(2);
    KeDelayExecutionThread(0, 0, &d);
    check("a timer signals and queues its DPC", s == X_STATUS_SUCCESS && g_dpc_ran == 1);

    KDPC direct;
    KeInitializeDpc(&direct, reinterpret_cast<void*>(count_dpc), (void*)10);
    KeInsertQueueDpc(&direct, nullptr, nullptr);
    check("a DPC queued at PASSIVE_LEVEL runs at once", g_dpc_ran == 11);

    // Queued at a device IRQL (as an ISR does): it waits for the IRQL to
    // drop below DISPATCH_LEVEL, through DISPATCH_LEVEL, and runs once.  A
    // second insert while queued is refused; one from inside a DPC (the
    // dispatch interrupt is running) is kept and runs in the same drain.
    KIRQL old = xk_raise_irql(26 - 3);
    bool ok = KeInsertQueueDpc(&direct, nullptr, nullptr) && !KeInsertQueueDpc(&direct, nullptr, nullptr);
    xk_lower_irql(DISPATCH_LEVEL);
    ok = ok && g_dpc_ran == 11;
    xk_lower_irql(old);
    check("a DPC queued at a device IRQL runs once when the IRQL drops", ok && g_dpc_ran == 21);

    KDPC first;
    KeInitializeDpc(&first, reinterpret_cast<void*>(chain_dpc), nullptr);
    KeInitializeDpc(&g_chained_dpc, reinterpret_cast<void*>(count_dpc), (void*)1000);
    old = xk_raise_irql(DISPATCH_LEVEL);
    KeInsertQueueDpc(&first, nullptr, nullptr);
    xk_lower_irql(old);
    check("a DPC queued by a DPC runs in the same drain", g_dpc_ran == 1121);

    // Queued while a DPC routine is active (no software interrupt requested),
    // then HalRequestSoftwareInterrupt(DISPATCH_LEVEL): not taken at
    // PASSIVE_LEVEL, nor at DISPATCH_LEVEL, but when the IRQL drops from
    // there, as on a console (Xbox kernel test suite, KeInsertQueueDpc 3c-3e).
    // Interrupts stay off so that no interrupt return takes it meanwhile.
    ULONG flags = xk_save_flags_cli();
    xk_pcr.PrcbData.DpcRoutineActive = 1;
    KeInsertQueueDpc(&direct, nullptr, nullptr);
    xk_pcr.PrcbData.DpcRoutineActive = 0;
    HalRequestSoftwareInterrupt(DISPATCH_LEVEL);
    ok = g_dpc_ran == 1121;
    old = xk_raise_irql(DISPATCH_LEVEL);
    HalRequestSoftwareInterrupt(DISPATCH_LEVEL);
    ok = ok && g_dpc_ran == 1121;
    xk_lower_irql(old);
    ok = ok && g_dpc_ran == 1131;
    xk_restore_flags(flags);
    check("HalRequestSoftwareInterrupt at PASSIVE_LEVEL waits for the next IRQL drop", ok);

    // A pending timer initialized again leaves the timer queue: setting it
    // again, others firing and cancelling all still work (PR 112 KeSetTimer).
    KTIMER pending, other;
    KeInitializeTimerEx(&pending, 0);
    KeInitializeTimerEx(&other, 0);
    KeSetTimer(&pending, ms(1000), nullptr);
    KeInitializeTimerEx(&pending, 0);
    ok = !pending.Header.Inserted && !KeSetTimer(&pending, ms(1000), nullptr) && pending.Header.Inserted;
    KeSetTimer(&other, ms(2), nullptr);
    LARGE_INTEGER w = ms(500);
    ok = ok && KeWaitForSingleObject(&other, 0, 0, 0, &w) == X_STATUS_SUCCESS && KeCancelTimer(&pending) &&
         !pending.Header.Inserted;
    check("a pending timer initialized again leaves the timer queue", ok);
}

// ---- Semaphores, mutants, wait-all ----------------------------------------------------------

void test_semaphore_mutant() {
    KSEMAPHORE sem;
    KeInitializeSemaphore(&sem, 2, 3);
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    bool ok = KeWaitForSingleObject(&sem, 0, 0, 0, &zero) == 0 && KeWaitForSingleObject(&sem, 0, 0, 0, &zero) == 0 &&
              KeWaitForSingleObject(&sem, 0, 0, 0, &zero) == X_STATUS_TIMEOUT;
    KeReleaseSemaphore(&sem, 0, 1, 0);
    ok = ok && KeWaitForSingleObject(&sem, 0, 0, 0, &zero) == 0;
    check("semaphores count", ok);

    KMUTANT m;
    KeInitializeMutant(&m, 0);
    ok = KeWaitForSingleObject(&m, 0, 0, 0, &zero) == 0 && KeWaitForSingleObject(&m, 0, 0, 0, &zero) == 0 &&
         m.OwnerThread == xk_thread();
    KeReleaseMutant(&m, 0, 0, 0);
    ok = ok && m.OwnerThread == xk_thread();
    KeReleaseMutant(&m, 0, 0, 0);
    ok = ok && m.OwnerThread == nullptr && m.Header.SignalState == 1;
    check("mutants are recursive and owned", ok);

    KEVENT a, b;
    KeInitializeEvent(&a, 0, 1);
    KeInitializeEvent(&b, 0, 0);
    void* objs[2] = {&a, &b};
    NTSTATUS s1 = KeWaitForMultipleObjects(2, objs, WaitAll, 0, 0, 0, &zero, nullptr);
    NTSTATUS s2 = KeWaitForMultipleObjects(2, objs, WaitAny, 0, 0, 0, &zero, nullptr);
    KeSetEvent(&b, 0, 0);
    NTSTATUS s3 = KeWaitForMultipleObjects(2, objs, WaitAll, 0, 0, 0, &zero, nullptr);
    check("wait-any and wait-all", s1 == X_STATUS_TIMEOUT && s2 == 0 && s3 == 0);
}

// ---- Scheduling ---------------------------------------------------------------------------

struct Spin {
    volatile LONG* stop;
    volatile LONG counter;
};

void XBOXAPI spinner(void* p) {
    auto* s = static_cast<Spin*>(p);
    while (!*s->stop) ++s->counter;
}

void test_round_robin() {
    volatile LONG stop = 0;
    Spin a = {&stop, 0}, b = {&stop, 0};
    HANDLE ha = spawn(reinterpret_cast<void*>(spinner), &a);
    HANDLE hb = spawn(reinterpret_cast<void*>(spinner), &b);
    // Same priority as us: we only run again when our quantum comes round;
    // a delay lets them share the processor meanwhile.
    LARGE_INTEGER t = ms(100);
    KeDelayExecutionThread(0, 0, &t);
    stop = 1;
    if (ha) NtWaitForSingleObject((HANDLE)ha, 0, nullptr);
    if (hb) NtWaitForSingleObject((HANDLE)hb, 0, nullptr);
    if (ha) NtClose((HANDLE)ha);
    if (hb) NtClose((HANDLE)hb);
    check("equal-priority busy threads share the processor", a.counter > 0 && b.counter > 0);
}

extern "C" LONG XBOXAPI KeQueryBasePriorityThread(XkThread*);

__attribute__((noinline)) void test_base_priority() {
    // Increments relative to the process's 8; +-16 saturates (reported as
    // +-16, base 15 or 1); restoring the queried increment restores the
    // base, as XAPI's GetThreadPriority/SetThreadPriority round trip does.
    XkThread* t = xk_thread();
    const LONG start = KeQueryBasePriorityThread(t);
    bool ok = start == 0;
    ok = ok && KeSetBasePriorityThread(t, 2) == 0 && KeQueryBasePriorityThread(t) == 2 && t->BasePriority == 10;
    ok = ok && KeSetBasePriorityThread(t, 16) == 2 && KeQueryBasePriorityThread(t) == 16 && t->BasePriority == 15;
    ok = ok && KeSetBasePriorityThread(t, -16) == 16 && KeQueryBasePriorityThread(t) == -16 && t->BasePriority == 1;
    ok = ok && KeSetBasePriorityThread(t, 9) == -16 && t->BasePriority == 15 && KeQueryBasePriorityThread(t) == 7;
    ok = ok && KeSetBasePriorityThread(t, start) == 7 && t->BasePriority == 8 && t->Priority == 8;
    check("KeSetBasePriorityThread / KeQueryBasePriorityThread: increments and saturation", ok);
}

// NT's unwait boost: a waiter below 16 wakes at base + increment (at most
// 15) unless its boosts are disabled; a real-time one keeps its priority; a
// boosted thread falls back one step per spent quantum.
struct Boost {
    KEVENT go;
    LONG realtime, disable;
    volatile LONG woke_priority;
    volatile ULONG drop1, drop2;   // ticks after waking at which the priority fell to base + 1, base
    LONG spin;
    LONG rebase;                   // after waking: base +2, back to 0, +16, back to 0
    volatile LONG rebased[4];      // the priority after each
};

void XBOXAPI boost_thread(void* p) {
    auto* b = static_cast<Boost*>(p);
    XkThread* t = xk_thread();
    if (b->realtime) KeSetPriorityThread(t, 16);
    if (b->disable) KeSetDisableBoostThread(t, 1);
    KeWaitForSingleObject(&b->go, 0, 0, 0, nullptr);
    b->woke_priority = t->Priority;
    if (b->rebase) {
        static const LONG kIncrements[4] = {2, 0, 16, 0};
        for (int i = 0; i < 4; ++i) {
            KeSetBasePriorityThread(t, kIncrements[i]);
            b->rebased[i] = t->Priority;
        }
    }
    if (!b->spin) return;
    const ULONG start = KeTickCount;
    volatile CHAR* priority = &t->Priority;   // the clock interrupt changes it
    while (KeTickCount - start < 100 && *priority > t->BasePriority) {
        if (!b->drop1 && *priority == t->BasePriority + 1) b->drop1 = KeTickCount - start;
    }
    b->drop2 = KeTickCount - start;
}

__attribute__((noinline)) LONG boost_case(LONG increment, LONG realtime, LONG disable, Boost* out) {
    Boost& b = *out;
    KeInitializeEvent(&b.go, 0, 0);
    b.realtime = realtime;
    b.disable = disable;
    b.woke_priority = -1;
    b.drop1 = b.drop2 = 0;
    HANDLE h = spawn(reinterpret_cast<void*>(boost_thread), &b);
    LARGE_INTEGER t = ms(5);
    KeDelayExecutionThread(0, 0, &t);   // let it reach its wait
    KeSetEvent(&b.go, increment, 0);
    if (h) {
        NtWaitForSingleObject((HANDLE)h, 0, nullptr);
        NtClose((HANDLE)h);
    }
    return b.woke_priority;
}

__attribute__((noinline)) void test_priority_boost() {
    Boost b = {};
    b.spin = 0;
    bool ok = boost_case(2, 0, 0, &b) == 10;
    ok = ok && boost_case(9, 0, 0, &b) == 15;
    ok = ok && boost_case(0, 0, 0, &b) == 8;
    check("unwait boost: base + increment, at most 15", ok);
    ok = boost_case(4, 0, 1, &b) == 8 && boost_case(4, 1, 0, &b) == 16;
    check("unwait boost: none with boosts disabled or at a real-time priority", ok);
    // Woken at 10 with 17 ticks of quantum left (20 less the wait's 3): 9
    // after those, 8 one full quantum (20) later.
    b.spin = 1;
    ok = boost_case(2, 0, 0, &b) == 10;
    ok = ok && b.drop1 >= 15 && b.drop1 <= 19 && b.drop2 - b.drop1 >= 18 && b.drop2 - b.drop1 <= 22;
    xk_printf("[selftest] boost decay: base + 1 after %u ticks, base after %u\n", b.drop1, b.drop2);
    check("unwait boost decays one step per quantum", ok);
    // A base change moves the boosted priority with it (10 -> 12 -> 10); a
    // saturated thread runs at 15 and returns to its base 8.
    b.spin = 0;
    b.rebase = 1;
    ok = boost_case(2, 0, 0, &b) == 10;
    ok = ok && b.rebased[0] == 12 && b.rebased[1] == 10 && b.rebased[2] == 15 && b.rebased[3] == 8;
    check("KeSetBasePriorityThread keeps a boost relative to the base", ok);
}

struct Preempt {
    KEVENT go;
    volatile LONG order;
    volatile LONG high_saw;
};

void XBOXAPI high_thread(void* p) {
    auto* pp = static_cast<Preempt*>(p);
    KeSetBasePriorityThread(xk_thread(), 4);   // above normal
    KeWaitForSingleObject(&pp->go, 0, 0, 0, nullptr);
    pp->high_saw = pp->order;   // runs before the setter continues
}

void test_preemption() {
    Preempt pp;
    KeInitializeEvent(&pp.go, 0, 0);
    pp.order = 0;
    pp.high_saw = -1;
    HANDLE h = spawn(reinterpret_cast<void*>(high_thread), &pp);
    LARGE_INTEGER t = ms(5);
    KeDelayExecutionThread(0, 0, &t);   // let it reach its wait
    KeSetEvent(&pp.go, 0, 0);           // it preempts us here
    pp.order = 1;
    if (h) {
        NtWaitForSingleObject((HANDLE)h, 0, nullptr);
        NtClose((HANDLE)h);
    }
    check("a higher-priority thread preempts at once", pp.high_saw == 0);
}

void test_suspend() {
    volatile LONG flag = 0;
    HANDLE h = spawn(reinterpret_cast<void*>(set_flag), (void*)&flag, true);
    LARGE_INTEGER t = ms(10);
    KeDelayExecutionThread(0, 0, &t);
    bool ok = h && flag == 0;
    ULONG prev = 0;
    if (h) NtResumeThread(h, &prev);
    if (h) NtWaitForSingleObject((HANDLE)h, 0, nullptr);
    if (h) NtClose((HANDLE)h);
    check("a thread created suspended runs after resume", ok && prev == 1 && flag == 1);

    // Suspend/resume cycles before the thread gets to run its suspend APC:
    // no semaphore limit exceeded, and it runs once resumed.
    flag = 0;
    h = spawn(reinterpret_cast<void*>(set_flag), (void*)&flag, true);
    ULONG was = 0;
    for (int i = 0; i < 5 && h; ++i) {
        NtResumeThread(h, &was);
        NtSuspendThread(h, &was);
    }
    if (h) NtResumeThread(h, &was);
    if (h) NtWaitForSingleObject((HANDLE)h, 0, nullptr);
    if (h) NtClose((HANDLE)h);
    check("suspend/resume cycles before the thread runs", h && was == 1 && flag == 1);
}

// ---- Critical sections ------------------------------------------------------------------------

struct CsTest {
    UCHAR cs[0x1C];
    volatile LONG inside, max_inside, total;
};

void XBOXAPI cs_worker(void* p) {
    auto* c = static_cast<CsTest*>(p);
    for (int i = 0; i < 20; ++i) {
        RtlEnterCriticalSection(c->cs);
        LONG n = ++c->inside;
        if (n > c->max_inside) c->max_inside = n;
        LARGE_INTEGER t = ms(1);
        KeDelayExecutionThread(0, 0, &t);   // hold it across a context switch
        ++c->total;
        --c->inside;
        RtlLeaveCriticalSection(c->cs);
    }
}

void test_critical_section() {
    CsTest c = {};
    RtlInitializeCriticalSection(c.cs);
    HANDLE h1 = spawn(reinterpret_cast<void*>(cs_worker), &c);
    HANDLE h2 = spawn(reinterpret_cast<void*>(cs_worker), &c);
    if (h1) NtWaitForSingleObject((HANDLE)h1, 0, nullptr);
    if (h2) NtWaitForSingleObject((HANDLE)h2, 0, nullptr);
    if (h1) NtClose((HANDLE)h1);
    if (h2) NtClose((HANDLE)h2);
    check("a critical section excludes", c.total == 40 && c.max_inside == 1);
}

// ---- APCs ------------------------------------------------------------------------------------

volatile LONG g_apc_kernel, g_apc_normal;
void XBOXAPI apc_kernel_routine(KAPC*, void**, void**, void**, void**) { ++g_apc_kernel; }
void XBOXAPI apc_normal_routine(void* context, void*, void*) { g_apc_normal += (LONG)(ULONG)context; }

struct ApcTarget {
    KEVENT done;
    NTSTATUS user_wait;
};

void XBOXAPI apc_waiter(void* p) {
    auto* a = static_cast<ApcTarget*>(p);
    KEVENT never;
    KeInitializeEvent(&never, 0, 0);
    LARGE_INTEGER t = ms(2000);
    a->user_wait = KeWaitForSingleObject(&never, 0, 1 /* UserMode */, 1 /* alertable */, &t);
    KeSetEvent(&a->done, 0, 0);
}

void test_apcs() {
    // A kernel APC to ourselves runs when the IRQL drops.
    KAPC k;
    g_apc_kernel = g_apc_normal = 0;
    KeInitializeApc(&k, xk_thread(), reinterpret_cast<void*>(apc_kernel_routine), nullptr,
                    reinterpret_cast<void*>(apc_normal_routine), 0, (void*)5);
    KeInsertQueueApc(&k, nullptr, nullptr, 0);
    check("a kernel APC runs its kernel and normal routines", g_apc_kernel == 1 && g_apc_normal == 5);

    // A user APC ends an alertable user-mode wait.
    ApcTarget a;
    KeInitializeEvent(&a.done, 0, 0);
    a.user_wait = 0;
    XkThread* t = nullptr;
    ULONG h = 0;
    xk_create_thread(&h, 0, 0x4000, 0, nullptr, reinterpret_cast<void*>(apc_waiter), &a, false, nullptr, &t);
    LARGE_INTEGER d = ms(5);
    KeDelayExecutionThread(0, 0, &d);
    KAPC u;
    KeInitializeApc(&u, t, reinterpret_cast<void*>(apc_kernel_routine), nullptr,
                    reinterpret_cast<void*>(apc_normal_routine), 1, (void*)100);
    bool queued = t && KeInsertQueueApc(&u, nullptr, nullptr, 0);
    LARGE_INTEGER w = ms(1000);
    KeWaitForSingleObject(&a.done, 0, 0, 0, &w);
    if (h) NtClose((HANDLE)h);
    check("a user APC ends an alertable wait with STATUS_USER_APC",
          queued && a.user_wait == X_STATUS_USER_APC && g_apc_normal == 105 && g_apc_kernel == 2);
}

// ---- Register state across interrupts, DPCs, APCs and switches ---------------------------------

// A loop that holds a pattern in every general register, the x87 stack and
// XMM7 and checks the general registers on each pass, while the clock,
// periodic timer DPCs, kernel APCs queued to it, software interrupts,
// suspension and an equal-priority rival take the processor from it.
struct RegLoop {
    ULONG pattern[7];   // 0x00 EAX EBX ECX EDX ESI EDI EBP (ECX counts up, EDX down)
    ULONG pad;          // 0x1C
    ULONG fpu[2];       // 0x20 a double (bits: no floating point in C here)
    ULONG xmm[4];       // 0x28
    ULONG got[7];       // 0x38 the registers at the end
    ULONG failed;       // 0x54 a register changed under the loop
    ULONG fpu_out[2];   // 0x58
    ULONG xmm_out[4];   // 0x60
};
static_assert(__builtin_offsetof(RegLoop, got) == 0x38 && __builtin_offsetof(RegLoop, xmm_out) == 0x60);

}  // namespace

extern "C" {
volatile LONG xk_st_reg_stop;
void XKCDECL xk_st_reg_loop(RegLoop* r);
}

// The expected values live on the loop's own stack (ESP is constant in it).
__asm__(R"(
    .text
    .p2align 4
_xk_st_reg_loop:
    pushl %ebp
    pushl %ebx
    pushl %esi
    pushl %edi
    movl 20(%esp), %eax
    pushl %eax
    pushl 0x18(%eax)
    pushl 0x14(%eax)
    pushl 0x10(%eax)
    pushl 0x0C(%eax)
    pushl 0x08(%eax)
    pushl 0x04(%eax)
    pushl 0x00(%eax)
    fldl 0x20(%eax)
    movups 0x28(%eax), %xmm7
    movl 4(%esp), %ebx
    movl 8(%esp), %ecx
    movl 12(%esp), %edx
    movl 16(%esp), %esi
    movl 20(%esp), %edi
    movl 24(%esp), %ebp
    movl 0(%esp), %eax
1:  cmpl 0(%esp), %eax
    jne 9f
    cmpl 4(%esp), %ebx
    jne 9f
    cmpl 8(%esp), %ecx
    jne 9f
    cmpl 12(%esp), %edx
    jne 9f
    cmpl 16(%esp), %esi
    jne 9f
    cmpl 20(%esp), %edi
    jne 9f
    cmpl 24(%esp), %ebp
    jne 9f
    incl %ecx
    movl %ecx, 8(%esp)
    decl %edx
    movl %edx, 12(%esp)
    cmpl $0, _xk_st_reg_stop
    je 1b
    pushl $0
    jmp 8f
9:  pushl $1
8:  pushl %eax
    movl 36(%esp), %eax
    popl 0x38(%eax)
    popl 0x54(%eax)
    movl %ebx, 0x3C(%eax)
    movl %ecx, 0x40(%eax)
    movl %edx, 0x44(%eax)
    movl %esi, 0x48(%eax)
    movl %edi, 0x4C(%eax)
    movl %ebp, 0x50(%eax)
    fstpl 0x58(%eax)
    movups %xmm7, 0x60(%eax)
    addl $32, %esp
    popl %edi
    popl %esi
    popl %ebx
    popl %ebp
    ret
)");

namespace {

void XBOXAPI reg_loop_thread(void* p) { xk_st_reg_loop(static_cast<RegLoop*>(p)); }

struct RegStress {
    XkThread* target[2];
    KAPC apc[2];
    volatile LONG dpcs, apcs, apc_sum;
};
RegStress* g_reg_stress;

// Kernel-side work that uses every register.
__attribute__((noinline)) ULONG scramble(ULONG seed) {
    volatile ULONG v[8];
    for (int i = 0; i < 8; ++i) v[i] = seed * (ULONG)(i + 3) ^ 0x9E3779B9u;
    ULONG a = v[0], b = v[1], c = v[2], d = v[3], e = v[4], f = v[5], g = v[6], h = v[7];
    for (int i = 0; i < 64; ++i) {
        a += b ^ (c << 3); b += c ^ (d >> 5); c += d ^ (e << 7); d += e ^ (f >> 11);
        e += f ^ (g << 13); f += g ^ (h >> 17); g += h ^ (a << 19); h += a ^ (b >> 23);
    }
    return a ^ b ^ c ^ d ^ e ^ f ^ g ^ h;
}

void XBOXAPI stress_apc_kernel(KAPC*, void**, void**, void**, void**) { g_reg_stress->apc_sum += scramble(7); }
void XBOXAPI stress_apc_normal(void*, void*, void*) {
    g_reg_stress->apc_sum += scramble(11);
    ++g_reg_stress->apcs;
}

void XBOXAPI stress_dpc(KDPC*, void*, void*, void*) {
    RegStress* r = g_reg_stress;
    const LONG n = ++r->dpcs;
    r->apc_sum += scramble((ULONG)n);
    KeInsertQueueApc(&r->apc[n & 1], nullptr, nullptr, 0);   // refused while still queued
    HalRequestSoftwareInterrupt(DISPATCH_LEVEL);
}

void test_register_preservation() {
    static RegLoop loops[2];
    static RegStress stress;
    static const ULONG kFpuHigh[2] = {0x3FF40000u, 0xC00C0000u};   // 1.25, -3.5
    for (int k = 0; k < 2; ++k) {
        RegLoop& l = loops[k];
        memset(&l, 0, sizeof l);
        for (int i = 0; i < 7; ++i) l.pattern[i] = 0x11111111u * (ULONG)(i + 1) ^ (k ? 0xA5A5A5A5u : 0x5A5A0000u);
        l.fpu[0] = 0;
        l.fpu[1] = kFpuHigh[k];
        for (int i = 0; i < 4; ++i) l.xmm[i] = 0xC0DE0000u + (ULONG)(k * 16 + i);
    }
    memset(&stress, 0, sizeof stress);
    g_reg_stress = &stress;
    xk_st_reg_stop = 0;

    XkThread* self = xk_thread();
    const LONG old_increment = KeSetBasePriorityThread(self, 4);   // above the loops
    HANDLE h[2] = {};
    for (int k = 0; k < 2; ++k) {
        ULONG handle = 0;
        xk_create_thread(&handle, 0, 0x3000, 0, nullptr, reinterpret_cast<void*>(reg_loop_thread), &loops[k], false,
                         nullptr, &stress.target[k]);
        h[k] = (HANDLE)handle;
        KeInitializeApc(&stress.apc[k], stress.target[k], reinterpret_cast<void*>(stress_apc_kernel), nullptr,
                        reinterpret_cast<void*>(stress_apc_normal), 0, nullptr);
    }
    KTIMER timer;
    KDPC dpc;
    KeInitializeTimerEx(&timer, 1);
    KeInitializeDpc(&dpc, reinterpret_cast<void*>(stress_dpc), nullptr);
    KeSetTimerEx(&timer, ms(1), 1, &dpc);
    ULONG suspends = 0;
    for (int round = 0; round < 20 && h[0] && h[1]; ++round) {
        LARGE_INTEGER t = ms(1);
        KeDelayExecutionThread(0, 0, &t);
        ULONG prev = 0;
        HANDLE victim = h[round & 1];
        if (XK_NT_SUCCESS(NtSuspendThread(victim, &prev))) ++suspends;
        HalRequestSoftwareInterrupt(DISPATCH_LEVEL);
        KeDelayExecutionThread(0, 0, &t);
        NtResumeThread(victim, &prev);
    }
    KeCancelTimer(&timer);
    xk_st_reg_stop = 1;
    for (int k = 0; k < 2; ++k)
        if (h[k]) {
            NtWaitForSingleObject(h[k], 0, nullptr);
            NtClose(h[k]);
        }
    KeSetBasePriorityThread(self, old_increment);
    LARGE_INTEGER d = ms(2);
    KeDelayExecutionThread(0, 0, &d);   // the loops' APCs, if any, are done with `stress`

    bool ok = h[0] && h[1] && stress.dpcs >= 20 && stress.apcs >= 5 && suspends == 20;
    for (int k = 0; k < 2; ++k) {
        const RegLoop& l = loops[k];
        const ULONG passes = l.got[2] - l.pattern[2];
        bool same = !l.failed && passes > 1000 && l.got[3] == l.pattern[3] - passes && !memcmp(l.fpu_out, l.fpu, sizeof l.fpu) &&
                    !memcmp(l.xmm_out, l.xmm, sizeof l.xmm);
        static const int kFixed[] = {0, 1, 4, 5, 6};
        for (int i : kFixed) same = same && l.got[i] == l.pattern[i];
        if (!same)
            xk_printf("[selftest]   loop %d: failed=%u eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x ebp=%08x "
                      "passes=%u xmm0=%08x\n",
                      k, l.failed, l.got[0], l.got[1], l.got[2], l.got[3], l.got[4], l.got[5], l.got[6], passes,
                      l.xmm_out[0]);
        ok = ok && same;
    }
    xk_printf("[selftest]   %d DPCs, %d APCs, %u suspensions\n", stress.dpcs, stress.apcs, suspends);
    check("registers, x87 and XMM survive interrupts, DPCs, APCs, suspension and switches", ok);
}

// ---- Queues ------------------------------------------------------------------------------------

struct QueueWorker {
    KQUEUE* q;
    KEVENT* block;               // waited on after the first entry (null: not)
    LIST_ENTRY* volatile got;
};

void XBOXAPI queue_worker(void* p) {
    auto* w = static_cast<QueueWorker*>(p);
    w->got = KeRemoveQueue(w->q, 0, nullptr);
    if (w->block) KeWaitForSingleObject(w->block, 0, 0, 0, nullptr);
}

void test_queues() {
    KQUEUE q;
    KeInitializeQueue(&q, 0);
    LIST_ENTRY a, b, c;
    bool ok = q.Header.Type == 4 && q.Header.Size == 10 && q.MaximumCount == 1;
    ok = ok && KeInsertQueue(&q, &a) == 0 && KeInsertQueue(&q, &b) == 1 && KeInsertHeadQueue(&q, &c) == 2;
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    LIST_ENTRY* r1 = KeRemoveQueue(&q, 0, &zero);
    ok = ok && r1 == &c && c.Flink == nullptr && q.CurrentCount == 1 && xk_thread()->Queue == &q;
    LIST_ENTRY* r2 = KeRemoveQueue(&q, 0, &zero);
    LIST_ENTRY* r3 = KeRemoveQueue(&q, 0, &zero);
    LIST_ENTRY* r4 = KeRemoveQueue(&q, 0, &zero);
    ok = ok && r2 == &a && r3 == &b && (ULONG)r4 == (ULONG)X_STATUS_TIMEOUT && q.Header.SignalState == 0;
    ok = ok && KeRundownQueue(&q) == nullptr && xk_thread()->Queue == nullptr;
    check("KeInsertQueue / KeInsertHeadQueue / KeRemoveQueue: order, counts and a zero timeout", ok);

    // MaximumCount 1.  The last waiter takes an entry at once; while it runs a
    // second entry stays queued; when it ends, the other waiter gets that one;
    // a queue thread blocked elsewhere does not count, woken it counts again.
    KQUEUE q2;
    KeInitializeQueue(&q2, 1);
    KEVENT go;
    KeInitializeEvent(&go, 0, 0);
    QueueWorker wa = {&q2, &go, nullptr}, wb = {&q2, nullptr, nullptr};
    LARGE_INTEGER t = ms(5);
    HANDLE ha = spawn(reinterpret_cast<void*>(queue_worker), &wa);
    KeDelayExecutionThread(0, 0, &t);
    HANDLE hb = spawn(reinterpret_cast<void*>(queue_worker), &wb);
    KeDelayExecutionThread(0, 0, &t);
    LIST_ENTRY e1, e2, e3;
    ok = ha && hb && KeInsertQueue(&q2, &e1) == 0 && q2.CurrentCount == 1 && q2.Header.SignalState == 0;
    ok = ok && KeInsertQueue(&q2, &e2) == 0 && q2.Header.SignalState == 1;
    KeDelayExecutionThread(0, 0, &t);   // B ends, A takes e2 and blocks on `go`
    ok = ok && wb.got == &e1 && wa.got == &e2 && q2.Header.SignalState == 0 && q2.CurrentCount == 0;
    ok = ok && KeInsertQueue(&q2, &e3) == 0 && q2.Header.SignalState == 1;
    KeSetEvent(&go, 0, 0);
    ok = ok && q2.CurrentCount == 1;
    if (ha) NtWaitForSingleObject(ha, 0, nullptr);
    if (hb) NtWaitForSingleObject(hb, 0, nullptr);
    ok = ok && q2.CurrentCount == 0;
    LIST_ENTRY* rest = KeRundownQueue(&q2);
    ok = ok && rest == &e3 && e3.Flink == &e3;
    if (ha) NtClose(ha);
    if (hb) NtClose(hb);
    if (!ok)
        xk_printf("[selftest]   a got %p, b got %p (e1 %p e2 %p), count %u, entries %d\n", wa.got, wb.got, &e1, &e2,
                  q2.CurrentCount, q2.Header.SignalState);
    check("KeRemoveQueue: hand-off to the last waiter, MaximumCount, blocked queue threads", ok);
}

// ---- Exceptions -------------------------------------------------------------------------------

struct Registration {
    Registration* next;
    void* handler;
};
inline Registration* seh_head() {
    Registration* r;
    __asm__ volatile("movl %%fs:0, %0" : "=r"(r));
    return r;
}
inline void seh_set_head(Registration* r) { __asm__ volatile("movl %0, %%fs:0" ::"r"(r) : "memory"); }

volatile LONG g_seh_code, g_seh_unwinds;

// Skips the faulting 2-byte instruction (UD2) and continues.
ULONG XKCDECL skip_handler(ULONG* record, void*, UCHAR* context, void*) {
    if (record[1] & 0x06) {   // unwinding
        ++g_seh_unwinds;
        return 1;
    }
    g_seh_code = (LONG)record[0];
    *reinterpret_cast<ULONG*>(context + 0x224) += 2;   // EIP
    return 0;   // ExceptionContinueExecution
}

ULONG XKCDECL raise_handler(ULONG* record, void*, UCHAR*, void*) {
    if (record[1] & 0x06) {
        ++g_seh_unwinds;
        return 1;
    }
    g_seh_code = (LONG)record[0];
    return 0;   // continue after RtlRaiseException
}

// INT 3 without a debugger: continued after it, no handler called.
void test_breakpoint() {
    Registration reg = {seh_head(), reinterpret_cast<void*>(raise_handler)};
    seh_set_head(&reg);
    g_seh_code = 0;
    volatile LONG after = 0;
    __asm__ volatile("int3" ::: "memory");
    after = 1;
    seh_set_head(reg.next);
    check("INT 3 without a debugger continues, unseen by handlers", after == 1 && g_seh_code == 0);
}

void test_exceptions() {
    Registration reg = {seh_head(), reinterpret_cast<void*>(skip_handler)};
    seh_set_head(&reg);
    g_seh_code = 0;
    __asm__ volatile("ud2" ::: "memory");
    seh_set_head(reg.next);
    check("a CPU exception reaches the handler, which continues", g_seh_code == (LONG)0xC000001D);

    Registration reg2 = {seh_head(), reinterpret_cast<void*>(raise_handler)};
    seh_set_head(&reg2);
    g_seh_code = 0;
    ULONG record[20] = {0xE0001234, 0, 0, 0, 0};
    RtlRaiseException(record);
    seh_set_head(reg2.next);
    check("RtlRaiseException reaches the handler", g_seh_code == (LONG)0xE0001234);

    // RtlUnwind calls the handlers of the frames it removes.
    Registration outer = {seh_head(), reinterpret_cast<void*>(raise_handler)};
    seh_set_head(&outer);
    Registration inner = {&outer, reinterpret_cast<void*>(raise_handler)};
    seh_set_head(&inner);
    g_seh_unwinds = 0;
    ULONG r = RtlUnwind(&outer, nullptr, nullptr, reinterpret_cast<PVOID>(0x55));
    bool ok = r == 0x55 && g_seh_unwinds == 1 && seh_head() == &outer;
    seh_set_head(outer.next);
    check("RtlUnwind unwinds to its target", ok);
}

// ---- Object manager --------------------------------------------------------------------

extern "C" NTSTATUS XBOXAPI NtCreateEvent(PHANDLE, OBJECT_ATTRIBUTES*, ULONG, BOOLEAN);
extern "C" NTSTATUS XBOXAPI NtSetEvent(HANDLE, PLONG);
extern "C" NTSTATUS XBOXAPI IoCreateSymbolicLink(ANSI_STRING*, ANSI_STRING*);
extern "C" NTSTATUS XBOXAPI IoDeleteSymbolicLink(ANSI_STRING*);

void test_named_objects() {
    char name_buffer[] = "XkSelfTestEvent";
    ANSI_STRING name = {sizeof name_buffer - 1, sizeof name_buffer, name_buffer};
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, &name, OBJ_OPENIF, ObWin32NamedObjectsDirectory());
    HANDLE h1 = nullptr, h2 = nullptr;
    NTSTATUS s1 = NtCreateEvent(&h1, &attributes, 0, 0);
    NTSTATUS s2 = NtCreateEvent(&h2, &attributes, 0, 0);
    bool ok = NT_SUCCESS(s1) && s2 == STATUS_OBJECT_NAME_EXISTS && h1 && h2 && h1 != h2;
    if (ok) {
        NtSetEvent(h1, nullptr);   // signals the one object both handles name
        LARGE_INTEGER zero;
        zero.QuadPart = 0;
        ok = NtWaitForSingleObject((HANDLE)h2, 0, &zero) == X_STATUS_SUCCESS;
    }
    if (h1) NtClose((HANDLE)h1);
    if (h2) NtClose((HANDLE)h2);
    check("named objects: OBJ_OPENIF opens the existing one", ok);

    // Handles are reused after closing.
    HANDLE first = nullptr, again = nullptr;
    NtCreateEvent(&first, nullptr, 0, 0);
    NtClose((HANDLE)first);
    NtCreateEvent(&again, nullptr, 0, 0);
    NtClose((HANDLE)again);
    check("closed handles are reused", first && first == again);

    // Past the first handle table (64 handles) and the first segment of the
    // root table (512): every handle names its own object; closed ones are
    // refused.
    static HANDLE many[600];
    bool mok = true;
    for (ULONG i = 0; i < 600; ++i) {
        many[i] = nullptr;
        mok = mok && NT_SUCCESS(NtCreateEvent(&many[i], nullptr, 0, 0)) && many[i];
    }
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    if (mok) {
        NtSetEvent(many[599], nullptr);
        mok = NtWaitForSingleObject((HANDLE)many[599], 0, &zero) == X_STATUS_SUCCESS &&
              NtWaitForSingleObject((HANDLE)many[0], 0, &zero) == X_STATUS_TIMEOUT &&
              NtWaitForSingleObject((HANDLE)many[70], 0, &zero) == X_STATUS_TIMEOUT;
    }
    for (ULONG i = 0; i < 600; ++i)
        if (many[i]) NtClose((HANDLE)many[i]);
    mok = mok && !NT_SUCCESS(NtWaitForSingleObject((HANDLE)many[70], 0, &zero));
    check("600 handles: past the first table and segment, closed ones refused", mok);
}

void test_symbolic_links() {
    // The I/O manager's IoCreateSymbolicLink (ported from nboxkrnl) validates
    // that the target object exists, as the real kernel does, so the link must
    // point at a real object: the \Device directory, created by the object
    // manager at boot.  (A drive letter to \Device\CdRom0 needs the DVD driver,
    // which is not built yet.)
    char link_buffer[] = "\\??\\Q:", target_buffer[] = "\\Device";
    ANSI_STRING link = {sizeof link_buffer - 1, sizeof link_buffer, link_buffer};
    ANSI_STRING target = {sizeof target_buffer - 1, sizeof target_buffer, target_buffer};
    bool ok = NT_SUCCESS(IoCreateSymbolicLink(&link, &target));
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, &link, OBJ_CASE_INSENSITIVE, nullptr);
    HANDLE h = nullptr;
    char out_buffer[64];
    ANSI_STRING out = {0, sizeof out_buffer, out_buffer};
    ULONG length = 0;
    ok = ok && NT_SUCCESS(NtOpenSymbolicLinkObject(&h, &attributes)) &&
         NT_SUCCESS(NtQuerySymbolicLinkObject(h, &out, &length)) && RtlEqualString(&out, &target, 1);
    if (h) NtClose(h);
    ok = ok && NT_SUCCESS(IoDeleteSymbolicLink(&link));
    h = nullptr;
    ok = ok && !NT_SUCCESS(NtOpenSymbolicLinkObject(&h, &attributes));
    check("symbolic links: create, query, delete", ok);
}

// ---- Rtl time and 64-bit division --------------------------------------------------

// RtlTime* and TIME_FIELDS come from rtl.h.

__attribute__((noinline)) void test_rtl_time() {
    // 2000-01-01 00:00:00 is FILETIME 125911584000000000, a Saturday.
    TIME_FIELDS tf = {2000, 1, 1, 0, 0, 0, 0, 0};
    LARGE_INTEGER t = {};
    bool ok = RtlTimeFieldsToTime(&tf, &t) && t.QuadPart == 125911584000000000LL;
    TIME_FIELDS back = {};
    RtlTimeToTimeFields(&t, &back);
    ok = ok && back.Year == 2000 && back.Month == 1 && back.Day == 1 && back.Hour == 0 && back.Weekday == 6;
    // A leap day with every field set survives the round trip.
    TIME_FIELDS leap = {2024, 2, 29, 23, 59, 58, 999, 0};
    ok = ok && RtlTimeFieldsToTime(&leap, &t);
    RtlTimeToTimeFields(&t, &back);
    ok = ok && back.Year == 2024 && back.Month == 2 && back.Day == 29 && back.Hour == 23 && back.Minute == 59 &&
         back.Second == 58 && back.Millisecond == 999 && back.Weekday == 4;
    TIME_FIELDS bad = {2023, 2, 29, 0, 0, 0, 0, 0};
    ok = ok && !RtlTimeFieldsToTime(&bad, &t);
    check("RtlTimeFieldsToTime and RtlTimeToTimeFields", ok);

    // The _alldiv family (volatile: the divisions happen at run time).
    volatile LONGLONG a = -1000000000007LL, b = 7;
    volatile ULONGLONG ua = 0xFFFFFFFFFFFFFFFFULL, ub = 0x100000001ULL;
    bool dok = a / b == -142857142858LL && a % b == -1 && ua / ub == 0xFFFFFFFFULL && ua % ub == 0 &&
               (ULONGLONG)ua / 10 == 1844674407370955161ULL;
    check("64-bit division helpers", dok);
}

// ---- FATX on the HDD ---------------------------------------------------------------
// The test harness attaches a small FATX image to the IDE primary master: a
// 1 MiB partition 1 holding one file, "test.txt" = "Hello, FATX!\n".  This
// exercises the I/O manager, the HDD/ATA driver and the FATX file system end to
// end, and is the CreateDevice milestone (opening \Device\Harddisk0\Partition1).

namespace { struct SELFTEST_IOSB { NTSTATUS Status; ULONG Information; }; }
extern "C" NTSTATUS XBOXAPI NtOpenFile(HANDLE*, ACCESS_MASK, OBJECT_ATTRIBUTES*, SELFTEST_IOSB*, ULONG, ULONG);
extern "C" NTSTATUS XBOXAPI NtCreateFile(HANDLE*, ACCESS_MASK, OBJECT_ATTRIBUTES*, SELFTEST_IOSB*, LARGE_INTEGER*,
                                         ULONG, ULONG, ULONG, ULONG);
extern "C" NTSTATUS XBOXAPI NtReadFile(HANDLE, HANDLE, void*, void*, SELFTEST_IOSB*, void*, ULONG, LARGE_INTEGER*);
extern "C" NTSTATUS XBOXAPI NtWriteFile(HANDLE, HANDLE, void*, void*, SELFTEST_IOSB*, void*, ULONG, LARGE_INTEGER*);
extern "C" NTSTATUS XBOXAPI NtQueryInformationFile(HANDLE, SELFTEST_IOSB*, void*, ULONG, ULONG);
extern "C" NTSTATUS XBOXAPI NtDeleteFile(OBJECT_ATTRIBUTES*);
extern "C" NTSTATUS XBOXAPI NtSetInformationFile(HANDLE, SELFTEST_IOSB*, void*, ULONG, ULONG);
extern "C" NTSTATUS XBOXAPI NtCreateIoCompletion(HANDLE*, ULONG, void*, ULONG);
extern "C" NTSTATUS XBOXAPI NtSetIoCompletion(HANDLE, void*, void*, NTSTATUS, ULONG);
extern "C" NTSTATUS XBOXAPI NtRemoveIoCompletion(HANDLE, void**, void**, SELFTEST_IOSB*, LARGE_INTEGER*);
extern "C" NTSTATUS XBOXAPI NtQueryIoCompletion(HANDLE, LONG*);
extern "C" OBJECT_TYPE IoCompletionObjectType;
extern "C" NTSTATUS XBOXAPI NtQueryVolumeInformationFile(HANDLE, SELFTEST_IOSB*, void*, ULONG, ULONG);
extern "C" NTSTATUS XBOXAPI NtQueryDirectoryFile(HANDLE, HANDLE, void*, void*, SELFTEST_IOSB*, void*, ULONG, ULONG,
                                                 ANSI_STRING*, BOOLEAN);

namespace {
constexpr ACCESS_MASK ST_GENERIC_READ = 0x80000000u, ST_GENERIC_WRITE = 0x40000000u, ST_SYNCHRONIZE = 0x100000u,
                      ST_DELETE = 0x10000u;
constexpr ULONG ST_FILE_SHARE_READ = 1, ST_FILE_DIRECTORY_FILE = 1, ST_FILE_NON_DIRECTORY_FILE = 0x40,
                ST_FILE_SYNCHRONOUS_IO_NONALERT = 0x20, ST_FILE_NO_INTERMEDIATE_BUFFERING = 8;
constexpr ULONG ST_FILE_OPEN = 1, ST_FILE_CREATE = 2, ST_FILE_OVERWRITE_IF = 5;

// An ANSI path on partition 1 ("\Device\Harddisk0\Partition1\" + name).
struct StPath {
    char buf[96];
    ANSI_STRING str;
    OBJECT_ATTRIBUTES attr;
    explicit StPath(const char* name) {
        const char* prefix = "\\Device\\Harddisk0\\Partition1\\";
        USHORT n = 0;
        for (const char* p = prefix; *p; ++p) buf[n++] = *p;
        for (const char* p = name; *p && n < sizeof buf - 1; ++p) buf[n++] = *p;
        buf[n] = 0;
        str = {n, (USHORT)(n + 1), buf};
        InitializeObjectAttributes(&attr, &str, OBJ_CASE_INSENSITIVE, nullptr);
    }
};

NTSTATUS st_create(HANDLE* h, const char* name, ACCESS_MASK access, ULONG disposition, ULONG options,
                   ULONG share = ST_FILE_SHARE_READ) {
    StPath p(name);
    SELFTEST_IOSB iosb = {};
    *h = nullptr;
    return NtCreateFile(h, access | ST_SYNCHRONIZE, &p.attr, &iosb, nullptr, 0, share, disposition,
                        options | ST_FILE_SYNCHRONOUS_IO_NONALERT);
}

ULONG st_write(HANDLE h, const char* data, ULONG n, LONGLONG offset) {
    LARGE_INTEGER off; off.QuadPart = offset;
    SELFTEST_IOSB w = {};
    NTSTATUS s = NtWriteFile(h, nullptr, nullptr, nullptr, &w, (void*)data, n, &off);
    return NT_SUCCESS(s) ? w.Information : 0;
}

// FILE_DIRECTORY_INFORMATION with room for a FATX name
struct StDirInfo {
    ULONG NextEntryOffset, FileIndex;
    LARGE_INTEGER Creation, LastAccess, LastWrite, Change, EndOfFile, Allocation;
    ULONG Attributes, FileNameLength;
    char FileName[64];
};
constexpr ULONG ST_FileDirectoryInformation = 1, ST_FileBothDirectoryInformation = 3;
constexpr ULONG ST_FILE_ATTRIBUTE_DIRECTORY = 0x10;

bool st_name_is(const char* name, ULONG len, const char* expect) {
    ULONG i = 0;
    for (; expect[i]; ++i) if (i >= len || name[i] != expect[i]) return false;
    return i == len;
}

// FILE_NETWORK_OPEN_INFORMATION
struct StNetOpen { LARGE_INTEGER Creation, LastAccess, LastWrite, Change, Allocation, EndOfFile; ULONG Attributes; };
constexpr ULONG ST_FileNetworkOpenInformation = 34;
constexpr ULONG ST_FileCompletionInformation = 30;
}  // namespace

// Kept out of line so its sizeable frame (path buffers, I/O status blocks) is
// not folded into selftest_main's, which shares the self-test thread's stack
// with the deep exception-dispatch tests.
__attribute__((noinline)) void test_fatx() {
    constexpr ACCESS_MASK GENERIC_READ_ = 0x80000000u, SYNCHRONIZE_ = 0x100000u;
    constexpr ULONG FILE_SHARE_READ_ = 1, FILE_DIRECTORY_FILE_ = 1, FILE_SYNCHRONOUS_IO_NONALERT_ = 0x20;

    // Open the partition's root directory (the CreateDevice milestone).
    char root_buf[] = "\\Device\\Harddisk0\\Partition1\\";
    ANSI_STRING root = {sizeof root_buf - 1, sizeof root_buf, root_buf};
    OBJECT_ATTRIBUTES ra; InitializeObjectAttributes(&ra, &root, OBJ_CASE_INSENSITIVE, nullptr);
    HANDLE rh = nullptr; SELFTEST_IOSB riosb = {};
    NTSTATUS s = NtOpenFile(&rh, GENERIC_READ_ | SYNCHRONIZE_, &ra, &riosb,
                            FILE_SHARE_READ_, FILE_DIRECTORY_FILE_ | FILE_SYNCHRONOUS_IO_NONALERT_);
    bool root_ok = NT_SUCCESS(s) && rh;
    if (rh) NtClose(rh);
    check("FATX: open partition1 root directory", root_ok);

    // Open and read the file.
    char path_buf[] = "\\Device\\Harddisk0\\Partition1\\test.txt";
    ANSI_STRING path = {sizeof path_buf - 1, sizeof path_buf, path_buf};
    OBJECT_ATTRIBUTES fa; InitializeObjectAttributes(&fa, &path, OBJ_CASE_INSENSITIVE, nullptr);
    HANDLE fh = nullptr; SELFTEST_IOSB fiosb = {};
    s = NtOpenFile(&fh, GENERIC_READ_ | SYNCHRONIZE_, &fa, &fiosb, FILE_SHARE_READ_, FILE_SYNCHRONOUS_IO_NONALERT_);
    bool ok = NT_SUCCESS(s) && fh;
    char data[32] = {};
    if (ok) {
        LARGE_INTEGER off; off.QuadPart = 0;
        SELFTEST_IOSB r = {};
        s = NtReadFile(fh, nullptr, nullptr, nullptr, &r, data, 13, &off);
        const char* expect = "Hello, FATX!\n";
        bool match = true;
        for (int i = 0; i < 13; ++i) if (data[i] != expect[i]) match = false;
        ok = NT_SUCCESS(s) && r.Information == 13 && match;
    }
    if (fh) NtClose(fh);
    check("FATX: open and read a file on partition1", ok);

    // Create a new file, write to it, then reopen and read it back.
    constexpr ACCESS_MASK GENERIC_WRITE_ = 0x40000000u;
    constexpr ULONG FILE_NON_DIRECTORY_FILE_ = 0x40, FILE_OVERWRITE_IF_ = 5;
    const char* payload = "oxkrnl writes FATX!";   // 19 bytes
    char newpath_buf[] = "\\Device\\Harddisk0\\Partition1\\new.txt";
    ANSI_STRING np = {sizeof newpath_buf - 1, sizeof newpath_buf, newpath_buf};
    OBJECT_ATTRIBUTES na; InitializeObjectAttributes(&na, &np, OBJ_CASE_INSENSITIVE, nullptr);
    HANDLE nh = nullptr; SELFTEST_IOSB niosb = {};
    s = NtCreateFile(&nh, GENERIC_WRITE_ | SYNCHRONIZE_, &na, &niosb, nullptr, 0, FILE_SHARE_READ_,
                     FILE_OVERWRITE_IF_, FILE_NON_DIRECTORY_FILE_ | FILE_SYNCHRONOUS_IO_NONALERT_);
    bool wok = NT_SUCCESS(s) && nh;
    if (wok) {
        LARGE_INTEGER off; off.QuadPart = 0;
        SELFTEST_IOSB w = {};
        s = NtWriteFile(nh, nullptr, nullptr, nullptr, &w, (void*)payload, 19, &off);
        wok = NT_SUCCESS(s) && w.Information == 19;
    }
    if (nh) NtClose(nh);
    // Reopen and verify.
    if (wok) {
        HANDLE rh2 = nullptr; SELFTEST_IOSB r2 = {};
        s = NtOpenFile(&rh2, GENERIC_READ_ | SYNCHRONIZE_, &na, &r2, FILE_SHARE_READ_, FILE_SYNCHRONOUS_IO_NONALERT_);
        wok = NT_SUCCESS(s) && rh2;
        char back[32] = {};
        if (wok) {
            LARGE_INTEGER off; off.QuadPart = 0;
            SELFTEST_IOSB r3 = {};
            s = NtReadFile(rh2, nullptr, nullptr, nullptr, &r3, back, 19, &off);
            bool match = NT_SUCCESS(s) && r3.Information == 19;
            for (int i = 0; i < 19 && match; ++i) if (back[i] != payload[i]) match = false;
            wok = match;
        }
        if (rh2) NtClose(rh2);
    }
    check("FATX: create, write and read back a file", wok);
}

// Asynchronous I/O (a handle opened without FILE_SYNCHRONOUS_IO_*): the
// handle signals when a read without an event completes; an APC routine runs
// as a user APC when the thread waits alertably, with its context, the I/O
// status block; NtUserIoApcDispatcher calls ReadFileEx's completion routine.
extern "C" VOID XBOXAPI NtUserIoApcDispatcher(void*, SELFTEST_IOSB*, ULONG);
namespace {
volatile LONG g_io_apc_runs;
void* volatile g_io_apc_context;
SELFTEST_IOSB* volatile g_io_apc_iosb;
void XBOXAPI io_apc(void* context, void* iosb, void*) {
    ++g_io_apc_runs;
    g_io_apc_context = context;
    g_io_apc_iosb = static_cast<SELFTEST_IOSB*>(iosb);
}
volatile ULONG g_completion_error = ~0u, g_completion_bytes;
void* volatile g_completion_overlapped;
void XBOXAPI io_completion(ULONG error, ULONG bytes, void* overlapped) {
    g_completion_error = error;
    g_completion_bytes = bytes;
    g_completion_overlapped = overlapped;
}
}  // namespace

__attribute__((noinline)) void test_async_io() {
    StPath p("test.txt");
    SELFTEST_IOSB o = {};
    HANDLE fh = nullptr;
    NTSTATUS s = NtOpenFile(&fh, ST_GENERIC_READ | ST_SYNCHRONIZE, &p.attr, &o, ST_FILE_SHARE_READ,
                            ST_FILE_NON_DIRECTORY_FILE);
    bool ok = NT_SUCCESS(s) && fh;
    char data[16] = {};
    LARGE_INTEGER off; off.QuadPart = 7;
    SELFTEST_IOSB r = {(NTSTATUS)0x103, 0};
    LARGE_INTEGER zero; zero.QuadPart = 0;
    if (ok) {
        s = NtReadFile(fh, nullptr, nullptr, nullptr, &r, data, 6, &off);
        ok = NT_SUCCESS(s) && r.Status == 0 && r.Information == 6 && data[0] == 'F' && data[4] == '!' &&
             NtWaitForSingleObject(fh, 0, &zero) == X_STATUS_SUCCESS;
        // No byte offset: an asynchronous handle has no position of its own.
        ok = ok && NtReadFile(fh, nullptr, nullptr, nullptr, &r, data, 6, nullptr) == STATUS_INVALID_PARAMETER;
    }
    check("async I/O: a read completes, the file handle signals", ok);

    bool apc_ok = false, ex_ok = false;
    if (fh) {
        g_io_apc_runs = 0;
        SELFTEST_IOSB a = {};
        off.QuadPart = 0;
        s = NtReadFile(fh, nullptr, reinterpret_cast<void*>(io_apc), (void*)0x1234, &a, data, 5, &off);
        const bool before = g_io_apc_runs == 0;   // not until the thread waits alertably
        LARGE_INTEGER t = ms(50);
        NTSTATUS w = KeDelayExecutionThread(1 /* UserMode */, 1 /* alertable */, &t);
        apc_ok = NT_SUCCESS(s) && before && w == X_STATUS_USER_APC && g_io_apc_runs == 1 &&
                 g_io_apc_context == (void*)0x1234 && g_io_apc_iosb == &a && a.Information == 5;

        SELFTEST_IOSB e = {};
        s = NtReadFile(fh, nullptr, reinterpret_cast<void*>(NtUserIoApcDispatcher),
                       reinterpret_cast<void*>(io_completion), &e, data, 13, &off);
        w = KeDelayExecutionThread(1, 1, &t);
        ex_ok = NT_SUCCESS(s) && w == X_STATUS_USER_APC && g_completion_error == 0 && g_completion_bytes == 13 &&
                g_completion_overlapped == &e;
        NtClose(fh);
    }
    check("async I/O: the APC routine runs on an alertable wait", apc_ok);
    check("async I/O: NtUserIoApcDispatcher calls the completion routine", ex_ok);

    // I/O completion objects: packets queued by NtSetIoCompletion and by the
    // completion of a read on an associated file with an APC context.
    HANDLE port = nullptr;
    s = NtCreateIoCompletion(&port, 0, nullptr, 0);
    ok = NT_SUCCESS(s) && port;
    void* obj = nullptr;
    ok = ok && NT_SUCCESS(ObReferenceObjectByHandle(port, &IoCompletionObjectType, &obj));
    if (obj) ObfDereferenceObject(obj);
    ok = ok && NT_SUCCESS(NtSetIoCompletion(port, (void*)1, (void*)0x10, 0, 5)) &&
         NT_SUCCESS(NtSetIoCompletion(port, (void*)2, (void*)0x20, (NTSTATUS)0xC0000001, 6));
    LONG depth = -1;
    ok = ok && NT_SUCCESS(NtQueryIoCompletion(port, &depth)) && depth == 2;
    void *key = nullptr, *apc = nullptr;
    SELFTEST_IOSB ci = {};
    ok = ok && NtRemoveIoCompletion(port, &key, &apc, &ci, &zero) == X_STATUS_SUCCESS && key == (void*)1 &&
         apc == (void*)0x10 && ci.Status == 0 && ci.Information == 5;
    ok = ok && NtRemoveIoCompletion(port, &key, &apc, &ci, &zero) == X_STATUS_SUCCESS && key == (void*)2 &&
         apc == (void*)0x20 && ci.Status == (NTSTATUS)0xC0000001 && ci.Information == 6;
    ok = ok && NtRemoveIoCompletion(port, &key, &apc, &ci, &zero) == X_STATUS_TIMEOUT;
    check("I/O completion: NtSetIoCompletion, NtQueryIoCompletion, NtRemoveIoCompletion", ok);

    bool file_ok = false;
    HANDLE fh2 = nullptr;
    if (port && NT_SUCCESS(NtOpenFile(&fh2, ST_GENERIC_READ | ST_SYNCHRONIZE, &p.attr, &o, ST_FILE_SHARE_READ,
                                      ST_FILE_NON_DIRECTORY_FILE))) {
        struct { HANDLE port; void* key; } info = {port, (void*)0x77};
        SELFTEST_IOSB si = {};
        file_ok = NT_SUCCESS(NtSetInformationFile(fh2, &si, &info, sizeof info, ST_FileCompletionInformation));
        file_ok = file_ok && NtSetInformationFile(fh2, &si, &info, sizeof info, ST_FileCompletionInformation) ==
                                 STATUS_INVALID_PARAMETER;
        SELFTEST_IOSB rd = {};
        off.QuadPart = 0;
        static LONG marker;
        file_ok = file_ok && NT_SUCCESS(NtReadFile(fh2, nullptr, nullptr, &marker, &rd, data, 4, &off));
        LARGE_INTEGER t = ms(50);
        file_ok = file_ok && NtRemoveIoCompletion(port, &key, &apc, &ci, &t) == X_STATUS_SUCCESS &&
                  key == (void*)0x77 && apc == &marker && ci.Status == 0 && ci.Information == 4;
        // Without an APC context, no packet.
        file_ok = file_ok && NT_SUCCESS(NtReadFile(fh2, nullptr, nullptr, nullptr, &rd, data, 4, &off)) &&
                  NtRemoveIoCompletion(port, &key, &apc, &ci, &t) == X_STATUS_TIMEOUT;
        NtClose(fh2);
    }
    if (port) {
        NtSetIoCompletion(port, nullptr, nullptr, 0, 0);   // freed with the object
        NtClose(port);
    }
    check("I/O completion: an associated file's completions with an APC context queue packets", file_ok);
}

// Created and written files carry the current time, to FATX's two seconds.
__attribute__((noinline)) void test_fatx_times() {
    LARGE_INTEGER before; KeQuerySystemTime(&before);
    HANDLE h;
    NTSTATUS s = st_create(&h, "stamp.txt", ST_GENERIC_WRITE | ST_GENERIC_READ, ST_FILE_OVERWRITE_IF, ST_FILE_NON_DIRECTORY_FILE);
    bool ok = NT_SUCCESS(s) && st_write(h, "tick", 4, 0) == 4;
    StNetOpen ni = {};
    SELFTEST_IOSB iosb = {};
    ok = ok && NT_SUCCESS(NtQueryInformationFile(h, &iosb, &ni, sizeof ni, ST_FileNetworkOpenInformation));
    if (h) NtClose(h);
    const LONGLONG slack = 4LL * 10000000;   // two-second resolution, rounded up
    ok = ok && ni.EndOfFile.QuadPart == 4 && ni.Creation.QuadPart > before.QuadPart - slack &&
         ni.Creation.QuadPart < before.QuadPart + slack && ni.LastWrite.QuadPart >= ni.Creation.QuadPart &&
         ni.LastWrite.QuadPart < before.QuadPart + 2 * slack;
    if (!ok) xk_printf("[selftest]   created %lld, written %lld, now %lld\n", ni.Creation.QuadPart, ni.LastWrite.QuadPart, before.QuadPart);
    check("FATX: create and write set the timestamps", ok);
}

// Information classes: FATX rejects FileFsFullSizeInformation and
// FileEaInformation (STATUS_INVALID_PARAMETER, as the retail kernel); a
// file's allocation is whole clusters; FileInternalInformation and
// FileModeInformation answer.
__attribute__((noinline)) void test_fatx_info_classes() {
    HANDLE h;
    NTSTATUS s = st_create(&h, "info.txt", ST_GENERIC_WRITE | ST_GENERIC_READ, ST_FILE_OVERWRITE_IF, ST_FILE_NON_DIRECTORY_FILE);
    bool ok = NT_SUCCESS(s) && st_write(h, "12345", 5, 0) == 5;
    SELFTEST_IOSB iosb = {};
    struct { LARGE_INTEGER total, avail; ULONG spc, bps; } fs = {};
    struct { LARGE_INTEGER total, caller, actual; ULONG spc, bps; } ff = {};
    ok = ok && NT_SUCCESS(NtQueryVolumeInformationFile(h, &iosb, &fs, sizeof fs, 3 /* FileFsSizeInformation */)) &&
         NtQueryVolumeInformationFile(h, &iosb, &ff, sizeof ff, 7 /* FileFsFullSizeInformation */) ==
             (NTSTATUS)0xC000000D /* STATUS_INVALID_PARAMETER */;
    const LONGLONG cluster = (LONGLONG)fs.spc * fs.bps;
    StNetOpen ni = {};
    ok = ok && NT_SUCCESS(NtQueryInformationFile(h, &iosb, &ni, sizeof ni, ST_FileNetworkOpenInformation)) &&
         ni.EndOfFile.QuadPart == 5 && ni.Allocation.QuadPart == cluster;
    LARGE_INTEGER index = {};
    ULONG ea = 1, mode = 0;
    ok = ok && NT_SUCCESS(NtQueryInformationFile(h, &iosb, &index, sizeof index, 6 /* FileInternalInformation */)) &&
         index.QuadPart != 0 &&
         NtQueryInformationFile(h, &iosb, &ea, sizeof ea, 7 /* FileEaInformation */) == (NTSTATUS)0xC000000D &&
         NT_SUCCESS(NtQueryInformationFile(h, &iosb, &mode, sizeof mode, 16 /* FileModeInformation */)) &&
         mode == ST_FILE_SYNCHRONOUS_IO_NONALERT;
    if (h) NtClose(h);
    if (!ok)
        xk_printf("[selftest]   cluster %lld, allocation %lld, index %lld, mode %x\n", cluster, ni.Allocation.QuadPart,
                  index.QuadPart, mode);
    check("FATX: no full-size/EA information, cluster-sized allocation, internal/mode information", ok);
}

int st_read_all(const char* name, char* buf, ULONG size);
bool st_exists(const char* name);
extern "C" NTSTATUS XBOXAPI IoDismountVolumeByName(ANSI_STRING*);

// IoDismountVolumeByName: a handle open on the volume then fails with
// STATUS_VOLUME_DISMOUNTED, the next open mounts the partition again and
// finds what was written; NtOpenDirectoryObject opens \Device.
__attribute__((noinline)) void test_dismount_by_name() {
    HANDLE h;
    NTSTATUS s = st_create(&h, "keep.txt", ST_GENERIC_WRITE | ST_GENERIC_READ, ST_FILE_OVERWRITE_IF, ST_FILE_NON_DIRECTORY_FILE);
    bool ok = NT_SUCCESS(s) && st_write(h, "kept", 4, 0) == 4;
    char name[] = "\\Device\\Harddisk0\\Partition1";
    ANSI_STRING vol = {(USHORT)(sizeof name - 1), (USHORT)sizeof name, name};
    ok = ok && NT_SUCCESS(IoDismountVolumeByName(&vol));
    char buf[8] = {};
    if (h) {
        LARGE_INTEGER off; off.QuadPart = 0;
        SELFTEST_IOSB r = {};
        ok = ok && NtReadFile(h, nullptr, nullptr, nullptr, &r, buf, 4, &off) == (NTSTATUS)0xC000026E;   // VOLUME_DISMOUNTED
        NtClose(h);
    }
    ok = ok && st_read_all("keep.txt", buf, sizeof buf) == 4 && buf[0] == 'k' && buf[3] == 't';
    ok = ok && NT_SUCCESS(IoDismountVolumeByName(&vol)) && st_exists("keep.txt");   // nothing open: remounts at once
    char dev[] = "\\Device";
    ANSI_STRING ds = {(USHORT)(sizeof dev - 1), (USHORT)sizeof dev, dev};
    OBJECT_ATTRIBUTES da;
    InitializeObjectAttributes(&da, &ds, OBJ_CASE_INSENSITIVE, nullptr);
    HANDLE dh = nullptr;
    ok = ok && NT_SUCCESS(NtOpenDirectoryObject(&dh, &da)) && dh;
    if (dh) NtClose(dh);
    // No name, relative to \?? (ObDosDevicesDirectory's handle): \?? itself.
    InitializeObjectAttributes(&da, nullptr, OBJ_CASE_INSENSITIVE, (HANDLE)0xFFFFFFFD);
    dh = nullptr;
    ok = ok && NT_SUCCESS(NtOpenDirectoryObject(&dh, &da)) && dh;
    if (dh) NtClose(dh);
    check("IoDismountVolumeByName remounts on the next open; NtOpenDirectoryObject", ok);
}

// FindFirstFile/FindNextFile: wildcard enumeration of a directory that grows
// past one cluster, restart, the BOTH record and the empty-result statuses.
__attribute__((noinline)) void test_fatx_dirs() {
    HANDLE d;
    NTSTATUS s = st_create(&d, "dir", ST_GENERIC_READ, ST_FILE_CREATE, ST_FILE_DIRECTORY_FILE);
    bool ok = NT_SUCCESS(s);
    if (d) NtClose(d);
    // Nine files: eight *.txt, one *.dat.  512-byte clusters hold eight entries,
    // so the directory takes a second cluster.
    char name[] = "dir\\f0.txt";
    for (int i = 0; i < 9 && ok; ++i) {
        if (i == 8) { name[4] = 'g'; name[5] = '0'; name[7] = 'd'; name[8] = 'a'; name[9] = 't'; }
        else name[5] = (char)('0' + i);
        HANDLE f;
        s = st_create(&f, name, ST_GENERIC_WRITE, ST_FILE_CREATE, ST_FILE_NON_DIRECTORY_FILE);
        ok = NT_SUCCESS(s) && st_write(f, "x", 1, 0) == 1;
        if (f) NtClose(f);
    }
    check("FATX: a directory grows past one cluster", ok);

    s = st_create(&d, "dir", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_DIRECTORY_FILE);
    ok = NT_SUCCESS(s);
    char mask_buf[] = "*.TXT";
    ANSI_STRING mask = {5, 6, mask_buf};
    StDirInfo info;
    SELFTEST_IOSB iosb;
    int txt = 0, others = 0;
    ULONG seen = 0;
    for (int i = 0; ok && i < 20; ++i) {
        s = NtQueryDirectoryFile(d, nullptr, nullptr, nullptr, &iosb, &info, sizeof info, ST_FileDirectoryInformation,
                                 i == 0 ? &mask : nullptr, FALSE);
        if (s == STATUS_NO_MORE_FILES) break;
        if (!NT_SUCCESS(s)) { ok = false; break; }
        if (info.FileNameLength == 6 && info.FileName[0] == 'f' && info.EndOfFile.QuadPart == 1 &&
            !(info.Attributes & ST_FILE_ATTRIBUTE_DIRECTORY) && iosb.Information == 0x40 + 6) {
            ++txt;
            seen |= 1u << (info.FileName[1] - '0');
        } else {
            ++others;
        }
    }
    ok = ok && s == STATUS_NO_MORE_FILES && txt == 8 && others == 0 && seen == 0xFF;
    // Restart with another mask, through the BOTH record (FindFirstFile again).
    char dat_buf[] = "g?.d*";
    ANSI_STRING dat = {5, 6, dat_buf};
    s = NtQueryDirectoryFile(d, nullptr, nullptr, nullptr, &iosb, &info, sizeof info, ST_FileBothDirectoryInformation,
                             &dat, TRUE);
    const char* both_name = (const char*)&info + 0x51;   // FILE_BOTH_DIR_INFORMATION.FileName
    ok = ok && NT_SUCCESS(s) && info.FileNameLength == 6 && st_name_is(both_name, 6, "g0.dat");
    s = NtQueryDirectoryFile(d, nullptr, nullptr, nullptr, &iosb, &info, sizeof info, ST_FileDirectoryInformation,
                             nullptr, FALSE);
    ok = ok && s == STATUS_NO_MORE_FILES;
    char none_buf[] = "*.none";
    ANSI_STRING none = {6, 7, none_buf};
    s = NtQueryDirectoryFile(d, nullptr, nullptr, nullptr, &iosb, &info, sizeof info, ST_FileDirectoryInformation,
                             &none, TRUE);
    ok = ok && s == STATUS_NO_SUCH_FILE;
    if (d) NtClose(d);
    check("FATX: enumerate a directory with wildcards", ok);

    // "~*.*" matches a name without a dot: a '.' followed only by '*' also
    // matches the end of the name (50 Cent: Bulletproof's save "~P49E71C1B").
    {
        HANDLE f = nullptr;
        s = st_create(&f, "dir\\~P49E71C1B", ST_GENERIC_WRITE, ST_FILE_CREATE, ST_FILE_NON_DIRECTORY_FILE);
        ok = NT_SUCCESS(s);
        if (f) NtClose(f);
        s = st_create(&d, "dir", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_DIRECTORY_FILE);
        ok = ok && NT_SUCCESS(s);
        char tilde_buf[] = "~*.*";
        ANSI_STRING tilde = {4, 5, tilde_buf};
        s = NtQueryDirectoryFile(d, nullptr, nullptr, nullptr, &iosb, &info, sizeof info, ST_FileDirectoryInformation,
                                 &tilde, TRUE);
        ok = ok && NT_SUCCESS(s) && info.FileNameLength == 10 && info.FileName[0] == '~';
        s = NtQueryDirectoryFile(d, nullptr, nullptr, nullptr, &iosb, &info, sizeof info, ST_FileDirectoryInformation,
                                 nullptr, FALSE);
        ok = ok && s == STATUS_NO_MORE_FILES;
        if (d) NtClose(d);
        check("FATX: \"~*.*\" matches a name without a dot", ok);
    }

    // A name relative to an open directory (OBJECT_ATTRIBUTES.RootDirectory a
    // file handle), as XAPI's save game enumeration opens each entry
    // (Blowout's SaveMeta.xbx).
    s = st_create(&d, "dir\\", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_DIRECTORY_FILE);
    ok = NT_SUCCESS(s) && d;
    if (ok) {
        char rel_buf[] = "f3.txt";
        ANSI_STRING rel = {6, 7, rel_buf};
        OBJECT_ATTRIBUTES ra;
        InitializeObjectAttributes(&ra, &rel, OBJ_CASE_INSENSITIVE, d);
        HANDLE f = nullptr;
        SELFTEST_IOSB fiosb = {};
        s = NtOpenFile(&f, ST_GENERIC_READ | ST_SYNCHRONIZE, &ra, &fiosb, 7,
                       ST_FILE_NON_DIRECTORY_FILE | ST_FILE_SYNCHRONOUS_IO_NONALERT);
        char c = 0;
        ok = NT_SUCCESS(s) && f;
        if (ok) {
            LARGE_INTEGER off; off.QuadPart = 0;
            SELFTEST_IOSB r = {};
            s = NtReadFile(f, nullptr, nullptr, nullptr, &r, &c, 1, &off);
            ok = NT_SUCCESS(s) && r.Information == 1 && c == 'x';
        }
        if (f) NtClose(f);
        char miss_buf[] = "nofile.txt";
        ANSI_STRING miss = {10, 11, miss_buf};
        InitializeObjectAttributes(&ra, &miss, OBJ_CASE_INSENSITIVE, d);
        f = nullptr;
        s = NtOpenFile(&f, ST_GENERIC_READ | ST_SYNCHRONIZE, &ra, &fiosb, 7, ST_FILE_SYNCHRONOUS_IO_NONALERT);
        ok = ok && s == STATUS_OBJECT_NAME_NOT_FOUND && !f;
    }
    if (d) NtClose(d);
    check("FATX: open a name relative to an open directory", ok);

    // The root lists the original file and the new directory.
    s = st_create(&d, "", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_DIRECTORY_FILE);
    ok = NT_SUCCESS(s);
    bool saw_test = false, saw_dir = false;
    for (int i = 0; ok && i < 20; ++i) {
        s = NtQueryDirectoryFile(d, nullptr, nullptr, nullptr, &iosb, &info, sizeof info, ST_FileDirectoryInformation,
                                 nullptr, FALSE);
        if (!NT_SUCCESS(s)) break;
        if (st_name_is(info.FileName, info.FileNameLength, "test.txt") && info.EndOfFile.QuadPart == 13) saw_test = true;
        if (st_name_is(info.FileName, info.FileNameLength, "dir") && (info.Attributes & ST_FILE_ATTRIBUTE_DIRECTORY))
            saw_dir = true;
    }
    if (d) NtClose(d);
    check("FATX: enumerate the root directory", ok && s == STATUS_NO_MORE_FILES && saw_test && saw_dir);
}

// Handles of one file share its state: sharing is checked across them and a
// write through one is seen through the other.
__attribute__((noinline)) void test_fatx_sharing() {
    HANDLE a, b, c;
    NTSTATUS s = st_create(&a, "share.txt", ST_GENERIC_READ | ST_GENERIC_WRITE, ST_FILE_CREATE, ST_FILE_NON_DIRECTORY_FILE);
    bool ok = NT_SUCCESS(s);
    // a allows readers only: a second writer is refused, a reader is not.
    s = st_create(&b, "share.txt", ST_GENERIC_WRITE, ST_FILE_OPEN, ST_FILE_NON_DIRECTORY_FILE);
    ok = ok && s == STATUS_SHARING_VIOLATION && !b;
    s = st_create(&c, "share.txt", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_NON_DIRECTORY_FILE);
    // ...but c, a reader, does not share writing, while a writes: refused too.
    ok = ok && s == STATUS_SHARING_VIOLATION;
    if (c) NtClose(c);
    ok = ok && st_write(a, "shared", 6, 0) == 6;
    if (a) NtClose(a);
    // After a is closed the file opens again, and a second handle sees the size
    // a write through the first one left.
    s = st_create(&a, "share.txt", ST_GENERIC_READ | ST_GENERIC_WRITE, ST_FILE_OPEN, ST_FILE_NON_DIRECTORY_FILE);
    ok = ok && NT_SUCCESS(s);
    {
        StPath p("share.txt");
        SELFTEST_IOSB iosb = {};
        b = nullptr;
        s = NtOpenFile(&b, ST_GENERIC_READ | ST_SYNCHRONIZE, &p.attr, &iosb, ST_FILE_SHARE_READ | 2 /* FILE_SHARE_WRITE */,
                       ST_FILE_SYNCHRONOUS_IO_NONALERT);
        // b only reads, which a shares, and b shares writing, which a does.
        ok = ok && NT_SUCCESS(s);
    }
    ok = ok && st_write(a, "-and-seen", 9, 6) == 9;
    StNetOpen ni = {};
    SELFTEST_IOSB iosb = {};
    ok = ok && b && NT_SUCCESS(NtQueryInformationFile(b, &iosb, &ni, sizeof ni, ST_FileNetworkOpenInformation)) &&
         ni.EndOfFile.QuadPart == 15;
    if (b) NtClose(b);
    if (a) NtClose(a);
    check("FATX: handles share one file: sharing checks and size", ok);
}

// Free clusters on partition 1, through a handle on it.
ULONG st_free_clusters(HANDLE h) {
    struct { LARGE_INTEGER Total, Available; ULONG SectorsPerUnit, BytesPerSector; } fs = {};
    SELFTEST_IOSB iosb = {};
    if (!NT_SUCCESS(NtQueryVolumeInformationFile(h, &iosb, &fs, sizeof fs, 3 /* FileFsSizeInformation */))) return ~0u;
    return fs.Available.u.LowPart;
}

// SetEndOfFile shrinks (freeing clusters) and grows (zero-filled), SetFilePointer
// moves the position a read without offset uses, an overwriting open empties
// the file, and SetFileTime/SetFileAttributes reach the directory entry.
__attribute__((noinline)) void test_fatx_set_information() {
    char data[1500];
    for (int i = 0; i < 1500; ++i) data[i] = (char)('A' + i % 26);
    HANDLE h;
    NTSTATUS s = st_create(&h, "trunc.bin", ST_GENERIC_READ | ST_GENERIC_WRITE, ST_FILE_CREATE, ST_FILE_NON_DIRECTORY_FILE);
    bool ok = NT_SUCCESS(s);
    ULONG free0 = ok ? st_free_clusters(h) : 0;
    ok = ok && st_write(h, data, 1500, 0) == 1500 && st_free_clusters(h) == free0 - 3;   // three 512-byte clusters
    SELFTEST_IOSB iosb = {};
    LARGE_INTEGER eof; eof.QuadPart = 100;
    ok = ok && NT_SUCCESS(NtSetInformationFile(h, &iosb, &eof, sizeof eof, 20 /* FileEndOfFileInformation */));
    ok = ok && st_free_clusters(h) == free0 - 1;
    char back[700];
    LARGE_INTEGER off; off.QuadPart = 100;
    SELFTEST_IOSB r = {};
    ok = ok && NtReadFile(h, nullptr, nullptr, nullptr, &r, back, 10, &off) == STATUS_END_OF_FILE;
    eof.QuadPart = 700;
    ok = ok && NT_SUCCESS(NtSetInformationFile(h, &iosb, &eof, sizeof eof, 20));
    off.QuadPart = 0;
    ok = ok && NT_SUCCESS(NtReadFile(h, nullptr, nullptr, nullptr, &r, back, sizeof back, &off)) && r.Information == 700;
    for (int i = 0; ok && i < 700; ++i) ok = back[i] == (i < 100 ? data[i] : 0);
    check("FATX: set end of file shrinks and zero-fills", ok);

    // SetFilePointer, then a read at the current position.
    LARGE_INTEGER pos; pos.QuadPart = 50;
    bool pok = NT_SUCCESS(NtSetInformationFile(h, &iosb, &pos, sizeof pos, 14 /* FilePositionInformation */));
    char four[4] = {};
    pok = pok && NT_SUCCESS(NtReadFile(h, nullptr, nullptr, nullptr, &r, four, 4, nullptr)) && r.Information == 4 &&
          four[0] == data[50] && four[3] == data[53];
    check("FATX: the file position set and used", pok);
    if (h) NtClose(h);

    // FILE_OVERWRITE_IF on the existing file: FILE_OVERWRITTEN, empty, clusters back.
    SELFTEST_IOSB ciosb = {};
    StPath p("trunc.bin");
    h = nullptr;
    s = NtCreateFile(&h, ST_GENERIC_READ | ST_GENERIC_WRITE | ST_SYNCHRONIZE, &p.attr, &ciosb, nullptr, 0,
                     ST_FILE_SHARE_READ, ST_FILE_OVERWRITE_IF, ST_FILE_NON_DIRECTORY_FILE | ST_FILE_SYNCHRONOUS_IO_NONALERT);
    StNetOpen ni = {};
    bool ook = NT_SUCCESS(s) && ciosb.Information == 3 /* FILE_OVERWRITTEN */ &&
               NT_SUCCESS(NtQueryInformationFile(h, &iosb, &ni, sizeof ni, ST_FileNetworkOpenInformation)) &&
               ni.EndOfFile.QuadPart == 0 && st_free_clusters(h) == free0;
    if (h) NtClose(h);
    check("FATX: an overwriting open truncates", ook);

    // SetFileTime / SetFileAttributes: read-only then refuses an overwrite.
    struct { LARGE_INTEGER Creation, LastAccess, LastWrite, Change; ULONG Attributes; } bi = {};
    TIME_FIELDS tf = {2010, 5, 5, 10, 0, 0, 0, 0};
    RtlTimeFieldsToTime(&tf, &bi.LastWrite);
    bi.Attributes = 0x01 | 0x20;   // READONLY | ARCHIVE
    s = st_create(&h, "attr.txt", ST_GENERIC_WRITE, ST_FILE_CREATE, ST_FILE_NON_DIRECTORY_FILE);
    bool aok = NT_SUCCESS(s) && NT_SUCCESS(NtSetInformationFile(h, &iosb, &bi, sizeof bi, 4 /* FileBasicInformation */));
    if (h) NtClose(h);
    s = st_create(&h, "attr.txt", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_NON_DIRECTORY_FILE);
    ni = {};
    aok = aok && NT_SUCCESS(s) && NT_SUCCESS(NtQueryInformationFile(h, &iosb, &ni, sizeof ni, ST_FileNetworkOpenInformation)) &&
          ni.LastWrite.QuadPart == bi.LastWrite.QuadPart && ni.Attributes == 0x21;
    if (h) NtClose(h);
    s = st_create(&h, "attr.txt", ST_GENERIC_WRITE, ST_FILE_OVERWRITE_IF, ST_FILE_NON_DIRECTORY_FILE);
    aok = aok && s == STATUS_ACCESS_DENIED;
    if (h) NtClose(h);
    check("FATX: set times and attributes; read-only refuses overwrite", aok);
}

// Delete: on the last handle after FileDispositionInformation, with
// FILE_DELETE_ON_CLOSE, through NtDeleteFile; read-only files and non-empty
// directories refuse; a deleted entry's slot is reused.
__attribute__((noinline)) void test_fatx_delete() {
    constexpr ULONG SHARE_ALL = 7;   // read | write | delete
    HANDLE a, b, c;
    NTSTATUS s = st_create(&a, "del.txt", ST_GENERIC_WRITE | ST_DELETE, ST_FILE_CREATE, ST_FILE_NON_DIRECTORY_FILE, SHARE_ALL);
    bool ok = NT_SUCCESS(s);
    ULONG free0 = ok ? st_free_clusters(a) : 0;
    char buf[600] = {};
    ok = ok && st_write(a, buf, sizeof buf, 0) == sizeof buf && st_free_clusters(a) == free0 - 2;
    s = st_create(&b, "del.txt", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_NON_DIRECTORY_FILE, SHARE_ALL);
    ok = ok && NT_SUCCESS(s);
    SELFTEST_IOSB iosb = {};
    BOOLEAN del = TRUE;
    ok = ok && NT_SUCCESS(NtSetInformationFile(a, &iosb, &del, sizeof del, 13 /* FileDispositionInformation */));
    s = st_create(&c, "del.txt", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_NON_DIRECTORY_FILE, SHARE_ALL);
    ok = ok && s == STATUS_DELETE_PENDING;
    if (a) NtClose(a);
    s = st_create(&c, "del.txt", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_NON_DIRECTORY_FILE, SHARE_ALL);
    ok = ok && s == STATUS_DELETE_PENDING;   // b still has it open
    if (b) NtClose(b);
    s = st_create(&c, "del.txt", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_NON_DIRECTORY_FILE, SHARE_ALL);
    ok = ok && s == STATUS_OBJECT_NAME_NOT_FOUND;
    if (c) NtClose(c);
    // The clusters are back; the freed slot takes the next new file.
    s = st_create(&a, "del2.txt", ST_GENERIC_WRITE, ST_FILE_CREATE, ST_FILE_NON_DIRECTORY_FILE);
    ok = ok && NT_SUCCESS(s) && st_free_clusters(a) == free0;
    if (a) NtClose(a);
    check("FATX: delete on the last handle", ok);

    // FILE_DELETE_ON_CLOSE.
    constexpr ULONG FILE_DELETE_ON_CLOSE_ = 0x1000;
    s = st_create(&a, "tmp.txt", ST_GENERIC_WRITE | ST_DELETE, ST_FILE_CREATE, ST_FILE_NON_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE_);
    bool dok = NT_SUCCESS(s) && st_write(a, "temp", 4, 0) == 4;
    if (a) NtClose(a);
    s = st_create(&a, "tmp.txt", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_NON_DIRECTORY_FILE);
    dok = dok && s == STATUS_OBJECT_NAME_NOT_FOUND;
    if (a) NtClose(a);
    check("FATX: FILE_DELETE_ON_CLOSE", dok);

    // NtDeleteFile; refusals; an empty directory goes.
    StPath ro("attr.txt");
    bool nok = NtDeleteFile(&ro.attr) == STATUS_CANNOT_DELETE;
    StPath g0("dir\\g0.dat");
    nok = nok && NT_SUCCESS(NtDeleteFile(&g0.attr));
    s = st_create(&a, "dir\\g0.dat", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_NON_DIRECTORY_FILE);
    nok = nok && s == STATUS_OBJECT_NAME_NOT_FOUND;
    if (a) NtClose(a);
    s = st_create(&a, "dir", ST_DELETE, ST_FILE_OPEN, ST_FILE_DIRECTORY_FILE);
    nok = nok && NT_SUCCESS(s) &&
          NtSetInformationFile(a, &iosb, &del, sizeof del, 13) == STATUS_DIRECTORY_NOT_EMPTY;
    if (a) NtClose(a);
    s = st_create(&a, "empty", ST_GENERIC_READ, ST_FILE_CREATE, ST_FILE_DIRECTORY_FILE);
    nok = nok && NT_SUCCESS(s);
    if (a) NtClose(a);
    s = st_create(&a, "empty", ST_DELETE, ST_FILE_OPEN, ST_FILE_DIRECTORY_FILE);
    nok = nok && NT_SUCCESS(s) && NT_SUCCESS(NtSetInformationFile(a, &iosb, &del, sizeof del, 13));
    if (a) NtClose(a);
    s = st_create(&a, "empty", ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_DIRECTORY_FILE);
    nok = nok && s == STATUS_OBJECT_NAME_NOT_FOUND;
    if (a) NtClose(a);
    check("FATX: NtDeleteFile, refusals, an empty directory", nok);
}

// FILE_RENAME_INFORMATION: the Xbox's, with an OBJECT_STRING name.
struct StRename { BOOLEAN ReplaceIfExists; HANDLE RootDirectory; ANSI_STRING FileName; };

NTSTATUS st_rename(HANDLE h, char* to, USHORT n, BOOLEAN replace) {
    StRename ri = {replace, nullptr, {n, (USHORT)(n + 1), to}};
    SELFTEST_IOSB iosb = {};
    return NtSetInformationFile(h, &iosb, &ri, sizeof ri, 10 /* FileRenameInformation */);
}

// Read a whole small file into buf (NUL-terminated); its length, or -1.
int st_read_all(const char* name, char* buf, ULONG size) {
    HANDLE h;
    if (!NT_SUCCESS(st_create(&h, name, ST_GENERIC_READ, ST_FILE_OPEN, ST_FILE_NON_DIRECTORY_FILE))) return -1;
    LARGE_INTEGER off; off.QuadPart = 0;
    SELFTEST_IOSB r = {};
    NTSTATUS s = NtReadFile(h, nullptr, nullptr, nullptr, &r, buf, size - 1, &off);
    NtClose(h);
    if (!NT_SUCCESS(s)) return -1;
    buf[r.Information] = 0;
    return (int)r.Information;
}

bool st_exists(const char* name) {
    HANDLE h;
    NTSTATUS s = st_create(&h, name, ST_GENERIC_READ, ST_FILE_OPEN, 0);
    if (h) NtClose(h);
    return NT_SUCCESS(s);
}

bool st_streq(const char* a, const char* b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}

// MoveFile: a rename in place, a move into another directory by full path
// (the handle keeps working), and replacing an existing file only on request.
__attribute__((noinline)) void test_fatx_rename() {
    HANDLE h;
    NTSTATUS s = st_create(&h, "old.txt", ST_GENERIC_WRITE | ST_DELETE, ST_FILE_CREATE, ST_FILE_NON_DIRECTORY_FILE);
    bool ok = NT_SUCCESS(s) && st_write(h, "rename me", 9, 0) == 9;
    char bare[] = "renamed.txt";
    ok = ok && NT_SUCCESS(st_rename(h, bare, sizeof bare - 1, FALSE));
    if (h) NtClose(h);
    char buf[32];
    ok = ok && !st_exists("old.txt") && st_read_all("renamed.txt", buf, sizeof buf) == 9 && st_streq(buf, "rename me");
    check("FATX: rename in place", ok);

    s = st_create(&h, "renamed.txt", ST_GENERIC_WRITE | ST_DELETE, ST_FILE_OPEN, ST_FILE_NON_DIRECTORY_FILE);
    char full[] = "\\Device\\Harddisk0\\Partition1\\dir\\moved.txt";
    bool mok = NT_SUCCESS(s) && NT_SUCCESS(st_rename(h, full, sizeof full - 1, FALSE));
    mok = mok && st_write(h, "!", 1, 9) == 1;   // the handle follows the file
    if (h) NtClose(h);
    mok = mok && !st_exists("renamed.txt") && st_read_all("dir\\moved.txt", buf, sizeof buf) == 10 &&
          st_streq(buf, "rename me!");
    check("FATX: move into another directory", mok);

    HANDLE c1, c2;
    s = st_create(&c1, "c1.txt", ST_GENERIC_WRITE | ST_DELETE, ST_FILE_CREATE, ST_FILE_NON_DIRECTORY_FILE);
    bool cok = NT_SUCCESS(s) && st_write(c1, "one", 3, 0) == 3;
    s = st_create(&c2, "c2.txt", ST_GENERIC_WRITE, ST_FILE_CREATE, ST_FILE_NON_DIRECTORY_FILE);
    cok = cok && NT_SUCCESS(s) && st_write(c2, "two", 3, 0) == 3;
    char to[] = "c2.txt";
    cok = cok && st_rename(c1, to, sizeof to - 1, TRUE) == STATUS_ACCESS_DENIED;   // c2 is open
    if (c2) NtClose(c2);
    cok = cok && st_rename(c1, to, sizeof to - 1, FALSE) == STATUS_OBJECT_NAME_COLLISION;
    cok = cok && NT_SUCCESS(st_rename(c1, to, sizeof to - 1, TRUE));
    if (c1) NtClose(c1);
    cok = cok && !st_exists("c1.txt") && st_read_all("c2.txt", buf, sizeof buf) == 3 && st_streq(buf, "one");
    check("FATX: rename over an existing file", cok);
}

// ---- CD-ROM (ATAPI) -----------------------------------------------------------------
// The harness puts a 48-sector XDVDFS disc in the DVD drive (primary slave).

}  // namespace

NTSTATUS AtapiTestUnitReady();
NTSTATUS CdromGetSectorCount(ULONG* SectorCount);
NTSTATUS CdromReadSectors(ULONG Lba, ULONG Count, PVOID Buffer);

namespace {
__attribute__((noinline)) void test_cdrom() {
    NTSTATUS t = AtapiTestUnitReady();
    check("CD-ROM: TEST UNIT READY with a disc", NT_SUCCESS(t));
    ULONG sectors = 0;
    NTSTATUS s = CdromGetSectorCount(&sectors);
    check("CD-ROM: READ CAPACITY", NT_SUCCESS(s) && sectors == 48);

    // Sectors 32-33 in one READ(10): the volume descriptor and the root directory.
    auto* buf = static_cast<UCHAR*>(ExAllocatePoolWithTag(2 * 2048, 'tsCS'));
    bool ok = buf && NT_SUCCESS(CdromReadSectors(32, 2, buf));
    const char* magic = "MICROSOFT*XBOX*MEDIA";
    for (int i = 0; ok && i < 20; ++i) ok = buf[i] == (UCHAR)magic[i] && buf[0x7EC + i] == (UCHAR)magic[i];
    ok = ok && buf[2048 + 13] == 5 && buf[2048 + 14] == 'm';   // root directory: "media"
    check("CD-ROM: READ(10) of the volume descriptor", ok);

    // Past the end of the disc: CHECK CONDITION, LBA out of range.
    s = buf ? CdromReadSectors(48, 1, buf) : STATUS_UNSUCCESSFUL;
    check("CD-ROM: a read past the disc fails with its sense", s == STATUS_NONEXISTENT_SECTOR);
    if (buf) ExFreePool(buf);
}
}  // namespace

// ---- XDVDFS on the DVD ------------------------------------------------------------
// The same disc through the I/O manager: \Device\CdRom0 mounts XDVDFS.

extern "C" NTSTATUS XBOXAPI NtDeviceIoControlFile(HANDLE, HANDLE, void*, void*, SELFTEST_IOSB*, ULONG, void*, ULONG,
                                                  void*, ULONG);

namespace {
// Open a path on the disc ("\Device\CdRom0\" + name) for reading.
NTSTATUS st_cd_open(HANDLE* h, const char* name, ULONG options = 0, ACCESS_MASK access = ST_GENERIC_READ,
                   bool sync = true) {
    char buf[96];
    const char* prefix = "\\Device\\CdRom0\\";
    USHORT n = 0;
    for (const char* p = prefix; *p; ++p) buf[n++] = *p;
    for (const char* p = name; *p && n < sizeof buf - 1; ++p) buf[n++] = *p;
    buf[n] = 0;
    ANSI_STRING str = {n, (USHORT)(n + 1), buf};
    OBJECT_ATTRIBUTES attr;
    InitializeObjectAttributes(&attr, &str, OBJ_CASE_INSENSITIVE, nullptr);
    SELFTEST_IOSB iosb = {};
    *h = nullptr;
    return NtOpenFile(h, access | ST_SYNCHRONIZE, &attr, &iosb, ST_FILE_SHARE_READ,
                      options | (sync ? ST_FILE_SYNCHRONOUS_IO_NONALERT : 0));
}

ULONG st_read(HANDLE h, void* buf, ULONG n, LONGLONG offset, NTSTATUS* status = nullptr) {
    LARGE_INTEGER off; off.QuadPart = offset;
    SELFTEST_IOSB r = {};
    NTSTATUS s = NtReadFile(h, nullptr, nullptr, nullptr, &r, buf, n, &off);
    if (status) *status = s;
    return NT_SUCCESS(s) ? r.Information : 0;
}

bool st_bytes_are(const char* got, const char* expect, ULONG n) {
    for (ULONG i = 0; i < n; ++i) if (got[i] != expect[i]) return false;
    return true;
}
}  // namespace

// ---- Av ---------------------------------------------------------------------------

// The CRTC registers AvSetDisplayMode leaves, read back through PRMCIO:
// depth, pitch and display size, then the RAMDAC format and PCRTC_START.
__attribute__((noinline)) void test_display_mode() {
    volatile UCHAR* nv = reinterpret_cast<volatile UCHAR*>(0xFD000000u);
    auto cr = [&](UCHAR i) -> ULONG { nv[0x6013D4] = i; return nv[0x6013D5]; };
    auto reg32 = [&](ULONG off) { return *reinterpret_cast<volatile ULONG*>(nv + off); };
    auto pitch = [&] { return (cr(0x13) | ((cr(0x19) & 0xE0) << 3) | ((cr(0x25) & 0x20) << 6)) * 8; };
    auto width = [&] { return (cr(0x01) + 1) * 8; };
    auto height = [&] { return (cr(0x12) | ((cr(0x07) & 0x02) << 7) | ((cr(0x07) & 0x40) << 3) | ((cr(0x25) & 0x02) << 9)) + 1; };

    auto vtotal = [&] { return (cr(0x06) | ((cr(0x07) & 0x01) << 8) | ((cr(0x07) & 0x20) << 4) | ((cr(0x25) & 0x01) << 10)) + 2; };
    auto htotal = [&] { return ((cr(0x00) | ((cr(0x2D) & 0x01) << 8)) + 5) * 8; };   // in pixels, rounded down to 8
    const AvEncoder enc = xk_av_encoder();
    auto enc_rd = [&](UCHAR reg) -> ULONG {
        ULONG v = 0xFFFF;
        const UCHAR a = enc == AvEncoder::Focus ? AV_FOCUS_ADDRESS : AV_CONEXANT_ADDRESS;
        HalReadSMBusValue((UCHAR)(a | 1), reg, FALSE, &v);
        return v;
    };

    check("AV: the memory and video PLLs as a console's kernel leaves them",
          reg32(0x680504) == 0x00007702 && reg32(0x680508) == 0x0003C20D);
    AvSetDisplayMode(reinterpret_cast<void*>(0xFD000000u), 0, 0x04010101, 0x1E, 640 * 4, 0x00200000);   // LIN_X8R8G8B8
    check("AvSetDisplayMode: 640x480, 32 bpp", (cr(0x28) & 3) == 3 && pitch() == 2560 && width() == 640 &&
                                                   height() == 480 && reg32(0x600800) == 0x00200000);
    // 480i (the default AV settings: NTSC-M, no HDTV flags): 858 x 525 at
    // 27 MHz, 640 pixels centred in the 720 of BT.601.
    check("AvSetDisplayMode: 480i timing in the PRAMDAC and the CRTC",
          reg32(0x680824) == 857 && reg32(0x680820) == 639 && reg32(0x68082C) == 698 && reg32(0x680830) == 760 &&
              reg32(0x680804) == 524 && reg32(0x680800) == 479 && reg32(0x68080C) == 487 && reg32(0x680810) == 493 &&
              reg32(0x680838) == 639 && reg32(0x680818) == 479 && htotal() == 856 && vtotal() == 525 &&
              cr(0x04) == 699 / 8 && cr(0x10) == 487 - 256);
    if (enc == AvEncoder::Conexant) {
        // H_CLKI 858, V_LINESI 525, H_CLKO 1716, H_ACTIVE 640 + 5, V_ACTIVEI
        // 480, H_BLANKI 159, NTSC-M mode, the subcarrier 0x21F07BDB,
        // PLL 12.0, outputs on after the timing reset.
        check("AvSetDisplayMode: Conexant 480i registers",
              enc_rd(0x8A) == 0x5A && enc_rd(0x90) == 0x0D && enc_rd(0x76) == 0xB4 && enc_rd(0x78) == 0x85 &&
                  enc_rd(0x94) == 0xE0 && enc_rd(0x8C) == 0x9F && enc_rd(0xA2) == 0x0A && enc_rd(0xAE) == 0xDB &&
                  enc_rd(0xB0) == 0x7B && enc_rd(0xB2) == 0xF0 && enc_rd(0xB4) == 0x21 &&
                  (enc_rd(0xA0) & 0x3F) == 12 && (enc_rd(0xC4) & 1) && (enc_rd(0x6C) & 0x80));
    } else if (enc == AvEncoder::Focus) {
        // 640 + 64 input pixels, scaled up to 710 (128 x 70 / 640), no
        // vertical scaling, PLL 6.75 MHz / 8 x 128 / 4 = 27 MHz.
        check("AvSetDisplayMode: Focus 480i registers",
              enc_rd(0x04) == 0xC0 && enc_rd(0x05) == 0x02 && enc_rd(0x08) == 0 && enc_rd(0x09) == 14 &&
                  enc_rd(0x06) == 0 && enc_rd(0x07) == 0 && enc_rd(0x18) == 128 - 17 && enc_rd(0x1A) == 7 &&
                  enc_rd(0x1C) == 3 && enc_rd(0x40) == 0x21 && (enc_rd(0x0C) & 1) == 0);
    }
    AvSetDisplayMode(reinterpret_cast<void*>(0xFD000000u), 0, 0x0A030303, 0x11, 1280 * 2, 0x00300000);  // LIN_R5G6B5
    check("AvSetDisplayMode: 1280x720, 16 bpp 5:6:5",
          (cr(0x28) & 3) == 2 && (reg32(0x680600) & 0x1000) && pitch() == 2560 && width() == 1280 &&
              height() == 720 && reg32(0x600800) == 0x00300000);
    check("AvSetDisplayMode: 720p timing (1650 x 750)",
          reg32(0x680824) == 1649 && reg32(0x680804) == 749 && reg32(0x68082C) == 1389 && reg32(0x680830) == 1429 &&
              reg32(0x68080C) == 724 && reg32(0x680810) == 729 && htotal() == 1648 && vtotal() == 750);
    if (enc == AvEncoder::Conexant)
        check("AvSetDisplayMode: Conexant 720p registers",
              enc_rd(0x2E) == 0xEA && enc_rd(0x32) == 0x49 && enc_rd(0xA0) == 33 && enc_rd(0xD6) == 0x0C);
    else if (enc == AvEncoder::Focus)
        check("AvSetDisplayMode: Focus 720p registers",
              enc_rd(0x92) == 0x1A && enc_rd(0x18) == 0x3B && enc_rd(0x94) == 0x28 && (enc_rd(0x93) & 1));
    // 1080i: the horizontal total needs bit 8 (CR2D).
    AvSetDisplayMode(reinterpret_cast<void*>(0xFD000000u), 0, 0x0E030303, 0x1E, 1920 * 4, 0x00400000);
    check("AvSetDisplayMode: 1080i timing (2200 x 1125)",
          width() == 1920 && height() == 1080 && reg32(0x680824) == 2199 && reg32(0x680804) == 1124 &&
              htotal() == 2200 && vtotal() == 1125 && pitch() == 7680);
    AvSetDisplayMode(reinterpret_cast<void*>(0xFD000000u), 0, 0x04010101, 0x1E, 640 * 4, 0x00200000);
}

// AvSendTVEncoderOption (ported from nboxkrnl's xermu branch): the AV
// capabilities, and the Conexant's flicker and luma filters.
extern "C" VOID XBOXAPI AvSendTVEncoderOption(void*, ULONG, ULONG, ULONG*);
__attribute__((noinline)) void test_tv_encoder_options() {
    ULONG caps = 0;
    AvSendTVEncoderOption(nullptr, 6, 0, &caps);   // AV_QUERY_AV_CAPABILITIES
    // Xermu's SMC: HDTV pack; its EEPROM: NTSC-M, 60 Hz; no user flags.
    check("AvSendTVEncoderOption: AV capabilities", caps == (0x00400100 | 4));
    if (xk_av_encoder() != AvEncoder::Conexant) return;
    auto rd = [](UCHAR reg) { ULONG v = 0; HalReadSMBusValue(0x8B, reg, FALSE, &v); return v; };
    const ULONG ylpf = rd(0xC8) & 0x80;
    AvSendTVEncoderOption(nullptr, 11, 3, nullptr);   // AV_OPTION_FLICKER_FILTER, level 4
    bool ok = rd(0xC8) == (ylpf | 0x1B) && rd(0x34) == 0x00;
    AvSendTVEncoderOption(nullptr, 11, 5, nullptr);   // level 5 and the adaptive filter
    ok = ok && rd(0xC8) == ylpf && rd(0x34) == 0x80;
    AvSendTVEncoderOption(nullptr, 11, 0, nullptr);   // off
    ok = ok && (rd(0xC8) & 0x40);
    const ULONG low = rd(0x96) & 0x0F;
    AvSendTVEncoderOption(nullptr, 14, 1, nullptr);   // AV_OPTION_ENABLE_LUMA_FILTER
    ok = ok && rd(0x96) == (low | 0x10);
    AvSendTVEncoderOption(nullptr, 14, 0, nullptr);
    ok = ok && rd(0x96) == low;
    check("AvSendTVEncoderOption: Conexant flicker and luma filters", ok);

    // Widescreen signalling on 480i (NTSC-M): EWSSF1|EWSSF2 and WSDAT[1]
    // (16:9) with AV_OPTION_WIDESCREEN or a _16x9 Mode, nothing without.
    const ULONG start = 0x00200000;   // as the display-mode test
    AvSetDisplayMode(nullptr, 0, 0x04010101, 0x1E, 640 * 4, start);   // 640x480 NTSC-M, X8R8G8B8
    ok = (rd(0x60) & 0xC0) == 0;
    AvSendTVEncoderOption(nullptr, 19, 1, nullptr);   // AV_OPTION_WIDESCREEN
    ok = ok && (rd(0x60) & 0xC1) == 0xC1 && rd(0x64) != 0;   // the CRC reaches WSDAT[20:15]
    AvSendTVEncoderOption(nullptr, 19, 0, nullptr);
    ok = ok && (rd(0x60) & 0xCF) == 0 && rd(0x62) == 0 && rd(0x64) == 0;
    AvSetDisplayMode(nullptr, 0, 0x14010101, 0x1E, 640 * 4, start);   // the _16x9 mode
    ok = ok && (rd(0x60) & 0xC1) == 0xC1;
    AvSetDisplayMode(nullptr, 0, 0x04010101, 0x1E, 640 * 4, start);
    check("WSS: widescreen signalling on the Conexant", ok && (rd(0x60) & 0xC0) == 0);
}

// The A/V pack changed while running (test_xkernel_boot plugs in the pack
// each "[selftest] av pack: NAME" line names): AV_QUERY_AV_CAPABILITIES
// follows it, 720p is refused on an SD pack (scan-out kept, returns 0, the
// last step), and the Conexant's outputs
// follow the pack: CVBS and Y/C (composite, S-video), RGB (SCART), Y/Pb/Pr
// (HDTV).  These check the kernel's own choices, not a console's.
namespace {
bool st_plug_av_pack(const char* name, ULONG pack) {
    xk_printf("[selftest] av pack: %s\n", name);
    for (int i = 0; i < 6000; ++i) {   // up to 60 s (see st_wait_tray)
        ULONG caps = 0;
        AvSendTVEncoderOption(nullptr, 6, 0, &caps);
        if ((caps & 0xFF) == pack) return true;
        LARGE_INTEGER ms10; ms10.QuadPart = -100000;
        KeDelayExecutionThread(0, 0, &ms10);
    }
    return false;
}
}  // namespace

__attribute__((noinline)) void test_av_pack_modes() {
    volatile ULONG* start = reinterpret_cast<volatile ULONG*>(0xFD600800u);
    auto rd = [](UCHAR reg) { ULONG v = 0; HalReadSMBusValue(0x8B, reg, FALSE, &v); return v; };
    const bool cx = xk_av_encoder() == AvEncoder::Conexant;
    bool ok = st_plug_av_pack("composite", AV_PACK_STANDARD);
    ok = ok && AvSetDisplayMode(nullptr, 0, 0x04010101, 0x1E, 640 * 4, 0x00200000) == X_STATUS_SUCCESS;
    if (cx) ok = ok && rd(0xD6) == 0x00 && (rd(0x6C) & 0x7F) == 0x46 && rd(0xBA) == 0x24 && rd(0xCE) == 0x19;
    const ULONG hd = AvSetDisplayMode(nullptr, 0, 0x0A030303, 0x1E, 1280 * 4, 0x00300000);
    ok = ok && hd == 0 && *start == 0x00200000;   // refused: done (0, no loop), scan-out kept
    const bool composite = ok;
    ok = st_plug_av_pack("svideo", AV_PACK_SVIDEO) &&
         AvSetDisplayMode(nullptr, 0, 0x04010101, 0x1E, 640 * 4, 0x00200000) == X_STATUS_SUCCESS;
    if (cx) ok = ok && rd(0xD6) == 0x00 && rd(0xCE) == 0x19;
    const bool svideo = ok;
    ok = st_plug_av_pack("scart", AV_PACK_SCART) &&
         AvSetDisplayMode(nullptr, 0, 0x04010101, 0x1E, 640 * 4, 0x00200000) == X_STATUS_SUCCESS;
    if (cx) ok = ok && rd(0xD6) == 0x0C && (rd(0x6C) & 0x7F) == 0x4E && rd(0xBA) == 0x20 && !(rd(0x2E) & 0x40);
    ok = ok && AvSetDisplayMode(nullptr, 0, 0x0E030303, 0x1E, 1920 * 4, 0x00400000) == 0 && *start == 0x00200000;
    const bool scart = ok;
    ok = st_plug_av_pack("vga", AV_PACK_VGA) &&
         AvSetDisplayMode(nullptr, 0, 0x0A030303, 0x1E, 1280 * 4, 0x00300000) == X_STATUS_SUCCESS;
    if (cx) ok = ok && rd(0x2E) == 0xAD;   // HDTV_EN, sync on green: RGB
    const bool vga = ok;
    ok = st_plug_av_pack("hdtv", AV_PACK_HDTV) &&
         AvSetDisplayMode(nullptr, 0, 0x04010101, 0x1E, 640 * 4, 0x00200000) == X_STATUS_SUCCESS;
    if (cx) ok = ok && (rd(0x2E) & 0x40) && rd(0xD6) == 0x0C && (rd(0x6C) & 0x7F) == 0x46;
    ok = ok && AvSetDisplayMode(nullptr, 0, 0x0A030303, 0x1E, 1280 * 4, 0x00300000) == X_STATUS_SUCCESS;
    if (cx) ok = ok && rd(0x2E) == 0xEA;   // 720p on component
    AvSetDisplayMode(nullptr, 0, 0x04010101, 0x1E, 640 * 4, 0x00200000);
    if (!(composite && svideo && scart && vga && ok))
        xk_printf("[selftest] av packs seen: composite %d svideo %d scart %d vga %d hdtv %d\n", composite, svideo, scart, vga, ok);
    check("A/V pack changes: capabilities follow, HD refused on SD packs, encoder outputs follow the pack",
          composite && svideo && scart && vga && ok);
}

// MmClaimGpuInstanceMemory as D3D calls it (twice, as Halo does): the end
// of the instance memory with its padding, the unclaimed pages freed (in
// both copies with 128 MB), nothing more on the second call.
__attribute__((noinline)) void test_gpu_instance_memory() {
    const ULONG copies = xk_ram_size() > (64u << 20) ? 2 : 1;
    const ULONG before = xk_free_page_count();
    SIZE_T padding = 0;
    const ULONG end = reinterpret_cast<ULONG_PTR>(MmClaimGpuInstanceMemory(0x4800, &padding));
    const ULONG after = xk_free_page_count();
    SIZE_T padding2 = 0;
    const ULONG end2 = reinterpret_cast<ULONG_PTR>(MmClaimGpuInstanceMemory(0x4800, &padding2));
    check("MmClaimGpuInstanceMemory keeps the top of the instance memory",
          end == xk_pa_to_va(xk_ram_size() - 0x10000) && padding == 0x10000 && after - before == 11 * copies &&
              end2 == end && padding2 == padding && xk_free_page_count() == after);
    check("MmClaimGpuInstanceMemory leaves a page allocated since boot",
          xk_selftest_claim_keeps_allocations());
}

__attribute__((noinline)) void test_xdvdfs() {
    // A file in the root, by name in any case.
    HANDLE h = nullptr;
    char data[64] = {};
    NTSTATUS s = st_cd_open(&h, "TEST.txt", ST_FILE_NON_DIRECTORY_FILE);
    bool ok = NT_SUCCESS(s) && h && st_read(h, data, sizeof data, 0) == 15 && st_bytes_are(data, "Hello, XDVDFS!\n", 15);
    if (h) NtClose(h);
    check("XDVDFS: open and read a file", ok);

    // Overlapped: a read pends although its data is in at once (the drive
    // pends every transfer: Otogi), and completes through the status block
    // and the file handle; a read at the end of the file fails at once and
    // leaves the status block alone.
    s = st_cd_open(&h, "TEST.txt", ST_FILE_NON_DIRECTORY_FILE, ST_GENERIC_READ, false);
    ok = NT_SUCCESS(s) && h;
    if (h) {
        LARGE_INTEGER off; off.QuadPart = 0;
        SELFTEST_IOSB r = {(NTSTATUS)0x103, 0};
        ok = ok && NtReadFile(h, nullptr, nullptr, nullptr, &r, data, sizeof data, &off) == STATUS_PENDING &&
             NtWaitForSingleObject(h, 0, nullptr) == X_STATUS_SUCCESS && r.Status == 0 && r.Information == 15;
        off.QuadPart = 15;
        r = {(NTSTATUS)0x103, 7};
        ok = ok && NtReadFile(h, nullptr, nullptr, nullptr, &r, data, sizeof data, &off) == STATUS_END_OF_FILE &&
             r.Status == (NTSTATUS)0x103 && r.Information == 7;
        NtClose(h);
    }
    check("XDVDFS: an overlapped read pends; one at the end of the file fails at once", ok);

    // A file in a subdirectory, and the left side of the tree.
    s = st_cd_open(&h, "media\\readme.txt");
    ok = NT_SUCCESS(s) && h && st_read(h, data, sizeof data, 0) == 7 && st_bytes_are(data, "Readme\n", 7);
    if (h) NtClose(h);
    s = st_cd_open(&h, "big.bin");
    // Unaligned reads across sector boundaries, and the end of the file.
    if (NT_SUCCESS(s) && h) {
        UCHAR big[160];
        ULONG n = st_read(h, big, 100, 2040);
        bool match = n == 100;
        for (ULONG i = 0; match && i < n; ++i) match = big[i] == (UCHAR)(((2040 + i) * 7 + 3) & 0xFF);
        NTSTATUS e;
        n = st_read(h, big, 160, 4900);
        match = match && n == 100 && big[99] == (UCHAR)((4999 * 7 + 3) & 0xFF);
        st_read(h, big, 16, 5000, &e);
        ok = ok && match && e == STATUS_END_OF_FILE;
    } else {
        ok = false;
    }
    if (h) NtClose(h);
    check("XDVDFS: subdirectories, unaligned reads, end of file", ok);

    // Without intermediate buffering: sector-aligned reads only, but the read
    // that ends the file leaves the position at its unaligned size, and a read
    // there gets the end of the file, not an alignment error.
    h = nullptr;
    s = st_cd_open(&h, "big.bin", ST_FILE_NO_INTERMEDIATE_BUFFERING);
    if (NT_SUCCESS(s) && h) {
        auto* sec = static_cast<UCHAR*>(ExAllocatePoolWithTag(4096, 'tsDX'));
        NTSTATUS e1 = STATUS_UNSUCCESSFUL, e2 = STATUS_UNSUCCESSFUL, e3 = STATUS_UNSUCCESSFUL;
        ULONG n = sec ? st_read(h, sec, 4096, 4096, &e1) : 0;
        ok = NT_SUCCESS(e1) && n == 904 && sec[903] == (UCHAR)((4999 * 7 + 3) & 0xFF);
        if (sec) st_read(h, sec, 2048, 5000, &e2);
        if (sec) st_read(h, sec, 2048, 1000, &e3);
        ok = ok && e2 == STATUS_END_OF_FILE && e3 == STATUS_INVALID_PARAMETER;
        if (sec) ExFreePool(sec);
    } else {
        ok = false;
    }
    if (h) NtClose(h);
    check("XDVDFS: unbuffered reads: alignment, and the end of the file at its unaligned size", ok);

    // Refusals: a missing name, a missing directory, write access, a file as a directory.
    s = st_cd_open(&h, "nothere.txt");
    ok = s == STATUS_OBJECT_NAME_NOT_FOUND;
    s = st_cd_open(&h, "nodir\\x.txt");
    ok = ok && s == STATUS_OBJECT_PATH_NOT_FOUND;
    s = st_cd_open(&h, "test.txt", 0, ST_GENERIC_WRITE);
    ok = ok && s == STATUS_ACCESS_DENIED;
    s = st_cd_open(&h, "test.txt", ST_FILE_DIRECTORY_FILE);
    ok = ok && s == STATUS_NOT_A_DIRECTORY;
    check("XDVDFS: missing names and write access are refused", ok);

    // Size and attributes.
    s = st_cd_open(&h, "big.bin");
    StNetOpen ni = {};
    SELFTEST_IOSB q = {};
    ok = NT_SUCCESS(s) && NT_SUCCESS(NtQueryInformationFile(h, &q, &ni, sizeof ni, ST_FileNetworkOpenInformation)) &&
         ni.EndOfFile.QuadPart == 5000 && (ni.Attributes & 0x01) && ni.LastWrite.QuadPart == 0x01C0FFEE2A3B4C5DLL;
    check("XDVDFS: query file information", ok);

    // Drive geometry through the file system, from the CD-ROM driver.
    struct { LARGE_INTEGER Cylinders; ULONG MediaType, TracksPerCylinder, SectorsPerTrack, BytesPerSector; } geo = {};
    ok = h && NT_SUCCESS(NtDeviceIoControlFile(h, nullptr, nullptr, nullptr, &q, 0x2404C /*IOCTL_CDROM_GET_DRIVE_GEOMETRY*/,
                                               nullptr, 0, &geo, sizeof geo)) &&
         geo.Cylinders.QuadPart == 48 && geo.BytesPerSector == 2048;
    // The DVD authentication page with SCSI pass-through (MODE SENSE(10), page 0x3E).
    UCHAR page[28] = {};
    struct {
        USHORT Length; UCHAR ScsiStatus, PathId, TargetId, Lun, CdbLength, SenseInfoLength, DataIn;
        ULONG DataTransferLength, TimeOutValue; void* DataBuffer; ULONG SenseInfoOffset; UCHAR Cdb[16];
    } spt = {};
    spt.Length = sizeof spt;
    spt.CdbLength = 0;   // as titles leave it (Otogi): the packet is sent anyway
    spt.DataIn = 1;
    spt.DataTransferLength = sizeof page;
    spt.DataBuffer = page;
    spt.Cdb[0] = 0x5A; spt.Cdb[2] = 0x3E; spt.Cdb[8] = sizeof page;
    ok = ok && NT_SUCCESS(NtDeviceIoControlFile(h, nullptr, nullptr, nullptr, &q, 0x4D014 /*IOCTL_SCSI_PASS_THROUGH_DIRECT*/,
                                                &spt, sizeof spt, nullptr, 0)) &&
         spt.ScsiStatus == 0 && page[8] == 0x3E && page[8 + 3] == 1 && page[8 + 4] == 1;
    if (h) NtClose(h);
    check("XDVDFS: drive geometry and SCSI pass-through through a file handle", ok);

    // Enumerate the root directory, all of it and with a mask.  The entries come
    // in table order (media, big.bin, test.txt), not name order, as on the retail kernel.
    s = st_cd_open(&h, "", ST_FILE_DIRECTORY_FILE);
    ok = NT_SUCCESS(s) && h;
    int count = 0;
    bool saw_media = false;
    while (ok) {
        StDirInfo di = {};
        SELFTEST_IOSB d = {};
        s = NtQueryDirectoryFile(h, nullptr, nullptr, nullptr, &d, &di, sizeof di, ST_FileDirectoryInformation, nullptr,
                                 FALSE);
        if (s == STATUS_NO_MORE_FILES) break;
        if (!NT_SUCCESS(s)) { ok = false; break; }
        const char* in_order[] = {"media", "big.bin", "test.txt"};
        ok = count < 3 && st_name_is(di.FileName, di.FileNameLength, in_order[count]);
        ++count;
        if (st_name_is(di.FileName, di.FileNameLength, "media")) saw_media = (di.Attributes & ST_FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    if (h) NtClose(h);
    ok = ok && count == 3 && saw_media;
    s = st_cd_open(&h, "", ST_FILE_DIRECTORY_FILE);
    char mask_buf[] = "*.TXT";
    ANSI_STRING mask = {5, 6, mask_buf};
    StDirInfo di = {};
    SELFTEST_IOSB d = {};
    s = NtQueryDirectoryFile(h, nullptr, nullptr, nullptr, &d, &di, sizeof di, ST_FileDirectoryInformation, &mask, FALSE);
    ok = ok && NT_SUCCESS(s) && st_name_is(di.FileName, di.FileNameLength, "test.txt") && di.EndOfFile.QuadPart == 15;
    s = NtQueryDirectoryFile(h, nullptr, nullptr, nullptr, &d, &di, sizeof di, ST_FileDirectoryInformation, nullptr, FALSE);
    ok = ok && s == STATUS_NO_MORE_FILES;
    if (h) NtClose(h);
    check("XDVDFS: enumerate a directory in table order, and with wildcards", ok);
}

// ---- Disc swap ----------------------------------------------------------------------
// The test asks for the eject button (test_xkernel_boot presses it, puts
// another disc in the open tray, whose test.txt reads "Second disc!!!\n",
// and presses it again).  Old handles fail, the next open mounts the new
// disc, and CHECK_VERIFY reports the change once.

extern "C" NTSTATUS XBOXAPI HalReadSMCTrayState(ULONG* state, ULONG* count);

namespace {
bool st_wait_tray(ULONG want) {
    // Up to 60 s: idle time passes quickly in the emulator (HLT skips to the
    // next timer), and the host acts only between its run slices.
    for (int i = 0; i < 6000; ++i) {
        ULONG state = 0, count = 0;
        HalReadSMCTrayState(&state, &count);
        if (state == want) return true;
        LARGE_INTEGER ms10; ms10.QuadPart = -100000;
        KeDelayExecutionThread(0, 0, &ms10);
    }
    return false;
}
}  // namespace

__attribute__((noinline)) void test_disc_swap() {
    HANDLE old = nullptr, h = nullptr;
    char data[32] = {};
    NTSTATUS s = st_cd_open(&old, "test.txt", ST_FILE_NON_DIRECTORY_FILE);
    bool ok = NT_SUCCESS(s) && old && st_read(old, data, 15, 0) == 15 && st_bytes_are(data, "Hello, XDVDFS!\n", 15);
    ULONG count0 = 0, count1 = 0, state = 0;
    HalReadSMCTrayState(&state, &count0);
    xk_printf("[selftest] disc swap: press eject\n");
    const bool opened = st_wait_tray(0x10);
    const bool closed = opened && st_wait_tray(0x60);
    HalReadSMCTrayState(&state, &count1);
    ok = ok && opened && closed && count1 == count0 + 2;
    NTSTATUS e = STATUS_SUCCESS;
    if (old) {
        st_read(old, data, 15, 0, &e);
        NtClose(old);
    }
    ok = ok && e == STATUS_VOLUME_DISMOUNTED;
    memset(data, 0, sizeof data);
    s = st_cd_open(&h, "test.txt", ST_FILE_NON_DIRECTORY_FILE);
    ok = ok && NT_SUCCESS(s) && h && st_read(h, data, 15, 0) == 15 && st_bytes_are(data, "Second disc!!!\n", 15);
    SELFTEST_IOSB q = {};
    NTSTATUS v1 = h ? NtDeviceIoControlFile(h, nullptr, nullptr, nullptr, &q, 0x24800 /*IOCTL_CDROM_CHECK_VERIFY*/,
                                            nullptr, 0, nullptr, 0) : STATUS_UNSUCCESSFUL;
    NTSTATUS v2 = h ? NtDeviceIoControlFile(h, nullptr, nullptr, nullptr, &q, 0x24800, nullptr, 0, nullptr, 0)
                    : STATUS_UNSUCCESSFUL;
    if (h) NtClose(h);
    if (!ok || v1 != STATUS_VERIFY_REQUIRED || v2 != STATUS_SUCCESS)
        xk_printf("[selftest] disc swap: opened %d closed %d count %u -> %u, old handle %08x, open %08x, data %c%c%c, "
                  "CHECK_VERIFY %08x then %08x\n", opened, closed, count0, count1, e, s, data[0], data[1], data[2], v1, v2);
    ok = ok && v1 == STATUS_VERIFY_REQUIRED && v2 == STATUS_SUCCESS;
    check("disc swap: old handles fail, the new disc's files open, CHECK_VERIFY reports the change once", ok);
}

// ---- Exports from nboxkrnl's xermu branch and their neighbours ---------------------

extern "C" VOID XBOXAPI XcRC4Key(UCHAR*, ULONG, UCHAR*);
extern "C" VOID XBOXAPI XcRC4Crypt(UCHAR*, ULONG, UCHAR*);
extern "C" VOID XBOXAPI XcDESKeyParity(UCHAR*, ULONG);
extern "C" NTSTATUS XBOXAPI NtSetSystemTime(LARGE_INTEGER*, LARGE_INTEGER*);
extern "C" VOID XBOXAPI KeQuerySystemTime(LARGE_INTEGER*);
extern "C" NTSTATUS XBOXAPI RtlUnicodeStringToAnsiString(ANSI_STRING*, UNICODE_STRING*, BOOLEAN);
extern "C" VOID XBOXAPI RtlFreeAnsiString(ANSI_STRING*);
extern "C" WCHAR XBOXAPI RtlUpcaseUnicodeChar(WCHAR);
extern "C" NTSTATUS XBOXAPI NtFlushBuffersFile(HANDLE, SELFTEST_IOSB*);
extern "C" NTSTATUS XBOXAPI NtQueryFullAttributesFile(OBJECT_ATTRIBUTES*, void*);
extern "C" NTSTATUS XBOXAPI ExQueryNonVolatileSetting(ULONG, ULONG*, void*, ULONG, ULONG*);

__attribute__((noinline)) void test_xermu_branch_exports() {
    // RC4: the well-known "Key" / "Plaintext" vector, in two pieces (the
    // state carries over between calls).
    UCHAR state[258], key[] = {'K', 'e', 'y'};
    UCHAR data[] = {'P', 'l', 'a', 'i', 'n', 't', 'e', 'x', 't'};
    static const UCHAR cipher[9] = {0xBB, 0xF3, 0x16, 0xE8, 0xD9, 0x40, 0xAF, 0x0A, 0xD3};
    XcRC4Key(state, sizeof key, key);
    XcRC4Crypt(state, 4, data);
    XcRC4Crypt(state, 5, data + 4);
    UCHAR des[4] = {0x00, 0x03, 0xFE, 0x10};
    XcDESKeyParity(des, sizeof des);
    check("XcRC4Key/XcRC4Crypt and XcDESKeyParity",
          memcmp(data, cipher, 9) == 0 && des[0] == 0x01 && des[1] == 0x02 && des[2] == 0xFE && des[3] == 0x10);

    // The game region from the EEPROM's security section (North America
    // without the EEPROM key).
    ULONG type = 0, region = 0, size = 0;
    NTSTATUS s = ExQueryNonVolatileSetting(0x104, &type, &region, sizeof region, &size);
    check("ExQueryNonVolatileSetting: the game region",
          NT_SUCCESS(s) && type == 4 && size == 4 && (region & 0x80000007) != 0);

    // NtSetSystemTime: the system clock and the RTC take the new time;
    // then the old one is put back.
    TIME_FIELDS tf = {2001, 9, 9, 1, 46, 40, 0, 0};
    LARGE_INTEGER t = {}, previous = {}, now = {};
    bool ok = RtlTimeFieldsToTime(&tf, &t) && NT_SUCCESS(NtSetSystemTime(&t, &previous));
    KeQuerySystemTime(&now);
    ok = ok && previous.QuadPart > 0 && now.QuadPart >= t.QuadPart && now.QuadPart < t.QuadPart + 10000000;
    outb(0x70, 0x0B);
    const bool binary = inb(0x71) & 0x04;
    outb(0x70, 0x09);
    const UCHAR year = inb(0x71);
    outb(0x70, 0x08);
    const UCHAR month = inb(0x71);
    ok = ok && year == 0x01 && month == (binary ? 9 : 0x09);
    // ... and the CMOS is marked valid (port 0x72 selects linearly, data on 0x71).
    outb(0x72, 0x10);
    const UCHAR mark0 = inb(0x71);
    outb(0x72, 0xFF);
    const UCHAR mark1 = inb(0x71);
    ok = ok && mark0 == 0x55 && mark1 == 0xAA;
    LARGE_INTEGER too_late;   // HighPart above 0x20000000: refused (nboxkrnl)
    too_late.QuadPart = 0x2000000100000000LL;
    ok = ok && NtSetSystemTime(&too_late, nullptr) == STATUS_INVALID_PARAMETER;
    LARGE_INTEGER back;
    back.QuadPart = previous.QuadPart + (now.QuadPart - t.QuadPart);
    ok = ok && NT_SUCCESS(NtSetSystemTime(&back, nullptr));
    check("NtSetSystemTime sets the system time and the RTC, marks the CMOS valid", ok);

    // The SMC's events reach the SCI: the HAL routed the SMI to it and enabled
    // EXTSMI and SMIs (nboxkrnl's HalpInitACPI).
    check("HAL: SCI_EN, GPE0 EXTSMI and the global SMI enable are set",
          (inw(0x8004) & 1) && (inw(0x8022) & 2) && (inw(0x8028) & 1));

    // Rtl strings.
    WCHAR wide[] = {'A', 'b', 'c'};
    UNICODE_STRING us = {sizeof wide, sizeof wide, wide};
    ANSI_STRING as = {};
    ok = NT_SUCCESS(RtlUnicodeStringToAnsiString(&as, &us, TRUE)) && as.Length == 3 && as.Buffer &&
         memcmp(as.Buffer, "Abc", 4) == 0;
    RtlFreeAnsiString(&as);
    ok = ok && !as.Buffer && as.Length == 0 && RtlUpcaseUnicodeChar('q') == 'Q' && RtlUpcaseUnicodeChar('7') == '7';
    check("RtlUnicodeStringToAnsiString, RtlFreeAnsiString, RtlUpcaseUnicodeChar", ok);

    // NtFlushBuffersFile and NtQueryFullAttributesFile on FATX.
    HANDLE h = nullptr;
    s = st_create(&h, "flush.bin", ST_GENERIC_WRITE | ST_DELETE, ST_FILE_OVERWRITE_IF, ST_FILE_NON_DIRECTORY_FILE);
    ok = NT_SUCCESS(s) && st_write(h, "0123456789", 10, 0) == 10;
    SELFTEST_IOSB f = {};
    ok = ok && NT_SUCCESS(NtFlushBuffersFile(h, &f)) && NT_SUCCESS(f.Status);
    if (h) NtClose(h);
    StPath p("flush.bin");
    StNetOpen ni = {};
    ok = ok && NT_SUCCESS(NtQueryFullAttributesFile(&p.attr, &ni)) && ni.EndOfFile.QuadPart == 10;
    ok = ok && NT_SUCCESS(NtDeleteFile(&p.attr));
    check("NtFlushBuffersFile and NtQueryFullAttributesFile", ok);
}

// ---- Mm protection of contiguous memory (nboxkrnl upstream b624049) -----------------

extern "C" PVOID XBOXAPI MmAllocateContiguousMemoryEx(SIZE_T, ULONG_PTR, ULONG_PTR, ULONG_PTR, ULONG);
extern "C" VOID XBOXAPI MmFreeContiguousMemory(PVOID);
extern "C" ULONG XBOXAPI MmQueryAddressProtect(PVOID);
extern "C" VOID XBOXAPI MmSetAddressProtect(PVOID, ULONG, ULONG);

// ---- Exports titles import that were stubs ---------------------------------------

extern "C" NTSTATUS XBOXAPI NtDuplicateObject(void*, void**, ULONG);
extern "C" NTSTATUS XBOXAPI RtlAnsiStringToUnicodeString(UNICODE_STRING*, ANSI_STRING*, BOOLEAN);
extern "C" ULONG XBOXAPI RtlWalkFrameChain(void**, ULONG, ULONG);
extern "C" VOID XBOXAPI ExFreePool(void*);
extern "C" OBJECT_TYPE IoDeviceObjectType;
extern "C" NTSTATUS XBOXAPI ObReferenceObjectByName(ANSI_STRING*, ULONG, OBJECT_TYPE*, void*, void**);
extern "C" VOID FASTCALL ObfDereferenceObject(void*);
extern "C" NTSTATUS XBOXAPI IoSynchronousFsdRequest(ULONG, void*, void*, ULONG, LARGE_INTEGER*);
extern "C" NTSTATUS XBOXAPI IoSynchronousDeviceIoControlRequest(ULONG, void*, void*, ULONG, void*, ULONG, ULONG*, BOOLEAN);

// DES and two-key triple DES against FIPS 81's CBC example (and a classic
// single-block one); XcModExp against values Python's pow() gave.
__attribute__((noinline)) void test_crypto() {
    auto same = [](const UCHAR* a, const UCHAR* b, ULONG n) {
        for (ULONG i = 0; i < n; ++i) if (a[i] != b[i]) return false;
        return true;
    };
    UCHAR table[384], out[24], back[24];
    UCHAR key1[8] = {0x13, 0x34, 0x57, 0x79, 0x9B, 0xBC, 0xDF, 0xF1};
    UCHAR plain1[8] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};
    const UCHAR cipher1[8] = {0x85, 0xE8, 0x13, 0x54, 0x0F, 0x0A, 0xB4, 0x05};
    XcKeyTable(0, table, key1);
    XcBlockCrypt(0, out, plain1, table, 1);
    XcBlockCrypt(0, back, out, table, 0);
    check("XcBlockCrypt: DES encrypts and decrypts a block", same(out, cipher1, 8) && same(back, plain1, 8));

    UCHAR key[24] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF, 0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54, 0x32, 0x10,
                     0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};   // K3 = K1: the two-key vectors
    UCHAR plain[24];
    const char* text = "Now is the time for all ";
    for (int i = 0; i < 24; ++i) plain[i] = (UCHAR)text[i];
    const UCHAR iv0[8] = {0x12, 0x34, 0x56, 0x78, 0x90, 0xAB, 0xCD, 0xEF};
    const UCHAR des_cbc[24] = {0xE5, 0xC7, 0xCD, 0xDE, 0x87, 0x2B, 0xF2, 0x7C, 0x43, 0xE9, 0x34, 0x00,
                               0x8C, 0x38, 0x9C, 0x0F, 0x68, 0x37, 0x88, 0x49, 0x9A, 0x7C, 0x05, 0xF6};
    const UCHAR tdes_cbc[24] = {0xF8, 0x5D, 0x4A, 0xB9, 0x20, 0x66, 0x78, 0x9E, 0x1D, 0x04, 0x30, 0x67,
                                0x1F, 0x28, 0xAE, 0x7A, 0xB9, 0x62, 0x7D, 0x35, 0x38, 0x5D, 0x2E, 0x24};
    UCHAR iv[8];
    bool ok = true;
    for (ULONG cipher = 0; cipher < 2; ++cipher) {
        XcKeyTable(cipher, table, key);
        for (int i = 0; i < 8; ++i) iv[i] = iv0[i];
        XcBlockCryptCBC(cipher, 24, out, plain, table, 1, iv);
        ok = ok && same(out, cipher ? tdes_cbc : des_cbc, 24) && same(iv, out + 16, 8);
        for (int i = 0; i < 8; ++i) iv[i] = iv0[i];
        for (int i = 0; i < 24; ++i) back[i] = out[i];
        XcBlockCryptCBC(cipher, 24, back, back, table, 0, iv);   // in place
        ok = ok && same(back, plain, 24);
    }
    check("XcBlockCryptCBC: DES and triple DES, both ways", ok);

    // The key table's layout (the console's: Eric Young's schedule) for
    // key1's first two rounds, and three-key triple DES, both from OpenSSL.
    XcKeyTable(0, table, key1);
    const UCHAR rounds01[16] = {0x60, 0xD0, 0xFC, 0x80, 0xC4, 0x40, 0x0F, 0xCE,
                                0x78, 0xDC, 0x6C, 0xE4, 0x8A, 0x85, 0xC9, 0x43};
    ok = same(table, rounds01, 16);
    UCHAR key3[24], test[8] = {'T', 'e', 's', 't'};
    for (int i = 0; i < 24; ++i) key3[i] = (UCHAR)(0x10 + (i / 8) * 0x10 + i % 8);
    XcDESKeyParity(key3, 24);
    XcKeyTable(1, table, key3);
    XcBlockCrypt(1, out, test, table, 1);
    const UCHAR ede[8] = {0x2B, 0x6E, 0xEA, 0xB5, 0xB7, 0xC1, 0x1E, 0x1E};
    ok = ok && same(out, ede, 8);
    XcBlockCrypt(1, back, out, table, 0);
    ok = ok && same(back, test, 8);
    check("XcKeyTable layout; three-key triple DES", ok);

    // 3^(2^64 - 1) mod (2^64 - 59) and a 96-bit case.
    ULONG r[3], b1[2] = {3, 0}, e1[2] = {0xFFFFFFFF, 0xFFFFFFFF}, m1[2] = {0xFFFFFFC5, 0xFFFFFFFF};
    ok = XcModExp(r, b1, e1, m1, 2) == 1 && r[0] == 0x616F2807 && r[1] == 0xEFA48D5F;
    ULONG b2[3] = {0x12345678, 0x9ABCDEF0, 0x0FEDCBA9}, e2[3] = {0x10001, 0, 0},
          m2[3] = {0x89ABCDEF, 0x01234567, 0xF0000000};
    ok = ok && XcModExp(r, b2, e2, m2, 3) == 1 && r[0] == 0x9788C0DD && r[1] == 0xAF3DF1AF && r[2] == 0x8DD3B62B;
    check("XcModExp", ok);
}

// XcVerifyPKCS1Signature with a 1024-bit key and signature made for this
// test with Python (SHA-1 of "oxkrnl", DigestInfo prefix, PKCS #1 v1.5).
static const UCHAR kPkcsKey[156] = {
    0x52, 0x53, 0x41, 0x31, 0x88, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x7F, 0x00, 0x00, 0x00,
    0x01, 0x00, 0x01, 0x00, 0x2D, 0xE3, 0xB0, 0xFD, 0x59, 0x2B, 0xAC, 0x93, 0xD6, 0x2B, 0xBD, 0x4F,
    0x40, 0xF6, 0xAF, 0x61, 0x1A, 0x03, 0x55, 0x3B, 0x58, 0x20, 0x87, 0x65, 0x00, 0x40, 0x04, 0x68,
    0xFB, 0x89, 0x6A, 0xE4, 0x51, 0xE2, 0xD7, 0x2B, 0x40, 0xE9, 0x30, 0xB9, 0x8D, 0x43, 0x99, 0x28,
    0x7A, 0x5A, 0x98, 0x19, 0xED, 0xAA, 0x45, 0xEE, 0x3C, 0xE5, 0x6C, 0xEF, 0x61, 0xE2, 0xE3, 0x45,
    0x57, 0x26, 0xA6, 0x1C, 0x40, 0x82, 0xFD, 0x36, 0x8F, 0x3D, 0x62, 0x59, 0x61, 0x87, 0x09, 0xDF,
    0x8B, 0xAD, 0x2B, 0x17, 0x6D, 0x78, 0x12, 0x1F, 0x60, 0xCD, 0xCE, 0x48, 0xAA, 0x05, 0x7F, 0x06,
    0x04, 0xD3, 0x34, 0xE1, 0x37, 0xC3, 0x20, 0x90, 0x02, 0x7D, 0x3F, 0x5F, 0xFE, 0x34, 0x1B, 0xB0,
    0xE7, 0xF0, 0xB2, 0xA5, 0x59, 0x01, 0xBC, 0x4F, 0xD8, 0xC6, 0x5A, 0xAA, 0xF3, 0x2C, 0xAB, 0x98,
    0x8F, 0xD9, 0xD6, 0xC2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const UCHAR kPkcsSig[128] = {
    0xE9, 0x15, 0x1F, 0x3F, 0xFA, 0x93, 0xA7, 0x51, 0x5F, 0x5A, 0x85, 0xD5, 0xC7, 0x4E, 0xF2, 0x71,
    0xF8, 0xC0, 0x9E, 0x55, 0xF3, 0x77, 0xC5, 0x1D, 0xD8, 0xA8, 0x6C, 0x42, 0xAB, 0x57, 0x9C, 0xCC,
    0x0C, 0x78, 0xB7, 0x91, 0x82, 0x23, 0xC3, 0xC3, 0xAA, 0xB9, 0xAA, 0x1A, 0x8C, 0x9D, 0xF6, 0xF0,
    0x43, 0xD5, 0x87, 0xD8, 0xCD, 0x40, 0x4C, 0x97, 0xF1, 0x6E, 0xD7, 0x96, 0x2A, 0x79, 0xD9, 0xC4,
    0x1E, 0xE3, 0x70, 0x92, 0xDD, 0xFF, 0x54, 0xA6, 0x0E, 0x9A, 0xE6, 0x74, 0x7D, 0x13, 0xC4, 0xD3,
    0xDE, 0x3F, 0x75, 0xB3, 0x36, 0xF7, 0x3D, 0x75, 0xFF, 0x4A, 0x27, 0xE6, 0xA7, 0xE6, 0xCF, 0xF1,
    0x19, 0xB1, 0x77, 0x10, 0x77, 0x04, 0x3B, 0xC4, 0x88, 0x7A, 0x70, 0x49, 0xE8, 0x9E, 0x13, 0x8C,
    0x48, 0x0D, 0x26, 0x65, 0x09, 0x12, 0x76, 0xC9, 0xB1, 0xF5, 0x77, 0x03, 0x80, 0x90, 0x97, 0x25,
};
static const UCHAR kPkcsDigest[20] = {
    0x2E, 0xF6, 0x1C, 0xD1, 0x36, 0xB1, 0xD5, 0x4D, 0x34, 0x7D, 0xAB, 0x6B, 0x53, 0x3E, 0x6C, 0xFF,
    0xE1, 0x38, 0x41, 0x87,
};


__attribute__((noinline)) void test_pkcs1_verify() {
    UCHAR key[sizeof(kPkcsKey)], sig[sizeof(kPkcsSig)], digest[20];
    memcpy(key, kPkcsKey, sizeof(key));
    memcpy(sig, kPkcsSig, sizeof(sig));
    memcpy(digest, kPkcsDigest, sizeof(digest));
    bool ok = XcVerifyPKCS1Signature(sig, key, digest) == TRUE;
    digest[0] ^= 1;
    ok = ok && XcVerifyPKCS1Signature(sig, key, digest) == FALSE;
    digest[0] ^= 1;
    sig[5] ^= 0x10;
    ok = ok && XcVerifyPKCS1Signature(sig, key, digest) == FALSE;
    sig[5] ^= 0x10;
    key[0] = 'X';
    ok = ok && XcVerifyPKCS1Signature(sig, key, digest) == FALSE;
    check("XcVerifyPKCS1Signature: a good signature passes, altered ones fail", ok);
    // XcPKEncPublic raises the signature to the public exponent: the PKCS
    // block, whose low 20 bytes are the digest reversed.  XcPKGetKeyLen is
    // the blob length.
    // Input and output span the padded modulus buffer, 8 bytes past the
    // key's bit length.
    key[0] = 'R';
    UCHAR in[sizeof(kPkcsSig) + 8] = {}, block[sizeof(kPkcsSig) + 8] = {};
    memcpy(in, sig, sizeof(sig));
    ok = XcPKEncPublic(key, in, block) == 1 && block[sizeof(kPkcsSig) - 1] == 0 && block[sizeof(kPkcsSig) - 2] == 1;
    for (int i = 0; i < 20; ++i) ok = ok && block[i] == digest[19 - i];
    ok = ok && XcPKGetKeyLen(key) == sizeof(kPkcsSig) + 8;
    key[0] = 'X';
    block[0] = 0x5A;
    ok = ok && XcPKEncPublic(key, in, block) == 0 && block[0] == 0x5A;
    check("XcPKEncPublic / XcPKGetKeyLen", ok);
    // An even modulus: 16^32 mod 48 = 16 (the console's result in the Xbox
    // kernel test suite).
    ULONG r = 0, a = 0x10, b = 0x20, c = 0x30;
    check("XcModExp with an even modulus", XcModExp(&r, &a, &b, &c, 1) == 1 && r == 0x10);
}

__attribute__((noinline)) void test_title_exports() {
    // NtDuplicateObject: a second handle to the same event; with
    // DUPLICATE_CLOSE_SOURCE the source goes; the current thread's pseudo
    // handle gives a real one.
    HANDLE ev = nullptr;
    void* dup = nullptr;
    void* moved = nullptr;
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    bool ok = NT_SUCCESS(NtCreateEvent(&ev, nullptr, 0, 0)) && NT_SUCCESS(NtDuplicateObject((void*)ev, &dup, 0)) &&
              dup && dup != (void*)ev;
    if (ok) {
        NtSetEvent(dup, nullptr);
        ok = NtWaitForSingleObject((HANDLE)ev, 0, &zero) == X_STATUS_SUCCESS &&
             NT_SUCCESS(NtDuplicateObject(dup, &moved, 1 /* DUPLICATE_CLOSE_SOURCE */)) && moved &&
             NtWaitForSingleObject(moved, 0, &zero) == X_STATUS_SUCCESS;   // (moved may reuse the closed slot)
    }
    if (moved) NtClose(moved);
    if (ev) NtClose((HANDLE)ev);
    void* self = nullptr;
    ok = ok && NT_SUCCESS(NtDuplicateObject((void*)-2, &self, 0)) && self &&
         NtWaitForSingleObject(self, 0, &zero) == X_STATUS_TIMEOUT;   // a running thread is not signalled
    if (self) NtClose(self);
    check("NtDuplicateObject", ok);

    // RtlAnsiStringToUnicodeString widens, terminates, allocates.
    char text[] = "Ab\xE9";
    ANSI_STRING as = {3, 4, text};
    UNICODE_STRING us = {};
    ok = NT_SUCCESS(RtlAnsiStringToUnicodeString(&us, &as, TRUE)) && us.Length == 6 && us.MaximumLength == 8 &&
         us.Buffer && us.Buffer[0] == 'A' && us.Buffer[2] == 0xE9 && us.Buffer[3] == 0;
    if (us.Buffer) ExFreePool(us.Buffer);
    WCHAR small[2];
    UNICODE_STRING tiny = {0, sizeof small, small};
    ok = ok && RtlAnsiStringToUnicodeString(&tiny, &as, FALSE) == STATUS_BUFFER_OVERFLOW;
    check("RtlAnsiStringToUnicodeString", ok);

    // RtlWalkFrameChain finds this function's caller.
    void* callers[4] = {};
    ULONG n = RtlWalkFrameChain(callers, 4, 0);
    check("RtlWalkFrameChain walks the frames", n >= 1 && (ULONG)callers[0] >= XK_KERNEL_BASE);

    // The synchronous requests a kernel-mode caller sends a device object:
    // the first sector of partition 1 (the FATX superblock) and the drive
    // geometry.
    char dev_name[] = "\\Device\\Harddisk0\\Partition1";
    ANSI_STRING dn = {sizeof dev_name - 1, sizeof dev_name, dev_name};
    void* dev = nullptr;
    ok = NT_SUCCESS(ObReferenceObjectByName(&dn, OBJ_CASE_INSENSITIVE, &IoDeviceObjectType, nullptr, &dev)) && dev;
    static UCHAR sector[512];
    LARGE_INTEGER at;
    at.QuadPart = 0;
    ok = ok && NT_SUCCESS(IoSynchronousFsdRequest(0x02 /* IRP_MJ_READ (the Xbox numbering) */, dev, sector, 512, &at)) &&
         memcmp(sector, "FATX", 4) == 0;
    UCHAR geometry[24] = {};
    ULONG returned = 0;
    ok = ok && NT_SUCCESS(IoSynchronousDeviceIoControlRequest(0x00070000 /* IOCTL_DISK_GET_DRIVE_GEOMETRY */, dev,
                                                              nullptr, 0, geometry, sizeof geometry, &returned, FALSE)) &&
         returned == sizeof geometry && *reinterpret_cast<ULONG*>(geometry + 20) == 512;   // BytesPerSector
    if (dev) ObfDereferenceObject(dev);
    check("IoSynchronousFsdRequest and IoSynchronousDeviceIoControlRequest", ok);
}

// A file grown across a cluster boundary: the FAT entry that ended its chain
// now links to the new cluster, which ends the chain (nxbx 0ddb9e1 lost this
// link).  The FAT16 of the self-test disk is read raw before and after.
extern "C" NTSTATUS XBOXAPI NtFlushBuffersFile(HANDLE, SELFTEST_IOSB*);
__attribute__((noinline)) void test_fatx_chain_extend() {
    static USHORT before[2048], after[2048];   // the FAT: 0x1000 bytes at 0x1000
    char dev_name[] = "\\Device\\Harddisk0\\Partition1";
    ANSI_STRING dn = {sizeof dev_name - 1, sizeof dev_name, dev_name};
    void* dev = nullptr;
    LARGE_INTEGER at; at.QuadPart = 0x1000;
    static char block[512];
    for (char& c : block) c = 'x';
    HANDLE h = nullptr;
    SELFTEST_IOSB f = {};
    bool ok = NT_SUCCESS(ObReferenceObjectByName(&dn, OBJ_CASE_INSENSITIVE, &IoDeviceObjectType, nullptr, &dev)) && dev;
    ok = ok && NT_SUCCESS(st_create(&h, "chain.bin", ST_GENERIC_WRITE | ST_GENERIC_READ, ST_FILE_OVERWRITE_IF, ST_FILE_NON_DIRECTORY_FILE));
    ok = ok && st_write(h, block, 512, 0) == 512 && NT_SUCCESS(NtFlushBuffersFile(h, &f)) &&
         NT_SUCCESS(IoSynchronousFsdRequest(0x02, dev, before, sizeof before, &at));
    ok = ok && st_write(h, block, 512, 512) == 512 && NT_SUCCESS(NtFlushBuffersFile(h, &f)) &&
         NT_SUCCESS(IoSynchronousFsdRequest(0x02, dev, after, sizeof after, &at));
    // Exactly two entries changed: the old end of chain now names the new
    // cluster, and the new cluster (free before) ends the chain.
    ULONG changed = 0, old_eoc = 0, linked = 0;
    for (ULONG c = 1; c < 2048; ++c) {
        if (before[c] == after[c]) continue;
        ++changed;
        if (before[c] == 0xFFFF) { old_eoc = c; linked = after[c]; }
    }
    ok = ok && changed == 2 && old_eoc && linked > 1 && linked < 2048 && before[linked] == 0 && after[linked] == 0xFFFF;
    if (h) NtClose(h);
    if (dev) ObfDereferenceObject(dev);
    check("FATX: a file grown past a cluster links its old end of chain to the new cluster", ok);
}

// ---- Page protection -----------------------------------------------------------------

extern "C" NTSTATUS XBOXAPI NtAllocateVirtualMemory(PVOID*, ULONG_PTR, PSIZE_T, ULONG, ULONG);
extern "C" NTSTATUS XBOXAPI NtProtectVirtualMemory(PVOID*, PSIZE_T, ULONG, PULONG);
extern "C" NTSTATUS XBOXAPI NtFreeVirtualMemory(PVOID*, PSIZE_T, ULONG);

// A write (movl %eax, (%ecx)) or read (movl (%ecx), %eax) of one word under
// skip_handler: the exception code, 0 if none.
__attribute__((noinline)) LONG probe(ULONG va, bool write) {
    Registration reg = {seh_head(), reinterpret_cast<void*>(skip_handler)};
    seh_set_head(&reg);
    g_seh_code = 0;
    if (write) __asm__ volatile(".byte 0x89, 0x01" ::"a"(0x5A5A5A5A), "c"(va) : "memory");
    else __asm__ volatile(".byte 0x8B, 0x01" ::"c"(va) : "eax", "memory");
    seh_set_head(reg.next);
    return g_seh_code;
}

__attribute__((noinline)) void test_page_protection() {
    constexpr ULONG MEM_COMMIT_ = 0x1000, MEM_RELEASE_ = 0x8000, RO = 0x02, RW = 0x04, NOACCESS = 0x01;
    constexpr LONG AV = (LONG)0xC0000005;
    PVOID base_va = nullptr;
    SIZE_T size = 0x2000;
    ULONG old = 0;
    bool ok = NT_SUCCESS(NtAllocateVirtualMemory(&base_va, 0, &size, MEM_COMMIT_, RW)) && base_va;
    const ULONG base = reinterpret_cast<ULONG_PTR>(base_va);
    ok = ok && probe(base, true) == 0 && probe(base + 0x1000, true) == 0;
    PVOID pb = reinterpret_cast<PVOID>(base + 0x1000);
    SIZE_T ps = 0x1000;
    ok = ok && NT_SUCCESS(NtProtectVirtualMemory(&pb, &ps, RO, &old)) && old == RW;
    ok = ok && probe(base + 0x1000, true) == AV && probe(base + 0x1000, false) == 0 && probe(base, true) == 0;
    pb = reinterpret_cast<PVOID>(base + 0x1000); ps = 0x1000;
    ok = ok && NT_SUCCESS(NtProtectVirtualMemory(&pb, &ps, NOACCESS, &old)) && probe(base + 0x1000, false) == AV;
    pb = reinterpret_cast<PVOID>(base + 0x1000); ps = 0x1000;
    ok = ok && NT_SUCCESS(NtProtectVirtualMemory(&pb, &ps, RW, &old)) && probe(base + 0x1000, true) == 0 &&
         *reinterpret_cast<volatile ULONG*>(base + 0x1000) == 0x5A5A5A5A;   // the page kept its contents
    // Read-only at allocation.
    PVOID rbase = nullptr;
    SIZE_T rsize = 0x1000;
    ok = ok && NT_SUCCESS(NtAllocateVirtualMemory(&rbase, 0, &rsize, MEM_COMMIT_, RO)) &&
         probe(reinterpret_cast<ULONG_PTR>(rbase), true) == AV && probe(reinterpret_cast<ULONG_PTR>(rbase), false) == 0;
    SIZE_T zero = 0;
    if (base_va) NtFreeVirtualMemory(&base_va, &zero, MEM_RELEASE_);
    zero = 0;
    if (rbase) NtFreeVirtualMemory(&rbase, &zero, MEM_RELEASE_);
    check("page protection: read-only and no-access pages fault, read/write again", ok);
}

// NtFreeVirtualMemory as on the console: MEM_RELEASE of a range inside a
// region frees just that range; size 0 needs the region's base.
__attribute__((noinline)) void test_partial_release() {
    constexpr ULONG MEM_COMMIT_ = 0x1000, MEM_DECOMMIT_ = 0x4000, MEM_RELEASE_ = 0x8000, RW = 0x04;
    PVOID b = nullptr;
    SIZE_T size = 0x4000;
    bool ok = NT_SUCCESS(NtAllocateVirtualMemory(&b, 0, &size, MEM_COMMIT_, RW)) && b;
    const ULONG base = reinterpret_cast<ULONG_PTR>(b);
    PVOID p = reinterpret_cast<PVOID>(base + 0x1000);
    SIZE_T s = 0;
    ok = ok && NtFreeVirtualMemory(&p, &s, MEM_RELEASE_) == (NTSTATUS)0xC000009F;   // not at base
    p = reinterpret_cast<PVOID>(base + 0x1234); s = 0x10;
    ok = ok && NT_SUCCESS(NtFreeVirtualMemory(&p, &s, MEM_RELEASE_)) &&
         reinterpret_cast<ULONG_PTR>(p) == base + 0x1000 && s == 0x1000;
    p = reinterpret_cast<PVOID>(base + 0x1000); s = 0x1000;
    ok = ok && NtFreeVirtualMemory(&p, &s, MEM_DECOMMIT_) == (NTSTATUS)0xC00000A0;   // released
    p = reinterpret_cast<PVOID>(base + 0x2000); s = 0x3000;
    ok = ok && NtFreeVirtualMemory(&p, &s, MEM_DECOMMIT_) == (NTSTATUS)0xC000001A;   // past the region
    ok = ok && probe(base, true) == 0 && probe(base + 0x2000, true) == 0;
    p = reinterpret_cast<PVOID>(base + 0x2000); s = 0;
    ok = ok && NtFreeVirtualMemory(&p, &s, 0x10000) == (NTSTATUS)0xC000000D;
    p = b; s = 0;
    ok = ok && NT_SUCCESS(NtFreeVirtualMemory(&p, &s, MEM_RELEASE_)) && s == 0x1000;
    p = reinterpret_cast<PVOID>(base + 0x2000); s = 0;
    ok = ok && NT_SUCCESS(NtFreeVirtualMemory(&p, &s, MEM_RELEASE_)) && s == 0x2000;
    check("NtFreeVirtualMemory releases part of a region", ok);
}

__attribute__((noinline)) void test_contiguous_protect() {
    constexpr ULONG RO = 0x02, RW = 0x04, NOCACHE = 0x200, WC = 0x400;
    // The allocation's protection is what the query returns, page by page.
    auto* a = static_cast<UCHAR*>(MmAllocateContiguousMemoryEx(3 * 4096, 0, 0xFFFFFFFF, 0, RW | WC));
    bool ok = a && MmQueryAddressProtect(a) == (RW | WC) && MmQueryAddressProtect(a + 2 * 4096 + 5) == (RW | WC);
    // MmSetAddressProtect changes the pages it covers; invalid protections
    // and zero sizes change nothing.
    MmSetAddressProtect(a + 4096, 4096, RO | NOCACHE);
    ok = ok && MmQueryAddressProtect(a) == (RW | WC) && MmQueryAddressProtect(a + 4096) == (RO | NOCACHE) &&
         MmQueryAddressProtect(a + 2 * 4096) == (RW | WC);
    MmSetAddressProtect(a, 4096, RO | RW);
    MmSetAddressProtect(a, 4096, RW | NOCACHE | WC);
    MmSetAddressProtect(a, 0, RO);
    ok = ok && MmQueryAddressProtect(a) == (RW | WC);
    // Allocations with an invalid protection fail; freed pages leave the
    // map (no protection) and forget theirs.
    ok = ok && !MmAllocateContiguousMemoryEx(4096, 0, 0xFFFFFFFF, 0, 0x40 /* PAGE_EXECUTE_READWRITE */) &&
         !MmAllocateContiguousMemoryEx(4096, 0, 0xFFFFFFFF, 0, RO | RW);
    MmFreeContiguousMemory(a);
    ok = ok && MmQueryAddressProtect(a + 4096) == 0;
    auto* b = static_cast<UCHAR*>(MmAllocateContiguousMemoryEx(3 * 4096, 0, 0xFFFFFFFF, 0, RW));
    ok = ok && b == a && MmQueryAddressProtect(b + 4096) == RW;
    if (b) MmFreeContiguousMemory(b);
    check("contiguous memory: MmQueryAddressProtect and MmSetAddressProtect", ok);
}

// The window under a top that is not aligned (measured on the retail kernel
// under LLE): 3 pages aligned to 4 below an exclusive top of 4k+3 start at
// 4k-4, 5 pages at 4k-8, inside a free run found first.
__attribute__((noinline)) void test_contiguous_window() {
    constexpr ULONG RW = 0x04, PAGE = 4096;
    bool ok = true;
    for (ULONG n = 3; n <= 5 && ok; n += 2) {
        PVOID run = MmAllocateContiguousMemoryEx(24 * PAGE, 0, 0xFFFFFFFF, 0, RW);
        ok = run != nullptr;
        if (!ok) break;
        const ULONG r = ((ULONG)run - XK_CONTIGUOUS_VA) / PAGE;
        MmFreeContiguousMemory(run);
        ULONG top = r + 11;
        while ((top & 3) != 3) ++top;
        PVOID w = MmAllocateContiguousMemoryEx(n * PAGE, 0, top * PAGE - 1, 4 * PAGE, RW);
        ok = w && ((ULONG)w - XK_CONTIGUOUS_VA) / PAGE == top - (n == 3 ? 7 : 11);
        if (w) MmFreeContiguousMemory(w);
    }
    check("contiguous memory: the aligned window under an unaligned top", ok);
}

extern "C" PVOID XBOXAPI MmAllocateSystemMemory(ULONG, ULONG);
extern "C" ULONG XBOXAPI MmFreeSystemMemory(PVOID, ULONG);
extern "C" PVOID XBOXAPI MmCreateKernelStack(ULONG, BOOLEAN);
extern "C" VOID XBOXAPI MmDeleteKernelStack(PVOID, PVOID);
extern "C" BOOLEAN XBOXAPI MmIsAddressValid(PVOID);
extern "C" ULONG_PTR XBOXAPI MmGetPhysicalAddress(PVOID);

// System memory and kernel stacks in 0xD0000000-0xEFFFFFFF (where a console
// returns them, Xbox kernel test suite), zeroed, page aligned, above an
// unmapped guard page; freeing returns the page count, and the pages need
// not be physically contiguous.
__attribute__((noinline)) void test_system_memory() {
    constexpr ULONG RW = 0x04, NOCACHE = 0x200;
    auto in_range = [](const void* p) { return (ULONG)p - 0xD0000000u < 0x20000000u; };
    auto* a = static_cast<UCHAR*>(MmAllocateSystemMemory(100, RW | NOCACHE));
    auto* b = static_cast<UCHAR*>(MmAllocateSystemMemory(3 * 4096 + 1, RW));
    bool ok = a && b && in_range(a) && in_range(b) && !((ULONG)a & 0xFFF) && !((ULONG)b & 0xFFF);
    ok = ok && MmIsAddressValid(a) && !MmIsAddressValid(a - 1) && MmIsAddressValid(b + 4 * 4096 - 1) &&
         !MmIsAddressValid(b - 1) && a[0] == 0 && b[4 * 4096 - 1] == 0;
    ok = ok && MmQueryAddressProtect(a) == (RW | NOCACHE) && MmQueryAddressProtect(b + 4096) == RW;
    if (ok) {
        b[0] = 1;
        b[4 * 4096 - 1] = 2;
        ok = MmGetPhysicalAddress(b + 4096) != 0 && MmGetPhysicalAddress(b - 1) == 0;
    }
    ok = ok && !MmAllocateSystemMemory(4096, RW | 0x10 /* PAGE_EXECUTE */);
    ok = ok && MmFreeSystemMemory(a, 100) == 1 && MmFreeSystemMemory(b, 0) == 4 && !MmIsAddressValid(b) &&
         MmFreeSystemMemory(b, 0) == 0;
    auto* top = static_cast<UCHAR*>(MmCreateKernelStack(0x3000, 0));
    ok = ok && top && in_range(top) && MmIsAddressValid(top - 1) && !MmIsAddressValid(top - 0x3000 - 1);
    if (top) MmDeleteKernelStack(top, top - 0x3000);
    XkThread* self = xk_thread();
    ok = ok && in_range((void*)self->StackLimit) && !MmIsAddressValid((void*)(self->StackLimit - 1));
    check("system memory and kernel stacks: 0xD0000000 range, guard page, page counts", ok);
}

extern "C" PVOID XBOXAPI MmMapIoSpace(ULONG_PTR, SIZE_T, ULONG);
extern "C" VOID XBOXAPI MmUnmapIoSpace(PVOID, SIZE_T);

extern "C" LARGE_INTEGER XBOXAPI ExInterlockedAddLargeInteger(LARGE_INTEGER*, LARGE_INTEGER, void*);
extern "C" VOID FASTCALL ExInterlockedAddLargeStatistic(LARGE_INTEGER*, ULONG);
extern "C" LONGLONG FASTCALL ExInterlockedCompareExchange64(LONGLONG*, LONGLONG*, LONGLONG*);
extern "C" LIST_ENTRY* FASTCALL ExfInterlockedInsertHeadList(LIST_ENTRY*, LIST_ENTRY*);
extern "C" LIST_ENTRY* FASTCALL ExfInterlockedInsertTailList(LIST_ENTRY*, LIST_ENTRY*);
extern "C" LIST_ENTRY* FASTCALL ExfInterlockedRemoveHeadList(LIST_ENTRY*);
extern "C" NTSTATUS XBOXAPI FscSetCacheSize(ULONG);
extern "C" ULONG XBOXAPI FscGetCacheSize();
extern "C" NTSTATUS XBOXAPI NtQueryEvent(HANDLE, void*);
extern "C" NTSTATUS XBOXAPI NtCreateTimer(PHANDLE, OBJECT_ATTRIBUTES*, ULONG);
extern "C" NTSTATUS XBOXAPI NtSetTimerEx(HANDLE, LARGE_INTEGER*, void*, KPROCESSOR_MODE, void*, BOOLEAN, LONG, BOOLEAN*);
extern "C" NTSTATUS XBOXAPI NtQueryTimer(HANDLE, void*);
extern "C" NTSTATUS XBOXAPI KeBoostPriorityThread(XkThread*, KPRIORITY);
extern "C" ULONG XBOXAPI DbgPrompt(const char*, char*, ULONG);
extern "C" VOID XBOXAPI READ_PORT_BUFFER_UCHAR(PUCHAR, PUCHAR, ULONG);
extern "C" VOID XBOXAPI WRITE_PORT_BUFFER_UCHAR(PUCHAR, PUCHAR, ULONG);

// Small exports the HLE kernel had and this one stubbed: interlocked
// helpers, the file cache size, NtQueryEvent/NtQueryTimer, the priority
// boost, port string I/O and DbgPrompt.
bool xk_selftest_must_complete();   // io/io.cpp
extern "C" NTSTATUS XBOXAPI PsQueryStatistics(void*);
void XBOXAPI wait_on_event(void* e) { KeWaitForSingleObject(e, 0, 0, 0, nullptr); }
extern UCHAR XboxCERTKey[16];
extern "C" UCHAR XboxSignatureKey[16], XboxLANKey[16], XboxAlternateSignatureKeys[16][16];

// The certificate's keys under XboxCERTKey: HMAC-SHA1, first 16 bytes
// (expected values from Python's hmac with key 00..0F).
__attribute__((noinline)) void test_certificate_keys() {
    static UCHAR cert[0x1D0];
    UCHAR saved[16];
    memcpy(saved, XboxCERTKey, 16);
    for (int i = 0; i < 16; ++i) XboxCERTKey[i] = (UCHAR)i;
    memset(cert, 0, sizeof cert);
    *reinterpret_cast<ULONG*>(cert) = sizeof cert;
    for (int i = 0; i < 16; ++i) {
        cert[0xB0 + i] = (UCHAR)(0xA0 + i);
        cert[0xC0 + i] = (UCHAR)(0x50 + i);
    }
    for (int j = 0; j < 16; ++j)
        for (int i = 0; i < 16; ++i) cert[0xD0 + 16 * j + i] = (UCHAR)(j * 16 + i);
    xk_derive_certificate_keys(cert);
    static const UCHAR lan[16] = {0xe0, 0x1f, 0x5e, 0x4c, 0x3e, 0xaf, 0x6d, 0xdb, 0xd6, 0xac, 0x4c, 0x6d, 0xc9, 0xe7, 0x6e, 0x84};
    static const UCHAR sig[16] = {0x6e, 0x66, 0x8e, 0x79, 0x9c, 0x34, 0x76, 0x62, 0x1a, 0x75, 0xd7, 0x14, 0xff, 0xf4, 0xb4, 0xea};
    static const UCHAR alt15[16] = {0x5d, 0x96, 0xc7, 0xb4, 0x0a, 0x96, 0x15, 0xe7, 0x10, 0x77, 0xc7, 0xc2, 0xa7, 0x5a, 0xe6, 0x76};
    const bool ok = !memcmp(XboxLANKey, lan, 16) && !memcmp(XboxSignatureKey, sig, 16) &&
                    !memcmp(XboxAlternateSignatureKeys[15], alt15, 16);
    memcpy(XboxCERTKey, saved, 16);
    check("certificate keys: XboxLANKey, XboxSignatureKey, alternates (HMAC-SHA1 under XboxCERTKey)", ok);
}

extern "C" ANSI_STRING HalDiskModelNumber;
extern "C" ANSI_STRING HalDiskSerialNumber;
bool AtaIdentify(USHORT* words);

// HalDiskModelNumber / HalDiskSerialNumber come from IDENTIFY DEVICE: byte
// pairs swapped, space padding dropped.
__attribute__((noinline)) void test_disk_identity() {
    static USHORT w[256];
    for (auto& x : w) x = 0x2020;
    w[10] = ('S' << 8) | 'N'; w[11] = ('4' << 8) | '2';       // "SN42"
    w[27] = (' ' << 8) | 'M'; w[28] = ('o' << 8) | 'd'; w[29] = ('e' << 8) | 'l';   // " Model"
    xk_set_disk_identity(w);
    bool ok = HalDiskSerialNumber.Length == 4 && !memcmp(HalDiskSerialNumber.Buffer, "SN42", 4) &&
              HalDiskModelNumber.Length == 5 && !memcmp(HalDiskModelNumber.Buffer, "Model", 5);
    ok = ok && AtaIdentify(w);   // the drive's own again
    if (ok) xk_set_disk_identity(w);
    ok = ok && HalDiskModelNumber.Length > 0;
    xk_printf("[selftest]   disk: model \"%s\", serial \"%s\"\n", HalDiskModelNumber.Buffer, HalDiskSerialNumber.Buffer);
    check("HalDiskModelNumber / HalDiskSerialNumber from IDENTIFY DEVICE", ok);
}

__attribute__((noinline)) void test_small_exports() {
    LARGE_INTEGER v, inc;
    v.QuadPart = 0xFFFFFFFFLL;
    inc.QuadPart = 1;
    bool ok = ExInterlockedAddLargeInteger(&v, inc, nullptr).QuadPart == 0xFFFFFFFFLL && v.QuadPart == 0x100000000LL;
    ExInterlockedAddLargeStatistic(&v, 0xFFFFFFFFu);
    ok = ok && v.QuadPart == 0x1FFFFFFFFLL;
    LONGLONG d = 0x123456789ALL, x = 7, c = 0x123456789ALL, wrong = 1;
    ok = ok && ExInterlockedCompareExchange64(&d, &x, &wrong) == 0x123456789ALL && d == 0x123456789ALL;
    ok = ok && ExInterlockedCompareExchange64(&d, &x, &c) == 0x123456789ALL && d == 7;
    LIST_ENTRY head, a, b;
    list_init(&head);
    ok = ok && !ExfInterlockedInsertHeadList(&head, &a) && ExfInterlockedInsertTailList(&head, &b) == &a;
    ok = ok && ExfInterlockedRemoveHeadList(&head) == &a && ExfInterlockedRemoveHeadList(&head) == &b &&
         !ExfInterlockedRemoveHeadList(&head);
    check("ExInterlocked*/ExfInterlocked*: 64-bit add and compare-exchange, list results", ok);

    const ULONG pages = FscGetCacheSize();
    ok = pages == 16 && NT_SUCCESS(FscSetCacheSize(64)) && FscGetCacheSize() == 64 && NT_SUCCESS(FscSetCacheSize(pages));
    struct { ULONG type; LONG state; } ei = {9, 9};
    HANDLE ev = nullptr;
    ok = ok && NT_SUCCESS(NtCreateEvent(&ev, nullptr, 1, 0)) && NT_SUCCESS(NtQueryEvent(ev, &ei)) && ei.type == 1 &&
         ei.state == 0 && NT_SUCCESS(NtSetEvent(ev, nullptr)) && NT_SUCCESS(NtQueryEvent(ev, &ei)) && ei.state == 1;
    if (ev) NtClose(ev);
    struct { LARGE_INTEGER remaining; BOOLEAN state; } ti = {};
    HANDLE tm = nullptr;
    LARGE_INTEGER due = ms(50);
    ok = ok && NT_SUCCESS(NtCreateTimer(&tm, nullptr, 0)) &&
         NT_SUCCESS(NtSetTimerEx(tm, &due, nullptr, 0, nullptr, 0, 0, nullptr)) && NT_SUCCESS(NtQueryTimer(tm, &ti)) &&
         ti.remaining.QuadPart > 0 && ti.remaining.QuadPart <= 50 * 10000 && !ti.state;
    if (tm) NtClose(tm);
    check("FscSetCacheSize/FscGetCacheSize, NtQueryEvent, NtQueryTimer", ok);

    XkThread* self = xk_thread();
    const KPRIORITY before = self->Priority;
    KeBoostPriorityThread(self, 2);
    ok = self->Priority == self->BasePriority + 2 && self->Quantum > 0;
    KeSetPriorityThread(self, before);
    char reply[4] = {'x', 'x', 0, 0};
    ok = ok && DbgPrompt("?", reply, sizeof reply) == 0 && reply[0] == 0;
    UCHAR out = 0x6B, in[3] = {};
    WRITE_PORT_BUFFER_UCHAR((PUCHAR)0x3FF, &out, 1);   // COM1's scratch register
    READ_PORT_BUFFER_UCHAR((PUCHAR)0x3FF, in, 3);
    ok = ok && in[0] == 0x6B && in[2] == 0x6B;
    check("KeBoostPriorityThread, DbgPrompt, READ/WRITE_PORT_BUFFER_UCHAR", ok);
    check("IoMarkIrpMustComplete: marked and counted until the request completes", xk_selftest_must_complete());

    // PsQueryStatistics: live threads and open handles.
    struct { ULONG length, threads, handles; } st0 = {12, 0, 0}, st1 = {12, 0, 0};
    PsQueryStatistics(&st0);
    KEVENT go;
    KeInitializeEvent(&go, 0, 0);
    HANDLE th = spawn(reinterpret_cast<void*>(wait_on_event), &go);
    PsQueryStatistics(&st1);
    ok = th && st1.threads == st0.threads + 1 && st1.handles == st0.handles + 1;
    KeSetEvent(&go, 0, 0);
    if (th) {
        NtWaitForSingleObject(th, 0, nullptr);
        NtClose(th);
    }
    PsQueryStatistics(&st1);
    ok = ok && st1.threads == st0.threads && st1.handles == st0.handles;
    if (!ok) xk_printf("[selftest]   threads %u -> %u, handles %u -> %u\n", st0.threads, st1.threads, st0.handles, st1.handles);
    check("PsQueryStatistics: live threads and open handles", ok);
}

__attribute__((noinline)) void test_map_io_space() {
    constexpr ULONG RW = 0x04, NOCACHE = 0x200, WC = 0x400;
    // Device registers and the NV2A aperture come back at their own
    // addresses; empty and wrapping ranges fail.
    bool ok = MmMapIoSpace(0xFD000000u, 0x1000, RW | NOCACHE) == (PVOID)0xFD000000u &&
              MmMapIoSpace(0xF0001000u, 0x2000, RW | WC) == (PVOID)0xF0001000u &&
              !MmMapIoSpace(0xFD000000u, 0, RW | NOCACHE) &&
              !MmMapIoSpace(0xFFFFF000u, 0x2000, RW | NOCACHE);
    // The aperture's bytes are RAM's.
    auto* ram = static_cast<volatile ULONG*>(MmAllocateContiguousMemoryEx(4096, 0, 0xFFFFFFFF, 0, RW));
    const ULONG pa = (ULONG)ram - XK_CONTIGUOUS_VA;
    auto* wc = ram ? static_cast<volatile ULONG*>(MmMapIoSpace(0xF0000000u + pa, 4, RW | WC)) : nullptr;
    if (wc) {
        *wc = 0x5A5AA5A5u;
        ok = ok && *ram == 0x5A5AA5A5u && wc == (volatile ULONG*)(0xF0000000u + pa);
        MmUnmapIoSpace((PVOID)wc, 4);
    }
    else ok = false;
    // RAM gets a new mapping in system memory (with the address's page
    // offset), showing the same bytes; MmUnmapIoSpace removes it and leaves
    // the page itself alone.
    auto* map = ram ? static_cast<volatile ULONG*>(MmMapIoSpace(pa + 8, 8, RW)) : nullptr;
    if (map) {
        ram[2] = 0x12345678u;
        ok = ok && xk_is_system_va((ULONG)map) && ((ULONG)map & 0xFFF) == 8 && *map == 0x12345678u &&
             MmGetPhysicalAddress((PVOID)map) == pa + 8;
        MmUnmapIoSpace((PVOID)map, 8);
        ok = ok && !MmIsAddressValid((PVOID)map) && ram[2] == 0x12345678u;
    }
    else ok = false;
    if (ram) MmFreeContiguousMemory((PVOID)ram);
    // A freed contiguous page leaves the contiguous view.
    ok = ok && ram && !MmIsAddressValid((PVOID)ram);
    check("MmMapIoSpace: devices, the NV2A aperture and RAM", ok);
}

// ---- Xbox kernel test suite parity (expanded suite, PR 126) ---------------------------

extern "C" ULONG XBOXAPI MmQueryAllocationSize(PVOID);
extern "C" VOID XBOXAPI MmSetAddressProtect(PVOID, ULONG, ULONG);
extern "C" ULONG XBOXAPI KeIsExecutingDpc();
extern "C" NTSTATUS XBOXAPI PsSetCreateThreadNotifyRoutine(void*);
extern "C" VOID XBOXAPI XcUpdateCrypto(void*, void*);
extern "C" VOID XBOXAPI XcSHAInit(UCHAR*);
extern "C" NTSTATUS XBOXAPI ExSaveNonVolatileSetting(ULONG, ULONG, const void*, ULONG);
extern "C" NTSTATUS XBOXAPI HalReadSMBusValue(UCHAR, UCHAR, BOOLEAN, ULONG*);
ULONG xk_eeprom_checksum(const UCHAR* data, ULONG length);

__attribute__((noinline)) void test_system_memory_protect() {
    constexpr ULONG RO = 0x02, RW = 0x04;
    auto* a = static_cast<UCHAR*>(MmAllocateSystemMemory(4096, RO));
    auto* b = static_cast<UCHAR*>(MmAllocateSystemMemory(2 * 4096, RW));
    bool ok = a && b && MmQueryAddressProtect(a) == RO && MmQueryAllocationSize(a) == 4096 &&
              MmQueryAllocationSize(b) == 2 * 4096 && MmQueryAllocationSize(b + 4096) == 0;
    if (b) {
        b[4096] = 0x5A;
        MmSetAddressProtect(b, 2 * 4096, RO);
        ok = ok && MmQueryAddressProtect(b) == RO && MmQueryAddressProtect(b + 4096) == RO && b[4096] == 0x5A;
        MmSetAddressProtect(b, 2 * 4096, RW);
        b[4096] = 0xA5;
        ok = ok && MmQueryAddressProtect(b + 4096) == RW && b[4096] == 0xA5;
    }
    if (a) MmFreeSystemMemory(a, 0);
    if (b) MmFreeSystemMemory(b, 0);
    check("system memory: PAGE_READONLY in the PTEs, MmQueryAllocationSize", ok);
}

volatile LONG g_notify_create, g_notify_exit;
void XBOXAPI notify_routine(XkThread*, HANDLE id, BOOLEAN create) {
    if (id) ++*(create ? &g_notify_create : &g_notify_exit);
}

__attribute__((noinline)) void test_process_and_notify() {
    XkThread* self = xk_thread();
    bool ok = self->ApcState.Process == &xk_system_process && xk_system_process.BasePriority == 8 &&
              KeIsExecutingDpc() == 0;
    ok = ok && XK_NT_SUCCESS(PsSetCreateThreadNotifyRoutine(reinterpret_cast<void*>(notify_routine)));
    const LONG c0 = g_notify_create, e0 = g_notify_exit;
    volatile LONG flag = 0;
    HANDLE h = spawn(reinterpret_cast<void*>(set_flag), (void*)&flag);
    if (h) {
        NtWaitForSingleObject(h, 0, nullptr);
        NtClose(h);
    }
    ok = ok && h && flag == 1 && g_notify_create == c0 + 1 && g_notify_exit == e0 + 1;
    check("KPROCESS in ApcState.Process; thread notify routines on create and exit", ok);
}

__attribute__((noinline)) void test_directory_query() {
    STRING name = {1, 2, const_cast<char*>("\\")};
    OBJECT_ATTRIBUTES oa = {nullptr, &name, 0x40 /* OBJ_CASE_INSENSITIVE */};
    void* dir = nullptr;
    bool ok = XK_NT_SUCCESS(NtOpenDirectoryObject(&dir, &oa));
    bool device = false;
    ULONG entries = 0;
    if (ok) {
        UCHAR buf[128];
        ULONG context = 0, length = 0;
        NTSTATUS st = NtQueryDirectoryObject(dir, buf, sizeof buf, 1, &context, &length);
        while (XK_NT_SUCCESS(st) && st != (NTSTATUS)X_STATUS_NO_MORE_ENTRIES && entries < 64) {
            ++entries;
            auto* n = reinterpret_cast<STRING*>(buf);
            device |= n->Length == 6 && !memcmp(n->Buffer, "Device", 6) && n->Buffer == (char*)buf + 12;
            st = NtQueryDirectoryObject(dir, buf, sizeof buf, 0, &context, &length);
        }
        ok = st == (NTSTATUS)X_STATUS_NO_MORE_ENTRIES;
        context = 0;
        ok = ok && NtQueryDirectoryObject(dir, buf, 4, 1, &context, &length) == (NTSTATUS)X_STATUS_BUFFER_TOO_SMALL &&
             context == 0 && length > 12;
        NtClose(dir);
    }
    if (!ok || !device || entries < 2) xk_printf("[selftest]   open/query %d, Device entry %d, %u entries\n", ok, device, entries);
    ok = ok && device && entries > 1 &&
         NtQueryDirectoryObject((HANDLE)0xDEAD, nullptr, 0, 1, nullptr, nullptr) == (NTSTATUS)X_STATUS_INVALID_HANDLE;
    check("NtQueryDirectoryObject: the root's entries, one per call, then no more", ok);
}

void XBOXAPI counting_sha_init(UCHAR*) { ++g_notify_create; }

__attribute__((noinline)) void test_crypto_vector() {
    void* none[16] = {};
    void* rom[16] = {};
    void* rom2[16] = {};
    XcUpdateCrypto(none, rom);
    bool ok = true;
    for (void* f : rom) ok = ok && f;
    void* mine[16] = {reinterpret_cast<void*>(counting_sha_init)};
    XcUpdateCrypto(mine, rom2);
    const LONG before = g_notify_create;
    UCHAR ctx[128];
    XcSHAInit(ctx);
    ok = ok && g_notify_create == before + 1 && !memcmp(rom, rom2, sizeof rom);
    XcUpdateCrypto(rom, nullptr);   // back to the kernel's own
    XcSHAInit(ctx);
    ok = ok && g_notify_create == before + 1;
    check("XcUpdateCrypto: ROM vector, replaced and restored entries", ok);
}

__attribute__((noinline)) void test_eeprom_save() {
    // After a setting changes, the chip holds it and a user section
    // checksum that matches; then the old value goes back.
    auto chip = [](UCHAR* user) {
        for (ULONG i = 0; i < 0x60; ++i) {
            ULONG v = 0;
            if (!XK_NT_SUCCESS(HalReadSMBusValue(0xA9, (UCHAR)(0x60 + i), 0, &v))) return false;
            user[i] = (UCHAR)v;
        }
        return true;
    };
    UCHAR user[0x60];
    bool ok = chip(user);
    ULONG stored, old_value;
    memcpy(&stored, user, 4);
    memcpy(&old_value, user + 0x30, 4);   // index 7, the language
    const ULONG value = old_value ^ 3;
    ok = ok && XK_NT_SUCCESS(ExSaveNonVolatileSetting(7, 4, &value, 4)) && chip(user);
    ULONG now;
    memcpy(&now, user + 0x30, 4);
    memcpy(&stored, user, 4);
    ok = ok && now == value && stored == xk_eeprom_checksum(user + 4, 0x5C);
    ok = ok && XK_NT_SUCCESS(ExSaveNonVolatileSetting(7, 4, &old_value, 4)) && chip(user);
    memcpy(&now, user + 0x30, 4);
    memcpy(&stored, user, 4);
    ok = ok && now == old_value && stored == xk_eeprom_checksum(user + 4, 0x5C);
    check("ExSaveNonVolatileSetting: the setting and the user section checksum reach the EEPROM", ok);

    // The index, length and checksum rules measured on the retail kernel
    // under LLE (the chip is put back at the end).
    UCHAR all[256], bad[256], buf[8], serial[16];
    ULONG t = 0xEEEE, r = 0xEEEE, v = 0;
    ok = XK_NT_SUCCESS(ExQueryNonVolatileSetting(0xFFFF, &t, all, sizeof all, &r)) && r == 256;
    t = r = 0xEEEE;
    ok = ok && ExQueryNonVolatileSetting(0x13, &t, buf, sizeof buf, &r) == (NTSTATUS)0xC0000034 && t == 0xEEEE && r == 0xEEEE;
    ok = ok && ExQueryNonVolatileSetting(7, &t, buf, 2, &r) == (NTSTATUS)0xC0000023 && t == 0xEEEE && r == 0xEEEE;
    memset(buf, 0xCC, sizeof buf);
    ok = ok && XK_NT_SUCCESS(ExQueryNonVolatileSetting(7, &t, buf, sizeof buf, &r)) && t == 4 && r == 4 &&
         buf[4] == 0 && buf[7] == 0;
    ok = ok && XK_NT_SUCCESS(ExQueryNonVolatileSetting(0x1FF, &t, bad, sizeof bad, &r)) && r == 0x30 &&
         !memcmp(bad, all + 0x30, 0x30);
    ok = ok && ExSaveNonVolatileSetting(7, 4, buf, 8) == (NTSTATUS)0xC000000D &&
         ExSaveNonVolatileSetting(0x103, 4, all + 0x58, 4) == (NTSTATUS)0xC0000034 &&
         ExSaveNonVolatileSetting(0xFFFE, 3, all, 0x30) == (NTSTATUS)0xC0000034 &&
         ExSaveNonVolatileSetting(0xFFFF, 3, all, 4) == (NTSTATUS)0xC000000D;
    // A length of 0 zeroes the value.
    ok = ok && XK_NT_SUCCESS(ExSaveNonVolatileSetting(7, 4, buf, 0)) &&
         XK_NT_SUCCESS(ExQueryNonVolatileSetting(7, &t, &v, 4, &r)) && v == 0;
    // A whole-EEPROM save is stored as given: a factory byte changed under
    // its old checksum fails the factory values, not the game region.
    memcpy(bad, all, sizeof bad);
    bad[0x34] ^= 1;
    ok = ok && XK_NT_SUCCESS(ExSaveNonVolatileSetting(0xFFFF, 3, bad, sizeof bad));
    t = r = 0xEEEE;
    ok = ok && ExQueryNonVolatileSetting(0x100, &t, serial, sizeof serial, &r) == (NTSTATUS)0xC000009C && r == 0xEEEE &&
         XK_NT_SUCCESS(ExQueryNonVolatileSetting(0x104, &t, &v, 4, &r)) &&
         XK_NT_SUCCESS(ExQueryNonVolatileSetting(7, &t, &v, 4, &r));
    ok = ok && XK_NT_SUCCESS(ExSaveNonVolatileSetting(0xFFFF, 3, all, sizeof all)) && chip(user) &&
         !memcmp(user, all + 0x60, 0x60);
    check("ExQuery/ExSaveNonVolatileSetting: indices, lengths and section checksums as on the retail kernel", ok);
    // The fold is an end-around add (add, adc 0): FFFFFFFF + FFFFFFFF + 1 =
    // 1:FFFFFFFF folds to 0 carry 1, so 1, inverted FFFFFFFE.
    const UCHAR words[12] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 1, 0, 0, 0 };
    check("EEPROM checksum: the fold's own carry goes back in", xk_eeprom_checksum(words, 12) == 0xFFFFFFFEu);
}

extern "C" NTSTATUS XBOXAPI PhyInitialize(BOOLEAN, PVOID);
extern "C" ULONG XBOXAPI PhyGetLinkState(BOOLEAN);

__attribute__((noinline)) void test_phy() {
    // The PHY answers on the NIC's MDIO bus (PhyInitialize fails when it
    // reads all ones); without a network backend there is no link.
    const bool ok = XK_NT_SUCCESS(PhyInitialize(1, nullptr)) && PhyGetLinkState(1) == 0;
    check("PhyInitialize / PhyGetLinkState through the NIC's MDIO bus (no cable)", ok);
}

namespace {
void XBOXAPI selftest_main(void*) {
    xk_printf("[selftest] start\n");
    test_thread_runs();
    test_events();
    test_timeouts();
    test_timer_dpc();
    test_semaphore_mutant();
    test_round_robin();
    test_base_priority();
    test_priority_boost();
    test_preemption();
    test_suspend();
    test_critical_section();
    test_apcs();
    test_register_preservation();
    test_queues();
    test_exceptions();
    test_breakpoint();
    test_named_objects();
    test_symbolic_links();
    test_rtl_time();
    test_fatx();
    test_fatx_chain_extend();
    test_async_io();
    test_fatx_times();
    test_fatx_info_classes();
    test_dismount_by_name();
    test_fatx_dirs();
    test_fatx_sharing();
    test_fatx_set_information();
    test_fatx_delete();
    test_fatx_rename();
    test_cdrom();
    test_xdvdfs();
    test_disc_swap();
    test_display_mode();
    test_tv_encoder_options();
    test_av_pack_modes();
    test_gpu_instance_memory();
    test_xermu_branch_exports();
    test_title_exports();
    test_crypto();
    test_pkcs1_verify();
    test_page_protection();
    test_partial_release();
    test_contiguous_protect();
    test_contiguous_window();
    test_map_io_space();
    test_system_memory();
    test_small_exports();
    test_certificate_keys();
    test_disk_identity();
    test_system_memory_protect();
    test_process_and_notify();
    test_directory_query();
    test_crypto_vector();
    test_eeprom_save();
    test_phy();
    xk_printf("[selftest] done: %d passed, %d failed\n", g_passed, g_failed);
    HalReturnToFirmware(0);
}

}  // namespace

void xk_start_selftest() {
    if (!spawn(reinterpret_cast<void*>(selftest_main), nullptr)) xk_panic("cannot start the self-test");
}
