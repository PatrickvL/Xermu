// SPDX-License-Identifier: GPL-2.0-or-later
//
// Thread context switch.
//
// void xk_swap_context(XkThread* old, XkThread* new)  (cdecl, interrupts off)
//   Saves the callee-saved registers and the thread's SEH chain head
//   (FS:[0]) on the old thread's stack, stores ESP in old->KernelStack
//   (KTHREAD+0x24), and resumes the new thread the same way.
//
// A new thread's stack is laid out as if it had been switched out: the
// frame below makes the switch "return" into xk_thread_trampoline with
// EBP = start routine, EBX/ESI/EDI = its three arguments.

    .text
    .globl _xk_swap_context
    .p2align 4
_xk_swap_context:
    pushl %ebp
    pushl %ebx
    pushl %esi
    pushl %edi
    pushl %fs:0
    movl 24(%esp), %eax         // old
    movl 28(%esp), %edx         // new
    movl %esp, 0x24(%eax)
    movl 0x24(%edx), %esp
    popl %fs:0
    popl %edi
    popl %esi
    popl %ebx
    popl %ebp
    ret

    .globl _xk_thread_trampoline
    .p2align 4
_xk_thread_trampoline:
    pushl %edi
    pushl %esi
    pushl %ebx
    pushl %ebp
    call _xk_thread_startup     // (start, arg1, arg2, arg3); never returns
1:
    cli
    hlt
    jmp 1b
