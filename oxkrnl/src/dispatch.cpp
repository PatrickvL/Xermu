// SPDX-License-Identifier: GPL-2.0-or-later
//
// IRQLs, the DPC queue and the two software interrupts: a dispatch
// interrupt (DPCs, then rescheduling) taken when the IRQL drops below
// DISPATCH_LEVEL, and kernel APC delivery when it drops below APC_LEVEL.
//
// IRQLs above DISPATCH_LEVEL block hardware interrupts outright (IF clear)
// rather than masking PIC lines per level; a hardware ISR runs with
// interrupts off anyway.
#include "ke.h"

namespace {

// The DISPATCH_LEVEL software interrupt is requested: drain the DPC queue,
// then reschedule.  A queued DPC alone does not run until it is requested
// (KeInsertQueueDpc requests it unless a DPC routine is active).
volatile bool g_dispatch_pending;

void run_dpcs() {
    // Interrupts are off on entry and exit; each DPC runs with them on.
    xk_pcr.PrcbData.DpcRoutineActive = 1;
    while (!list_empty(&xk_pcr.PrcbData.DpcListHead)) {
        LIST_ENTRY* e = list_remove_head(&xk_pcr.PrcbData.DpcListHead);
        KDPC* dpc = XK_CONTAINING(e, KDPC, DpcListEntry);
        dpc->Inserted = 0;
        using Routine = void(XBOXAPI*)(KDPC*, void*, void*, void*);
        auto routine = reinterpret_cast<Routine>(dpc->DeferredRoutine);
        void* context = dpc->DeferredContext;
        void* a1 = dpc->SystemArgument1;
        void* a2 = dpc->SystemArgument2;
        xk_sti();
        if (routine) routine(dpc, context, a1, a2);
        xk_cli();
    }
    xk_pcr.PrcbData.DpcRoutineActive = 0;
}

// Take the software interrupts pending at `target`, then set the IRQL to it.
// Interrupts are off.
void process_pending(KIRQL target) {
    for (;;) {
        if (target < DISPATCH_LEVEL && g_dispatch_pending) {
            xk_pcr.Irql = DISPATCH_LEVEL;
            run_dpcs();
            if (g_dispatch_pending) {
                g_dispatch_pending = false;
                xk_reschedule();
            }
            continue;
        }
        XkThread* t = xk_pcr.PrcbData.CurrentThread;
        if (target < APC_LEVEL && t->ApcState.KernelApcPending && !t->KernelApcDisable &&
            !t->ApcState.KernelApcInProgress) {
            xk_pcr.Irql = APC_LEVEL;
            xk_sti();
            xk_deliver_apcs(0);
            xk_cli();
            continue;
        }
        break;
    }
    xk_pcr.Irql = target;
}

}  // namespace

KIRQL xk_irql() { return xk_pcr.Irql; }

KIRQL xk_raise_irql(KIRQL irql) {
    KIRQL old = xk_pcr.Irql;
    if (irql > DISPATCH_LEVEL && old <= DISPATCH_LEVEL) xk_cli();
    if (irql > old) xk_pcr.Irql = irql;
    return old;
}

void xk_lower_irql(KIRQL irql) {
    ULONG flags = xk_save_flags_cli();
    bool was_high = xk_pcr.Irql > DISPATCH_LEVEL;
    if (irql > xk_pcr.Irql) irql = xk_pcr.Irql;
    process_pending(irql);
    if (was_high && irql <= DISPATCH_LEVEL) flags |= 0x200;   // interrupts back on
    xk_restore_flags(flags);
}

void xk_request_dispatch() { g_dispatch_pending = true; }

void xk_end_of_interrupt(KIRQL old_irql) {
    if (old_irql < DISPATCH_LEVEL) process_pending(old_irql);
    else xk_pcr.Irql = old_irql;
}

// ---- Exports ------------------------------------------------------------------

extern "C" KIRQL FASTCALL KfRaiseIrql(KIRQL irql) { return xk_raise_irql(irql); }
XK_EXPORT(KfRaiseIrql);

extern "C" VOID FASTCALL KfLowerIrql(KIRQL irql) { xk_lower_irql(irql); }
XK_EXPORT(KfLowerIrql);

extern "C" KIRQL XBOXAPI KeRaiseIrqlToDpcLevel() { return xk_raise_irql(DISPATCH_LEVEL); }
XK_EXPORT(KeRaiseIrqlToDpcLevel);

extern "C" KIRQL XBOXAPI KeRaiseIrqlToSynchLevel() { return xk_raise_irql(SYNCH_LEVEL); }
XK_EXPORT(KeRaiseIrqlToSynchLevel);

// Releases the dispatcher lock taken by raising to DISPATCH_LEVEL.
extern "C" VOID FASTCALL KiUnlockDispatcherDatabase(KIRQL old_irql) { xk_lower_irql(old_irql); }
XK_EXPORT(KiUnlockDispatcherDatabase);

// Returns the whole 32-bit DpcRoutineActive (0 or 1), so EAX carries no stale upper
// bits: clang-built titles take a BOOLEAN return as zero-extended (Xbox kernel
// test suite 121 read 0x200 when only AL was set).
extern "C" ULONG XBOXAPI KeIsExecutingDpc() { return xk_pcr.PrcbData.DpcRoutineActive; }
XK_EXPORT(KeIsExecutingDpc);

extern "C" VOID XBOXAPI KeInitializeDpc(KDPC* dpc, void* routine, void* context) {
    dpc->Type = xboxkrnl::object_type::DPC;
    dpc->Inserted = 0;
    dpc->DeferredRoutine = routine;
    dpc->DeferredContext = context;
}
XK_EXPORT(KeInitializeDpc);

extern "C" BOOLEAN XBOXAPI KeInsertQueueDpc(KDPC* dpc, void* arg1, void* arg2) {
    ULONG flags = xk_save_flags_cli();
    if (dpc->Inserted) {
        xk_restore_flags(flags);
        return 0;
    }
    dpc->Inserted = 1;
    dpc->SystemArgument1 = arg1;
    dpc->SystemArgument2 = arg2;
    list_insert_tail(&xk_pcr.PrcbData.DpcListHead, &dpc->DpcListEntry);
    // Requests the DISPATCH_LEVEL interrupt unless a DPC routine is active
    // (whose loop takes the new one); below DISPATCH_LEVEL it runs now,
    // otherwise when the IRQL drops.  An NTSC console behaves so in the
    // Xbox kernel test suite (with DpcRoutineActive set, the DPC stays
    // queued until a requested software interrupt is taken).
    if (!xk_pcr.PrcbData.DpcRoutineActive) {
        g_dispatch_pending = true;
        if (xk_pcr.Irql < DISPATCH_LEVEL) process_pending(xk_pcr.Irql);
    }
    xk_restore_flags(flags);
    return 1;
}
XK_EXPORT(KeInsertQueueDpc);

extern "C" BOOLEAN XBOXAPI KeRemoveQueueDpc(KDPC* dpc) {
    ULONG flags = xk_save_flags_cli();
    BOOLEAN was = dpc->Inserted;
    if (was) {
        list_remove(&dpc->DpcListEntry);
        dpc->Inserted = 0;
    }
    xk_restore_flags(flags);
    return was;
}
XK_EXPORT(KeRemoveQueueDpc);

// Marks the interrupt pending.  It is taken when the IRQL next drops below
// its level or an interrupt returns there, not at once even at
// PASSIVE_LEVEL: an NTSC console does not run a queued DPC then, and runs
// it on the next KfLowerIrql from DISPATCH_LEVEL (Xbox kernel test suite,
// KeInsertQueueDpc cases 3c-3e).
extern "C" VOID FASTCALL HalRequestSoftwareInterrupt(KIRQL irql) {
    if (irql == DISPATCH_LEVEL) g_dispatch_pending = true;
}
XK_EXPORT(HalRequestSoftwareInterrupt);

extern "C" VOID FASTCALL HalClearSoftwareInterrupt(KIRQL irql) {
    if (irql == DISPATCH_LEVEL) g_dispatch_pending = false;
}
XK_EXPORT(HalClearSoftwareInterrupt);
