; ===========================================================================
; determinism.asm — the clocks a guest can read, mixed into a hash.
;
; Runs on the Xbox machine (--xbox) with the HLE stubs.  Each round does some
; work, so that device time moves, then reads the CPU's TSC (RDTSC), PTIMER
; (TIME_0/TIME_1) and the kernel's KeQueryPerformanceCounter and
; KeQuerySystemTime, and mixes all of them into a hash.  Results at RESULTS:
;   +0   hash
;   +4   first TSC (low)        +8   last TSC (low)
;   +12  first PTIMER TIME_0    +16  last PTIMER TIME_0
;   +20  first KeQPC (low)      +24  last KeQPC (low)
; On its own the program only checks that every clock moved forward;
; test_determinism runs it twice with device threads off and requires the
; same hash, so a clock that leaks host time fails there.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

RESULTS     equ 0x3000
SYSTIME     equ 0x3100
PTIMER_T0   equ 0xFD009400
PTIMER_T1   equ 0xFD009410
STUB_KeQueryPerformanceCounter equ 0x80000 + 126 * 8
STUB_KeQuerySystemTime         equ 0x80000 + 128 * 8
ROUNDS      equ 64

; MIX reg/mem: hash (EDI) = hash * 31 ^ value
%macro MIX 1
    imul edi, edi, 31
    xor  edi, %1
%endmacro

start:
    mov edi, 0x811C9DC5
    mov ebp, ROUNDS
.round:
    ; Work between the reads (device time follows executed code).
    mov ecx, 3000
    xor ebx, ebx
.work:
    add ebx, ecx
    rol ebx, 3
    dec ecx
    jnz .work
    MIX ebx

    rdtsc
    MIX eax
    MIX edx
    cmp ebp, ROUNDS
    jne .tsc_last
    mov [RESULTS + 4], eax
.tsc_last:
    mov [RESULTS + 8], eax

    mov eax, [PTIMER_T0]
    MIX eax
    cmp ebp, ROUNDS
    jne .pt_last
    mov [RESULTS + 12], eax
.pt_last:
    mov [RESULTS + 16], eax
    mov eax, [PTIMER_T1]
    MIX eax

    call STUB_KeQueryPerformanceCounter  ; ULONGLONG in EDX:EAX, no arguments
    MIX eax
    MIX edx
    cmp ebp, ROUNDS
    jne .qpc_last
    mov [RESULTS + 20], eax
.qpc_last:
    mov [RESULTS + 24], eax

    push SYSTIME
    call STUB_KeQuerySystemTime
    MIX dword [SYSTIME]
    MIX dword [SYSTIME + 4]

    dec ebp
    jnz .round
    mov [RESULTS], edi

    ; Every clock moved forward over the rounds.
    mov eax, [RESULTS + 8]
    cmp eax, [RESULTS + 4]
    ja .tsc_ok
    mov eax, 1
    hlt
.tsc_ok:
    mov eax, [RESULTS + 16]
    cmp eax, [RESULTS + 12]
    ja .pt_ok
    mov eax, 2
    hlt
.pt_ok:
    mov eax, [RESULTS + 24]
    cmp eax, [RESULTS + 20]
    ja .qpc_ok
    mov eax, 3
    hlt
.qpc_ok:
    PASS
