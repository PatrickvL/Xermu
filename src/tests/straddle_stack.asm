; ===========================================================================
; straddle_stack.asm — stack and special-register accesses across a page
; boundary with paging enabled, and #PF in the middle of POP [mem].
;
; VA 0x500000 -> PA 0x600000 and VA 0x501000 -> PA 0x700000 (not
; contiguous), so a dword at VA 0x500FFE takes two bytes from each page.
; Covered: PUSH/POP [mem], MOV ESP <-> [mem], PUSH reg/imm and CALL with a
; stack slot that straddles, and MOV AH/BH <-> [mem].
; ===========================================================================

%include "harness.inc"

ORG 0x1000

PD    equ 0x10000
PT    equ 0x11000
VA    equ 0x00500000
X     equ VA + 0xFFE           ; straddling dword
LOW   equ 0x600FFC             ; identity view: the dword holding X's low half
HIGH  equ 0x700000             ; identity view: the dword holding X's high half

    mov edi, PD
    mov ecx, 2048
    xor eax, eax
    rep stosd                             ; clears PD and PT
    mov dword [PD + 0], 0x00000083        ; identity 4 MB
    mov dword [PD + 4], PT | 0x03
    mov dword [PT + 0x100 * 4], 0x00600003   ; VA 0x500000
    mov dword [PT + 0x101 * 4], 0x00700003   ; VA 0x501000
    mov dword [PT + 0x102 * 4], 0x00800003   ; VA 0x502000 (for #PF below)
    mov dword [PT + 0x200 * 4], 0x00600003   ; identity views
    mov dword [PT + 0x300 * 4], 0x00700003
    mov eax, PD
    mov cr3, eax
    mov eax, cr0
    or eax, 0x80000000
    mov cr0, eax

    ; 1. PUSH [mem] reads across the boundary.
    mov dword [X], 0x44332211
    push dword [X]
    pop eax
    ASSERT_EQ eax, 0x44332211

    ; 2. POP [mem] writes across the boundary (both physical pages).
    mov dword [LOW], 0
    mov dword [HIGH], 0
    push dword 0x88776655
    pop dword [X]
    ASSERT_EQ_MEM LOW, 0x66550000
    ASSERT_EQ_MEM HIGH, 0x00008877

    ; 3. MOV ESP, [mem] and MOV [mem], ESP.
    mov [saved_esp], esp
    mov dword [X], 0x00070000
    mov esp, [X]
    mov ebx, esp
    mov esp, [saved_esp]
    ASSERT_EQ ebx, 0x00070000
    mov dword [X], 0
    mov [X], esp
    mov eax, [X]
    ASSERT_EQ eax, [saved_esp]

    ; 4. A stack slot that straddles: ESP = X + 4, so pushes write X.
    mov dword [X], 0
    mov esp, X + 4
    mov ecx, 0xCAFEF00D
    push ecx
    mov esp, [saved_esp]
    ASSERT_EQ dword [X], 0xCAFEF00D
    mov esp, X + 4
    push dword 0x13579BDF
    mov esp, [saved_esp]
    ASSERT_EQ dword [X], 0x13579BDF
    mov esp, X + 4
    call .callee                          ; return address goes to X
.callee:
    mov esp, [saved_esp]
    ASSERT_EQ dword [X], .callee

    ; 5. High-byte registers with memory operands.
    mov dword [X], 0x44332211
    mov eax, 0xFFFFFFFF
    mov ah, [X + 1]                       ; 0x22
    ASSERT_EQ eax, 0xFFFF22FF
    mov ebx, 0x0000AB00
    mov [X + 2], bh                       ; byte in the high page
    ASSERT_EQ dword [X], 0x44AB2211
    mov ecx, 0x00000500
    add ch, [X]                           ; 0x05 + 0x11
    ASSERT_EQ ecx, 0x00001600

    ; 6. #PF on the destination of POP [mem]: ESP must not change until
    ;    the retried POP completes (it is incremented once).
    mov dword [0x3000 + 14*8], pf_handler
    mov word  [0x3000 + 14*8 + 2], 0x0008
    mov byte  [0x3000 + 14*8 + 4], 0
    mov byte  [0x3000 + 14*8 + 5], 0x8E
    mov word  [0x3000 + 14*8 + 6], 0
    lidt [idt_desc]
    mov dword [pf_count], 0
    push dword 0x5A5A1234
    mov edx, esp
    pop dword [VA + 0x3000]               ; VA 0x503000: not present yet
    add edx, 4
    ASSERT_EQ esp, edx
    ASSERT_EQ dword [pf_count], 1
    ASSERT_EQ dword [VA + 0x3000], 0x5A5A1234

    ; 7. POP [ESP + n] uses ESP after the increment.
    push dword 0x0BADF00D                 ; destination slot: [ESP + 4] after the pop
    push dword 0x600DCAFE
    pop dword [esp]                       ; writes the 0x0BADF00D slot
    pop eax
    ASSERT_EQ eax, 0x600DCAFE

    PASS

pf_handler:
    push eax
    inc dword [pf_count]
    mov dword [PT + 0x103 * 4], 0x00900003   ; map VA 0x503000 -> PA 0x900000
    invlpg [VA + 0x3000]
    pop eax
    add esp, 4                               ; error code
    iretd

align 4
saved_esp: dd 0
pf_count:  dd 0
idt_desc:  dw 256*8 - 1
           dd 0x3000
