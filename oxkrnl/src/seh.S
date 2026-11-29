// SPDX-License-Identifier: GPL-2.0-or-later
//
// Structured exception handling helpers.
//
// RtlRaiseException(PEXCEPTION_RECORD): saves the caller's registers and
// hands them to xk_raise_exception, which dispatches the exception and
// resumes wherever the context says (after the call, if a handler
// continues execution).
//
// xk_continue_context(CONTEXT*): resumes at the integer and control
// registers of an Xbox CONTEXT (FPU state is restored by the caller).

    .text
    .globl _RtlRaiseException@4
    .p2align 4
_RtlRaiseException@4:
    pushfl
    pushal
    movl %esp, %eax
    pushl %eax
    call _xk_raise_exception        // (XkRaiseFrame*); does not return
1:
    cli
    hlt
    jmp 1b

// Xbox CONTEXT offsets: EDI 0x208, ESI 0x20C, EBX 0x210, EDX 0x214,
// ECX 0x218, EAX 0x21C, EBP 0x220, EIP 0x224, CS 0x228, EFLAGS 0x22C,
// ESP 0x230.
    .globl _xk_continue_context
    .p2align 4
_xk_continue_context:
    movl 4(%esp), %esi              // CONTEXT*
    movl 0x230(%esi), %edi          // target ESP
    subl $20, %edi                  // room for EDI, ESI, EIP, CS, EFLAGS below it
    movl 0x208(%esi), %eax
    movl %eax, 0(%edi)
    movl 0x20C(%esi), %eax
    movl %eax, 4(%edi)
    movl 0x224(%esi), %eax
    movl %eax, 8(%edi)
    movl $0x08, 12(%edi)
    movl 0x22C(%esi), %eax
    movl %eax, 16(%edi)
    movl 0x21C(%esi), %eax
    movl 0x218(%esi), %ecx
    movl 0x214(%esi), %edx
    movl 0x210(%esi), %ebx
    movl 0x220(%esi), %ebp
    movl %edi, %esp
    popl %edi
    popl %esi
    iretl
