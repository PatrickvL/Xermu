// SPDX-License-Identifier: GPL-2.0-or-later
//
// The clock: the PIT interrupt every millisecond advances interrupt time,
// system time and the tick count, charges the running thread's quantum,
// and queues the timer DPC when a kernel timer is due.  The timer DPC (at
// DISPATCH_LEVEL) signals the due timers, wakes their waiters and queues
// their DPCs.  The performance counter is the ACPI PM timer.
#include "rtl.h"   // RtlTimeToTimeFields

namespace {

constexpr ULONG CLOCK_TIME_INCREMENT = 10000;   // 1 ms in 100 ns units

// ACPI PM timer: 32-bit, in the MCPX's ACPI block at I/O 0x8000.  The
// original kernel reports 3.375 MHz (27 MHz / 8).
constexpr USHORT ACPI_PM_TIMER = 0x8008;
constexpr ULONG ACPI_TIMER_FREQUENCY = 3375000;

ULONG g_pm_last;       // last PM timer value read
ULONG g_pm_high;       // its wraps

LIST_ENTRY g_timer_list = {&g_timer_list, &g_timer_list};   // by due time
volatile ULONGLONG g_next_due = ~0ull;                      // the first timer's
KDPC g_timer_dpc;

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

void update_next_due() {
    g_next_due = list_empty(&g_timer_list)
                     ? ~0ull
                     : XK_CONTAINING(g_timer_list.Flink, KTIMER, TimerListEntry)->DueTime.QuadPart;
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

// Mark the CMOS as holding valid data, as nboxkrnl's HalpSetCmosAsValid
// does: 0x55, 0xAA, ... at bytes 0x10-0x6F and 0x80-0xFF.  The Xbox's
// extended index port (0x72) selects the byte linearly and the data still
// goes through port 0x71 (nxbx f28c410).
void cmos_write_pattern(ULONG start, ULONG count) {
    UCHAR pattern = 0x55;
    for (ULONG i = 0; i < count; ++i, pattern = (UCHAR)~pattern) {
        outb(0x72, (UCHAR)(start + i));
        outb(0x71, pattern);
    }
}

void cmos_set_valid() {
    cmos_write_pattern(0x10, 0x60);
    cmos_write_pattern(0x80, 0x80);
}

ULONG bcd(UCHAR v, bool binary) { return binary ? v : (v & 0xF) + (v >> 4) * 10; }

void cmos_write(UCHAR reg, UCHAR value) {
    outb(0x70, reg);
    outb(0x71, value);
}

UCHAR to_rtc(ULONG v, bool binary) { return (UCHAR)(binary ? v : (v / 10) << 4 | (v % 10)); }

// Set the CMOS RTC to a time in 100 ns units since 1601, in the RTC's own
// format (register B: binary or BCD, 24 or 12 hours), the century at 0x7F.
// Updates are held (B.SET) while the fields change.
void rtc_set(ULONGLONG time) {
    LARGE_INTEGER t;
    t.QuadPart = (LONGLONG)time;
    TIME_FIELDS f;
    RtlTimeToTimeFields(&t, &f);
    const UCHAR b = cmos(0x0B);
    const bool binary = b & 0x04, h24 = b & 0x02;
    ULONG hour = (ULONG)f.Hour;
    UCHAR hour_reg = to_rtc(hour, binary);
    if (!h24) hour_reg = (UCHAR)(to_rtc(hour % 12 ? hour % 12 : 12, binary) | (hour >= 12 ? 0x80 : 0));
    cmos_write(0x0B, (UCHAR)(b | 0x80));
    cmos_write(0x7F, to_rtc((ULONG)f.Year / 100, binary));
    cmos_write(0x00, to_rtc((ULONG)f.Second, binary));
    cmos_write(0x02, to_rtc((ULONG)f.Minute, binary));
    cmos_write(0x04, hour_reg);
    cmos_write(0x06, to_rtc((ULONG)f.Weekday + 1, binary));
    cmos_write(0x07, to_rtc((ULONG)f.Day, binary));
    cmos_write(0x08, to_rtc((ULONG)f.Month, binary));
    cmos_write(0x09, to_rtc((ULONG)f.Year % 100, binary));
    cmos_write(0x0B, b & 0x7F);
}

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

// The timers' expiration pass runs on the tick after the one a timer fell
// due on, and then also takes the timers due by the new tick: measured on
// the Complex 4627 kernel under Xermu, a timer set just after a tick for
// 1, 2, 20 or 21 ms fires 2, 3, 21 or 22 ticks later, and one due at 21 ms
// fires with one due at 20 ms on tick 21.
void clock_isr() {
    const ULONGLONG last_tick = read(KeInterruptTime);
    advance(KeInterruptTime, CLOCK_TIME_INCREMENT);
    advance(KeSystemTime, CLOCK_TIME_INCREMENT);
    KeTickCount = KeTickCount + 1;
    if ((KeTickCount & 0x3FF) == 0) pm_timer_64();   // keep the wrap count current
    xk_quantum_tick();
    if (g_next_due <= last_tick) KeInsertQueueDpc(&g_timer_dpc, nullptr, nullptr);
}

// DISPATCH_LEVEL.
void XBOXAPI timer_expiration(KDPC*, void*, void*, void*) {
    ULONGLONG now = read(KeInterruptTime);
    ULONG flags = xk_save_flags_cli();
    while (!list_empty(&g_timer_list)) {
        KTIMER* t = XK_CONTAINING(g_timer_list.Flink, KTIMER, TimerListEntry);
        if (t->DueTime.QuadPart > now) break;
        list_remove(&t->TimerListEntry);
        t->Header.Inserted = 0;
        update_next_due();
        xk_restore_flags(flags);

        t->Header.SignalState = 1;
        xk_wait_test(&t->Header, 0);
        KDPC* dpc = t->Dpc;
        if (t->Period > 0) {
            LARGE_INTEGER rel;
            rel.QuadPart = -(LONGLONG)t->Period * CLOCK_TIME_INCREMENT;
            xk_insert_timer(t, rel, t->Period);
        }
        if (dpc) KeInsertQueueDpc(dpc, (void*)(ULONG)now, (void*)(ULONG)(now >> 32));
        flags = xk_save_flags_cli();
    }
    xk_restore_flags(flags);
}

}  // namespace

bool xk_insert_timer(KTIMER* t, LARGE_INTEGER due, LONG period) {
    ULONGLONG now = read(KeInterruptTime);
    ULONGLONG at;
    if (due.QuadPart < 0) {
        at = now + (ULONGLONG)(-due.QuadPart);
    } else {
        ULONGLONG sys = read(KeSystemTime);
        at = (ULONGLONG)due.QuadPart > sys ? now + ((ULONGLONG)due.QuadPart - sys) : now;
    }
    t->DueTime.QuadPart = at;
    t->Period = period;
    t->Header.SignalState = 0;
    t->Header.Inserted = 1;
    ULONG flags = xk_save_flags_cli();
    LIST_ENTRY* e = g_timer_list.Flink;
    while (e != &g_timer_list && XK_CONTAINING(e, KTIMER, TimerListEntry)->DueTime.QuadPart <= at) e = e->Flink;
    list_insert_tail(e, &t->TimerListEntry);   // before e
    update_next_due();
    xk_restore_flags(flags);
    return at > now;
}

void xk_remove_timer(KTIMER* t) {
    ULONG flags = xk_save_flags_cli();
    if (t->Header.Inserted) {
        list_remove(&t->TimerListEntry);
        t->Header.Inserted = 0;
        update_next_due();
    }
    xk_restore_flags(flags);
}

void xk_clock_init() {
    ULONGLONG now = rtc_now();
    KeSystemTime.High2Time = (LONG)(now >> 32);
    KeSystemTime.LowTime = (ULONG)now;
    KeSystemTime.High1Time = (LONG)(now >> 32);
    g_pm_last = inl(ACPI_PM_TIMER);
    KeInitializeDpc(&g_timer_dpc, reinterpret_cast<void*>(timer_expiration), nullptr);
    xk_set_irq_handler(0, clock_isr, CLOCK_LEVEL);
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

// NtSetSystemTime(SystemTime, PreviousTime): the new time goes to the system
// clock and the CMOS RTC.  A null SystemTime only returns the current time.
// Timers already set keep their interrupt-time due times (absolute timers
// are not moved).
extern "C" NTSTATUS XBOXAPI NtSetSystemTime(LARGE_INTEGER* system_time, LARGE_INTEGER* previous_time) {
    // HighPart above 0x20000000 (or negative): refused, nothing changes (nboxkrnl).
    if (system_time && (system_time->u.HighPart < 0 || system_time->u.HighPart > 0x20000000))
        return X_STATUS_INVALID_PARAMETER;
    ULONG flags = xk_save_flags_cli();
    const ULONGLONG previous = read(KeSystemTime);
    if (system_time) {
        const ULONGLONG now = (ULONGLONG)system_time->QuadPart;
        KeSystemTime.High2Time = (LONG)(now >> 32);
        KeSystemTime.LowTime = (ULONG)now;
        KeSystemTime.High1Time = (LONG)(now >> 32);
    }
    xk_restore_flags(flags);
    if (system_time) {
        rtc_set((ULONGLONG)system_time->QuadPart);
        cmos_set_valid();
    }
    if (previous_time) previous_time->QuadPart = (LONGLONG)previous;
    return X_STATUS_SUCCESS;
}
XK_EXPORT(NtSetSystemTime);

// Polls the 32-bit PM timer with interrupts left as they are (the clock
// keeps ticking through a stall, as on a console: the Xbox kernel test suite
// sees KeTickCount advance by about 20 over a 20 ms stall).
extern "C" VOID XBOXAPI KeStallExecutionProcessor(ULONG microseconds) {
    // 3.375 ticks per microsecond = 27 / 8.
    ULONGLONG left = (((ULONGLONG)microseconds * 27) >> 3) + 1;
    ULONG prev = inl(ACPI_PM_TIMER);
    for (;;) {
        const ULONG now = inl(ACPI_PM_TIMER);
        const ULONG delta = now - prev;   // wraps with the counter
        prev = now;
        if (delta >= left) break;
        left -= delta;
    }
}
XK_EXPORT(KeStallExecutionProcessor);

extern "C" VOID XBOXAPI KeInitializeTimerEx(KTIMER* timer, ULONG type) {
    // A timer initialized again while it is queued leaves the queue first:
    // otherwise the queue keeps pointing at an entry that no longer points
    // back, and the next insertion walks it for ever.  (The original kernel
    // does not unlink it; the Xbox kernel test suite's KeSetTimer test, PR
    // 112, re-initializes a pending timer and passes on a console.)  Only an
    // entry found in the queue is unlinked: the memory may be anything.
    {
        ULONG flags = xk_save_flags_cli();
        for (LIST_ENTRY* e = g_timer_list.Flink; e != &g_timer_list; e = e->Flink) {
            if (e == &timer->TimerListEntry) {
                list_remove(e);
                update_next_due();
                break;
            }
        }
        xk_restore_flags(flags);
    }
    timer->Header.Type = (UCHAR)(xboxkrnl::object_type::TIMER_NOTIFICATION + type);
    timer->Header.Inserted = 0;
    timer->Header.Size = sizeof(KTIMER) / 4;
    timer->Header.SignalState = 0;
    list_init(&timer->Header.WaitListHead);
    timer->DueTime.QuadPart = 0;   // Absolute, TimerListEntry, Dpc stay (the retail kernel, kernel test suite)
    timer->Period = 0;
}
XK_EXPORT(KeInitializeTimerEx);

extern "C" BOOLEAN XBOXAPI KeCancelTimer(KTIMER* timer) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    BOOLEAN was = timer->Header.Inserted;
    xk_remove_timer(timer);
    xk_lower_irql(old);
    return was;
}
XK_EXPORT(KeCancelTimer);

// DueTime: negative = relative (100 ns), positive = absolute system time.
// Period in milliseconds.  An already due timer is signaled at once.
extern "C" BOOLEAN XBOXAPI KeSetTimerEx(KTIMER* timer, LARGE_INTEGER due_time, LONG period, KDPC* dpc) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    BOOLEAN was = timer->Header.Inserted;
    xk_remove_timer(timer);
    timer->Dpc = dpc;
    if (!xk_insert_timer(timer, due_time, period)) KeInsertQueueDpc(&g_timer_dpc, nullptr, nullptr);
    xk_lower_irql(old);
    return was;
}
XK_EXPORT(KeSetTimerEx);

extern "C" BOOLEAN XBOXAPI KeSetTimer(KTIMER* timer, LARGE_INTEGER due_time, KDPC* dpc) {
    return KeSetTimerEx(timer, due_time, 0, dpc);
}
XK_EXPORT(KeSetTimer);
