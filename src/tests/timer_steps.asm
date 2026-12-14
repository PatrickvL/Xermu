; ===========================================================================
; timer_steps.asm — the CPU reads the timers to the step, not to the device
; tick (device_step_cycles, src/systems/microsoft/xbox/device_events.hpp).
;
; Requires --xbox mode.  A device tick is 1.4 us; a port access 1 us
; (io_timing.hpp).  Read back to back:
;   1. the PM timer (3.375 MHz): 64 deltas, each 3..4 counts (one read,
;      1 us = 3.4 counts).  Read per tick they would be 0 or 4..5.
;   2. the TSC around one IN 0x61: 733..800 cycles (per tick: 32 or 1024+).
;   3. PIT channel 2 (1.125 MHz), latch + LSB + MSB per read (3 us): 32
;      deltas, each 3..4 counts (per tick: 3 or 5 as well).
;   4. NV2A PTIMER TIME_0 around one IN 0x61: 976..1056 ns (per tick: the
;      32 ns read-to-read step or about 1397 ns).
; ===========================================================================

%include "harness.inc"

PM_TMR    equ 0x8008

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
    cli

    ; ---- 1. PM timer deltas ----
    mov dx, PM_TMR
    in eax, dx
    mov ebx, eax
    mov ecx, 64
    xor esi, esi            ; smallest delta
    not esi
    xor edi, edi            ; largest delta
.l1:
    in eax, dx
    mov ebp, eax
    sub eax, ebx
    mov ebx, ebp
    cmp eax, esi
    jae .n1
    mov esi, eax
.n1:
    cmp eax, edi
    jbe .m1
    mov edi, eax
.m1:
    dec ecx
    jnz .l1
    ASSERT_RANGE esi, 3, 4
    ASSERT_RANGE edi, 3, 4

    ; ---- 2. TSC around one port read ----
    rdtsc
    mov ebx, eax
    in al, 0x61
    rdtsc
    sub eax, ebx
    ASSERT_RANGE eax, 733, 800

    ; ---- 3. PIT channel 2 deltas ----
    in al, 0x61
    and al, 0xFD
    or al, 0x01             ; gate high, speaker off
    out 0x61, al
    mov al, 0xB4            ; channel 2, LSB/MSB, mode 2, binary
    out 0x43, al
    mov al, 0xFF
    out 0x42, al
    out 0x42, al
    call pit2
    mov ebx, eax
    mov ecx, 32
    xor esi, esi
    not esi
    xor edi, edi
.l3:
    call pit2
    mov ebp, eax
    neg eax
    add eax, ebx            ; counts down: previous - current
    mov ebx, ebp
    cmp eax, esi
    jae .n3
    mov esi, eax
.n3:
    cmp eax, edi
    jbe .m3
    mov edi, eax
.m3:
    dec ecx
    jnz .l3
    ASSERT_RANGE esi, 3, 4
    ASSERT_RANGE edi, 3, 4

    ; ---- 4. PTIMER TIME_0 around one port read ----
    mov ebx, [0xFD009400]   ; NV2A PTIMER TIME_0
    in al, 0x61
    mov eax, [0xFD009400]
    sub eax, ebx
    ASSERT_RANGE eax, 976, 1056

    PASS

; Channel 2's count in eax (latched).
pit2:
    mov al, 0x80            ; latch channel 2
    out 0x43, al
    in al, 0x42
    mov ah, al
    in al, 0x42
    xchg al, ah
    movzx eax, ax
    ret
