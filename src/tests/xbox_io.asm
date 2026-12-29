; ===========================================================================
; xbox_io.asm — Miscellaneous Xbox I/O port tests (--xbox mode).
;
; Tests system control port (0x61), POST code port (0x80), and
; debug console signature (0xE9):
;   1. System port B read returns value with bit 5 set
;   2. System port B refresh toggle: bit 4 changes with time (~15 us), within
;      a bounded number of reads
;   3. System port B write bits 0-1, readback preserves them
;   4. POST code write/read (port 0x80)
;   5. POST code second write overwrites first
;   6. Debug console read returns magic 0xE9
; ===========================================================================

%include "harness.inc"

ORG 0x1000

; === 1. System port B read — initial value has bit 5 set ===
    in  al, 0x61
    movzx eax, al
    and eax, 0x20          ; bit 5 = timer 2 output
    ASSERT_EQ eax, 0x20

; === 2. Refresh toggle: bit 4 flips with the refresh clock, not per read ===
    in  al, 0x61
    and al, 0x10           ; bit 4 now
    mov ah, al
    mov ecx, 100000        ; reads cost I/O time: a flip comes long before
.refresh:
    in  al, 0x61
    and al, 0x10
    cmp al, ah
    jne .flipped
    dec ecx
    jnz .refresh
.flipped:
    xor eax, eax
    test ecx, ecx
    setnz al               ; 1 if it flipped
    ASSERT_EQ eax, 1

; === 3. Write bits 0-1, readback preserves them ===
    mov al, 0x03           ; set timer gate + speaker
    out 0x61, al
    in  al, 0x61
    movzx eax, al
    and eax, 0x03
    ASSERT_EQ eax, 0x03

; === 4. POST code write/read (port 0x80) ===
    mov al, 0xAA
    out 0x80, al
    in  al, 0x80
    movzx eax, al
    ASSERT_EQ eax, 0xAA

; === 5. POST code second write overwrites ===
    mov al, 0x55
    out 0x80, al
    in  al, 0x80
    movzx eax, al
    ASSERT_EQ eax, 0x55

; === 6. Debug console read returns magic 0xE9 ===
    mov dx, 0xE9
    in  al, dx
    movzx eax, al
    ASSERT_EQ eax, 0xE9

    PASS
