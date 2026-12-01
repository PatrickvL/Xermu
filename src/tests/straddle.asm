; ===========================================================================
; straddle.asm — accesses that cross a page boundary with paging enabled.
;
; VA 0x00500000 maps 4 KB pages to non-contiguous physical pages:
;   VA 0x500000 -> PA 0x600000
;   VA 0x501000 -> PA 0x700000
; A dword at VA 0x500FFE takes two bytes from each physical page.  The
; second half must come from PA 0x700000, not from PA 0x601000.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

PD    equ 0x10000
PT    equ 0x11000
VA    equ 0x00500000
STATUS equ 0x8D5

    ; Physical contents: end of page A, start of page B, and the decoy page
    ; that directly follows page A physically.
    mov dword [0x600FFC], 0x2211AAAA      ; bytes FFE,FFF = 0x11 0x22
    mov dword [0x700000], 0xBBBB4433      ; bytes 0,1     = 0x33 0x44
    mov dword [0x601000], 0xDEADDEAD      ; decoy (contiguous PA)

    ; Page tables: PDE[0] identity 4 MB, PDE[1] -> PT with two 4 KB pages.
    mov edi, PD
    mov ecx, 2048
    xor eax, eax
    rep stosd                             ; clears PD and PT
    mov dword [PD + 0], 0x00000083
    mov dword [PD + 4], PT | 0x03
    mov dword [PT + 0x100 * 4], 0x00600003   ; VA 0x500000
    mov dword [PT + 0x101 * 4], 0x00700003   ; VA 0x501000
    ; identity entries to read the physical pages back
    mov dword [PT + 0x200 * 4], 0x00600003   ; VA 0x600000
    mov dword [PT + 0x201 * 4], 0x00601003   ; VA 0x601000
    mov dword [PT + 0x300 * 4], 0x00700003   ; VA 0x700000
    mov eax, PD
    mov cr3, eax
    mov eax, cr0
    or eax, 0x80000000
    mov cr0, eax

    ; 1. Straddling load.
    mov eax, [VA + 0xFFE]
    ASSERT_EQ eax, 0x44332211

    ; 2. Straddling store, then read both physical pages through the
    ;    identity map.
    mov dword [VA + 0xFFE], 0x88776655
    mov eax, [0x600FFC]
    ASSERT_EQ eax, 0x6655AAAA
    mov eax, [0x700000]
    ASSERT_EQ eax, 0xBBBB8877
    mov eax, [0x601000]
    ASSERT_EQ eax, 0xDEADDEAD            ; decoy untouched

    ; 3. Read-modify-write across the boundary, with its flags.
    mov dword [VA + 0xFFE], 0xFFFFFFFF
    add dword [VA + 0xFFE], 1
    pushfd
    pop edx
    and edx, STATUS
    ASSERT_EQ edx, 0x055                  ; CF ZF AF PF
    mov eax, [VA + 0xFFE]
    ASSERT_EQ eax, 0

    ; 4. Flags survive a straddling load.
    push dword STATUS | 0x2
    popfd
    mov eax, [VA + 0xFFE]
    pushfd
    pop edx
    and edx, STATUS
    ASSERT_EQ edx, STATUS

    ; 5. 16-byte SSE load across the boundary.
    mov dword [VA + 0xFF8], 0x03020100
    mov dword [VA + 0xFFC], 0x07060504
    mov dword [VA + 0x1000], 0x0B0A0908
    mov dword [VA + 0x1004], 0x0F0E0D0C
    movups xmm0, [VA + 0xFF8]
    movups [0x3000], xmm0
    mov eax, [0x3008]
    ASSERT_EQ eax, 0x0B0A0908
    mov eax, [0x300C]
    ASSERT_EQ eax, 0x0F0E0D0C

    ; 6. String I/O whose element straddles the boundary (an odd buffer):
    ;    the bytes past FFF go to PA 0x700000, not to the decoy page.
    mov dx, 0xCF8
    mov eax, 0x80000000                   ; PCI 0:0.0, vendor/device ID
    out dx, eax
    mov dx, 0xCFC
    in eax, dx
    mov ebx, eax                          ; the ID read directly
    mov dword [0x601000], 0xDEADDEAD
    mov edi, VA + 0xFFE
    mov ecx, 1
    cld
    rep insd
    mov eax, [VA + 0xFFE]
    ASSERT_EQ eax, ebx
    mov eax, [0x601000]
    ASSERT_EQ eax, 0xDEADDEAD            ; decoy untouched
    mov dx, 0xCF8
    mov eax, 0x80000008                   ; another register first
    out dx, eax
    mov dword [VA + 0xFFE], 0x80000000
    mov esi, VA + 0xFFE
    mov ecx, 1
    rep outsd                             ; CF8 = 0x80000000 again
    mov dx, 0xCFC
    in eax, dx
    ASSERT_EQ eax, ebx

    ; 7. #PF on the second page: the handler sees CR2 = start of that
    ;    page, maps it, and the retried access completes.
    mov dword [0x3000 + 14*8], pf_handler
    mov word  [0x3000 + 14*8 + 2], 0x0008
    mov byte  [0x3000 + 14*8 + 4], 0
    mov byte  [0x3000 + 14*8 + 5], 0x8E
    mov word  [0x3000 + 14*8 + 6], 0
    lidt [idt_desc]
    mov dword [PT + 0x102 * 4], 0x00800003   ; VA 0x502000 present
    mov dword [PT + 0x103 * 4], 0            ; VA 0x503000 not present
    mov dword [PD + 8], 0x00800083           ; identity 8-12 MB (PA 0x800000/0x900000)
    mov eax, cr3
    mov cr3, eax
    mov dword [0x800FFC], 0x2211AAAA
    mov dword [0x900000], 0xBBBB4433
    mov dword [pf_cr2], 0
    mov eax, [VA + 0x2FFE]
    ASSERT_EQ eax, 0x44332211
    mov eax, [pf_cr2]
    ASSERT_EQ eax, VA + 0x3000

    PASS

pf_handler:
    push eax
    mov eax, cr2
    mov [pf_cr2], eax
    mov dword [PT + 0x103 * 4], 0x00900003   ; map VA 0x503000 -> PA 0x900000
    invlpg [VA + 0x3000]
    pop eax
    add esp, 4                               ; error code
    iretd

pf_cr2:   dd 0
idt_desc: dw 256*8 - 1
          dd 0x3000
