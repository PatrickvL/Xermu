; ===========================================================================
; irq_exit.asm — an interrupt an MMIO access raises in a linked loop is taken
; at the end of that iteration's trace (cycle time, --xbox --no-hle).
;
; With cycle time, an MMIO access in a trace that leaves an interrupt
; deliverable ends the dispatch at the end of the trace, linked or not, by
; pushing cycles_left below zero (Executor::mmio_after_access).  The link
; checks see "below zero" from the high dword of cycles_left alone (all ones
; from -1 down to -2^32): pushed further (by 2^40, as it was) the check never
; fired, and a self-linked loop ran until it ended on its own, with the
; interrupt held back all that time (Half-Life 2 under oxkrnl hung there).
;
; The loop, linked to itself, starts writing PMC_INTR_EN after 100000
; iterations, with a PCRTC vblank pending: the write raises IRQ 3 at once.
; The ISR records ECX: it must come right after that, not after the loop
; counted down.
; ===========================================================================

%include "harness.inc"

IDT_BASE equ 0x3000
VARS     equ 0x5000         ; data off the code page
isr_ecx  equ VARS
isr_flag equ VARS + 4
NV2A     equ 0xFD000000
PMC_INTR_EN_0   equ NV2A + 0x000140
PCRTC_INTR_0    equ NV2A + 0x600100
PCRTC_INTR_EN_0 equ NV2A + 0x600140
LOOPS    equ 20000000
RAISE    equ LOOPS - 100000

section .text
org 0x1000

start:
    cli
    lidt [idt_desc]
    ; Master PIC at 0x40, IRQ 3 (the NV2A) only.
    mov al, 0x11
    out 0x20, al
    mov al, 0x40
    out 0x21, al
    mov al, 0x04
    out 0x21, al
    mov al, 0x01
    out 0x21, al
    mov al, 0xF7
    out 0x21, al

    mov eax, isr
    mov word [IDT_BASE + 0x43*8 + 0], ax
    mov word [IDT_BASE + 0x43*8 + 2], 0x0008
    mov byte [IDT_BASE + 0x43*8 + 4], 0
    mov byte [IDT_BASE + 0x43*8 + 5], 0x8E
    shr eax, 16
    mov word [IDT_BASE + 0x43*8 + 6], ax
    mov dword [isr_ecx], 0
    mov dword [isr_flag], 0

    ; A vblank pending in PCRTC, the NV2A's master enable off: no IRQ yet.
    mov dword [PMC_INTR_EN_0], 0
    mov dword [PCRTC_INTR_EN_0], 1
    mov eax, 0xDEAD                     ; a stop at the step limit is no PASS
    mov ecx, 20000000
.vblank:
    test dword [PCRTC_INTR_0], 1
    jnz .pending
    dec ecx
    jnz .vblank
    mov eax, 4                          ; no vblank
    hlt
.pending:
    sti

    ; The loop runs linked; from ECX = RAISE down it writes the enable,
    ; which raises IRQ 3: the ISR must run right after that iteration's
    ; trace.
    mov ecx, LOOPS
.loop:
    mov edx, ecx
    sub edx, RAISE + 1
    sar edx, 31                         ; all ones from ECX = RAISE
    and edx, 0x01000001
    mov [PMC_INTR_EN_0], edx
    cmp dword [isr_flag], 0
    jne .done
    dec ecx
    jnz .loop
.done:
    cli
    ASSERT_EQ_MEM isr_flag, 1           ; test 1: the ISR ran
    mov eax, [isr_ecx]
    cmp eax, RAISE - 1000               ; test 2: soon after the raise
    jae .early
    mov eax, 3
    hlt
.early:
    PASS

isr:
    mov [isr_ecx], ecx
    mov dword [isr_flag], 1
    mov dword [PMC_INTR_EN_0], 0
    mov dword [PCRTC_INTR_0], 1
    mov al, 0x20
    out 0x20, al
    iretd

idt_desc:
    dw 256*8 - 1
    dd IDT_BASE
