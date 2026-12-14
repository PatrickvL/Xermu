; ===========================================================================
; io_cost.asm — port I/O takes bus time (src/systems/microsoft/xbox/io_timing.hpp).
;
; Requires --xbox mode.  An IN or OUT to an LPC-class port (PIT, port 0x61,
; RTC) takes about 1 us, one to a PCI function's port (SMBus) 0.25 us; the
; ACPI PM timer (3.375 MHz) and the TSC (733 MHz) see that time pass.
;
;   1. 1000 x IN 0x61:          ~1000 us  (PM timer 3300..3480 ticks)
;   2. 1000 x OUT 0x70:         ~1000 us
;   3. 1000 x IN from 0xC000:   ~250 us   (820..890)
;   4. REP INSB x 512 from 0x61: ~512 us  (1680..1780): one cost per element
;   5. TSC over 1000 x IN 0x61: 720k..750k cycles
;   6. Linux pit_calibrate_tsc: PIT ch2 mode 0 for 10 ms (11250 counts at
;      1.125 MHz), polling port 0x61 bit 5: the TSC counts 7.26M..7.40M
;      cycles (733 MHz within 1%) and the loop runs 9500..10200 times (Linux
;      wants at least 5000).
;   7. Linux quick_pit_calibrate (pit_expect_msb): two reads of port 0x42
;      per loop see each MSB value 90..130 times (Linux wants more than 50:
;      "each IO is going to take about 1us on real hardware").
; Without the cost every check is off by orders of magnitude.
; ===========================================================================

%include "harness.inc"

PM_TMR    equ 0x8008
SMB_STS   equ 0xC000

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

; PM_START / PM_END reg: PM timer ticks between them in reg (uses EDX, EAX).
%macro PM_START 0
    mov dx, PM_TMR
    in eax, dx
    mov [pm0], eax
%endmacro
%macro PM_END 1
    mov dx, PM_TMR
    in eax, dx
    sub eax, [pm0]
    mov %1, eax
%endmacro

section .text
org 0x1000

start:
    cli

    ; ---- 1. LPC reads ----
    PM_START
    mov ecx, 1000
.l1:
    in al, 0x61
    dec ecx
    jnz .l1
    PM_END esi
    ASSERT_RANGE esi, 3300, 3480

    ; ---- 2. LPC writes (RTC index) ----
    PM_START
    mov ecx, 1000
    mov al, 0x0D
.l2:
    out 0x70, al
    dec ecx
    jnz .l2
    PM_END esi
    ASSERT_RANGE esi, 3300, 3480

    ; ---- 3. PCI reads (SMBus host status) ----
    PM_START
    mov ecx, 1000
.l3:
    mov dx, SMB_STS
    in al, dx
    dec ecx
    jnz .l3
    PM_END esi
    ASSERT_RANGE esi, 820, 890

    ; ---- 4. REP INSB ----
    PM_START
    cld
    mov edi, buffer
    mov ecx, 512
    mov dx, 0x61
    rep insb
    PM_END esi
    ASSERT_RANGE esi, 1680, 1780

    ; ---- 5. TSC across LPC reads ----
    rdtsc
    mov ebx, eax
    mov ecx, 1000
.l5:
    in al, 0x61
    dec ecx
    jnz .l5
    rdtsc
    sub eax, ebx
    ASSERT_RANGE eax, 720000, 750000

    ; ---- 6. PIT calibration of the TSC (Linux pit_calibrate_tsc) ----
    in al, 0x61
    and al, 0xFD            ; speaker off
    or al, 0x01             ; channel 2 gate high
    out 0x61, al
    mov al, 0xB0            ; channel 2, LSB then MSB, mode 0, binary
    out 0x43, al
    mov al, 11250 & 0xFF
    out 0x42, al
    mov al, 11250 >> 8
    out 0x42, al
    rdtsc
    mov ebx, eax
    xor ecx, ecx
.l6:
    inc ecx
    in al, 0x61
    test al, 0x20
    jz .l6
    rdtsc
    sub eax, ebx
    mov edi, ecx
    ASSERT_RANGE eax, 7260000, 7400000
    ASSERT_RANGE edi, 9500, 10200

    ; ---- 7. quick_pit_calibrate's MSB loop ----
    mov al, 0xB0            ; restart channel 2 at 0xFFFF
    out 0x43, al
    mov al, 0xFF
    out 0x42, al
    out 0x42, al
    in al, 0x42             ; let the count start (Linux: one 16-bit read)
    in al, 0x42
    ; Wait for the next MSB change, then count loops per MSB value.
    mov bl, al
.sync:
    in al, 0x42
    in al, 0x42
    cmp al, bl
    je .sync
    mov ebp, 4              ; four MSB values
.msb:
    mov bl, al
    xor ecx, ecx
.same:
    inc ecx
    in al, 0x42
    in al, 0x42
    cmp al, bl
    je .same
    ASSERT_RANGE ecx, 90, 130
    dec ebp
    jnz .msb

    PASS

pm0:    dd 0
buffer: times 512 db 0
