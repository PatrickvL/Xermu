; ===========================================================================
; if_inline.asm — CLI/STI run in the trace (if_inline_helper) or as
; privileged stops, with the same results.
;
; Run with --xbox --no-hle (a PIC and PIT, no HLE handler: as under a guest
; kernel) and cycle time, where CLI/STI run inline, in fastmem, handler and
; generic modes; and without cycle time (if_inline_steps), where they stay
; privileged stops.
;
; The STI interrupt shadow: an STI that sets IF lets an interrupt waiting in
; only after the next instruction (Intel SDM, STI).
;
; Tests:
;   1-3. The guest's status flags pass CLI/STI unchanged; IF reads back.
;   4.   STI; CLI with IRQ 0 waiting: not taken (the shadow covers the CLI).
;   5.   STI; HLT with IRQ 0 waiting: the HLT runs, then the interrupt is
;        taken at once (the STI; HLT idiom).
;   6.   STI; NOP; CLI with IRQ 0 waiting: taken after the NOP.
;   7.   A loop of CLI/STI pairs with the PIT running: every iteration counted.
; ===========================================================================

%include "harness.inc"

IDT_BASE equ 0x3000

%macro BUILD_IDT_ENTRY 2
    mov eax, %2
    mov word [IDT_BASE + %1*8 + 0], ax
    mov word [IDT_BASE + %1*8 + 2], 0x0008
    mov byte [IDT_BASE + %1*8 + 4], 0
    mov byte [IDT_BASE + %1*8 + 5], 0x8E
    shr eax, 16
    mov word [IDT_BASE + %1*8 + 6], ax
%endmacro

; IF (EFLAGS bit 9) into eax.
%macro READ_IF 0
    pushfd
    pop eax
    shr eax, 9
    and eax, 1
%endmacro

; Spin with IF clear until IRQ 0 waits in the master PIC's IRR.
%macro WAIT_IRR0 0
%%w:
    mov al, 0x0A        ; OCW3: read IRR
    out 0x20, al
    in al, 0x20
    test al, 1
    jz %%w
%endmacro

section .text
org 0x1000

start:
    cli
    lidt [idt_desc]
    mov al, 0x11        ; ICW1
    out 0x20, al
    mov al, 0x40        ; ICW2: vectors 0x40-0x47
    out 0x21, al
    mov al, 0x04        ; ICW3
    out 0x21, al
    mov al, 0x01        ; ICW4
    out 0x21, al
    mov al, 0xFF        ; all masked for tests 1-3
    out 0x21, al
    BUILD_IDT_ENTRY 0x40, timer_isr

; === 1. CLI keeps ZF; IF reads 0 ===
    mov ebx, 5
    cmp ebx, 5          ; ZF = 1
    cli
    jne .bad1
    READ_IF
    ASSERT_EQ eax, 0
    jmp .t2
.bad1:
    mov eax, 100
    hlt

; === 2. STI keeps CF and SF; IF reads 1 ===
.t2:
    mov ebx, -1
    add ebx, 0          ; SF = 1
    stc                 ; CF = 1
    sti
    jnc .bad2
    jns .bad2
    READ_IF
    ASSERT_EQ eax, 1
    jmp .t3
.bad2:
    mov eax, 101
    hlt

; === 3. CLI; STI back to back, flags from before both ===
.t3:
    xor ebx, ebx        ; ZF = 1, CF = 0
    cli
    sti
    cli
    jnz .bad3
    jc .bad3
    READ_IF
    ASSERT_EQ eax, 0
    jmp .t4
.bad3:
    mov eax, 102
    hlt

; === 4. STI; CLI with IRQ 0 waiting: not taken (shadow) ===
.t4:
    mov al, 0x34        ; PIT ch0, lo/hi, mode 2
    out 0x43, al
    mov al, 0xE8        ; count 1000 (about 1.19 kHz)
    out 0x40, al
    mov al, 0x03
    out 0x40, al
    mov al, 0xFE        ; unmask IRQ 0
    out 0x21, al
    WAIT_IRR0
    mov dword [timer_count], 0
    sti
    cli
    mov eax, [timer_count]
    ASSERT_EQ eax, 0

; === 5. STI; HLT with IRQ 0 waiting: the HLT, then the interrupt ===
; (IRQ 0 still waits from test 4.)
    WAIT_IRR0
    mov dword [timer_count], 0
    sti
    hlt
    cli
    mov eax, [timer_count]
    ASSERT_EQ eax, 1

; === 6. STI; NOP; CLI with IRQ 0 waiting: taken after the NOP ===
    WAIT_IRR0
    mov dword [timer_count], 0
    sti
    nop
    cli
    mov eax, [timer_count]
    ASSERT_EQ eax, 1

; === 7. CLI/STI pairs in a loop, the PIT running ===
    mov dword [timer_count], 0
    xor edx, edx
    mov ecx, 1000000
    sti
.loop6:
    cli
    inc edx
    sti
    dec ecx
    jnz .loop6
    cli
    ASSERT_EQ edx, 1000000
    mov eax, [timer_count]
    ASSERT_NE eax, 0

    mov al, 0xFF
    out 0x21, al
    PASS

timer_isr:
    inc dword [timer_count]
    push eax
    mov al, 0x20        ; EOI
    out 0x20, al
    pop eax
    iretd

align 4
timer_count: dd 0
idt_desc:
    dw 256*8 - 1
    dd IDT_BASE
