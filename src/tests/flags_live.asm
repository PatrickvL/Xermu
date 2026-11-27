; ===========================================================================
; flags_live.asm — guest flags around memory instructions.
;
; 1. ADC/SBB with a memory destination read CF and define new flags; the
;    trace builder used to restore the flags from before the instruction.
; 2. The inline memory checks skip saving flags where the flag-liveness
;    analysis says they are dead.  A shift by CL = 0 leaves all flags
;    unchanged, so it must not count as overwriting them.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

MEM equ 0x2000

    ; 1. ADC/SBB [mem] produce their own flags.
    mov dword [MEM], 5
    stc
    adc dword [MEM], 0                  ; 6, CF = 0
    setc al
    movzx eax, al
    ASSERT_EQ eax, 0
    ASSERT_EQ_MEM MEM, 6
    mov dword [MEM], 0xFFFFFFFF
    clc
    sbb dword [MEM], 0xFFFFFFFF         ; 0, CF = 0, ZF = 1
    setz al
    movzx eax, al
    ASSERT_EQ eax, 1
    mov dword [MEM], 0
    stc
    adc dword [MEM], 0xFFFFFFFF         ; 0, CF = 1
    setc al
    movzx eax, al
    ASSERT_EQ eax, 1

    ; 2. ZF from the CMP must survive the load's checks and the zero shift.
    mov dword [MEM], 7
    xor ecx, ecx
    mov eax, 1
    cmp eax, 1                          ; ZF = 1
    mov ebx, [MEM]
    shl eax, cl                         ; count 0: flags unchanged
    setz al
    movzx eax, al
    ASSERT_EQ eax, 1

    PASS
