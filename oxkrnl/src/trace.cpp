// SPDX-License-Identifier: GPL-2.0-or-later
//
// Export call trace: with XK_BOOT_TRACE in the boot information the XBE
// loader points each function thunk at a trampoline here instead of at the
// export, and every call the title makes is logged with its caller and
// arguments, and its result for the functions that return one:
//
//     [trace] 190 NtCreateFile(0012fd00 00100080 0012fd08 0012fd10 ...) "\??\D:\x.dat" <- 0001a2b3
//     [trace]     NtCreateFile -> c0000034
//
// The first TRACE_FIRST calls of each export are logged (all of them with
// XK_BOOT_TRACE_ALL) and every failure (an NTSTATUS error).
// A debugging aid for comparing title boots with the HLE's
// XERMU_HLE_TRACE; it costs nothing when off.
#include "kernel.h"
#include "ke.h"
#include "exports.h"

extern "C" void xk_trace_entry();
extern "C" void xk_trace_return();

namespace {

constexpr ULONG XK_EXPORT_COUNT = 378;   // the highest ordinal

enum Ret : UCHAR { R_VOID, R_VALUE, R_NTSTATUS, R_DATA };
struct Info {
    UCHAR conv;    // xk_abi::Conv
    UCHAR ret;     // Ret
    USHORT bytes;  // stack argument bytes
};

constexpr ULONG TRACE_FIRST = 24;
constexpr ULONG FAIL_LIMIT = 64;
bool g_all;
bool g_enabled;

// pushl $ordinal (68 imm32); jmp rel32 (E9 rel32)
struct alignas(16) Tramp {
    UCHAR code[16];
};

// The return addresses a thread's traced calls replaced (innermost last).
struct Pending {
    ULONG slot;     // where the return address was (the caller's ESP at the call)
    ULONG ret;      // the caller's return address
    USHORT ordinal;
    USHORT pop;     // bytes the callee pops besides the return address
};
struct Shadow {
    void* thread;
    ULONG depth;
    Pending p[16];
};
// The trace's tables, in pages allocated when tracing starts: not in the
// kernel image, which has to stay small (titles count on the physical
// memory below 0x61000 the retail kernel leaves free).
struct TraceTables {
    Info info[XK_EXPORT_COUNT + 1];
    Tramp tramp[XK_EXPORT_COUNT + 1];
    Shadow shadow[48];
    USHORT calls[XK_EXPORT_COUNT + 1];
    USHORT fails[XK_EXPORT_COUNT + 1];
};
TraceTables* g_tt;
#define g_info (g_tt->info)
#define g_tramp (g_tt->tramp)
#define g_shadow (g_tt->shadow)
#define g_calls (g_tt->calls)
#define g_fails (g_tt->fails)

Shadow* shadow_for(void* thread, bool create) {
    Shadow* free_slot = nullptr;
    for (Shadow& s : g_shadow) {
        if (s.thread == thread) return &s;
        if (!free_slot && (!s.thread || !s.depth)) free_slot = &s;
    }
    if (!create || !free_slot) return nullptr;
    free_slot->thread = thread;
    free_slot->depth = 0;
    return free_slot;
}

// Calls that do not return to their caller the normal way.
bool never_returns(ULONG ordinal) {
    const char* n = xk_export_name(ordinal);
    static const char* const names[] = {"NtContinue", "PsTerminateSystemThread", "HalReturnToFirmware",
                                        "KeBugCheck", "KeBugCheckEx", "RtlRaiseException", "RtlUnwind"};
    for (const char* m : names)
        if (!__builtin_strcmp(n, m)) return true;
    return false;
}

// Arguments worth printing as text: OBJECT_ATTRIBUTES (ObjectName at +4)
// or a STRING, by argument index.
struct StrArg {
    const char* name;
    UCHAR index;
    bool attributes;
};
const StrArg g_str_args[] = {
    {"NtCreateFile", 2, true},          {"NtOpenFile", 2, true},
    {"NtQueryAttributesFile", 0, true}, {"NtQueryFullAttributesFile", 0, true},
    {"NtDeleteFile", 0, true},          {"NtOpenSymbolicLinkObject", 1, true},
    {"NtCreateEvent", 1, true},         {"NtCreateMutant", 1, true},
    {"NtCreateSemaphore", 1, true},     {"NtCreateTimer", 1, true},
    {"NtCreateDirectoryObject", 1, true},
    {"IoCreateSymbolicLink", 0, false}, {"IoDeleteSymbolicLink", 0, false},
    {"IoDismountVolumeByName", 0, false}, {"ObReferenceObjectByName", 0, false},
};

bool readable(ULONG va) { return va >= 0x10000 && va < 0xFFFF0000u; }

void append_string(char* out, size_t size, ULONG arg, bool attributes) {
    ULONG s = arg;
    if (attributes) {
        if (!readable(arg)) return;
        s = reinterpret_cast<const ULONG*>(arg)[1];
    }
    if (!readable(s)) return;
    const auto* str = reinterpret_cast<const ANSI_STRING*>(s);
    const char* b = str->Buffer;
    if (!readable((ULONG)b)) return;
    size_t n = str->Length < 120 ? str->Length : 120;
    size_t at = strlen(out);
    if (at + n + 4 > size) return;
    out[at++] = ' ';
    out[at++] = '"';
    for (size_t i = 0; i < n; ++i) out[at++] = b[i] >= 0x20 && b[i] < 0x7F ? b[i] : '?';
    out[at++] = '"';
    out[at] = 0;
}

}  // namespace

// Called from xk_trace_entry: frame = [ordinal][return address][arguments].
extern "C" ULONG XKCDECL xk_trace_call(ULONG* frame, ULONG edx, ULONG ecx) {
    const ULONG ordinal = frame[0];
    const Info& in = g_info[ordinal];
    const ULONG target = xk_export_address(ordinal);
    const ULONG calls = g_calls[ordinal] < 0xFFFF ? ++g_calls[ordinal] : 0xFFFF;
    void* thread = KeGetCurrentThread();
    if (g_all || calls <= TRACE_FIRST) {
        ULONG args[8], n = 0;
        if (in.conv == xk_abi::FAST) { args[n++] = ecx; args[n++] = edx; }
        for (ULONG i = 0; i < in.bytes / 4u && n < 8; ++i) args[n++] = frame[2 + i];
        if (in.conv == xk_abi::CDECL && n == 0)
            for (ULONG i = 0; i < 3; ++i) args[n++] = frame[2 + i];   // varargs: the first few
        char line[256];
        int at = xk_snprintf(line, sizeof line, "[trace] %p %u %s(", thread, ordinal, xk_export_name(ordinal));
        for (ULONG i = 0; i < n && at < 200; ++i) at += xk_snprintf(line + at, sizeof line - at, i ? " %08x" : "%08x", args[i]);
        xk_snprintf(line + at, sizeof line - at, ")");
        const char* name = xk_export_name(ordinal);
        for (const StrArg& s : g_str_args)
            if (!__builtin_strcmp(name, s.name) && s.index < n) append_string(line, sizeof line, args[s.index], s.attributes);
        // In/out arguments worth their value: the base and size of the
        // virtual memory calls.
        const ULONG size_arg = !__builtin_strcmp(name, "NtAllocateVirtualMemory") ? 2
                               : !__builtin_strcmp(name, "NtFreeVirtualMemory") ||
                                         !__builtin_strcmp(name, "NtProtectVirtualMemory") ? 1 : 0;
        if (size_arg && n > size_arg && readable(args[0]) && readable(args[size_arg])) {
            at = (int)strlen(line);
            xk_snprintf(line + at, sizeof line - at, " [*base %08x *size %08x]", *reinterpret_cast<ULONG*>(args[0]),
                        *reinterpret_cast<ULONG*>(args[size_arg]));
        }
        // A file position being set (FilePositionInformation, low part).
        if (!__builtin_strcmp(name, "NtSetInformationFile") && n > 4 && args[4] == 14 && readable(args[2])) {
            at = (int)strlen(line);
            xk_snprintf(line + at, sizeof line - at, " [pos %08x]", *reinterpret_cast<ULONG*>(args[2]));
        }
        // The file offset of a read or write (LARGE_INTEGER*, low part).
        if ((!__builtin_strcmp(name, "NtReadFile") || !__builtin_strcmp(name, "NtWriteFile")) && n > 7 &&
            readable(args[7])) {
            at = (int)strlen(line);
            xk_snprintf(line + at, sizeof line - at, " [@%08x]", *reinterpret_cast<ULONG*>(args[7]));
        }
        at = (int)strlen(line);
        xk_snprintf(line + at, sizeof line - at, " <- %08x\n", frame[1]);
        xk_puts(line);
    }
    if (in.ret == R_VOID || never_returns(ordinal)) return target;

    const ULONG slot = (ULONG)&frame[1];
    const ULONG flags = xk_save_flags_cli();
    Shadow* s = shadow_for(thread, true);
    if (s) {
        // Calls abandoned by an exception or a longjmp left deeper entries.
        while (s->depth && s->p[s->depth - 1].slot <= slot) --s->depth;
        if (s->depth < 16) {
            Pending& p = s->p[s->depth++];
            p.slot = slot;
            p.ret = frame[1];
            p.ordinal = (USHORT)ordinal;
            p.pop = in.conv == xk_abi::CDECL ? 0 : in.bytes;
            frame[1] = (ULONG)&xk_trace_return;
        }
    }
    xk_restore_flags(flags);
    return target;
}

// Called from xk_trace_return with the result and the caller's ESP.
extern "C" ULONG XKCDECL xk_trace_ret(ULONG eax, ULONG edx, ULONG esp) {
    (void)edx;
    void* thread = KeGetCurrentThread();
    const ULONG flags = xk_save_flags_cli();
    Shadow* s = shadow_for(thread, false);
    Pending p{};
    bool found = false;
    if (s) {
        for (ULONG i = s->depth; i-- > 0;) {
            if (s->p[i].slot + 4 + s->p[i].pop == esp) {
                p = s->p[i];
                s->depth = i;
                found = true;
                break;
            }
        }
    }
    xk_restore_flags(flags);
    if (!found) xk_panic("trace: no pending call returns to ESP %08x", esp);
    const Info& in = g_info[p.ordinal];
    const bool failed = in.ret == R_NTSTATUS && (eax >> 30) == 3;   // an error, not a warning (STATUS_NO_MORE_FILES)
    if ((g_all || g_calls[p.ordinal] <= TRACE_FIRST) || (failed && g_fails[p.ordinal]++ < FAIL_LIMIT))
        xk_printf("[trace] %p     %s -> %08x%s\n", thread, xk_export_name(p.ordinal), eax,
                  failed && !(g_all || g_calls[p.ordinal] <= TRACE_FIRST) ? " (failed)" : "");
    return p.ret;
}

void xk_trace_init(bool all) {
    const ULONG pages = (sizeof(TraceTables) + XK_PAGE_SIZE - 1) / XK_PAGE_SIZE;
    const ULONG pa = xk_alloc_pages(pages, 0, 0xFFFFFFFF, 1);
    if (!pa) return;   // no trace then
    g_tt = xk_pa_ptr<TraceTables>(pa);
    memset(g_tt, 0, pages * XK_PAGE_SIZE);
    g_all = all;
    g_enabled = true;
#define XK_FUNC(ord, name, conv, bytes, ret) g_info[ord] = {xk_abi::conv, R_##ret, bytes};
#define XK_DATA(ord, name) g_info[ord] = {0, R_DATA, 0};
#include <xboxkrnl/exports.inc>
#undef XK_FUNC
#undef XK_DATA
}

// The address a thunk for this ordinal gets: its trampoline, or the export
// itself for a variable.
ULONG xk_trace_thunk(ULONG ordinal, ULONG target) {
    if (ordinal > XK_EXPORT_COUNT || g_info[ordinal].ret == R_DATA || !target) return target;
    UCHAR* c = g_tramp[ordinal].code;
    c[0] = 0x68;
    memcpy(c + 1, &ordinal, 4);
    c[5] = 0xE9;
    const ULONG rel = (ULONG)&xk_trace_entry - ((ULONG)c + 10);
    memcpy(c + 6, &rel, 4);
    return (ULONG)c;
}

bool xk_trace_enabled() { return g_enabled; }
