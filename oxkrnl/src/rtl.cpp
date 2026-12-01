// SPDX-License-Identifier: GPL-2.0-or-later
//
// Run-time library: interlocked operations, critical sections, memory and
// string helpers, status to Win32 error mapping.
#include "ke.h"

// ---- Interlocked (fastcall) --------------------------------------------------------

extern "C" LONG FASTCALL InterlockedCompareExchange(volatile LONG* d, LONG exchange, LONG comparand) {
    __atomic_compare_exchange_n(d, &comparand, exchange, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return comparand;
}
XK_EXPORT(InterlockedCompareExchange);

extern "C" LONG FASTCALL InterlockedIncrement(volatile LONG* a) { return __atomic_add_fetch(a, 1, __ATOMIC_SEQ_CST); }
XK_EXPORT(InterlockedIncrement);

extern "C" LONG FASTCALL InterlockedDecrement(volatile LONG* a) { return __atomic_sub_fetch(a, 1, __ATOMIC_SEQ_CST); }
XK_EXPORT(InterlockedDecrement);

extern "C" LONG FASTCALL InterlockedExchange(volatile LONG* d, LONG v) { return __atomic_exchange_n(d, v, __ATOMIC_SEQ_CST); }
XK_EXPORT(InterlockedExchange);

extern "C" LONG FASTCALL InterlockedExchangeAdd(volatile LONG* a, LONG v) {
    return __atomic_fetch_add(a, v, __ATOMIC_SEQ_CST);
}
XK_EXPORT(InterlockedExchangeAdd);

// SLIST_HEADER: {Next, Depth (16), Sequence (16)} as one 64-bit value.
struct SLIST_ENTRY {
    SLIST_ENTRY* Next;
};
struct SLIST_HEADER {
    SLIST_ENTRY* Next;
    USHORT Depth;
    USHORT Sequence;
};

extern "C" SLIST_ENTRY* FASTCALL InterlockedPushEntrySList(SLIST_HEADER* head, SLIST_ENTRY* entry) {
    ULONG flags = xk_save_flags_cli();   // one processor: no CMPXCHG8B loop needed
    SLIST_ENTRY* first = head->Next;
    entry->Next = first;
    head->Next = entry;
    ++head->Depth;
    ++head->Sequence;
    xk_restore_flags(flags);
    return first;
}
XK_EXPORT(InterlockedPushEntrySList);

extern "C" SLIST_ENTRY* FASTCALL InterlockedPopEntrySList(SLIST_HEADER* head) {
    ULONG flags = xk_save_flags_cli();
    SLIST_ENTRY* first = head->Next;
    if (first) {
        head->Next = first->Next;
        --head->Depth;
        ++head->Sequence;
    }
    xk_restore_flags(flags);
    return first;
}
XK_EXPORT(InterlockedPopEntrySList);

extern "C" SLIST_ENTRY* FASTCALL InterlockedFlushSList(SLIST_HEADER* head) {
    ULONG flags = xk_save_flags_cli();
    SLIST_ENTRY* first = head->Next;
    head->Next = nullptr;
    head->Depth = 0;
    xk_restore_flags(flags);
    return first;
}
XK_EXPORT(InterlockedFlushSList);

// ---- Critical sections ----------------------------------------------------------------
// The event is a synchronization KEVENT in place; LockCount starts at -1.

struct RTL_CRITICAL_SECTION {
    KEVENT Event;          // 0x00
    LONG LockCount;        // 0x10
    LONG RecursionCount;   // 0x14
    XkThread* OwningThread;   // 0x18
};
static_assert(sizeof(RTL_CRITICAL_SECTION) == 0x1C);

extern "C" VOID XBOXAPI RtlInitializeCriticalSection(RTL_CRITICAL_SECTION* cs) {
    KeInitializeEvent(&cs->Event, xboxkrnl::object_type::EVENT_SYNCHRONIZATION, 0);
    cs->LockCount = -1;
    cs->RecursionCount = 0;
    cs->OwningThread = nullptr;
}
XK_EXPORT(RtlInitializeCriticalSection);

extern "C" VOID XBOXAPI RtlEnterCriticalSection(RTL_CRITICAL_SECTION* cs) {
    XkThread* t = xk_thread();
    if (__atomic_add_fetch(&cs->LockCount, 1, __ATOMIC_SEQ_CST) != 0) {
        if (cs->OwningThread == t) {
            ++cs->RecursionCount;
            return;
        }
        KeWaitForSingleObject(&cs->Event, 7 /* WrExecutive */, 0, 0, nullptr);
    }
    cs->OwningThread = t;
    cs->RecursionCount = 1;
}
XK_EXPORT(RtlEnterCriticalSection);

extern "C" BOOLEAN XBOXAPI RtlTryEnterCriticalSection(RTL_CRITICAL_SECTION* cs) {
    XkThread* t = xk_thread();
    LONG expected = -1;
    if (__atomic_compare_exchange_n(&cs->LockCount, &expected, 0, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        cs->OwningThread = t;
        cs->RecursionCount = 1;
        return 1;
    }
    if (cs->OwningThread == t) {
        __atomic_add_fetch(&cs->LockCount, 1, __ATOMIC_SEQ_CST);
        ++cs->RecursionCount;
        return 1;
    }
    return 0;
}
XK_EXPORT(RtlTryEnterCriticalSection);

extern "C" VOID XBOXAPI RtlLeaveCriticalSection(RTL_CRITICAL_SECTION* cs) {
    if (--cs->RecursionCount != 0) {
        __atomic_sub_fetch(&cs->LockCount, 1, __ATOMIC_SEQ_CST);
        return;
    }
    cs->OwningThread = nullptr;
    if (__atomic_sub_fetch(&cs->LockCount, 1, __ATOMIC_SEQ_CST) >= 0) KeSetEvent(&cs->Event, 0, 0);
}
XK_EXPORT(RtlLeaveCriticalSection);

extern "C" VOID XBOXAPI KeEnterCriticalRegion() { --xk_thread()->KernelApcDisable; }
XK_EXPORT(KeEnterCriticalRegion);

extern "C" VOID XBOXAPI KeLeaveCriticalRegion() {
    XkThread* t = xk_thread();
    if (++t->KernelApcDisable == 0 && t->ApcState.KernelApcPending) {
        KIRQL old = xk_raise_irql(APC_LEVEL);
        xk_lower_irql(old);   // delivers them
    }
}
XK_EXPORT(KeLeaveCriticalRegion);

extern "C" VOID XBOXAPI RtlEnterCriticalSectionAndRegion(RTL_CRITICAL_SECTION* cs) {
    KeEnterCriticalRegion();
    RtlEnterCriticalSection(cs);
}
XK_EXPORT(RtlEnterCriticalSectionAndRegion);

// Leaves the critical region only when the section is released: entered
// twice and left once, KernelApcDisable stays 2 below where it was, and the
// final leave raises it by one only (an NTSC console's result, recorded by
// the Xbox kernel test suite; the caller then leaves the remaining region).
extern "C" VOID XBOXAPI RtlLeaveCriticalSectionAndRegion(RTL_CRITICAL_SECTION* cs) {
    const bool releases = cs->RecursionCount == 1;
    RtlLeaveCriticalSection(cs);
    if (releases) KeLeaveCriticalRegion();
}
XK_EXPORT(RtlLeaveCriticalSectionAndRegion);

// ---- Memory ---------------------------------------------------------------------------

extern "C" VOID XBOXAPI RtlZeroMemory(void* d, ULONG n) { memset(d, 0, n); }
XK_EXPORT(RtlZeroMemory);
extern "C" VOID XBOXAPI RtlFillMemory(void* d, ULONG n, UCHAR v) { memset(d, v, n); }
XK_EXPORT(RtlFillMemory);
extern "C" VOID XBOXAPI RtlMoveMemory(void* d, const void* s, ULONG n) { memmove(d, s, n); }
XK_EXPORT(RtlMoveMemory);

extern "C" ULONG XBOXAPI RtlCompareMemory(const void* a, const void* b, ULONG n) {
    auto* x = static_cast<const UCHAR*>(a);
    auto* y = static_cast<const UCHAR*>(b);
    ULONG i = 0;
    while (i < n && x[i] == y[i]) ++i;
    return i;
}
XK_EXPORT(RtlCompareMemory);

// Bytes, from the start, that hold `pattern` (whole ULONGs only).
extern "C" ULONG XBOXAPI RtlCompareMemoryUlong(const void* source, ULONG length, ULONG pattern) {
    auto* p = static_cast<const ULONG*>(source);
    ULONG n = 0;
    while (n + 4 <= length && p[n / 4] == pattern) n += 4;
    return n;
}
XK_EXPORT(RtlCompareMemoryUlong);

extern "C" VOID XBOXAPI RtlFillMemoryUlong(void* d, ULONG length, ULONG pattern) {
    auto* p = static_cast<ULONG*>(d);
    for (ULONG i = 0; i < length / 4; ++i) p[i] = pattern;
}
XK_EXPORT(RtlFillMemoryUlong);

// ---- Strings ----------------------------------------------------------------------------

struct UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    WCHAR* Buffer;
};

extern "C" VOID XBOXAPI RtlInitAnsiString(ANSI_STRING* s, const CHAR* source) {
    s->Buffer = const_cast<CHAR*>(source);
    if (source) {
        ULONG n = strlen(source);
        if (n > 0xFFFE) n = 0xFFFE;
        s->Length = (USHORT)n;
        s->MaximumLength = (USHORT)(n + 1);
    } else {
        s->Length = s->MaximumLength = 0;
    }
}
XK_EXPORT(RtlInitAnsiString);

extern "C" VOID XBOXAPI RtlInitUnicodeString(UNICODE_STRING* s, const WCHAR* source) {
    s->Buffer = const_cast<WCHAR*>(source);
    ULONG n = 0;
    if (source)
        while (source[n]) ++n;
    if (n > 0x7FFE) n = 0x7FFE;
    s->Length = (USHORT)(n * 2);
    s->MaximumLength = source ? (USHORT)(n * 2 + 2) : 0;
}
XK_EXPORT(RtlInitUnicodeString);

// Latin-1 (the Xbox's ANSI code page), as an NTSC console's RtlUpperChar
// gives for all 256 inputs (recorded by the Xbox kernel test suite): a-z and
// U+00E0-U+00FE less U+00F7 move down by 32; U+00FF, whose capital is not in
// Latin-1, becomes '?'.
static CHAR upper(CHAR ch) {
    const UCHAR c = (UCHAR)ch;
    if ((c >= 'a' && c <= 'z') || (c >= 0xE0 && c <= 0xFE && c != 0xF7)) return (CHAR)(c - 32);
    if (c == 0xFF) return '?';
    return ch;
}

extern "C" BOOLEAN XBOXAPI RtlEqualString(const ANSI_STRING* a, const ANSI_STRING* b, BOOLEAN case_insensitive) {
    if (a->Length != b->Length) return 0;
    for (USHORT i = 0; i < a->Length; ++i) {
        CHAR x = a->Buffer[i], y = b->Buffer[i];
        if (case_insensitive) {
            x = upper(x);
            y = upper(y);
        }
        if (x != y) return 0;
    }
    return 1;
}
XK_EXPORT(RtlEqualString);

extern "C" VOID XBOXAPI RtlCopyString(ANSI_STRING* d, const ANSI_STRING* s) {
    if (!s) {
        d->Length = 0;
        return;
    }
    USHORT n = s->Length < d->MaximumLength ? s->Length : d->MaximumLength;
    memcpy(d->Buffer, s->Buffer, n);
    d->Length = n;
}
XK_EXPORT(RtlCopyString);

extern "C" CHAR XBOXAPI RtlUpperChar(CHAR c) { return upper(c); }
XK_EXPORT(RtlUpperChar);

// ---- Status to Win32 error ---------------------------------------------------------------

extern "C" ULONG XBOXAPI RtlNtStatusToDosError(NTSTATUS status) {
    struct Map {
        ULONG status, error;
    };
    static const Map map[] = {
        {0x00000000, 0},    {0x00000102, 258},  {0x00000103, 997},  {0x80000005, 234},  {0x80000006, 18},
        {0x8000001A, 259},  {0xC0000001, 31},   {0xC0000002, 1},    {0xC0000003, 87},   {0xC0000004, 24},
        {0xC0000005, 998},  {0xC0000008, 6},    {0xC000000D, 87},   {0xC000000E, 55},   {0xC000000F, 2},
        {0xC0000010, 1},    {0xC0000011, 38},   {0xC0000017, 8},    {0xC0000018, 487},  {0xC0000022, 5},
        {0xC0000023, 122},  {0xC0000024, 6},    {0xC0000033, 123},  {0xC0000034, 2},    {0xC0000035, 183},
        {0xC000003A, 3},    {0xC0000046, 288},  {0xC0000047, 298},  {0xC000007F, 112},  {0xC000009A, 1450},
        {0xC000009F, 487},  {0xC00000A2, 19},   {0xC00000BA, 5},    {0xC00000BB, 50},   {0xC0000101, 145},
        {0xC0000103, 267},  {0xC0000185, 1117},
    };
    if (((ULONG)status & 0xFFFF0000) == 0xC0070000 || ((ULONG)status & 0xFFFF0000) == 0x80070000)
        return (ULONG)status & 0xFFFF;   // a Win32 error in an NTSTATUS
    for (const Map& m : map)
        if (m.status == (ULONG)status) return m.error;
    return 317;   // ERROR_MR_MID_NOT_FOUND
}
XK_EXPORT(RtlNtStatusToDosError);
