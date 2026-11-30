// SPDX-License-Identifier: GPL-2.0-or-later
//
// Interrupt and exception entry stubs.  Each pushes an error code (0 when
// the CPU does not) and its vector, then the common path saves the general
// registers and calls xk_trap(XkTrapFrame*).

    .text

.macro EXC_NOERR n
    .p2align 4
_xk_exc\n:
    pushl $0
    pushl $\n
    jmp xk_trap_common
.endm

.macro EXC_ERR n
    .p2align 4
_xk_exc\n:
    pushl $\n
    jmp xk_trap_common
.endm

.macro IRQ n
    .p2align 4
_xk_irq\n:
    pushl $0
    pushl $(0x30 + \n)
    jmp xk_trap_common
.endm

    EXC_NOERR 0
    EXC_NOERR 1
    EXC_NOERR 2
    EXC_NOERR 3
    EXC_NOERR 4
    EXC_NOERR 5
    EXC_NOERR 6
    EXC_NOERR 7
    EXC_ERR   8
    EXC_NOERR 9
    EXC_ERR   10
    EXC_ERR   11
    EXC_ERR   12
    EXC_ERR   13
    EXC_ERR   14
    EXC_NOERR 15
    EXC_NOERR 16
    EXC_ERR   17
    EXC_NOERR 18
    EXC_NOERR 19
    EXC_NOERR 20
    EXC_NOERR 21
    EXC_NOERR 22
    EXC_NOERR 23
    EXC_NOERR 24
    EXC_NOERR 25
    EXC_NOERR 26
    EXC_NOERR 27
    EXC_NOERR 28
    EXC_NOERR 29
    EXC_NOERR 30
    EXC_NOERR 31

    IRQ 0
    IRQ 1
    IRQ 2
    IRQ 3
    IRQ 4
    IRQ 5
    IRQ 6
    IRQ 7
    IRQ 8
    IRQ 9
    IRQ 10
    IRQ 11
    IRQ 12
    IRQ 13
    IRQ 14
    IRQ 15

    .globl _xk_isr_unexpected
    .p2align 4
_xk_isr_unexpected:
    pushl $0
    pushl $0xFFFFFFFF
    jmp xk_trap_common

// INT 2D, the debug service (DbgPrint and friends without a debugger).
    .globl _xk_isr_debug_service
    .p2align 4
_xk_isr_debug_service:
    pushl $0
    pushl $0x2D
    jmp xk_trap_common

    .p2align 4
xk_trap_common:
    pushal
    cld
    pushl %esp
    call _xk_trap
    addl $4, %esp
    popal
    addl $8, %esp
    iretl

    .section .rdata,"dr"
    .p2align 2
    .globl _xk_isr_exceptions
_xk_isr_exceptions:
    .long _xk_exc0, _xk_exc1, _xk_exc2, _xk_exc3, _xk_exc4, _xk_exc5, _xk_exc6, _xk_exc7
    .long _xk_exc8, _xk_exc9, _xk_exc10, _xk_exc11, _xk_exc12, _xk_exc13, _xk_exc14, _xk_exc15
    .long _xk_exc16, _xk_exc17, _xk_exc18, _xk_exc19, _xk_exc20, _xk_exc21, _xk_exc22, _xk_exc23
    .long _xk_exc24, _xk_exc25, _xk_exc26, _xk_exc27, _xk_exc28, _xk_exc29, _xk_exc30, _xk_exc31

    .globl _xk_isr_irqs
_xk_isr_irqs:
    .long _xk_irq0, _xk_irq1, _xk_irq2, _xk_irq3, _xk_irq4, _xk_irq5, _xk_irq6, _xk_irq7
    .long _xk_irq8, _xk_irq9, _xk_irq10, _xk_irq11, _xk_irq12, _xk_irq13, _xk_irq14, _xk_irq15
