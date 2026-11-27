; ===========================================================================
; smc_paging.asm — self-modifying code and remapped code.
;
; 1-2. A store into the trace that is running (by the JIT code itself, or
;      by a C helper for REP MOVSB): the modified instruction later in the
;      same trace must execute in its new form.
; 3.   Code at VA 0x400000 lives at PA 0x600000; it is modified through
;      another virtual address (the identity view of PA 0x600000).
; 4.   The page at VA 0x400000 is remapped to other code (PTE + INVLPG).
; 5.   CR3 switches to page tables that map other code there.
; The function at VA 0x400000 is reached by a direct CALL, which gets
; linked to its trace after the first call.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

PD    equ 0x10000
PT    equ 0x11000
PD2   equ 0x12000
PT2   equ 0x13000
FN    equ 0x00400000            ; VA of the function

    ; ---- 1. Modify the immediate of a later instruction in this trace ----
    mov byte [.imm1 + 1], 42
.imm1:
    mov eax, 0                  ; B8 imm32: becomes mov eax, 42
    ASSERT_EQ eax, 42

    ; ---- 2. Modify the very next instruction ----
    mov byte [.imm2 + 1], 7
.imm2:
    mov ebx, 1                  ; becomes mov ebx, 7
    ASSERT_EQ ebx, 7

    ; ---- 2b. The same, written by REP MOVSB (a C helper) ----
    mov esi, new_imm
    mov edi, .imm3 + 1
    mov ecx, 1
    rep movsb
.imm3:
    mov edx, 0                  ; becomes mov edx, 9
    ASSERT_EQ edx, 9

    ; ---- Paging: identity 4 MB except VA 0x400000 -> PA 0x600000 ----
    mov edi, PD
    mov ecx, 4096
    xor eax, eax
    rep stosd                   ; clears PD, PT, PD2, PT2
    mov dword [PD + 0], 0x00000083           ; identity 0-4 MB
    mov dword [PD + 4], PT | 0x03            ; 4-8 MB through PT
    mov dword [PD + 8], 0x00800083           ; identity 8-12 MB
    mov dword [PT + 0x000 * 4], 0x00600003   ; VA 0x400000 -> PA 0x600000
    mov dword [PT + 0x200 * 4], 0x00600003   ; identity view of PA 0x600000
    mov dword [PT + 0x300 * 4], 0x00700003   ; identity view of PA 0x700000
    ; Second page directory: VA 0x400000 -> PA 0x800000.
    mov dword [PD2 + 0], 0x00000083
    mov dword [PD2 + 4], PT2 | 0x03
    mov dword [PD2 + 8], 0x00800083
    mov dword [PT2 + 0x000 * 4], 0x00800003

    ; Functions: mov eax, imm32 / ret
    mov dword [0x600000], 0x000001B8         ; mov eax, 1
    mov dword [0x600004], 0x0000C300         ;   ... ret
    mov dword [0x700000], 0x000003B8         ; mov eax, 3
    mov dword [0x700004], 0x0000C300
    mov dword [0x800000], 0x000004B8         ; mov eax, 4
    mov dword [0x800004], 0x0000C300

    mov eax, PD
    mov cr3, eax
    mov eax, cr0
    or eax, 0x80000000
    mov cr0, eax

    call FN
    ASSERT_EQ eax, 1
    call FN                     ; linked now
    ASSERT_EQ eax, 1

    ; ---- 3. Modify the function through another virtual address ----
    mov byte [0x600000 + 1], 2  ; identity view of the function's frame
    call FN
    ASSERT_EQ eax, 2

    ; ---- 4. Remap the function's page to PA 0x700000 ----
    call FN                     ; linked again
    mov dword [PT + 0x000 * 4], 0x00700003
    invlpg [FN]
    call FN
    ASSERT_EQ eax, 3

    ; ---- 5. Switch to the second page directory ----
    call FN
    mov eax, PD2
    mov cr3, eax
    call FN
    ASSERT_EQ eax, 4

    PASS

new_imm: db 9
