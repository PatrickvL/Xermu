; ===========================================================================
; guest_isa.asm — the guest is a Pentium III (SSE1, no SSE2).
;
; Zydis decodes every later extension, and the host CPU has them, so a
; trace that copied them would run them.  They must raise #UD instead.
; Encodings that later extensions reuse keep their Pentium III meaning
; (66h on an MMX instruction is ignored: the MMX form runs):
; F3 0F BD / F3 0F BC are BSR / BSF (not LZCNT / TZCNT), and ENDBR32 is a
; hint NOP.
; ===========================================================================

%include "harness.inc"

IDT_BASE equ 0x3000

section .text
org 0x1000

; UD_CASE bytes...: the instruction must raise #UD at its first byte.
%macro UD_CASE 1+
    mov dword [resume], %%after
    mov eax, 0xBAD0
%%fault:
    db %1
%%after:
    inc dword [expected]
    mov eax, [expected]
    ASSERT_EQ dword [ud_count], eax
    ASSERT_EQ dword [ud_eip], %%fault
%endmacro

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
    mov dword [expected], 0

    ; ---- SSE1 and MMX still run ----
    xorps xmm0, xmm0
    addps xmm0, xmm0
    pminub mm0, mm1
    emms
    ASSERT_EQ dword [ud_count], 0

    ; ---- 66h on MMX instructions: ignored, the MMX form runs ----
    ; (no SSE2 on a Pentium III; reported for Dr. Muto)
    db 0x66, 0x0F, 0xFC, 0xC1               ; paddb mm0, mm1
    db 0x66, 0x0F, 0x6F, 0xC1               ; movq mm0, mm1
    db 0x66, 0x0F, 0x6E, 0xC0               ; movd mm0, eax
    emms
    ASSERT_EQ dword [ud_count], 0

    ; ---- SSE2 and later raise #UD ----
    UD_CASE 0x66, 0x0F, 0x28, 0xC1          ; movapd xmm0, xmm1 (no MMX form)
    UD_CASE 0xF3, 0x0F, 0x6F, 0xC1          ; movdqu xmm0, xmm1
    UD_CASE 0x66, 0x0F, 0xD6, 0xC1          ; movq xmm1, xmm0 (no MMX form)
    UD_CASE 0xF2, 0x0F, 0x10, 0xC1          ; movsd xmm0, xmm1
    mov esi, scratch
    UD_CASE 0x66, 0x0F, 0x58, 0x06          ; addpd xmm0, [esi]
    UD_CASE 0x0F, 0xD4, 0xC1                ; paddq mm0, mm1 (SSE2 on MMX)
    UD_CASE 0x0F, 0xAE, 0xE8                ; lfence
    UD_CASE 0x0F, 0xAE, 0xF0                ; mfence
    UD_CASE 0x0F, 0xAE, 0x3E                ; clflush [esi]
    UD_CASE 0xDB, 0x0E                      ; fisttp dword [esi] (SSE3)
    UD_CASE 0xF3, 0x0F, 0xB8, 0xC1          ; popcnt eax, ecx
    UD_CASE 0x0F, 0x38, 0x00, 0xC1          ; pshufb mm0, mm1 (SSSE3)
    UD_CASE 0xC5, 0xF8, 0x77                ; vzeroupper (VEX)
    UD_CASE 0x0F, 0x01, 0xF9                ; rdtscp

    ; ---- reused encodings keep their old meaning ----
    mov ecx, 0x00010000
    db 0xF3, 0x0F, 0xBD, 0xC1               ; bsr eax, ecx (not lzcnt)
    ASSERT_EQ eax, 16
    mov ecx, 0x00010000
    db 0xF3, 0x0F, 0xBC, 0xC1               ; bsf eax, ecx (not tzcnt)
    ASSERT_EQ eax, 16
    db 0xF3, 0x0F, 0x1E, 0xFB               ; endbr32 = hint nop
    mov eax, [expected]
    ASSERT_EQ dword [ud_count], eax

    PASS

; #UD handler: count, record the faulting EIP, resume at [resume].
isr_ud:
    push eax
    inc dword [ud_count]
    mov eax, [esp + 4]
    mov [ud_eip], eax
    mov eax, [resume]
    mov [esp + 4], eax
    pop eax
    iretd

align 16
scratch:     times 16 db 0
ud_count:    dd 0
ud_eip:      dd 0
expected:    dd 0
resume:      dd 0
idt_desc:
    dw 256*8 - 1
    dd IDT_BASE
