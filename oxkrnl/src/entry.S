// SPDX-License-Identifier: GPL-2.0-or-later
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
    call _xk_image_snapshot // the first time: the writable sections' initial data (reboot.cpp)
    call _xk_main           // never returns
1:
    cli
    hlt
    jmp 1b

// xk_restart_kernel(boot_info_pa, page_dir_pa): the quick reboot's last
// step (reboot.cpp).  Interrupts are off.  Switches to the page directory
// and stack in .xkkeep, puts the writable sections back and enters the
// kernel again with the boot information.
    .globl _xk_restart_kernel
    .p2align 4
_xk_restart_kernel:
    cli
    movl 4(%esp), %ebx
    movl 8(%esp), %eax
    movl %eax, %cr3
    movl $(_xk_reboot_stack + 0x1000), %esp
    clts
    fninit
    pushl %ebx
    call _xk_image_restore
    popl %ebx
    movl $0x49424B58, %eax  // XK_BOOT_MAGIC
    jmp _KernelEntry

    .bss
    .p2align 4
    .globl _xk_boot_stack
_xk_boot_stack:
    .space 0x8000
