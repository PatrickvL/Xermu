; ===========================================================================
; sreg_stack.asm — PUSH/POP of segment registers.
;
; These are ordinary 32-bit instructions; they used to be rejected by the
; trace builder and raised #UD.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

    mov ax, 0x23
    mov ds, ax                  ; flat model: only the selector is recorded

    ; 1. PUSH DS / POP ES copies the selector; 32-bit slots move ESP by 4.
    mov ebx, esp
    push ds
    mov ecx, ebx
    sub ecx, esp
    ASSERT_EQ ecx, 4
    movzx edx, word [esp]
    ASSERT_EQ edx, 0x23
    pop es
    ASSERT_EQ esp, ebx
    mov ax, es
    movzx eax, ax
    ASSERT_EQ eax, 0x23

    ; 2. PUSH CS / PUSH SS work too (CS cannot be popped).
    push cs
    push ss
    add esp, 8
    ASSERT_EQ esp, ebx

    ; 3. 16-bit forms (66 prefix) move ESP by 2.
    o16 push es
    mov ecx, ebx
    sub ecx, esp
    ASSERT_EQ ecx, 2
    o16 pop gs
    ASSERT_EQ esp, ebx
    mov ax, gs
    movzx eax, ax
    ASSERT_EQ eax, 0x23

    ; 4. POP DS from a value written to the stack.
    push dword 0x2B
    pop ds
    mov ax, ds
    movzx eax, ax
    ASSERT_EQ eax, 0x2B

    PASS
