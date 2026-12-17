; ===========================================================================
; cross_page_remap.asm — an instruction across two pages, the second remapped.
;
; MOV EAX, imm32 starts 3 bytes before the end of VA page 0x500000 and ends
; on VA page 0x501000.  After the first run, the PTE of 0x501000 is pointed
; at another physical page (with other immediate bytes) and INVLPG'd: the
; next run must read the instruction's tail from the new page.
; ===========================================================================

%include "harness.inc"

PD       equ 0x10000
PT       equ 0x11000
VA       equ 0x00500000             ; -> PA 0x600000; VA + 0x1000 -> PA 0x700000, then 0x710000

section .text
org 0x1000

start:
    ; mov eax, 0x11223344 / 0x55663344; ret
    mov dword [0x600FFC], 0x3344B800      ; (byte 0x600FFC unused)
    mov dword [0x700000], 0x00C31122
    mov dword [0x710000], 0x00C35566
    mov edi, PD
    mov ecx, 2048
    xor eax, eax
    rep stosd                             ; clears PD and PT
    mov dword [PD + 0], 0x00000083        ; identity 4 MB
    mov dword [PD + 4], PT | 0x03
    mov dword [PT + 0x100 * 4], 0x00600003
    mov dword [PT + 0x101 * 4], 0x00700003
    mov eax, PD
    mov cr3, eax
    mov eax, cr0
    or eax, 0x80000000
    mov cr0, eax

    mov ebx, VA + 0xFFD
    call ebx
    ASSERT_EQ eax, 0x11223344
    call ebx                              ; once more: the trace is reused
    ASSERT_EQ eax, 0x11223344

    mov dword [PT + 0x101 * 4], 0x00710003
    invlpg [VA + 0x1000]
    call ebx
    ASSERT_EQ eax, 0x55663344
    call ebx
    ASSERT_EQ eax, 0x55663344

    PASS
