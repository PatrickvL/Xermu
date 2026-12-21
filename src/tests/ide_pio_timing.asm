; ===========================================================================
; ide_pio_timing.asm — IDE PIO accesses take the bus cycle the controller's
; timing registers give (io_timing.hpp ide_pio_cost; PCI 0:9 config 0x50+).
;
; Requires --xbox mode.  PM timer (3.375 MHz) ticks over 1000 accesses:
;   1. data port 0x1F0, the boot's drive timing (setup 4, active 3,
;      recovery 1 PCI clocks + the PCI transaction: 0.36 us):  1190..1290
;   2. status port 0x1F7, the boot's 8-bit timing (4 + 16 + 16: 1.2 us):
;                                                              3980..4150
;   3. data port after programming drive 0 for PIO mode 4 as Linux does
;      (0x5B = 0x20: active 3, recovery 1; setup 1: 0.27 us):    880..960
;   4. device 1 selected: its own drive timing (setup 4) again: 1190..1290
; ===========================================================================

%include "harness.inc"

PM_TMR    equ 0x8008
IDE_CFG   equ 0x80004858    ; bus 0, device 9, function 0, register 0x58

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

; TIME port, width(al/ax): PM ticks over 1000 reads in esi
%macro TIME_READS 2
    mov dx, PM_TMR
    in eax, dx
    mov edi, eax
    mov ecx, 1000
    mov dx, %1
%%l:
    in %2, dx
    dec ecx
    jnz %%l
    mov dx, PM_TMR
    in eax, dx
    sub eax, edi
    mov esi, eax
%endmacro

section .text
org 0x1000

start:
    cli
    mov dx, 0x1F6
    mov al, 0xA0            ; device 0
    out dx, al

    TIME_READS 0x1F0, ax
    ASSERT_RANGE esi, 1190, 1290

    TIME_READS 0x1F7, al
    ASSERT_RANGE esi, 3980, 4150

    ; Drive 0 (primary master): drive timing 0x5B = 0x20, setup bits 7:6 = 0.
    mov dx, 0xCF8
    mov eax, IDE_CFG
    out dx, eax
    mov dx, 0xCFF
    mov al, 0x20
    out dx, al
    mov dx, 0xCF8
    mov eax, IDE_CFG + 4    ; register 0x5C
    out dx, eax
    mov dx, 0xCFC
    in al, dx
    and al, 0x3F
    out dx, al

    TIME_READS 0x1F0, ax
    ASSERT_RANGE esi, 880, 960

    mov dx, 0x1F6
    mov al, 0xB0            ; device 1
    out dx, al
    TIME_READS 0x1F0, ax
    ASSERT_RANGE esi, 1190, 1290
    mov dx, 0x1F6
    mov al, 0xA0
    out dx, al

    PASS
