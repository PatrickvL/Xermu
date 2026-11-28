; ===========================================================================
; smc_selfcheck.asm — code on a page that keeps getting data written to it.
;
; Data stores that miss the code bytes of a protected page are let through
; one by one; after Executor::SELF_CHECK_THRESHOLD of them the page stays
; writable and its traces check their code bytes on entry instead.  Code
; changes must still be seen there: a patched routine that was translated
; before, and a store into the next instruction of the same trace.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

start:
    ; ---- 1. Data written next to the code, far past the threshold ----
    mov ecx, 200
.fill:
    mov [data], ecx
    dec ecx
    jnz .fill
    ASSERT_EQ dword [data], 1

    ; ---- 2. A routine translated before, then patched ----
    call patched
    ASSERT_EQ eax, 1
    mov dword [patched + 1], 2          ; mov eax, imm32 → imm32 = 2
    call patched
    ASSERT_EQ eax, 2

    ; ---- 3. A store into the next instruction of the same trace ----
    xor ebx, ebx
.next:
    mov [.load + 1], ebx                ; the imm32 of the MOV below
.load:
    mov eax, 0x12345678
    cmp eax, ebx
    je .ok
    mov eax, 0x300
    hlt
.ok:
    inc ebx
    cmp ebx, 4
    jne .next

    ; ---- 4. Data stores keep working (and keep the code) ----
    mov ecx, 50
.fill2:
    mov [data], ecx
    dec ecx
    jnz .fill2
    call patched
    ASSERT_EQ eax, 2

    PASS

patched:
    mov eax, 1
    ret

align 4
data: dd 0
