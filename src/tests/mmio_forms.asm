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

; The RAM run's results, on the data page of RAM: kept off the code pages,
; whose stores would put the last forms on a code page written as data
; (write faults, self-checking traces, single-step traps), which is not
; what this test is about.  (The Rosetta 2 CI job failed the flags check
; of the last forms now and then, with the results stored after the code.)
res_eax   equ RAM + 0x100
res_ecx   equ RAM + 0x104
res_edx   equ RAM + 0x108
res_mem   equ RAM + 0x10C
res_flags equ RAM + 0x110

; CHECK reg, expected: as ASSERT_EQ (EAX = the assertion's number on a
; mismatch), and print the form, the assertion and both values to the debug
; console first.
%assign __form 0
%macro CHECK 2
    %assign __test_num __test_num + 1
    cmp %1, %2
    je %%ok
    push dword %2
    push %1
    push dword __test_num
    push dword __form
    call report
    hlt
%%ok:
%endmacro

; The flags each form starts from: CF PF ZF SF set, AF clear (a form that
; leaves the flags alone must come back with AF clear); the AH..BH forms
; also run from AF set, at the end.
%define FLAGS0 0x2C7

; FORM name, instruction with OPND as the memory operand
; Runs `insn` on [RAM] and [MMIO] (both preset to 0x8D5A3C96, EBX/ECX/EDX
; preset), then compares EAX, ECX, EDX, the memory dword and the flags.
; Run on a generic machine (--generic): with the Xbox memory map,
; 0x08000000 is not MMIO.
%macro FORM 1+
    %assign __form __form + 1
    %define OPND dword [RAM]
    %define OPNDW word [RAM]
    %define OPNDB byte [RAM]
    %define RAM_OR_MMIO_Q RAM
    mov dword [RAM], 0x8D5A3C96
    mov eax, 0x13572468
    mov ebx, 0x00000305
    mov ecx, 0x00000003
    mov edx, 0x80000001
    push dword FLAGS0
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
    push dword FLAGS0
    popfd
    %1
    pushfd
    pop edi
    CHECK eax, [res_eax]
    CHECK ecx, [res_ecx]
    CHECK edx, [res_edx]
    mov esi, [MMIO]
    CHECK esi, [res_mem]
    and edi, STATUS
    mov esi, [res_flags]
    and esi, STATUS
    CHECK edi, esi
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

    ; ---- AH..BH forms from AF set (CF PF AF ZF SF) ----
    ; The Rosetta 2 CI job once returned AF set after mov [MMIO], bh from AF
    ; clear (the fault handler ran it then; it resolves like handler mode now).
%define FLAGS0 0x2D7
    FORM mov ah, OPNDB
    FORM mov OPNDB, bh
    FORM or ah, OPNDB
    FORM mov OPNDB, ch
%define FLAGS0 0x2C7

    PASS

; report(form, assertion, got, want): "mmio_forms: form F check C got G
; want W" on the debug console; returns EAX = the assertion's number.
report:
    PUTS msg_form
    mov eax, [esp + 4]
    call put_hex
    PUTS msg_check
    mov eax, [esp + 8]
    call put_hex
    PUTS msg_got
    mov eax, [esp + 12]
    call put_hex
    PUTS msg_want
    mov eax, [esp + 16]
    call put_hex
    PUTC 10
    mov eax, [esp + 8]
    ret

; EAX as 8 hex digits.  Clobbers EAX.
put_hex:
    push ecx
    push edx
    push ebx
    mov ecx, 8
.digit:
    rol eax, 4
    mov ebx, eax
    and ebx, 0xF
    mov bl, [hex_digits + ebx]
    push eax
    mov al, bl
    mov dx, 0xE9
    out dx, al
    pop eax
    dec ecx
    jnz .digit
    pop ebx
    pop edx
    pop ecx
    ret

hex_digits: db "0123456789ABCDEF"
msg_form:   db "mmio_forms: form ", 0
msg_check:  db " check ", 0
msg_got:    db " got ", 0
msg_want:   db " want ", 0
