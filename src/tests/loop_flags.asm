; ===========================================================================
; loop_flags.asm — JECXZ, JCXZ, LOOP, LOOPE and LOOPNE: both outcomes, and
; the flags are unchanged (they used to be clobbered by TEST/DEC).
; ===========================================================================

%include "harness.inc"

ORG 0x1000

STATUS equ 0x8D5

; Set CF ZF SF (and the reserved bit) and check they survive.
%macro SET_FLAGS 0
    push dword 0x2C3
    popfd
%endmacro
%macro CHECK_FLAGS 0
    pushfd
    pop edx
    and edx, STATUS
    ASSERT_EQ edx, 0xC1                 ; CF ZF SF
%endmacro

    ; 1. JECXZ taken / not taken
    xor ecx, ecx
    SET_FLAGS
    jecxz .t1
    mov eax, 100
    hlt
.t1:
    CHECK_FLAGS
    mov ecx, 5
    SET_FLAGS
    jecxz .f1
    jmp .n1
.f1:
    mov eax, 101
    hlt
.n1:
    CHECK_FLAGS

    ; 2. JCXZ tests CX only
    mov ecx, 0x10000                    ; CX = 0
    SET_FLAGS
    a16 jcxz .t2
    mov eax, 102
    hlt
.t2:
    CHECK_FLAGS
    ASSERT_EQ ecx, 0x10000

    ; 3. LOOP: three iterations, flags untouched
    mov ecx, 3
    xor ebx, ebx
.l3:
    inc ebx
    SET_FLAGS
    loop .l3
    CHECK_FLAGS
    ASSERT_EQ ebx, 3
    ASSERT_EQ ecx, 0

    ; 4. LOOPNE continues while ZF = 0: stops when EBX = 4
    mov ecx, 10
    xor ebx, ebx
.l4:
    inc ebx
    cmp ebx, 4
    loopne .l4
    ASSERT_EQ ebx, 4
    ASSERT_EQ ecx, 6

    ; 5. LOOPE continues while ZF = 1: ZF = 1 while EBX < 3
    mov ecx, 10
    xor ebx, ebx
.l5:
    inc ebx
    xor eax, eax
    cmp ebx, 3
    setae al
    test eax, eax
    loope .l5
    ASSERT_EQ ebx, 3
    ASSERT_EQ ecx, 7

    ; 6. LOOP with ECX = 1 falls through with ECX = 0, flags intact
    mov ecx, 1
    SET_FLAGS
    loop .f6
    jmp .n6
.f6:
    mov eax, 106
    hlt
.n6:
    CHECK_FLAGS
    ASSERT_EQ ecx, 0

    PASS
