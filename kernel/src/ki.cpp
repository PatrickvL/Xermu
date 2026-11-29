// SPDX-License-Identifier: GPL-2.0-or-later
//
// Descriptor tables, the processor control region and trap dispatch.
//
// Selectors as in the original kernel (and nboxkrnl): 0x08 code, 0x10 data,
// 0x18 the KPCR (FS), 0x20 the TSS.  Everything runs in ring 0, titles too.
// Hardware interrupts use vectors 0x30-0x3F.
#include "kernel.h"

// ---- KPCR / KTHREAD (Xbox layouts; see Cxbx-Reloaded's kernel types.h) ----

struct XkNtTib {
    ULONG ExceptionList;   // 0x00
    ULONG StackBase;       // 0x04
    ULONG StackLimit;      // 0x08
    ULONG SubSystemTib;    // 0x0C
    ULONG FiberData;       // 0x10
    ULONG ArbitraryUserPointer;  // 0x14
    ULONG Self;            // 0x18
};

struct XkKthread {
    DISPATCHER_HEADER Header;   // 0x00
    LIST_ENTRY MutantListHead;  // 0x10
    ULONG KernelTime;           // 0x18
    ULONG StackBase;            // 0x1C
    ULONG StackLimit;           // 0x20
    ULONG KernelStack;          // 0x24
    void* TlsData;              // 0x28: what titles' TLS accesses read
    UCHAR rest[0x110 - 0x2C];
};
static_assert(__builtin_offsetof(XkKthread, StackBase) == xboxkrnl::kthread::STACK_BASE, "KTHREAD.StackBase");
static_assert(__builtin_offsetof(XkKthread, StackLimit) == xboxkrnl::kthread::STACK_LIMIT, "KTHREAD.StackLimit");
static_assert(__builtin_offsetof(XkKthread, TlsData) == xboxkrnl::kthread::TLS_DATA, "KTHREAD.TlsData");
static_assert(sizeof(XkKthread) == 0x110, "KTHREAD size");

struct XkKprcb {
    XkKthread* CurrentThread;  // KPCR+0x28
    XkKthread* NextThread;
    XkKthread* IdleThread;
    ULONG Unknown1[7];
    LIST_ENTRY DpcListHead;    // KPCR+0x50
    ULONG DpcRoutineActive;
    UCHAR Unknown[0x224];
};

struct XkKpcr {
    XkNtTib NtTib;    // 0x00
    XkKpcr* SelfPcr;  // 0x1C
    XkKprcb* Prcb;    // 0x20
    KIRQL Irql;       // 0x24
    UCHAR pad[3];
    XkKprcb PrcbData; // 0x28
};
static_assert(__builtin_offsetof(XkKpcr, PrcbData) == xboxkrnl::kpcr::PRCB_DATA, "KPCR.PrcbData");
static_assert(__builtin_offsetof(XkKpcr, SelfPcr) == xboxkrnl::kpcr::SELF_PCR, "KPCR.SelfPcr");
static_assert(__builtin_offsetof(XkKpcr, Prcb) == xboxkrnl::kpcr::PRCB, "KPCR.Prcb");
static_assert(__builtin_offsetof(XkNtTib, Self) == xboxkrnl::kpcr::NT_TIB_SELF, "NT_TIB.Self");

extern "C" unsigned char xk_boot_stack[];
constexpr ULONG XK_BOOT_STACK_SIZE = 0x8000;   // matches entry.S

namespace {

XkKpcr g_pcr;
XkKthread g_boot_thread;

// ---- GDT / TSS / IDT --------------------------------------------------------

struct __attribute__((packed)) DescriptorPtr {
    USHORT limit;
    ULONG base;
};

struct Tss {
    ULONG link, esp0, ss0, esp1, ss1, esp2, ss2, cr3, eip, eflags;
    ULONG eax, ecx, edx, ebx, esp, ebp, esi, edi;
    ULONG es, cs, ss, ds, fs, gs, ldt;
    USHORT trap, iomap;
};

alignas(8) ULONGLONG g_gdt[5];
Tss g_tss;

struct IdtEntry {
    USHORT offset_lo;
    USHORT selector;
    UCHAR zero;
    UCHAR type;
    USHORT offset_hi;
};
alignas(8) IdtEntry g_idt[256];

XkIrqHandler g_irq_handlers[16];

ULONGLONG make_descriptor(ULONG base, ULONG limit, UCHAR access, UCHAR flags) {
    ULONGLONG d = 0;
    d |= limit & 0xFFFF;
    d |= (ULONGLONG)(base & 0xFFFFFF) << 16;
    d |= (ULONGLONG)access << 40;
    d |= (ULONGLONG)((limit >> 16) & 0xF) << 48;
    d |= (ULONGLONG)(flags & 0xF) << 52;
    d |= (ULONGLONG)((base >> 24) & 0xFF) << 56;
    return d;
}

void set_gate(ULONG vector, void (*handler)()) {
    ULONG a = (ULONG)handler;
    g_idt[vector] = {(USHORT)a, 0x08, 0, 0x8E, (USHORT)(a >> 16)};   // present, ring 0, 32-bit interrupt gate
}

const char* const g_exception_names[32] = {
    "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range", "invalid opcode",
    "device not available", "double fault", "coprocessor overrun", "invalid TSS", "segment not present",
    "stack fault", "general protection", "page fault", "reserved", "x87 error", "alignment check",
    "machine check", "SIMD error",
};

}  // namespace

// Stubs from isr.S.
extern "C" void (*const xk_isr_exceptions[32])();
extern "C" void (*const xk_isr_irqs[16])();
extern "C" void xk_isr_unexpected();

XkKthread* xk_current_thread() { return g_pcr.PrcbData.CurrentThread; }
void xk_thread_set_tls(void* tls_data) { g_pcr.PrcbData.CurrentThread->TlsData = tls_data; }

void xk_set_irq_handler(ULONG irq, XkIrqHandler fn) {
    if (irq < 16) g_irq_handlers[irq] = fn;
}

void xk_ki_init() {
    // Processor control region and the boot thread.
    const ULONG stack_base = (ULONG)xk_boot_stack + XK_BOOT_STACK_SIZE;
    g_pcr.NtTib.ExceptionList = 0xFFFFFFFF;
    g_pcr.NtTib.StackBase = stack_base;
    g_pcr.NtTib.StackLimit = (ULONG)xk_boot_stack;
    g_pcr.NtTib.Self = (ULONG)&g_pcr.NtTib;
    g_pcr.SelfPcr = &g_pcr;
    g_pcr.Prcb = &g_pcr.PrcbData;
    g_pcr.Irql = 0;
    g_boot_thread.Header.Type = xboxkrnl::object_type::THREAD;
    g_boot_thread.Header.Size = sizeof(XkKthread) / 4;
    g_boot_thread.StackBase = stack_base;
    g_boot_thread.StackLimit = (ULONG)xk_boot_stack;
    g_pcr.PrcbData.CurrentThread = &g_boot_thread;
    g_pcr.PrcbData.IdleThread = &g_boot_thread;

    // GDT: flat code and data, the KPCR, the TSS.
    g_tss.ss0 = 0x10;
    g_tss.esp0 = stack_base;
    g_tss.iomap = sizeof(Tss);
    g_gdt[0] = 0;
    g_gdt[1] = make_descriptor(0, 0xFFFFF, 0x9B, 0xC);   // code, ring 0, 4 GB
    g_gdt[2] = make_descriptor(0, 0xFFFFF, 0x93, 0xC);   // data, ring 0, 4 GB
    g_gdt[3] = make_descriptor((ULONG)&g_pcr, sizeof(XkKpcr) - 1, 0x93, 0x4);
    g_gdt[4] = make_descriptor((ULONG)&g_tss, sizeof(Tss) - 1, 0x89, 0x0);
    DescriptorPtr gdtr = {sizeof(g_gdt) - 1, (ULONG)g_gdt};
    __asm__ volatile(
        "lgdt %0\n\t"
        "ljmp $0x08, $1f\n"
        "1:\n\t"
        "movw $0x10, %%ax\n\t"
        "movw %%ax, %%ds\n\t"
        "movw %%ax, %%es\n\t"
        "movw %%ax, %%ss\n\t"
        "movw %%ax, %%gs\n\t"
        "movw $0x18, %%ax\n\t"
        "movw %%ax, %%fs\n\t"
        "movw $0x20, %%ax\n\t"
        "ltr %%ax"
        :
        : "m"(gdtr)
        : "eax", "memory");

    // IDT: exceptions, the 16 PIC lines, everything else "unexpected".
    for (ULONG v = 0; v < 256; ++v) set_gate(v, xk_isr_unexpected);
    for (ULONG v = 0; v < 32; ++v) set_gate(v, xk_isr_exceptions[v]);
    for (ULONG i = 0; i < 16; ++i) set_gate(XK_IRQ_VECTOR_BASE + i, xk_isr_irqs[i]);
    DescriptorPtr idtr = {sizeof(g_idt) - 1, (ULONG)g_idt};
    __asm__ volatile("lidt %0" ::"m"(idtr) : "memory");

    // x87: default control word, all exceptions masked.
    USHORT cw = 0x027F;
    __asm__ volatile("fninit; fldcw %0" ::"m"(cw));
}

// Common trap entry (isr.S).
extern "C" void XKCDECL xk_trap(XkTrapFrame* f) {
    if (f->vector >= XK_IRQ_VECTOR_BASE && f->vector < XK_IRQ_VECTOR_BASE + 16) {
        ULONG irq = f->vector - XK_IRQ_VECTOR_BASE;
        if (g_irq_handlers[irq]) {
            g_irq_handlers[irq](f);
        } else {
            xk_printf("xboxkrnl: unhandled IRQ %u\n", irq);
            xk_pic_eoi(irq);
        }
        return;
    }
    if (f->vector < 32) {
        const char* name = g_exception_names[f->vector] ? g_exception_names[f->vector] : "exception";
        xk_printf("\n*** xboxkrnl: %s (vector %u, error %08x) at %08x\n", name, f->vector, f->error, f->eip);
        xk_printf("    eax=%08x ebx=%08x ecx=%08x edx=%08x\n", f->eax, f->ebx, f->ecx, f->edx);
        xk_printf("    esi=%08x edi=%08x ebp=%08x esp=%08x\n", f->esi, f->edi, f->ebp, f->esp_at_pusha + 20);
        xk_printf("    eflags=%08x cr2=%08x\n", f->eflags, xk_read_cr2());
        xk_panic("unhandled exception");
    }
    xk_printf("xboxkrnl: unexpected interrupt (vector unknown) at %08x\n", f->eip);
}

// ---- Exports ------------------------------------------------------------------

extern "C" XkKthread* XBOXAPI KeGetCurrentThread() { return g_pcr.PrcbData.CurrentThread; }
XK_EXPORT(KeGetCurrentThread);

extern "C" KIRQL XBOXAPI KeGetCurrentIrql() { return g_pcr.Irql; }
XK_EXPORT(KeGetCurrentIrql);

// IRQLs are bookkeeping only in phase 1: nothing is deferred by level yet.
extern "C" KIRQL FASTCALL KfRaiseIrql(KIRQL new_irql) {
    KIRQL old = g_pcr.Irql;
    g_pcr.Irql = new_irql;
    return old;
}
XK_EXPORT(KfRaiseIrql);

extern "C" VOID FASTCALL KfLowerIrql(KIRQL new_irql) { g_pcr.Irql = new_irql; }
XK_EXPORT(KfLowerIrql);

extern "C" KIRQL XBOXAPI KeRaiseIrqlToDpcLevel() { return KfRaiseIrql(2); }
XK_EXPORT(KeRaiseIrqlToDpcLevel);
