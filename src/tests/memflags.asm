; ===========================================================================
; memflags.asm — EFLAGS across memory accesses, for RAM and MMIO.
;
; MOV loads/stores must leave every status flag untouched, and read-modify-
; write instructions on memory must produce the architectural flags.  In
; handler mode each access is bracketed by inline checks that save and
; restore the flags themselves (LAHF/SAHF + OF), which this verifies.
; The MMIO half uses test_runner's register-file device at 0x08000000.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

RAMV  equ 0x00002000
MMIOV equ 0x08000020

STATUS equ 0x8D5                       ; CF PF AF ZF SF OF

; Expect (EFLAGS & STATUS) == %1
%macro EXPECT_FLAGS 1
    pushfd
    pop edx
    and edx, STATUS
    ASSERT_EQ edx, %1
%endmacro

%macro FLAG_CASES 1
    ; 1. All status flags set (OF via signed overflow, CF/AF/PF/ZF/SF via
    ;    pushed EFLAGS), then a load and a store must keep them.
    push dword 0x8D5 | 0x2
    popfd
    mov eax, [%1]
    EXPECT_FLAGS 0x8D5
    push dword 0x8D5 | 0x2
    popfd
    mov [%1 + 4], eax
    EXPECT_FLAGS 0x8D5

    ; 2. All status flags clear across a load and a store.
    push dword 0x2
    popfd
    mov eax, [%1]
    EXPECT_FLAGS 0
    push dword 0x2
    popfd
    mov [%1 + 4], eax
    EXPECT_FLAGS 0

    ; 3. ADD [mem] with signed overflow: 0x7FFFFFFF + 1 -> OF SF AF PF
    mov dword [%1], 0x7FFFFFFF
    add dword [%1], 1
    EXPECT_FLAGS 0x894
    ASSERT_EQ_MEM %1, 0x80000000

    ; 4. ADD [mem] with carry out and zero result -> CF ZF AF PF
    mov dword [%1], 0xFFFFFFFF
    add dword [%1], 1
    EXPECT_FLAGS 0x055
    ASSERT_EQ_MEM %1, 0

    ; 5. CMP [mem] (read only) borrow -> CF SF AF PF; memory unchanged
    mov dword [%1], 1
    cmp dword [%1], 2
    EXPECT_FLAGS 0x095
    ASSERT_EQ_MEM %1, 1
%endmacro

    FLAG_CASES RAMV
    FLAG_CASES MMIOV

    PASS
