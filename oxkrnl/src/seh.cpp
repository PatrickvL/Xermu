// SPDX-License-Identifier: GPL-2.0-or-later
//
// Structured exception handling: CPU exceptions and RtlRaiseException are
// dispatched through the thread's FS:[0] chain of registrations
// {Next, Handler}; RtlUnwind runs the handlers of the frames it removes.
// After NT's RtlDispatchException/RtlUnwind, as nboxkrnl's rtl/exp_sup.cpp
// and Xermu's HLE (hle_seh.hpp) implement them.
//
// Handlers are __cdecl:
//   EXCEPTION_DISPOSITION Handler(EXCEPTION_RECORD*, void* EstablisherFrame,
//                                 CONTEXT*, void* DispatcherContext)
// A handler that takes the exception (an __except block, a C++ catch)
// calls RtlUnwind and jumps to its code; it never returns here.
//
// Not yet: guarding handler calls against nested exceptions and collided
// unwinds (RtlpExecuteHandlerForException's own registration).
#include "ke.h"

namespace {

constexpr ULONG CHAIN_END = 0xFFFFFFFF;
// EXCEPTION_RECORD.ExceptionFlags
constexpr ULONG NONCONTINUABLE = 0x01, UNWINDING = 0x02, EXIT_UNWIND = 0x04, STACK_INVALID = 0x08;
// EXCEPTION_DISPOSITION
constexpr ULONG CONTINUE_EXECUTION = 0, CONTINUE_SEARCH = 1;
// Status codes
constexpr ULONG ST_ACCESS_VIOLATION = 0xC0000005, ST_ILLEGAL_INSTRUCTION = 0xC000001D,
                ST_NONCONTINUABLE = 0xC0000025, ST_INVALID_DISPOSITION = 0xC0000026, ST_UNWIND = 0xC0000027,
                ST_ARRAY_BOUNDS = 0xC000008C, ST_FLOAT_INVALID = 0xC0000090, ST_DIVIDE_BY_ZERO = 0xC0000094,
                ST_INTEGER_OVERFLOW = 0xC0000095, ST_PRIVILEGED = 0xC0000096,
                ST_SINGLE_STEP = 0x80000004, ST_FLOAT_MULTIPLE = 0xC00002B5;

}  // namespace

struct EXCEPTION_RECORD {
    ULONG ExceptionCode;
    ULONG ExceptionFlags;
    EXCEPTION_RECORD* ExceptionRecord;
    ULONG ExceptionAddress;
    ULONG NumberParameters;
    ULONG ExceptionInformation[15];
};
static_assert(sizeof(EXCEPTION_RECORD) == 0x50);

// The Xbox CONTEXT: FLOATING_SAVE_AREA is the FXSAVE image plus Cr0NpxState.
struct CONTEXT {
    ULONG ContextFlags;           // 0x000
    UCHAR FloatSave[512];         // 0x004 FXSAVE layout
    ULONG Cr0NpxState;            // 0x204
    ULONG Edi, Esi, Ebx, Edx, Ecx, Eax;   // 0x208
    ULONG Ebp, Eip, SegCs, EFlags, Esp, SegSs;   // 0x220
};
static_assert(__builtin_offsetof(CONTEXT, Edi) == 0x208);
static_assert(__builtin_offsetof(CONTEXT, Eip) == 0x224);
static_assert(sizeof(CONTEXT) == 0x238);
constexpr ULONG CONTEXT_FULL = 0x00010007, CONTEXT_FLOATING_POINT = 0x00010008;

struct REGISTRATION {
    REGISTRATION* Next;
    void* Handler;
};

extern "C" [[noreturn]] void xk_continue_context(CONTEXT* c);
extern "C" VOID XBOXAPI RtlRaiseException(EXCEPTION_RECORD* record);   // seh.S
extern "C" VOID XBOXAPI RtlCaptureContext(CONTEXT* context);         // seh.S
XK_EXPORT(RtlCaptureContext);

namespace {

alignas(16) UCHAR g_fx_scratch[512];   // FXSAVE needs alignment; used with interrupts off

void save_fpu(CONTEXT* c) {
    ULONG flags = xk_save_flags_cli();
    __asm__ volatile("fxsave (%0)" ::"r"(g_fx_scratch) : "memory");
    memcpy(c->FloatSave, g_fx_scratch, 512);
    xk_restore_flags(flags);
    c->ContextFlags |= CONTEXT_FLOATING_POINT;
}

[[noreturn]] void resume(CONTEXT* c) {
    xk_cli();
    if ((c->ContextFlags & CONTEXT_FLOATING_POINT) == CONTEXT_FLOATING_POINT) {
        memcpy(g_fx_scratch, c->FloatSave, 512);
        __asm__ volatile("fxrstor (%0)" ::"r"(g_fx_scratch) : "memory");
    }
    xk_continue_context(c);
}

ULONG call_handler(void* handler, EXCEPTION_RECORD* r, REGISTRATION* frame, CONTEXT* c) {
    void* dispatcher_context = nullptr;
    using Handler = ULONG(XKCDECL*)(EXCEPTION_RECORD*, void*, CONTEXT*, void*);
    return reinterpret_cast<Handler>(handler)(r, frame, c, &dispatcher_context);
}

bool frame_on_stack(REGISTRATION* reg) {
    ULONG a = (ULONG)reg;
    return !(a & 3) && a >= xk_pcr.NtTib.StackLimit && a + sizeof(REGISTRATION) <= xk_pcr.NtTib.StackBase;
}

[[noreturn]] void unhandled(EXCEPTION_RECORD* r, CONTEXT* c) {
    xk_printf("\n*** xboxkrnl: unhandled exception %08x at %08x (thread %u)\n", r->ExceptionCode,
              r->ExceptionAddress, xk_thread()->UniqueThread);
    if (r->NumberParameters >= 2) xk_printf("    information %08x %08x\n", r->ExceptionInformation[0],
                                            r->ExceptionInformation[1]);
    xk_printf("    eax=%08x ebx=%08x ecx=%08x edx=%08x\n", c->Eax, c->Ebx, c->Ecx, c->Edx);
    xk_printf("    esi=%08x edi=%08x ebp=%08x esp=%08x eflags=%08x\n", c->Esi, c->Edi, c->Ebp, c->Esp, c->EFlags);
    // The top of the stack and the EBP chain's return addresses, within the
    // thread's stack.
    const ULONG lo = xk_pcr.NtTib.StackLimit, hi = xk_pcr.NtTib.StackBase;
    auto on_stack = [&](ULONG a) { return !(a & 3) && a >= lo && a + 4 <= hi; };
    xk_printf("    stack:");
    for (ULONG i = 0, a = c->Esp; i < 24 && on_stack(a); ++i, a += 4) xk_printf(" %08x", *reinterpret_cast<ULONG*>(a));
    xk_printf("\n    frames:");
    for (ULONG i = 0, f = c->Ebp; i < 12 && on_stack(f) && on_stack(f + 4); ++i) {
        xk_printf(" %08x", reinterpret_cast<ULONG*>(f)[1]);
        const ULONG next = reinterpret_cast<ULONG*>(f)[0];
        if (next <= f) break;
        f = next;
    }
    xk_printf("\n    %u pages free\n", xk_free_page_count());
    xk_panic("KMODE_EXCEPTION_NOT_HANDLED");
}

}  // namespace

// True when a handler continued execution (the context may have changed).
bool xk_dispatch_exception(EXCEPTION_RECORD* r, CONTEXT* c) {
    for (REGISTRATION* reg = reinterpret_cast<REGISTRATION*>(xk_pcr.NtTib.ExceptionList);
         (ULONG)reg != CHAIN_END; reg = reg->Next) {
        if (!frame_on_stack(reg)) {
            r->ExceptionFlags |= STACK_INVALID;
            return false;
        }
        ULONG disposition = call_handler(reg->Handler, r, reg, c);
        if (disposition == CONTINUE_EXECUTION) {
            if (r->ExceptionFlags & NONCONTINUABLE) {
                EXCEPTION_RECORD nested = {ST_NONCONTINUABLE, NONCONTINUABLE, r, r->ExceptionAddress, 0, {}};
                RtlRaiseException(&nested);
            }
            return true;
        }
        if (disposition != CONTINUE_SEARCH) {
            EXCEPTION_RECORD nested = {ST_INVALID_DISPOSITION, NONCONTINUABLE, r, r->ExceptionAddress, 0, {}};
            RtlRaiseException(&nested);
        }
    }
    return false;
}

// CPU exceptions (ki.cpp).
void xk_dispatch_trap(XkTrapFrame* f) {
    if (f->vector == 3) {
        // No kernel debugger: as NT's debugger stub does when none is
        // attached, a breakpoint is handled before any frame sees it and
        // execution continues after the INT 3 (Blowout was seen
        // with an INT 3 left in its code; DbgBreakPoint is one too).
        if (xk_trace_enabled())
            xk_printf("[ki] INT 3 at %08x (thread %u): no debugger, continued\n", f->eip - 1,
                      xk_thread()->UniqueThread);
        return;
    }
    EXCEPTION_RECORD r = {};
    CONTEXT c;
    memset(&c, 0, sizeof c);
    c.ContextFlags = CONTEXT_FULL;
    c.Edi = f->edi;
    c.Esi = f->esi;
    c.Ebx = f->ebx;
    c.Edx = f->edx;
    c.Ecx = f->ecx;
    c.Eax = f->eax;
    c.Ebp = f->ebp;
    c.Eip = f->eip;
    c.SegCs = f->cs;
    c.EFlags = f->eflags;
    c.Esp = f->esp_at_pusha + 20;   // vector, error code, EIP, CS, EFLAGS
    c.SegSs = 0x10;
    save_fpu(&c);

    r.ExceptionAddress = f->eip;
    switch (f->vector) {
    case 0: r.ExceptionCode = ST_DIVIDE_BY_ZERO; break;
    case 1: r.ExceptionCode = ST_SINGLE_STEP; break;
    case 4: r.ExceptionCode = ST_INTEGER_OVERFLOW; break;
    case 5: r.ExceptionCode = ST_ARRAY_BOUNDS; break;
    case 6: r.ExceptionCode = ST_ILLEGAL_INSTRUCTION; break;
    case 13:
        r.ExceptionCode = ST_PRIVILEGED;
        if (f->error) {
            r.ExceptionCode = ST_ACCESS_VIOLATION;
            r.NumberParameters = 2;
            r.ExceptionInformation[1] = 0xFFFFFFFF;
        }
        break;
    case 14:
        r.ExceptionCode = ST_ACCESS_VIOLATION;
        r.NumberParameters = 2;
        r.ExceptionInformation[0] = (f->error >> 1) & 1;   // write
        r.ExceptionInformation[1] = xk_read_cr2();
        break;
    case 16: r.ExceptionCode = ST_FLOAT_INVALID; break;
    case 19: r.ExceptionCode = ST_FLOAT_MULTIPLE; break;
    default:
        xk_printf("\n*** xboxkrnl: CPU exception %u (error %08x) at %08x\n", f->vector, f->error, f->eip);
        xk_panic("unexpected CPU exception");
    }
    if (f->eflags & 0x200) xk_sti();   // the handlers run as the code that faulted did
    if (xk_dispatch_exception(&r, &c)) resume(&c);
    unhandled(&r, &c);
}

// The frame RtlRaiseException (seh.S) saves.
struct XkRaiseFrame {
    ULONG edi, esi, ebp, esp, ebx, edx, ecx, eax;
    ULONG eflags;
    ULONG return_address;
    EXCEPTION_RECORD* record;
};

extern "C" [[noreturn]] void XKCDECL xk_raise_exception(XkRaiseFrame* f) {
    CONTEXT c;
    memset(&c, 0, sizeof c);
    c.ContextFlags = CONTEXT_FULL;
    c.Edi = f->edi;
    c.Esi = f->esi;
    c.Ebx = f->ebx;
    c.Edx = f->edx;
    c.Ecx = f->ecx;
    c.Eax = f->eax;
    c.Ebp = f->ebp;
    c.Eip = f->return_address;
    c.SegCs = 0x08;
    c.EFlags = f->eflags;
    c.Esp = (ULONG)&f->record + 4;   // as after the stdcall return
    c.SegSs = 0x10;
    save_fpu(&c);
    EXCEPTION_RECORD* r = f->record;
    r->ExceptionAddress = f->return_address;
    if (xk_dispatch_exception(r, &c)) resume(&c);
    unhandled(r, &c);
}

// ---- Exports ------------------------------------------------------------------

XK_EXPORT(RtlRaiseException);

extern "C" VOID XBOXAPI ExRaiseException(EXCEPTION_RECORD* record) { RtlRaiseException(record); }
XK_EXPORT(ExRaiseException);

extern "C" VOID XBOXAPI RtlRaiseStatus(NTSTATUS status) {
    EXCEPTION_RECORD r = {(ULONG)status, NONCONTINUABLE, nullptr, (ULONG)__builtin_return_address(0), 0, {}};
    RtlRaiseException(&r);
}
XK_EXPORT(RtlRaiseStatus);

extern "C" VOID XBOXAPI ExRaiseStatus(NTSTATUS status) { RtlRaiseStatus(status); }
XK_EXPORT(ExRaiseStatus);

// Unwinds the registrations newer than `target` (all with target null),
// calling their handlers with EXCEPTION_UNWINDING, then returns to the
// caller with `return_value` in EAX.  Callers pass the address right after
// the call as `target_ip`, so returning is resuming there.
extern "C" ULONG XBOXAPI RtlUnwind(REGISTRATION* target, void* /*target_ip*/, EXCEPTION_RECORD* record,
                                   PVOID return_value) {
    EXCEPTION_RECORD local = {ST_UNWIND, 0, nullptr, (ULONG)__builtin_return_address(0), 0, {}};
    if (!record) record = &local;
    record->ExceptionFlags |= UNWINDING;
    if (!target) record->ExceptionFlags |= EXIT_UNWIND;
    CONTEXT c;
    memset(&c, 0, sizeof c);
    c.ContextFlags = CONTEXT_FULL;
    c.Eax = reinterpret_cast<ULONG_PTR>(return_value);
    c.Eip = (ULONG)__builtin_return_address(0);
    REGISTRATION* reg = reinterpret_cast<REGISTRATION*>(xk_pcr.NtTib.ExceptionList);
    while ((ULONG)reg != CHAIN_END && reg != target) {
        if (target && (ULONG)target < (ULONG)reg) {   // the target is not on the chain any more
            EXCEPTION_RECORD bad = {0xC0000029 /* INVALID_UNWIND_TARGET */, NONCONTINUABLE, record,
                                    record->ExceptionAddress, 0, {}};
            RtlRaiseException(&bad);
        }
        if (!frame_on_stack(reg)) {
            EXCEPTION_RECORD bad = {0xC0000028 /* BAD_STACK */, NONCONTINUABLE, record, record->ExceptionAddress,
                                    0, {}};
            RtlRaiseException(&bad);
        }
        call_handler(reg->Handler, record, reg, &c);
        reg = reg->Next;
        xk_pcr.NtTib.ExceptionList = (ULONG)reg;
    }
    return reinterpret_cast<ULONG_PTR>(return_value);
}
XK_EXPORT(RtlUnwind);
