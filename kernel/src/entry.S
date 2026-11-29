// SPDX-License-Identifier: GPL-3.0-or-later
//
// KernelEntry: where the loader jumps.
//
// Entry state (the 2BL's): 32-bit protected mode, paging on with RAM at
// 0x80000000, flat segments, interrupts off.  Optionally EAX = XK_BOOT_MAGIC
// and EBX = the physical address of an XkBootInfo (see bootinfo.h).
// Nothing else is assumed: the kernel loads its own GDT, IDT and page tables.

    .text
    .globl _KernelEntry
    .p2align 4
_KernelEntry:
    cli
    cld
    movl $(_xk_boot_stack + 0x8000), %esp
    xorl %ebp, %ebp
    pushl %ebx              // boot info (physical), if EAX holds the magic
    pushl %eax              // boot magic
    call _xk_main           // never returns
1:
    cli
    hlt
    jmp 1b

    .bss
    .p2align 4
    .globl _xk_boot_stack
_xk_boot_stack:
    .space 0x8000
