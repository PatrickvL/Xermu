; ===========================================================================
; host_ud.asm — #UD raised by the host CPU.
;
; UD1 and UD0 decode as valid instructions and are copied into traces as
; they are; the host CPU raises #UD on them.  The guest must get #UD at the
; instruction, with the state of the instructions before it (in the same
; trace) intact.
; ===========================================================================

%include "harness.inc"

IDT_BASE equ 0x3000

section .text
org 0x1000

start:
    mov eax, isr_ud
    mov word [IDT_BASE + 6*8 + 0], ax
    mov word [IDT_BASE + 6*8 + 2], 0x0008
    mov byte [IDT_BASE + 6*8 + 4], 0
    mov byte [IDT_BASE + 6*8 + 5], 0x8E
    shr eax, 16
    mov word [IDT_BASE + 6*8 + 6], ax
    lidt [idt_desc]
    mov dword [ud_count], 0

    ; ---- 1. UD1 after register and flag updates in the same trace ----
    mov ebx, 0x12345678
    mov ecx, 5
    mov dword [resume], after1
    mov eax, 0xBAD1             ; a halt here must not look like a pass
    sub ecx, 5                  ; ZF = 1
fault1:
    db 0x0F, 0xB9, 0xC1         ; ud1 eax, ecx
after1:
    ASSERT_EQ dword [ud_count], 1
    ASSERT_EQ dword [ud_eip], fault1
    ASSERT_EQ dword [ud_ebx], 0x12345678
    ASSERT_EQ dword [ud_flags_zf], 0x40

    ; ---- 2. UD0 ----
    mov dword [resume], after2
    mov eax, 0xBAD2
fault2:
    db 0x0F, 0xFF, 0xC0         ; ud0 eax, eax
after2:
    ASSERT_EQ dword [ud_count], 2
    ASSERT_EQ dword [ud_eip], fault2

    PASS

; #UD handler: record the faulting EIP, EBX and ZF, resume at [resume].
isr_ud:
    push eax
    inc dword [ud_count]
    mov eax, [esp + 4]          ; faulting EIP
    mov [ud_eip], eax
    mov [ud_ebx], ebx
    mov eax, [esp + 12]         ; EFLAGS
    and eax, 0x40
    mov [ud_flags_zf], eax
    mov eax, [resume]
    mov [esp + 4], eax
    pop eax
    iretd

align 4
ud_count:    dd 0
ud_eip:      dd 0
ud_ebx:      dd 0
ud_flags_zf: dd 0
resume:      dd 0
idt_desc:
    dw 256*8 - 1
    dd IDT_BASE
