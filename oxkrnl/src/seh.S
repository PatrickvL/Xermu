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

// RtlCaptureContext(PCONTEXT): the caller's integer registers, flags and
// selectors as they are at the call, and EBP, EIP and ESP from the caller's
// EBP frame (EBP = [EBP], EIP = [EBP + 4], ESP = EBP + 8), as the retail
// kernel returns them (kernel test suite).  ContextFlags and the FPU area
// stay as they are, and CS and SS are stored as words.
    .globl _RtlCaptureContext@4
    .p2align 4
_RtlCaptureContext@4:
    pushfl                          // the caller's flags, before anything changes them
    pushl %ebx
    movl 12(%esp), %ebx             // CONTEXT*
    movl %eax, 0x21C(%ebx)
    movl %ecx, 0x218(%ebx)
    movl %edx, 0x214(%ebx)
    movl %esi, 0x20C(%ebx)
    movl %edi, 0x208(%ebx)
    popl %eax                       // the caller's EBX
    movl %eax, 0x210(%ebx)
    popl %eax                       // the caller's EFLAGS
    movl %eax, 0x22C(%ebx)
    movl (%ebp), %eax               // the caller's frame: saved EBP,
    movl %eax, 0x220(%ebx)
    movl 4(%ebp), %eax              // return address
    movl %eax, 0x224(%ebx)
    leal 8(%ebp), %eax              // and ESP above it
    movl %eax, 0x230(%ebx)
    movw %cs, 0x228(%ebx)
    movw %ss, 0x234(%ebx)
    movl 0x210(%ebx), %ebx
    ret $4
