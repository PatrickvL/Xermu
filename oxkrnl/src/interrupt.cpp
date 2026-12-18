// SPDX-License-Identifier: GPL-2.0-or-later
//
// Hardware interrupts: the 16 PIC lines at vectors 0x30-0x3F, kernel ISRs
// (the clock) and interrupt objects titles connect (KINTERRUPT: the GPU,
// USB, audio and network drivers live in the titles).
//
// Bus interrupt level n has IRQL 26 - n, as in the original kernel; the
// clock is at CLOCK_LEVEL.  An ISR runs with interrupts off at its IRQL;
// DPCs it queues run when the interrupted IRQL is below DISPATCH_LEVEL.
#include "ke.h"

struct KINTERRUPT {
    void* ServiceRoutine;      // 0x00 BOOLEAN (stdcall *)(KINTERRUPT*, void*)
    void* ServiceContext;      // 0x04
    ULONG BusInterruptLevel;   // 0x08
    ULONG Irql;                // 0x0C
    BOOLEAN Connected;         // 0x10
    BOOLEAN ShareVector;       // 0x11
    UCHAR Mode;                // 0x12 LevelSensitive (0) or Latched (1)
    UCHAR pad;
    ULONG ServiceCount;        // 0x14
    ULONG DispatchCode[22];    // 0x18
};
static_assert(__builtin_offsetof(KINTERRUPT, ServiceCount) == 0x14);
static_assert(sizeof(KINTERRUPT) == 0x70);

namespace {

constexpr USHORT PIC1_CMD = 0x20, PIC1_DATA = 0x21, PIC2_CMD = 0xA0, PIC2_DATA = 0xA1;
constexpr USHORT ELCR1 = 0x4D0, ELCR2 = 0x4D1;

struct Line {
    XkIrqHandler kernel_isr;
    KINTERRUPT* object;
    KIRQL irql;
};
Line g_lines[16];

KIRQL irql_of_level(ULONG level) { return (KIRQL)(26 - level); }

void set_mask(ULONG irq, bool masked) {
    USHORT port = irq < 8 ? PIC1_DATA : PIC2_DATA;
    UCHAR bit = (UCHAR)(1u << (irq & 7));
    ULONG flags = xk_save_flags_cli();
    UCHAR m = inb(port);
    outb(port, masked ? (UCHAR)(m | bit) : (UCHAR)(m & ~bit));
    if (irq >= 8 && !masked) outb(PIC1_DATA, inb(PIC1_DATA) & ~0x04);   // the cascade line
    xk_restore_flags(flags);
}

void set_trigger(ULONG irq, bool level) {
    USHORT port = irq < 8 ? ELCR1 : ELCR2;
    UCHAR bit = (UCHAR)(1u << (irq & 7));
    UCHAR v = inb(port);
    outb(port, level ? (UCHAR)(v | bit) : (UCHAR)(v & ~bit));
}

bool in_service(ULONG irq) {
    USHORT cmd = irq < 8 ? PIC1_CMD : PIC2_CMD;
    outb(cmd, 0x0B);   // OCW3: read ISR
    bool set = inb(cmd) & (1u << (irq & 7));
    outb(cmd, 0x0A);   // back to IRR
    return set;
}

}  // namespace

void xk_set_irq_handler(ULONG irq, XkIrqHandler fn, KIRQL irql) {
    g_lines[irq].kernel_isr = fn;
    g_lines[irq].irql = irql;
    set_mask(irq, false);
}

void xk_dispatch_irq(ULONG irq) {
    // IRQ 7 and 15 may be spurious: then nothing is in service.
    if ((irq == 7 || irq == 15) && !in_service(irq)) {
        if (irq == 15) outb(PIC1_CMD, 0x62);   // the master saw the cascade
        return;
    }
    Line& line = g_lines[irq];
    KIRQL old = xk_pcr.Irql;
    KIRQL irql = line.irql ? line.irql : irql_of_level(irq);
    if (irql > old) xk_pcr.Irql = irql;
    if (line.kernel_isr) {
        line.kernel_isr();
    } else if (KINTERRUPT* obj = line.object) {
        ++obj->ServiceCount;
        using Isr = BOOLEAN(XBOXAPI*)(KINTERRUPT*, void*);
        reinterpret_cast<Isr>(obj->ServiceRoutine)(obj, obj->ServiceContext);
    } else {
        set_mask(irq, true);   // nobody wants it
    }
    xk_pic_eoi(irq);
    xk_end_of_interrupt(old);
}

// ---- Exports ------------------------------------------------------------------

extern "C" ULONG XBOXAPI HalGetInterruptVector(ULONG bus_interrupt_level, KIRQL* irql) {
    if (bus_interrupt_level > 15) return 0;
    if (irql) *irql = irql_of_level(bus_interrupt_level);
    return XK_IRQ_VECTOR_BASE + bus_interrupt_level;
}
XK_EXPORT(HalGetInterruptVector);

extern "C" VOID XBOXAPI KeInitializeInterrupt(KINTERRUPT* obj, void* service_routine, void* service_context,
                                               ULONG vector, KIRQL irql, ULONG mode, BOOLEAN share_vector) {
    obj->ServiceRoutine = service_routine;
    obj->ServiceContext = service_context;
    obj->BusInterruptLevel = vector - XK_IRQ_VECTOR_BASE;
    obj->Irql = irql;
    obj->Mode = (UCHAR)mode;
    obj->ShareVector = share_vector;
    obj->Connected = 0;
    obj->ServiceCount = 0;
}
XK_EXPORT(KeInitializeInterrupt);

extern "C" BOOLEAN XBOXAPI KeConnectInterrupt(KINTERRUPT* obj) {
    ULONG irq = obj->BusInterruptLevel;
    if (irq > 15 || obj->Connected) return 0;
    KIRQL old = xk_raise_irql(HIGH_LEVEL);
    BOOLEAN ok = 0;
    if (!g_lines[irq].object && !g_lines[irq].kernel_isr) {
        g_lines[irq].object = obj;
        g_lines[irq].irql = (KIRQL)obj->Irql;
        set_trigger(irq, obj->Mode == 0);
        set_mask(irq, false);
        obj->Connected = 1;
        ok = 1;
    }
    xk_lower_irql(old);
    return ok;
}
XK_EXPORT(KeConnectInterrupt);

// FALSE for an object not connected (kernel test suite on the retail kernel).
extern "C" BOOLEAN XBOXAPI KeDisconnectInterrupt(KINTERRUPT* obj) {
    ULONG irq = obj->BusInterruptLevel;
    if (irq > 15 || !obj->Connected) return 0;
    KIRQL old = xk_raise_irql(HIGH_LEVEL);
    if (g_lines[irq].object == obj) {
        set_mask(irq, true);
        g_lines[irq].object = nullptr;
        g_lines[irq].irql = 0;
    }
    obj->Connected = 0;
    xk_lower_irql(old);
    return 1;
}
XK_EXPORT(KeDisconnectInterrupt);

// Runs the routine with the interrupt's ISR held off.
extern "C" BOOLEAN XBOXAPI KeSynchronizeExecution(KINTERRUPT* obj, void* routine, void* context) {
    KIRQL old = xk_raise_irql((KIRQL)obj->Irql > DISPATCH_LEVEL ? (KIRQL)obj->Irql : HIGH_LEVEL);
    BOOLEAN r = reinterpret_cast<BOOLEAN(XBOXAPI*)(void*)>(routine)(context);
    xk_lower_irql(old);
    return r;
}
XK_EXPORT(KeSynchronizeExecution);

extern "C" VOID XBOXAPI HalEnableSystemInterrupt(ULONG bus_interrupt_level, ULONG mode) {
    if (bus_interrupt_level > 15) return;
    set_trigger(bus_interrupt_level, mode == 0);
    set_mask(bus_interrupt_level, false);
}
XK_EXPORT(HalEnableSystemInterrupt);

extern "C" VOID XBOXAPI HalDisableSystemInterrupt(ULONG bus_interrupt_level) {
    if (bus_interrupt_level <= 15) set_mask(bus_interrupt_level, true);
}
XK_EXPORT(HalDisableSystemInterrupt);
