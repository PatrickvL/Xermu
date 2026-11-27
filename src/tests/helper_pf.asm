; ===========================================================================
; helper_pf.asm — #PF inside instructions run by C helpers.
;
; Pages at VA 0x501000, 0x503000, 0x504000 and 0x506000 start unmapped; the
; #PF handler maps the faulting page to the frame VA + 0x100000 (prepared
; beforehand) and returns.  Each instruction must restart and complete once:
; REP MOVSB / STOSD across into an unmapped page (the iterations before the
; fault stay done), CALL [mem], JMP [mem], XLATB, POPAD and IRETD with their
; operand in an unmapped page.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

PD     equ 0x10000
PT0    equ 0x11000           ; 0-4 MB
PT1    equ 0x12000           ; 4-8 MB
IDT    equ 0x3000

    ; ---- frames for the pages mapped on demand (physical, paging off) ----
    mov dword [0x604000], target_call     ; VA 0x504000: CALL [0x504000]
    mov dword [0x604004], target_jmp      ;              JMP  [0x504004]
    mov byte  [0x604100 + 7], 0x5A        ;              XLAT table at 0x504100
    ; VA 0x506000: the end of a POPAD frame
    mov dword [0x606000], 0x11111111      ; POPAD: EDX
    mov dword [0x606004], 0x22222222      ;        ECX
    mov dword [0x606008], 0x33333333      ;        EAX

    ; ---- page tables ----
    mov edi, PD
    mov ecx, 3 * 1024
    xor eax, eax
    rep stosd
    mov dword [PD + 0], PT0 | 3
    mov dword [PD + 4], PT1 | 3
    mov ecx, 0
.id:                                      ; PT0: identity 0-4 MB
    mov eax, ecx
    shl eax, 12
    or eax, 3
    mov [PT0 + ecx * 4], eax
    inc ecx
    cmp ecx, 1024
    jne .id
    mov ecx, 0x200                        ; PT1: identity 6-7 MB (the frames)
.fr:
    mov eax, ecx
    shl eax, 12
    or eax, 0x400003
    mov [PT1 + ecx * 4], eax
    inc ecx
    cmp ecx, 0x300
    jne .fr
    mov dword [PT1 + 0x100 * 4], 0x600003 ; VA 0x500000 -> PA 0x600000
    mov dword [PT1 + 0x102 * 4], 0x602003 ; VA 0x502000
    mov dword [PT1 + 0x105 * 4], 0x605003 ; VA 0x505000

    ; ---- #PF handler ----
    mov eax, pf_handler
    mov word [IDT + 14*8 + 0], ax
    mov word [IDT + 14*8 + 2], 0x0008
    mov byte [IDT + 14*8 + 4], 0
    mov byte [IDT + 14*8 + 5], 0x8E
    shr eax, 16
    mov word [IDT + 14*8 + 6], ax
    lidt [idt_desc]

    mov eax, PD
    mov cr3, eax
    mov eax, cr0
    or eax, 0x80000000
    mov cr0, eax

    ; ---- 1. REP MOVSB across into VA 0x501000 ----
    mov esi, src
    mov edi, 0x500FF8
    mov ecx, 16
    cld
    rep movsb
    ASSERT_EQ dword [pf_count], 1
    ASSERT_EQ ecx, 0
    ASSERT_EQ edi, 0x501008
    ASSERT_EQ dword [0x500FF8], 0x03020100
    ASSERT_EQ dword [0x501004], 0x0F0E0D0C

    ; ---- 2. REP STOSD with an element across into VA 0x503000 ----
    mov edi, 0x502FF6
    mov ecx, 4
    mov eax, 0xA5A5A5A5
    rep stosd
    ASSERT_EQ dword [pf_count], 2
    ASSERT_EQ ecx, 0
    ASSERT_EQ dword [0x502FFE], 0xA5A5A5A5
    ASSERT_EQ dword [0x503002], 0xA5A5A5A5

    ; ---- 3. CALL [mem] with the pointer in VA 0x504000 ----
    mov edx, esp
    call [0x504000]
    ASSERT_EQ dword [pf_count], 3
    ASSERT_EQ eax, 0xCA11
    ASSERT_EQ esp, edx                    ; one return address pushed and popped

    ; ---- 4. JMP [mem] (page now mapped: no fault) and XLATB ----
    jmp [0x504004]
back_from_jmp:
    ASSERT_EQ eax, 0x0333
    mov ebx, 0x504100
    mov eax, 7
    xlatb
    ASSERT_EQ eax, 0x5A
    ASSERT_EQ dword [pf_count], 3

    ; ---- 5. POPAD reading across into VA 0x506000 ----
    mov [saved_esp], esp
    mov esp, 0x505FEC                     ; frame: 0x505FEC..0x50600C
    mov dword [0x505FEC], 0x77777777      ; EDI
    mov dword [0x505FF0], 0x66666666      ; ESI
    mov dword [0x505FF4], 0x55555555      ; EBP
    mov dword [0x505FFC], 0x44444444      ; EBX
    popad
    mov [popad_eax], eax
    mov [popad_esp], esp
    mov esp, [saved_esp]
    ASSERT_EQ dword [pf_count], 4
    ASSERT_EQ dword [popad_eax], 0x33333333
    ASSERT_EQ dword [popad_esp], 0x50600C
    ASSERT_EQ ebx, 0x44444444
    ASSERT_EQ edx, 0x11111111
    mov esi, src                          ; (POPAD replaced ESI)

    ; ---- 6. IRETD with its frame across into VA 0x506000 (unmapped again) ----
    mov dword [PT1 + 0x106 * 4], 0
    invlpg [0x506000]
    mov dword [0x606000], 0               ; CS     (frame, through its identity view)
    mov dword [0x606004], 0x202           ; EFLAGS
    mov [saved_esp], esp
    mov esp, 0x505FFC
    mov dword [0x505FFC], after_iret      ; EIP
    iretd                                 ; reads 0x505FFC..0x506007: faults once
after_iret:
    mov esp, [saved_esp]
    ASSERT_EQ dword [pf_count], 5

    PASS

target_call:
    mov eax, 0xCA11
    ret

target_jmp:
    mov eax, 0x0333
    jmp back_from_jmp

; #PF: map the page at CR2 to the frame CR2 + 0x100000 and return.
pf_handler:
    push eax
    push ebx
    mov eax, cr2
    and eax, 0xFFFFF000
    lea ebx, [eax + 0x100003]
    shr eax, 12
    and eax, 0x3FF
    mov [PT1 + eax * 4], ebx
    mov eax, cr2
    invlpg [eax]
    inc dword [pf_count]
    pop ebx
    pop eax
    add esp, 4                            ; error code
    iretd

align 4
pf_count:  dd 0
saved_esp: dd 0
popad_eax: dd 0
popad_esp: dd 0
src:       db 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
idt_desc:  dw 256*8 - 1
           dd IDT
