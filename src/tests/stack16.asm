; ===========================================================================
; stack16.asm — 16-bit stack forms (operand-size prefix 66) on the guest stack.
;
; PUSHFW / POPFW (66 9C / 66 9D), PUSH r16 / POP r16 (66 50+r / 66 58+r) and
; PUSH imm16 (66 6A / 66 68) move ESP by 2 and touch only the low word of
; the guest stack.  They must not run on the host stack.  PUSHA / POPA
; (66 60 / 66 61) move ESP by 16 and keep the registers' upper words.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

    mov ebx, esp                ; ESP at the start

; === 1. PUSHFW: ESP - 2, the low word of EFLAGS at [ESP] ===
    mov dword [esp-4], 0xDEADBEEF
    stc
    o16 pushf
    mov eax, ebx
    sub eax, esp
    ASSERT_EQ eax, 2
    movzx eax, word [esp]
    and eax, 0x0001             ; CF
    ASSERT_EQ eax, 1
    movzx eax, word [esp-2]     ; the word below is untouched
    ASSERT_EQ eax, 0xBEEF

; === 2. POPFW: ESP + 2, flags from the word ===
    clc
    mov word [esp], 0x0003      ; CF set (bit 1 is always 1)
    o16 popf
    setc dl                     ; CF before any compare
    mov eax, esp
    ASSERT_EQ eax, ebx
    movzx eax, dl
    ASSERT_EQ eax, 1
    mov word [esp-2], 0x0002    ; CF clear
    sub esp, 2
    stc
    o16 popf
    setc dl
    movzx eax, dl
    ASSERT_EQ eax, 0
    mov eax, esp
    ASSERT_EQ eax, ebx

; === 3. PUSH r16 / POP r16 ===
    mov ecx, 0x12345678
    push cx
    mov eax, ebx
    sub eax, esp
    ASSERT_EQ eax, 2
    movzx eax, word [esp]
    ASSERT_EQ eax, 0x5678
    mov edx, 0xFFFFFFFF
    pop dx
    ASSERT_EQ edx, 0xFFFF5678
    mov eax, esp
    ASSERT_EQ eax, ebx

; === 4. PUSH imm16 ===
    o16 push word 0x4321
    mov eax, ebx
    sub eax, esp
    ASSERT_EQ eax, 2
    movzx eax, word [esp]
    ASSERT_EQ eax, 0x4321
    add esp, 2

; === 5. PUSHA / POPA: eight words; POPA keeps the upper words ===
; (GTA: Vice City brackets RDTSC with them and stores through [ESP+0x24],
; its pointer above the 16 bytes; 32 bytes pushed overwrote an object.)
    mov dword [esp-20], 0xDEADBEEF
    mov eax, 0x11110001
    mov ecx, 0x22220002
    mov edx, 0x33330003
    mov esi, 0x55550005
    mov edi, 0x66660006
    o16 pusha
    mov ebp, ebx
    sub ebp, esp
    ASSERT_EQ ebp, 16
    movzx ebp, word [esp+14]    ; AX first, at the top
    ASSERT_EQ ebp, 0x0001
    movzx ebp, word [esp+6]     ; SP as it was
    xor bp, bx
    ASSERT_EQ ebp, 0
    movzx ebp, word [esp]       ; DI last, at the bottom
    ASSERT_EQ ebp, 0x0006
    mov ebp, [esp-4]            ; nothing written below
    ASSERT_EQ ebp, 0xDEADBEEF
    mov word [esp+14], 0x00AA   ; AX
    mov word [esp+12], 0x00CC   ; CX
    mov word [esp], 0x00DD      ; DI
    o16 popa
    ASSERT_EQ eax, 0x111100AA
    ASSERT_EQ ecx, 0x222200CC
    ASSERT_EQ edi, 0x666600DD
    ASSERT_EQ esi, 0x55550005
    mov eax, esp
    ASSERT_EQ eax, ebx

; === 6. Odd ESP: a 32-bit call / ret still pairs ===
    sub esp, 2
    call .leaf
    add esp, 2
    mov eax, esp
    ASSERT_EQ eax, ebx
    jmp .done
.leaf:
    o16 pushf
    o16 popf
    ret
.done:
    PASS
