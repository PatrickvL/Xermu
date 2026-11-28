; ===========================================================================
; mmio_forms.asm — instruction forms against MMIO.
;
; The test runner's register file at 0x08000000 behaves like memory.  Each
; form runs once on a RAM copy and once on the register file, starting from
; the same value and flags; the results (register, memory and flags) must
; match.  In fastmem mode this covers the patched sites (MOV forms) and the
; forms the fault handler emulates; in handler mode the bounce buffer path.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

MMIO   equ 0x08000000
RAM    equ 0x9000
STATUS equ 0x8D5

; FORM name, instruction with OPND as the memory operand
; Runs `insn` on [RAM] and [MMIO] (both preset to 0x8D5A3C96, EBX/ECX/EDX
; preset), then compares EAX, ECX, EDX, the memory dword and the flags.
; Run on a generic machine (--generic): with the Xbox memory map,
; 0x08000000 is not MMIO.
%macro FORM 1+
    %define OPND dword [RAM]
    %define OPNDW word [RAM]
    %define OPNDB byte [RAM]
    %define RAM_OR_MMIO_Q RAM
    mov dword [RAM], 0x8D5A3C96
    mov eax, 0x13572468
    mov ebx, 0x00000305
    mov ecx, 0x00000003
    mov edx, 0x80000001
    push dword 0x2C7                    ; CF PF AF ZF SF set
    popfd
    %1
    pushfd
    pop dword [res_flags]
    mov [res_eax], eax
    mov [res_ecx], ecx
    mov [res_edx], edx
    mov esi, [RAM]
    mov [res_mem], esi
    %undef OPND
    %undef OPNDW
    %undef OPNDB
    %undef RAM_OR_MMIO_Q
    %define OPND dword [MMIO]
    %define OPNDW word [MMIO]
    %define OPNDB byte [MMIO]
    %define RAM_OR_MMIO_Q MMIO
    mov dword [MMIO], 0x8D5A3C96
    mov eax, 0x13572468
    mov ebx, 0x00000305
    mov ecx, 0x00000003
    mov edx, 0x80000001
    push dword 0x2C7
    popfd
    %1
    pushfd
    pop edi
    ASSERT_EQ eax, [res_eax]
    ASSERT_EQ ecx, [res_ecx]
    ASSERT_EQ edx, [res_edx]
    mov esi, [MMIO]
    ASSERT_EQ esi, [res_mem]
    and edi, STATUS
    mov esi, [res_flags]
    and esi, STATUS
    ASSERT_EQ edi, esi
    %undef OPND
    %undef OPNDW
    %undef OPNDB
    %undef RAM_OR_MMIO_Q
%endmacro

    ; ---- moves (patched in fastmem) ----
    FORM mov eax, OPND
    FORM mov OPND, edx
    FORM mov ax, OPNDW
    FORM mov OPNDW, cx
    FORM mov al, OPNDB
    FORM mov OPNDB, dl
    FORM mov ah, OPNDB
    FORM mov OPNDB, bh
    FORM movzx eax, OPNDB
    FORM movzx eax, OPNDW
    FORM movsx eax, OPNDB
    FORM movsx edx, OPNDW
    FORM mov OPND, 0x12345678
    FORM mov OPNDW, 0x4321
    FORM mov OPNDB, 0x99

    ; ---- arithmetic and logic (emulated in fastmem) ----
    FORM add OPND, edx
    FORM add eax, OPND
    FORM sub OPND, 7
    FORM sub eax, OPND
    FORM adc OPND, ecx
    FORM sbb eax, OPND
    FORM and OPND, 0xFF00FF00
    FORM or OPND, edx
    FORM xor eax, OPND
    FORM cmp OPND, 0x8D5A3C96
    FORM cmp eax, OPND
    FORM test OPND, 0x10
    FORM test OPND, ebx
    FORM inc OPND
    FORM dec OPNDW
    FORM not OPND
    FORM neg OPND
    FORM add OPNDB, cl
    FORM or ah, OPNDB
    FORM add OPNDW, bx

    ; ---- shifts, bit tests ----
    FORM shl OPND, 1
    FORM shr OPND, cl
    FORM sar OPND, 4
    FORM bt OPND, 2
    FORM bts OPND, ecx

    ; ---- exchanges and compare-exchange ----
    FORM xchg OPND, edx
    FORM xadd OPND, ecx
    FORM cmpxchg OPND, ebx

    ; ---- flag readers ----
    FORM setz OPNDB
    FORM cmovc eax, OPND

    ; ---- rotates, double shifts, multiplies ----
    FORM rol OPND, 3
    FORM rcr OPND, 1
    FORM shld OPND, edx, 5
    FORM imul eax, OPND
    FORM mul OPND
    FORM bsf eax, OPND

    ; ---- 64-bit compare-exchange, SSE and x87 (results through EAX) ----
    FORM cmpxchg8b qword [RAM_OR_MMIO_Q]
    ; (Pentium III: MOVD to/from XMM is SSE2, so MMX MOVD and SSE1 MOVSS.)
    FORM movd mm1, OPND
    FORM movd eax, mm1
    FORM emms
    FORM movss xmm2, OPND
    FORM movss OPND, xmm2
    FORM fld OPND
    FORM fistp OPND
    FORM push OPND
    FORM pop OPND

    PASS

align 4
res_eax:   dd 0
res_ecx:   dd 0
res_edx:   dd 0
res_mem:   dd 0
res_flags: dd 0
