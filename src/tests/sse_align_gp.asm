; ===========================================================================
; sse_align_gp.asm — #GP from a misaligned 16-byte SSE memory operand.
;
; MOVAPS, and legacy-SSE instructions with an m128 operand (MULPS), need a
; 16-byte aligned address; the CPU raises #GP(0) otherwise.  The guest must
; get #GP at the instruction, with error code 0 and the state of the
; instructions before it (in the same trace) intact.  MOVUPS and aligned
; operands do not fault.  The same holds for an access that straddles two
; physically separate pages (run against a bounce buffer).
; ===========================================================================

%include "harness.inc"

IDT_BASE equ 0x3000
PD       equ 0x10000
PT       equ 0x11000
VA       equ 0x00500000             ; -> PA 0x600000, VA + 0x1000 -> PA 0x700000

section .text
org 0x1000

start:
    mov eax, isr_gp
    mov word [IDT_BASE + 13*8 + 0], ax
    mov word [IDT_BASE + 13*8 + 2], 0x0008
    mov byte [IDT_BASE + 13*8 + 4], 0
    mov byte [IDT_BASE + 13*8 + 5], 0x8E
    shr eax, 16
    mov word [IDT_BASE + 13*8 + 6], ax
    lidt [idt_desc]
    mov dword [gp_count], 0

    ; ---- 1. MOVAPS from an address 8 bytes off alignment ----
    mov ebx, 0x12345678
    mov esi, vec + 8
    mov dword [resume], after1
    mov eax, 0xBAD1             ; a halt here must not look like a pass
fault1:
    movaps xmm0, [esi]
after1:
    ASSERT_EQ dword [gp_count], 1
    ASSERT_EQ dword [gp_eip], fault1
    ASSERT_EQ dword [gp_err], 0
    ASSERT_EQ dword [gp_ebx], 0x12345678

    ; ---- 2. MULPS with a misaligned m128 operand ----
    mov dword [resume], after2
    mov eax, 0xBAD2
fault2:
    mulps xmm0, [esi]
after2:
    ASSERT_EQ dword [gp_count], 2
    ASSERT_EQ dword [gp_eip], fault2

    ; ---- 3. MOVUPS from the same address, MOVAPS aligned: no fault ----
    movups xmm1, [esi]
    movaps xmm2, [vec]
    movups [out], xmm1
    ASSERT_EQ dword [gp_count], 2
    ASSERT_EQ dword [out], 3

    ; ---- 4. Paging: 16 bytes at VA 0x500FF8 straddle two physically
    ;         separate pages.  MOVAPS there faults, MOVUPS reads both. ----
    mov dword [0x600FF8], 11
    mov dword [0x600FFC], 22
    mov dword [0x700000], 33
    mov dword [0x700004], 44
    mov edi, PD
    mov ecx, 2048
    xor eax, eax
    rep stosd                             ; clears PD and PT
    mov dword [PD + 0], 0x00000083        ; identity 4 MB
    mov dword [PD + 4], PT | 0x03
    mov dword [PT + 0x100 * 4], 0x00600003
    mov dword [PT + 0x101 * 4], 0x00700003
    mov dword [PT + 0x300 * 4], 0x00700003   ; identity, to read PA 0x700000 back
    mov eax, PD
    mov cr3, eax
    mov eax, cr0
    or eax, 0x80000000
    mov cr0, eax

    mov esi, VA + 0xFF8
    mov dword [resume], after4
    mov eax, 0xBAD4
fault4:
    movaps xmm0, [esi]
after4:
    ASSERT_EQ dword [gp_count], 3
    ASSERT_EQ dword [gp_eip], fault4

    movups xmm1, [esi]
    movups [out], xmm1
    ASSERT_EQ dword [gp_count], 3
    ASSERT_EQ dword [out], 11
    ASSERT_EQ dword [out + 8], 33
    ASSERT_EQ dword [out + 12], 44

    ; ---- 5. A misaligned straddling MOVAPS store faults and writes nothing ----
    mov dword [resume], after5
    mov eax, 0xBAD5
fault5:
    movaps [esi], xmm1
after5:
    ASSERT_EQ dword [gp_count], 4
    ASSERT_EQ dword [gp_eip], fault5
    movups xmm2, [esi]                    ; a later access: no stale write-back
    mov dword [VA + 0x800], 0
    ASSERT_EQ dword [0x700000], 33

    PASS

; #GP handler: record the faulting EIP, error code and EBX, resume at [resume].
isr_gp:
    push eax
    inc dword [gp_count]
    mov eax, [esp + 4]          ; error code
    mov [gp_err], eax
    mov eax, [esp + 8]          ; faulting EIP
    mov [gp_eip], eax
    mov [gp_ebx], ebx
    mov eax, [resume]
    mov [esp + 8], eax
    pop eax
    add esp, 4                  ; the error code
    iretd

align 16
vec:      dd 1, 2, 3, 4, 5, 6
align 16
out:      dd 0, 0, 0, 0
gp_count: dd 0
gp_eip:   dd 0
gp_err:   dd 0
gp_ebx:   dd 0
resume:   dd 0
idt_desc:
    dw 256*8 - 1
    dd IDT_BASE
