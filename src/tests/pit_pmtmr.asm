; ===========================================================================
; pit_pmtmr.asm — PIT IRQ 0 ticks while the CPU polls the ACPI PM timer.
;
; Requires --xbox mode.  The kernel's clock runs on PIT channel 0 at 1 kHz
; (1125 counts at 1.125 MHz) and KeStallExecutionProcessor busy-waits on
; the PM timer (3.375 MHz, port 0x8008): both clocks must agree, and every
; IRQ 0 that falls into a polling loop must be delivered.
;
;   1. Poll the PM timer for 2 ms (6750 ticks) with interrupts on:
;      2 IRQ 0s (1..3 for the phase of the first and last tick).
;   2. 4 ms with each read inside pushf / cli ... popf, as oxkrnl's
;      pm_timer_64 does: interrupts are open only between popf and the
;      next cli, and every tick must still be taken there (3..5).
; (Short spans: the ctest runs within test_runner's default step budget.
; With --steps 300000000, 20 ms spans gave 20 ticks open and 19..21 with
; pushf / cli ... popf.)
; ===========================================================================

%include "harness.inc"

IDT_BASE  equ 0x3000
PM_TMR    equ 0x8008
TICKS_MS  equ 3375

%macro BUILD_IDT_ENTRY 2
    mov eax, %2
    mov word [IDT_BASE + %1*8 + 0], ax
    mov word [IDT_BASE + %1*8 + 2], 0x0008
    mov byte [IDT_BASE + %1*8 + 4], 0
    mov byte [IDT_BASE + %1*8 + 5], 0x8E
    shr eax, 16
    mov word [IDT_BASE + %1*8 + 6], ax
%endmacro

; POLL_MS ms: count IRQ 0s over ms milliseconds of PM-timer polling.
; Result in timer_count.
%macro POLL_MS 1
    cli
    mov dword [timer_count], 0
    mov dx, PM_TMR
    in eax, dx
    mov ebx, eax
    sti
%%spin:
    in eax, dx
    sub eax, ebx
    cmp eax, %1 * TICKS_MS
    jb %%spin
    cli
%endmacro

; ASSERT_RANGE reg, lo, hi
%macro ASSERT_RANGE 3
    %assign __test_num __test_num + 1
    cmp %1, %2
    jb %%bad
    cmp %1, %3
    jbe %%ok
%%bad:
    mov eax, __test_num
    hlt
%%ok:
%endmacro

section .text
org 0x1000

start:
    lidt [idt_desc]
    mov al, 0x11        ; ICW1
    out 0x20, al
    mov al, 0x40        ; ICW2: vectors 0x40-0x47
    out 0x21, al
    mov al, 0x04        ; ICW3
    out 0x21, al
    mov al, 0x01        ; ICW4
    out 0x21, al
    mov al, 0xFE        ; IRQ 0 only
    out 0x21, al
    BUILD_IDT_ENTRY 0x40, timer_isr

    ; PIT ch0: mode 2, 1125 counts = 1 ms.
    mov al, 0x34
    out 0x43, al
    mov al, 1125 & 0xFF
    out 0x40, al
    mov al, 1125 >> 8
    out 0x40, al

    ; Let the first tick pass so the phase is settled.
    sti
.first:
    cmp dword [timer_count], 0
    je .first

    ; ---- 1. 2 ms ----
    POLL_MS 2
    mov ecx, [timer_count]
    ASSERT_RANGE ecx, 1, 3

    ; ---- 2. 4 ms, reads with interrupts closed around them ----
    cli
    mov dword [timer_count], 0
    mov dx, PM_TMR
    in eax, dx
    mov ebx, eax
    sti
.spin3:
    call read_closed
    sub eax, ebx
    cmp eax, 4 * TICKS_MS
    jb .spin3
    cli
    mov ecx, [timer_count]
    ASSERT_RANGE ecx, 3, 5

    PASS

; The PM timer in eax, read with interrupts off (pushf / cli / popf).
read_closed:
    pushfd
    cli
    in eax, dx
    popfd
    ret

timer_isr:
    inc dword [timer_count]
    push eax
    mov al, 0x20
    out 0x20, al
    pop eax
    iretd

timer_count: dd 0

idt_desc:
    dw 256*8 - 1
    dd IDT_BASE
