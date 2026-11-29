// SPDX-License-Identifier: GPL-2.0-or-later
//
// The clock: the PIT interrupt every millisecond advances interrupt time,
// system time and the tick count, and expires kernel timers.  The
// performance counter is the ACPI PM timer.
//
// Phase 1 has no scheduler: an expired timer is signaled and its DPC runs
// at the end of the clock interrupt; nothing waits on dispatcher objects yet.
#include "kernel.h"

namespace {

constexpr ULONG CLOCK_TIME_INCREMENT = 10000;   // 1 ms in 100 ns units

// ACPI PM timer: 32-bit, in the MCPX's ACPI block at I/O 0x8000.  The
// original kernel reports 3.375 MHz (27 MHz / 8).
constexpr USHORT ACPI_PM_TIMER = 0x8008;
constexpr ULONG ACPI_TIMER_FREQUENCY = 3375000;

ULONG g_pm_last;       // last PM timer value read
ULONG g_pm_high;       // its wraps

LIST_ENTRY g_timer_list = {&g_timer_list, &g_timer_list};

void list_insert_tail(LIST_ENTRY* head, LIST_ENTRY* e) {
    e->Flink = head;
    e->Blink = head->Blink;
    head->Blink->Flink = e;
    head->Blink = e;
}

void list_remove(LIST_ENTRY* e) {
    e->Blink->Flink = e->Flink;
    e->Flink->Blink = e->Blink;
    e->Flink = e->Blink = e;
}

void advance(volatile KSYSTEM_TIME& t, ULONG increment) {
    ULARGE_INTEGER v;
    v.u.LowPart = t.LowTime;
    v.u.HighPart = (ULONG)t.High1Time;
    v.QuadPart += increment;
    // Writers update High2, Low, High1; readers retry while High1 != High2.
    t.High2Time = (LONG)v.u.HighPart;
    t.LowTime = v.u.LowPart;
    t.High1Time = (LONG)v.u.HighPart;
}

ULONGLONG read(const volatile KSYSTEM_TIME& t) {
    for (;;) {
        LONG hi = t.High1Time;
        ULONG lo = t.LowTime;
        if (hi == t.High2Time) return ((ULONGLONG)(ULONG)hi << 32) | lo;
    }
}

ULONGLONG pm_timer_64() {
    ULONG flags = xk_save_flags_cli();
    ULONG now = inl(ACPI_PM_TIMER);
    if (now < g_pm_last) ++g_pm_high;
    g_pm_last = now;
    ULONGLONG v = ((ULONGLONG)g_pm_high << 32) | now;
    xk_restore_flags(flags);
    return v;
}

void insert_dpc_now(KDPC* dpc, void* arg1, void* arg2) {
    using Routine = void(XBOXAPI*)(KDPC*, void*, void*, void*);
    if (dpc && dpc->DeferredRoutine)
        reinterpret_cast<Routine>(dpc->DeferredRoutine)(dpc, dpc->DeferredContext, arg1, arg2);
}

void expire_timers(ULONGLONG now) {
    LIST_ENTRY* e = g_timer_list.Flink;
    while (e != &g_timer_list) {
        LIST_ENTRY* next = e->Flink;
        auto* t = reinterpret_cast<KTIMER*>(reinterpret_cast<char*>(e) - __builtin_offsetof(KTIMER, TimerListEntry));
        if (t->DueTime.QuadPart <= now) {
            list_remove(e);
            t->Header.Inserted = 0;
            t->Header.SignalState = 1;
            KDPC* dpc = t->Dpc;
            if (t->Period > 0) {
                t->DueTime.QuadPart = now + (ULONGLONG)t->Period * CLOCK_TIME_INCREMENT;
                t->Header.Inserted = 1;
                list_insert_tail(&g_timer_list, e);
            }
            insert_dpc_now(dpc, (void*)(ULONG)now, (void*)(ULONG)(now >> 32));
        }
        e = next;
    }
}

// Days from 1601-01-01 to the given date (proleptic Gregorian).
ULONG days_since_1601(ULONG year, ULONG month, ULONG day) {
    static const USHORT before_month[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    ULONG y = year - 1601;
    ULONG days = y * 365 + y / 4 - y / 100 + y / 400 + before_month[(month - 1) % 12] + day - 1;
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    if (leap && month > 2) ++days;
    return days;
}

UCHAR cmos(UCHAR reg) {
    outb(0x70, reg);
    return inb(0x71);
}

ULONG bcd(UCHAR v, bool binary) { return binary ? v : (v & 0xF) + (v >> 4) * 10; }

// Wall-clock time from the CMOS RTC, as 100 ns units since 1601.
ULONGLONG rtc_now() {
    for (int i = 0; i < 100000 && (cmos(0x0A) & 0x80); ++i) {}   // update in progress
    bool binary = cmos(0x0B) & 0x04;
    ULONG sec = bcd(cmos(0x00), binary), min = bcd(cmos(0x02), binary), hour = bcd(cmos(0x04) & 0x7F, binary);
    ULONG day = bcd(cmos(0x07), binary), month = bcd(cmos(0x08), binary), year = bcd(cmos(0x09), binary);
    ULONG century = bcd(cmos(0x7F), binary);   // the Xbox keeps the century at 0x7F
    year += (century >= 19 && century <= 21) ? century * 100 : 2000;
    if (month < 1 || month > 12 || day < 1 || day > 31) return 0;
    ULONGLONG seconds = (ULONGLONG)days_since_1601(year, month, day) * 86400 + hour * 3600 + min * 60 + sec;
    return seconds * 10000000ull;
}

void clock_isr(XkTrapFrame*);

}  // namespace

// ---- Exported variables ---------------------------------------------------------

extern "C" volatile ULONG KeTickCount = 0;
XK_EXPORT_DATA(KeTickCount);
extern "C" ULONG KeTimeIncrement = CLOCK_TIME_INCREMENT;
XK_EXPORT_DATA(KeTimeIncrement);
extern "C" volatile KSYSTEM_TIME KeInterruptTime = {0, 0, 0};
XK_EXPORT_DATA(KeInterruptTime);
extern "C" volatile KSYSTEM_TIME KeSystemTime = {0, 0, 0};
XK_EXPORT_DATA(KeSystemTime);

namespace {
void clock_isr(XkTrapFrame*) {
    advance(KeInterruptTime, CLOCK_TIME_INCREMENT);
    advance(KeSystemTime, CLOCK_TIME_INCREMENT);
    KeTickCount = KeTickCount + 1;
    if ((KeTickCount & 0x3FF) == 0) pm_timer_64();   // keep the wrap count current
    xk_pic_eoi(0);
    expire_timers(read(KeInterruptTime));
}
}  // namespace

void xk_clock_init() {
    ULONGLONG now = rtc_now();
    KeSystemTime.High2Time = (LONG)(now >> 32);
    KeSystemTime.LowTime = (ULONG)now;
    KeSystemTime.High1Time = (LONG)(now >> 32);
    g_pm_last = inl(ACPI_PM_TIMER);
    xk_set_irq_handler(0, clock_isr);
    xk_pic_unmask(0);
}

ULONGLONG xk_interrupt_time() { return read(KeInterruptTime); }

// ---- Exports ------------------------------------------------------------------

extern "C" ULONGLONG XBOXAPI KeQueryPerformanceCounter() { return pm_timer_64(); }
XK_EXPORT(KeQueryPerformanceCounter);

extern "C" ULONGLONG XBOXAPI KeQueryPerformanceFrequency() { return ACPI_TIMER_FREQUENCY; }
XK_EXPORT(KeQueryPerformanceFrequency);

extern "C" ULONGLONG XBOXAPI KeQueryInterruptTime() { return read(KeInterruptTime); }
XK_EXPORT(KeQueryInterruptTime);

extern "C" VOID XBOXAPI KeQuerySystemTime(LARGE_INTEGER* time) { time->QuadPart = (LONGLONG)read(KeSystemTime); }
XK_EXPORT(KeQuerySystemTime);

extern "C" VOID XBOXAPI KeStallExecutionProcessor(ULONG microseconds) {
    // 3.375 ticks per microsecond = 27 / 8.
    ULONGLONG end = pm_timer_64() + (((ULONGLONG)microseconds * 27) >> 3) + 1;
    while (pm_timer_64() < end) {}
}
XK_EXPORT(KeStallExecutionProcessor);

// No scheduler yet: the caller sleeps in place, with interrupts on.
extern "C" NTSTATUS XBOXAPI KeDelayExecutionThread(CHAR /*mode*/, BOOLEAN /*alertable*/, LARGE_INTEGER* interval) {
    ULONGLONG now = read(KeInterruptTime);
    ULONGLONG due = interval->QuadPart < 0 ? now + (ULONGLONG)(-interval->QuadPart)
                                           : now + ((ULONGLONG)interval->QuadPart > read(KeSystemTime)
                                                        ? (ULONGLONG)interval->QuadPart - read(KeSystemTime) : 0);
    ULONG flags = xk_save_flags_cli();
    while (read(KeInterruptTime) < due) {
        __asm__ volatile("sti; hlt; cli" ::: "memory");
    }
    xk_restore_flags(flags);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(KeDelayExecutionThread);

extern "C" VOID XBOXAPI KeInitializeDpc(KDPC* dpc, void* routine, void* context) {
    dpc->Type = xboxkrnl::object_type::DPC;
    dpc->Inserted = 0;
    dpc->DeferredRoutine = routine;
    dpc->DeferredContext = context;
}
XK_EXPORT(KeInitializeDpc);

// Phase 1 runs a queued DPC immediately (there is no DPC level yet).
extern "C" BOOLEAN XBOXAPI KeInsertQueueDpc(KDPC* dpc, void* arg1, void* arg2) {
    dpc->SystemArgument1 = arg1;
    dpc->SystemArgument2 = arg2;
    insert_dpc_now(dpc, arg1, arg2);
    return 1;
}
XK_EXPORT(KeInsertQueueDpc);

extern "C" BOOLEAN XBOXAPI KeRemoveQueueDpc(KDPC* dpc) {
    BOOLEAN was = dpc->Inserted;
    dpc->Inserted = 0;
    return was;
}
XK_EXPORT(KeRemoveQueueDpc);

extern "C" VOID XBOXAPI KeInitializeTimerEx(KTIMER* timer, ULONG type) {
    timer->Header.Type = (UCHAR)(xboxkrnl::object_type::TIMER_NOTIFICATION + type);
    timer->Header.Inserted = 0;
    timer->Header.Size = sizeof(KTIMER) / 4;
    timer->Header.SignalState = 0;
    timer->Header.WaitListHead.Flink = timer->Header.WaitListHead.Blink = &timer->Header.WaitListHead;
    timer->DueTime.QuadPart = 0;
    timer->Period = 0;
}
XK_EXPORT(KeInitializeTimerEx);

extern "C" BOOLEAN XBOXAPI KeCancelTimer(KTIMER* timer) {
    ULONG flags = xk_save_flags_cli();
    BOOLEAN was = timer->Header.Inserted;
    if (was) {
        list_remove(&timer->TimerListEntry);
        timer->Header.Inserted = 0;
    }
    xk_restore_flags(flags);
    return was;
}
XK_EXPORT(KeCancelTimer);

// DueTime: negative = relative (100 ns), positive = absolute system time.
// Period in milliseconds.
extern "C" BOOLEAN XBOXAPI KeSetTimerEx(KTIMER* timer, LARGE_INTEGER due_time, LONG period, KDPC* dpc) {
    ULONG flags = xk_save_flags_cli();
    BOOLEAN was = timer->Header.Inserted;
    if (was) list_remove(&timer->TimerListEntry);
    ULONGLONG now = read(KeInterruptTime);
    ULONGLONG due;
    if (due_time.QuadPart < 0) {
        due = now + (ULONGLONG)(-due_time.QuadPart);
    } else {
        ULONGLONG sys = read(KeSystemTime);
        due = (ULONGLONG)due_time.QuadPart > sys ? now + ((ULONGLONG)due_time.QuadPart - sys) : now;
    }
    timer->DueTime.QuadPart = due;
    timer->Period = period;
    timer->Dpc = dpc;
    timer->Header.SignalState = 0;
    timer->Header.Inserted = 1;
    list_insert_tail(&g_timer_list, &timer->TimerListEntry);
    xk_restore_flags(flags);
    return was;
}
XK_EXPORT(KeSetTimerEx);

extern "C" BOOLEAN XBOXAPI KeSetTimer(KTIMER* timer, LARGE_INTEGER due_time, KDPC* dpc) {
    return KeSetTimerEx(timer, due_time, 0, dpc);
}
XK_EXPORT(KeSetTimer);
