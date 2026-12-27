// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// Rtl string and integer helpers: appending, comparing, copying and case
// mapping counted strings, number <-> text conversion, ANSI <-> Unicode
// conversion, 64-bit helpers, byte swaps, call-stack capture and the
// formatted-print exports.
//
// The Xbox's ANSI code page is Latin-1: a character widens to the WCHAR of
// the same value, and a WCHAR above 0xFF narrows to '?'.  Unicode case
// mapping follows the retail kernel's table (include/xboxkrnl/unicode_case.hpp;
// U+00FF upcases to U+0178, which narrows to '?').  The tables of
// RtlUpperChar/RtlLowerChar for all 256 inputs, as the Xbox kernel test suite
// recorded them on an NTSC console, agree with it.  The rest follows NT's documented
// behaviour; where the suite records a console's result, it is noted.

#include "ex.h"
#include "rtl.h"
#include <xboxkrnl/unicode_case.hpp>
#include <stdarg.h>
#include <string.h>


namespace {

template <unsigned N>
WCHAR case_map(const xboxkrnl::unicode_case::Run (&runs)[N], WCHAR c) {
    unsigned lo = 0, hi = N;   // the first run after c
    while (lo < hi) {
        const unsigned mid = (lo + hi) / 2;
        if (runs[mid].first <= c) lo = mid + 1; else hi = mid;
    }
    if (!lo) return c;
    const xboxkrnl::unicode_case::Run& r = runs[lo - 1];
    const unsigned off = c - r.first;
    return off <= r.span && !(off & r.skip) ? (WCHAR)(c + r.delta) : c;
}

WCHAR upcase_w(WCHAR c) { return case_map(xboxkrnl::unicode_case::UPCASE, c); }
WCHAR downcase_w(WCHAR c) { return case_map(xboxkrnl::unicode_case::DOWNCASE, c); }

CHAR narrow(WCHAR c) { return c <= 0xFF ? (CHAR)c : '?'; }

ULONG wcs_len(const WCHAR* s) {
    ULONG n = 0;
    while (s[n]) ++n;
    return n;
}

// The digits of an unsigned number in base 2, 8, 10 or 16 (upper case),
// most significant first; returns their count.
ULONG to_digits(ULONG value, ULONG base, CHAR out[33]) {
    CHAR tmp[33];
    ULONG n = 0;
    do {
        const ULONG d = value % base;
        tmp[n++] = (CHAR)(d < 10 ? '0' + d : 'A' + d - 10);
        value /= base;
    } while (value);
    for (ULONG i = 0; i < n; ++i) out[i] = tmp[n - 1 - i];
    return n;
}

// Text to number, as RtlCharToInteger: leading white space, a sign, then
// with base 0 an optional 0x / 0o / 0b prefix (else decimal); digits up to
// the first that is not valid in the base.
template <class C>
NTSTATUS to_integer(const C* s, ULONG count, ULONG base, PULONG value) {
    ULONG i = 0;
    while (i < count && s[i] && (ULONG)s[i] <= ' ') ++i;
    bool negative = false;
    if (i < count && (s[i] == '-' || s[i] == '+')) negative = s[i++] == '-';
    if (base == 0) {
        base = 10;
        if (i + 1 < count && s[i] == '0') {
            const C c = s[i + 1];
            if (c == 'x') base = 16;
            else if (c == 'o') base = 8;
            else if (c == 'b') base = 2;
            if (base != 10) i += 2;
        }
    } else if (base != 2 && base != 8 && base != 10 && base != 16) {
        return STATUS_INVALID_PARAMETER;
    }
    ULONG result = 0;
    for (; i < count && s[i]; ++i) {
        const ULONG c = (ULONG)s[i];
        ULONG d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else break;
        if (d >= base) break;
        result = result * base + d;
    }
    *value = negative ? (ULONG)-(LONG)result : result;
    return STATUS_SUCCESS;
}

}  // namespace

extern "C" {

// ---- Appending, copying, comparing ------------------------------------------------------

NTSTATUS XBOXAPI RtlAppendStringToString(PSTRING Destination, PSTRING Source) {
    const USHORT n = Source->Length;
    if (n) {
        if ((ULONG)Destination->Length + n > Destination->MaximumLength) return STATUS_BUFFER_TOO_SMALL;
        memmove(Destination->Buffer + Destination->Length, Source->Buffer, n);
        Destination->Length += n;
    }
    return STATUS_SUCCESS;
}
XK_EXPORT(RtlAppendStringToString);

// The Unicode appends add a terminating 0 when it fits.
static NTSTATUS append_unicode(PUNICODE_STRING d, const WCHAR* s, ULONG bytes) {
    if (bytes) {
        if ((ULONG)d->Length + bytes > d->MaximumLength) return STATUS_BUFFER_TOO_SMALL;
        memmove((UCHAR*)d->Buffer + d->Length, s, bytes);
        d->Length += (USHORT)bytes;
        if (d->Length + sizeof(WCHAR) <= d->MaximumLength) d->Buffer[d->Length / sizeof(WCHAR)] = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS XBOXAPI RtlAppendUnicodeStringToString(PUNICODE_STRING Destination, PUNICODE_STRING Source) {
    return append_unicode(Destination, Source->Buffer, Source->Length);
}
XK_EXPORT(RtlAppendUnicodeStringToString);

NTSTATUS XBOXAPI RtlAppendUnicodeToString(PUNICODE_STRING Destination, WCHAR* Source) {
    return Source ? append_unicode(Destination, Source, wcs_len(Source) * sizeof(WCHAR)) : STATUS_SUCCESS;
}
XK_EXPORT(RtlAppendUnicodeToString);

VOID XBOXAPI RtlCopyUnicodeString(PUNICODE_STRING Destination, PUNICODE_STRING Source) {
    if (!Source) {
        Destination->Length = 0;
        return;
    }
    const USHORT n = Source->Length < Destination->MaximumLength ? Source->Length : Destination->MaximumLength;
    memmove(Destination->Buffer, Source->Buffer, n);
    Destination->Length = n;
    if (n + sizeof(WCHAR) <= Destination->MaximumLength) Destination->Buffer[n / sizeof(WCHAR)] = 0;
}
XK_EXPORT(RtlCopyUnicodeString);

BOOLEAN XBOXAPI RtlCreateUnicodeString(PUNICODE_STRING Destination, WCHAR* Source) {
    // Up to Length 0xFFFE succeeds, MaximumLength then wrapping to 0 (retail
    // kernel); what it does with longer sources is untested, here FALSE.
    const ULONG bytes = (wcs_len(Source) + 1) * sizeof(WCHAR);
    if (bytes > 0x10000) return FALSE;
    Destination->Buffer = (WCHAR*)ExAllocatePoolWithTag(bytes, 'grtS');
    if (!Destination->Buffer) return FALSE;
    memcpy(Destination->Buffer, Source, bytes);
    Destination->MaximumLength = (USHORT)bytes;
    Destination->Length = (USHORT)(bytes - sizeof(WCHAR));
    return TRUE;
}
XK_EXPORT(RtlCreateUnicodeString);

VOID XBOXAPI RtlFreeUnicodeString(PUNICODE_STRING UnicodeString) {
    if (UnicodeString->Buffer) ExFreePool(UnicodeString->Buffer);
    UnicodeString->Buffer = nullptr;
    UnicodeString->Length = UnicodeString->MaximumLength = 0;
}
XK_EXPORT(RtlFreeUnicodeString);

// The difference of the first characters that differ, else of the lengths
// (in bytes for Unicode strings), as the suite's console results show.
LONG XBOXAPI RtlCompareString(PSTRING String1, PSTRING String2, BOOLEAN CaseInSensitive) {
    const USHORT n = String1->Length < String2->Length ? String1->Length : String2->Length;
    for (USHORT i = 0; i < n; ++i) {
        UCHAR a = (UCHAR)String1->Buffer[i], b = (UCHAR)String2->Buffer[i];
        if (CaseInSensitive) {
            a = (UCHAR)RtlUpperChar((CHAR)a);
            b = (UCHAR)RtlUpperChar((CHAR)b);
        }
        if (a != b) return (LONG)a - (LONG)b;
    }
    return (LONG)String1->Length - (LONG)String2->Length;
}
XK_EXPORT(RtlCompareString);

LONG XBOXAPI RtlCompareUnicodeString(PUNICODE_STRING String1, PUNICODE_STRING String2, BOOLEAN CaseInSensitive) {
    const USHORT n = (String1->Length < String2->Length ? String1->Length : String2->Length) / sizeof(WCHAR);
    for (USHORT i = 0; i < n; ++i) {
        WCHAR a = String1->Buffer[i], b = String2->Buffer[i];
        if (CaseInSensitive) {
            a = upcase_w(a);
            b = upcase_w(b);
        }
        if (a != b) return (LONG)a - (LONG)b;
    }
    return (LONG)String1->Length - (LONG)String2->Length;
}
XK_EXPORT(RtlCompareUnicodeString);

BOOLEAN XBOXAPI RtlEqualUnicodeString(PUNICODE_STRING String1, PUNICODE_STRING String2, BOOLEAN CaseInSensitive) {
    return String1->Length == String2->Length && RtlCompareUnicodeString(String1, String2, CaseInSensitive) == 0;
}
XK_EXPORT(RtlEqualUnicodeString);

// ---- Case mapping -----------------------------------------------------------------------

CHAR XBOXAPI RtlLowerChar(CHAR Character) { return narrow(downcase_w((UCHAR)Character)); }
XK_EXPORT(RtlLowerChar);

WCHAR XBOXAPI RtlDowncaseUnicodeChar(WCHAR SourceCharacter) { return downcase_w(SourceCharacter); }
XK_EXPORT(RtlDowncaseUnicodeChar);

WCHAR XBOXAPI RtlUpcaseUnicodeChar(WCHAR SourceCharacter) { return upcase_w(SourceCharacter); }
XK_EXPORT(RtlUpcaseUnicodeChar);

VOID XBOXAPI RtlUpperString(PSTRING Destination, PSTRING Source) {
    const USHORT n = Source->Length < Destination->MaximumLength ? Source->Length : Destination->MaximumLength;
    for (USHORT i = 0; i < n; ++i) Destination->Buffer[i] = RtlUpperChar(Source->Buffer[i]);
    Destination->Length = n;
}
XK_EXPORT(RtlUpperString);

static NTSTATUS map_unicode_string(PUNICODE_STRING d, PUNICODE_STRING s, BOOLEAN allocate, WCHAR (*map)(WCHAR)) {
    if (allocate) {
        d->MaximumLength = s->Length;
        d->Buffer = (WCHAR*)ExAllocatePoolWithTag(s->Length ? s->Length : 1, 'grtS');
        if (!d->Buffer) return STATUS_NO_MEMORY;
    } else if (s->Length > d->MaximumLength) {
        return STATUS_BUFFER_OVERFLOW;
    }
    for (ULONG i = 0; i < s->Length / sizeof(WCHAR); ++i) d->Buffer[i] = map(s->Buffer[i]);
    d->Length = s->Length;
    return STATUS_SUCCESS;
}

NTSTATUS XBOXAPI RtlUpcaseUnicodeString(PUNICODE_STRING DestinationString, PUNICODE_STRING SourceString,
                                        BOOLEAN AllocateDestinationString) {
    return map_unicode_string(DestinationString, SourceString, AllocateDestinationString, upcase_w);
}
XK_EXPORT(RtlUpcaseUnicodeString);

NTSTATUS XBOXAPI RtlDowncaseUnicodeString(PUNICODE_STRING DestinationString, PUNICODE_STRING SourceString,
                                          BOOLEAN AllocateDestinationString) {
    return map_unicode_string(DestinationString, SourceString, AllocateDestinationString, downcase_w);
}
XK_EXPORT(RtlDowncaseUnicodeString);

// ---- Numbers and text -------------------------------------------------------------------

NTSTATUS XBOXAPI RtlCharToInteger(PCHAR String, ULONG Base, PULONG Value) {
    return to_integer(String, 0xFFFFFFFFu, Base, Value);
}
XK_EXPORT(RtlCharToInteger);

NTSTATUS XBOXAPI RtlUnicodeStringToInteger(PUNICODE_STRING String, ULONG Base, PULONG Value) {
    return to_integer(String->Buffer, String->Length / sizeof(WCHAR), Base, Value);
}
XK_EXPORT(RtlUnicodeStringToInteger);

// Writes the digits, and a terminating 0 when there is room for it.
NTSTATUS XBOXAPI RtlIntegerToChar(ULONG Value, ULONG Base, LONG OutputLength, PCHAR String) {
    if (Base == 0) Base = 10;
    if (Base != 2 && Base != 8 && Base != 10 && Base != 16) return STATUS_INVALID_PARAMETER;
    CHAR digits[33];
    const ULONG n = to_digits(Value, Base, digits);
    const ULONG room = OutputLength < 0 ? (ULONG)-OutputLength : (ULONG)OutputLength;
    if (n > room) return STATUS_BUFFER_OVERFLOW;
    memcpy(String, digits, n);
    if (n < room) String[n] = 0;
    return STATUS_SUCCESS;
}
XK_EXPORT(RtlIntegerToChar);

NTSTATUS XBOXAPI RtlIntegerToUnicodeString(ULONG Value, ULONG Base, PUNICODE_STRING String) {
    if (Base == 0) Base = 10;
    if (Base != 2 && Base != 8 && Base != 10 && Base != 16) return STATUS_INVALID_PARAMETER;
    CHAR digits[33];
    const ULONG n = to_digits(Value, Base, digits);
    String->Length = (USHORT)(n * sizeof(WCHAR));   // also on overflow (retail 4627)
    if ((n + 1) * sizeof(WCHAR) > String->MaximumLength) return STATUS_BUFFER_OVERFLOW;
    for (ULONG i = 0; i < n; ++i) String->Buffer[i] = (WCHAR)(UCHAR)digits[i];
    String->Buffer[n] = 0;
    return STATUS_SUCCESS;
}
XK_EXPORT(RtlIntegerToUnicodeString);

// ---- ANSI <-> Unicode -------------------------------------------------------------------

NTSTATUS XBOXAPI RtlMultiByteToUnicodeN(WCHAR* UnicodeString, ULONG MaxBytesInUnicodeString, PULONG BytesInUnicodeString,
                                        PCHAR MultiByteString, ULONG BytesInMultiByteString) {
    ULONG n = MaxBytesInUnicodeString / sizeof(WCHAR);
    if (n > BytesInMultiByteString) n = BytesInMultiByteString;
    for (ULONG i = 0; i < n; ++i) UnicodeString[i] = (WCHAR)(UCHAR)MultiByteString[i];
    if (BytesInUnicodeString) *BytesInUnicodeString = n * sizeof(WCHAR);
    return STATUS_SUCCESS;
}
XK_EXPORT(RtlMultiByteToUnicodeN);

NTSTATUS XBOXAPI RtlMultiByteToUnicodeSize(PULONG BytesInUnicodeString, PCHAR MultiByteString, ULONG BytesInMultiByteString) {
    (void)MultiByteString;
    *BytesInUnicodeString = BytesInMultiByteString * sizeof(WCHAR);
    return STATUS_SUCCESS;
}
XK_EXPORT(RtlMultiByteToUnicodeSize);

static NTSTATUS unicode_to_ansi(PCHAR d, ULONG max, PULONG written, const WCHAR* s, ULONG bytes, bool upcase) {
    ULONG n = bytes / sizeof(WCHAR);
    if (n > max) n = max;
    for (ULONG i = 0; i < n; ++i) d[i] = narrow(upcase ? upcase_w(s[i]) : s[i]);
    if (written) *written = n;
    return STATUS_SUCCESS;
}

NTSTATUS XBOXAPI RtlUnicodeToMultiByteN(PCHAR MultiByteString, ULONG MaxBytesInMultiByteString, PULONG BytesInMultiByteString,
                                        WCHAR* UnicodeString, ULONG BytesInUnicodeString) {
    return unicode_to_ansi(MultiByteString, MaxBytesInMultiByteString, BytesInMultiByteString, UnicodeString,
                           BytesInUnicodeString, false);
}
XK_EXPORT(RtlUnicodeToMultiByteN);

NTSTATUS XBOXAPI RtlUpcaseUnicodeToMultiByteN(PCHAR MultiByteString, ULONG MaxBytesInMultiByteString, PULONG BytesInMultiByteString,
                                              WCHAR* UnicodeString, ULONG BytesInUnicodeString) {
    return unicode_to_ansi(MultiByteString, MaxBytesInMultiByteString, BytesInMultiByteString, UnicodeString,
                           BytesInUnicodeString, true);
}
XK_EXPORT(RtlUpcaseUnicodeToMultiByteN);

NTSTATUS XBOXAPI RtlUnicodeToMultiByteSize(PULONG BytesInMultiByteString, WCHAR* UnicodeString, ULONG BytesInUnicodeString) {
    (void)UnicodeString;
    *BytesInMultiByteString = BytesInUnicodeString / sizeof(WCHAR);
    return STATUS_SUCCESS;
}
XK_EXPORT(RtlUnicodeToMultiByteSize);

// ---- 64-bit helpers and byte swaps ------------------------------------------------------

LARGE_INTEGER XBOXAPI RtlExtendedIntegerMultiply(LARGE_INTEGER Multiplicand, LONG Multiplier) {
    LARGE_INTEGER r;
    r.QuadPart = Multiplicand.QuadPart * Multiplier;
    return r;
}
XK_EXPORT(RtlExtendedIntegerMultiply);

LARGE_INTEGER XBOXAPI RtlExtendedLargeIntegerDivide(LARGE_INTEGER Dividend, ULONG Divisor, PULONG Remainder) {
    const ULONGLONG n = (ULONGLONG)Dividend.QuadPart;
    LARGE_INTEGER q;
    q.QuadPart = (LONGLONG)(n / Divisor);
    if (Remainder) *Remainder = (ULONG)(n % Divisor);
    return q;
}
XK_EXPORT(RtlExtendedLargeIntegerDivide);

ULONG FASTCALL RtlUlongByteSwap(ULONG Source) { return __builtin_bswap32(Source); }
XK_EXPORT(RtlUlongByteSwap);

USHORT FASTCALL RtlUshortByteSwap(USHORT Source) { return __builtin_bswap16(Source); }
XK_EXPORT(RtlUshortByteSwap);

// ---- Call stacks ------------------------------------------------------------------------

ULONG XBOXAPI RtlWalkFrameChain(PVOID* Callers, ULONG Count, ULONG Flags);

// Callers[i] is the return address i + 1 frames up: the walk's first entry
// is the return into this function, its second the return into the caller.
__attribute__((noinline)) USHORT XBOXAPI RtlCaptureStackBackTrace(ULONG FramesToSkip, ULONG FramesToCapture, PVOID* BackTrace,
                                                                   PULONG BackTraceHash) {
    PVOID frames[64];
    if (FramesToSkip + FramesToCapture + 1 > 64) return 0;
    const ULONG got = RtlWalkFrameChain(frames, FramesToSkip + FramesToCapture + 1, 0);
    ULONG n = 0, hash = 0;
    for (ULONG i = FramesToSkip + 1; i < got && n < FramesToCapture; ++i, ++n) {
        BackTrace[n] = frames[i];
        hash += (ULONG)frames[i];
    }
    if (BackTraceHash) *BackTraceHash = hash;
    return (USHORT)n;
}
XK_EXPORT(RtlCaptureStackBackTrace);

// The caller's return address and its caller's.
__attribute__((noinline)) VOID XBOXAPI RtlGetCallersAddress(PVOID* CallersAddress, PVOID* CallersCaller) {
    PVOID frames[4] = {};
    const ULONG got = RtlWalkFrameChain(frames, 4, 0);
    *CallersAddress = got > 2 ? frames[2] : nullptr;
    *CallersCaller = got > 3 ? frames[3] : nullptr;
}
XK_EXPORT(RtlGetCallersAddress);

// ---- Formatted output and assertions ----------------------------------------------------

// The v-forms take a va_list after the format; the export table declares
// them like the variadic forms (cdecl, so the caller pops either way).
int __cdecl RtlVsnprintf(char* Buffer, size_t Count, const char* Format, ...) {
    va_list ap;
    va_start(ap, Format);
    va_list args = va_arg(ap, va_list);
    va_end(ap);
    return xk_vsnprintf_truncating(Buffer, Count, Format, args);
}
XK_EXPORT(RtlVsnprintf);

int __cdecl RtlVsprintf(char* Buffer, const char* Format, ...) {
    va_list ap;
    va_start(ap, Format);
    va_list args = va_arg(ap, va_list);
    va_end(ap);
    return xk_vsnprintf(Buffer, 0x7FFFFFFF, Format, args);
}
XK_EXPORT(RtlVsprintf);

int __cdecl RtlSnprintf(char* Buffer, size_t Count, const char* Format, ...) {
    va_list ap;
    va_start(ap, Format);
    const int n = xk_vsnprintf_truncating(Buffer, Count, Format, ap);
    va_end(ap);
    return n;
}
XK_EXPORT(RtlSnprintf);

int __cdecl RtlSprintf(char* Buffer, const char* Format, ...) {
    va_list ap;
    va_start(ap, Format);
    const int n = xk_vsnprintf(Buffer, 0x7FFFFFFF, Format, ap);
    va_end(ap);
    return n;
}
XK_EXPORT(RtlSprintf);

// Reports the failed assertion on the debug output and continues (no
// debugger to break into).
VOID XBOXAPI RtlAssert(PVOID FailedAssertion, PVOID FileName, ULONG LineNumber, PCHAR Message) {
    xk_printf("\n*** Assertion failed: %s%s\n***   Source File: %s, line %u\n\n", Message ? Message : "",
              FailedAssertion ? (const char*)FailedAssertion : "", FileName ? (const char*)FileName : "", LineNumber);
}
XK_EXPORT(RtlAssert);

VOID XBOXAPI RtlRip(PVOID ApiName, PVOID Expression, PVOID Message) {
    xk_printf("RIP: %s %s %s\n", ApiName ? (const char*)ApiName : "", Expression ? (const char*)Expression : "",
              Message ? (const char*)Message : "");
}
XK_EXPORT(RtlRip);

}  // extern "C"
