; ===========================================================================
; movx.asm — MOVZX / MOVSX from RAM and from MMIO.
;
; Covers byte and word sources, 32- and 16-bit destinations.  The MMIO half
; uses test_runner's register-file device at 0x08000000 (just past RAM): in
; fastmem mode those loads fault and are patched into helper calls, which
; must zero- or sign-extend instead of merging into the old register value.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

RAMV  equ 0x00002000
MMIOV equ 0x08000010

%macro MOVX_CASES 1
    ; byte 0xF0, word 0x81F0 at %1
    mov eax, 0xAAAAAAAA
    movzx eax, byte [%1]
    ASSERT_EQ eax, 0x000000F0
    mov eax, 0xAAAAAAAA
    movzx eax, word [%1]
    ASSERT_EQ eax, 0x000081F0
    mov eax, 0xAAAAAAAA
    movsx eax, byte [%1]
    ASSERT_EQ eax, 0xFFFFFFF0
    mov eax, 0xAAAAAAAA
    movsx eax, word [%1]
    ASSERT_EQ eax, 0xFFFF81F0
    ; 16-bit destinations keep bits 16-31, and must not touch other registers
    mov esi, 0x11111111
    mov ebx, 0xBBBBBBBB
    movzx bx, byte [%1]
    ASSERT_EQ ebx, 0xBBBB00F0
    mov ebx, 0xBBBBBBBB
    movsx bx, byte [%1]
    ASSERT_EQ ebx, 0xBBBBFFF0
    ASSERT_EQ esi, 0x11111111
    ; ECX destination (a different helper register)
    mov ecx, 0xCCCCCCCC
    movsx ecx, byte [%1]
    ASSERT_EQ ecx, 0xFFFFFFF0
%endmacro

    mov dword [RAMV], 0x000081F0
    MOVX_CASES RAMV

    mov dword [MMIOV], 0x000081F0
    MOVX_CASES MMIOV

    PASS
