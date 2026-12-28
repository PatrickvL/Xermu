// SPDX-License-Identifier: GPL-2.0-or-later
//
// Descriptor tables, the processor control region and trap dispatch.
//
// Selectors as in the original kernel (and nboxkrnl): 0x08 code, 0x10 data,
// 0x18 the KPCR (FS), 0x20 the TSS.  Everything runs in ring 0, titles too.
// Hardware interrupts use vectors 0x30-0x3F.
#include "ke.h"

XkKpcr xk_pcr;

namespace {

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

}  // namespace

// Stubs from isr.S.
extern "C" void (*const xk_isr_exceptions[32])();
extern "C" void (*const xk_isr_irqs[16])();
extern "C" void xk_isr_unexpected();
extern "C" void xk_isr_debug_service();

void xk_ki_init(ULONG boot_stack_limit, ULONG boot_stack_base) {
    xk_pcr.NtTib.ExceptionList = 0xFFFFFFFF;
    xk_pcr.NtTib.StackBase = boot_stack_base;
    xk_pcr.NtTib.StackLimit = boot_stack_limit;
    xk_pcr.NtTib.Self = (ULONG)&xk_pcr.NtTib;
    xk_pcr.SelfPcr = &xk_pcr;
    xk_pcr.Prcb = &xk_pcr.PrcbData;
    xk_pcr.Irql = PASSIVE_LEVEL;
    list_init(&xk_pcr.PrcbData.DpcListHead);

    // GDT: flat code and data, the KPCR, the TSS.
    g_tss.ss0 = 0x10;
    g_tss.esp0 = boot_stack_base;
    g_tss.iomap = sizeof(Tss);
    g_gdt[0] = 0;
    g_gdt[1] = make_descriptor(0, 0xFFFFF, 0x9B, 0xC);   // code, ring 0, 4 GB
    g_gdt[2] = make_descriptor(0, 0xFFFFF, 0x93, 0xC);   // data, ring 0, 4 GB
    g_gdt[3] = make_descriptor((ULONG)&xk_pcr, sizeof(XkKpcr) - 1, 0x93, 0x4);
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
    set_gate(0x2D, xk_isr_debug_service);
    DescriptorPtr idtr = {sizeof(g_idt) - 1, (ULONG)g_idt};
    __asm__ volatile("lidt %0" ::"m"(idtr) : "memory");

    // FPU and SSE on for titles: CR0.NE, no MP/EM/TS (a console's title reads
    // CR0 80010031h, CR4 610h: Emusyne hardware research); CR4.OSFXSR|OSXMMEXCPT
    // (FXSAVE in context switches).  x87 defaults, all exceptions masked.
    // CR0.WP too, so that read-only pages (NtProtectVirtualMemory) hold in
    // ring 0, where titles run.
    __asm__ volatile(
        "movl %%cr0, %%eax\n\t"
        "andl $0xFFFFFFF1, %%eax\n\t"
        "orl $0x10020, %%eax\n\t"
        "movl %%eax, %%cr0\n\t"
        "movl %%cr4, %%eax\n\t"
        "orl $0x600, %%eax\n\t"
        "movl %%eax, %%cr4"
        ::: "eax", "memory");
    USHORT cw = 0x027F;
    __asm__ volatile("fninit; fldcw %0" ::"m"(cw));
}

// Common trap entry (isr.S).
extern "C" void XKCDECL xk_trap(XkTrapFrame* f) {
    if (f->vector >= XK_IRQ_VECTOR_BASE && f->vector < XK_IRQ_VECTOR_BASE + 16) {
        xk_dispatch_irq(f->vector - XK_IRQ_VECTOR_BASE);
        return;
    }
    if (f->vector < 32) {
        xk_dispatch_trap(f);   // to the thread's exception handlers; returns only to resume
        return;
    }
    if (f->vector == 0x2D) {
        // The debug service, as titles reach it without a debugger:
        // EAX = 1 (BREAKPOINT_PRINT) prints the STRING at ECX; a prompt
        // (2) reads nothing; symbol loads (3, 4) are ignored.  The INT 3
        // that follows each INT 2D, for a debugger, is skipped.
        if (f->eax == 1 && f->ecx >= 0x10000) {
            const auto* s = reinterpret_cast<const ANSI_STRING*>(f->ecx);
            if ((ULONG)s->Buffer >= 0x10000) {
                char line[256];
                ULONG n = s->Length < sizeof line - 1 ? s->Length : sizeof line - 1;
                memcpy(line, s->Buffer, n);
                line[n] = 0;
                xk_puts(line);
            }
        } else if (f->eax == 2) {
            f->eax = 0;   // nothing typed
        }
        if (*reinterpret_cast<const UCHAR*>(f->eip) == 0xCC) ++f->eip;
        return;
    }
    xk_printf("xboxkrnl: unexpected interrupt at %08x\n", f->eip);
}

// ---- Exports ------------------------------------------------------------------

extern "C" XkThread* XBOXAPI KeGetCurrentThread() { return xk_pcr.PrcbData.CurrentThread; }
XK_EXPORT(KeGetCurrentThread);

extern "C" KIRQL XBOXAPI KeGetCurrentIrql() { return xk_pcr.Irql; }
XK_EXPORT(KeGetCurrentIrql);
