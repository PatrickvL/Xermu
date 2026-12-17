; ===========================================================================
; far_transfer.asm — RETF and far JMP check the new CS as the hardware does.
;
; Without a GDT (the HLE flat model) only the running CS (or the kernel's
; 0x08) is a code segment; any other selector raises #GP(selector).  With a
; GDT, a data segment or a selector past the limit raises #GP, a code
; segment that is not present #NP, and a usable one is loaded.  A faulting
; RETF leaves ESP and CS as they were.
; ===========================================================================

%include "harness.inc"

IDT_BASE equ 0x3000
GDT_BASE equ 0x2000

%macro BUILD_IDT_ENTRY 2  ; %1=vector, %2=handler_label
    mov eax, %2
    mov word [IDT_BASE + %1*8 + 0], ax
    mov word [IDT_BASE + %1*8 + 2], 0x0008
    mov byte [IDT_BASE + %1*8 + 4], 0
    mov byte [IDT_BASE + %1*8 + 5], 0x8E
    shr eax, 16
    mov word [IDT_BASE + %1*8 + 6], ax
%endmacro

; RETF to SEL:target with recovery at `recover`; the handler stores the
; vector in [fault_vec] and the error code in [fault_err].
%macro RETF_TO 1
    mov dword [fault_vec], 0
    mov dword [fault_err], 0xFFFFFFFF
    mov dword [recover], %%back
    push dword %1
    push dword %%landed
    retf
%%landed:
    mov dword [fault_vec], 0xAA       ; reached: no fault
    jmp %%done
%%back:
    add esp, 8                         ; the faulting RETF popped nothing
%%done:
%endmacro

section .text
org 0x1000

start:
    BUILD_IDT_ENTRY 11, isr_np
    BUILD_IDT_ENTRY 13, isr_gp
    lidt [idt_desc]

    ; ==== No GDT: RETF to the running CS works ====
    mov ebx, esp
    xor eax, eax
    mov ax, cs
    mov [saved_cs], eax
    RETF_TO [saved_cs]
    ASSERT_EQ_MEM fault_vec, 0xAA                 ; 1
    ASSERT_EQ esp, ebx                            ; 2

    ; ==== No GDT: a junk selector raises #GP(selector), CS unchanged ====
    RETF_TO 0xB191
    ASSERT_EQ_MEM fault_vec, 13                   ; 3
    ASSERT_EQ_MEM fault_err, 0xB190               ; 4
    ASSERT_EQ esp, ebx                            ; 5
    xor eax, eax
    mov ax, cs
    ASSERT_EQ eax, [saved_cs]                     ; 6

    ; ==== A GDT: null, 0x08 code, 0x10 data, 0x18 code not present ====
    mov dword [GDT_BASE + 0x00], 0
    mov dword [GDT_BASE + 0x04], 0
    mov dword [GDT_BASE + 0x08], 0x0000FFFF
    mov dword [GDT_BASE + 0x0C], 0x00CF9A00
    mov dword [GDT_BASE + 0x10], 0x0000FFFF
    mov dword [GDT_BASE + 0x14], 0x00CF9200
    mov dword [GDT_BASE + 0x18], 0x0000FFFF
    mov dword [GDT_BASE + 0x1C], 0x00CF1A00
    lgdt [gdt_desc]

    ; far JMP to 0x08 loads it
    jmp 0x08:after_jmp
after_jmp:
    xor eax, eax
    mov ax, cs
    ASSERT_EQ eax, 0x08                           ; 7

    RETF_TO 0x08                                  ; a code segment: fine
    ASSERT_EQ_MEM fault_vec, 0xAA                 ; 8

    RETF_TO 0x10                                  ; data: #GP(0x10)
    ASSERT_EQ_MEM fault_vec, 13                   ; 9
    ASSERT_EQ_MEM fault_err, 0x10                 ; 10

    RETF_TO 0x18                                  ; not present: #NP(0x18)
    ASSERT_EQ_MEM fault_vec, 11                   ; 11
    ASSERT_EQ_MEM fault_err, 0x18                 ; 12

    RETF_TO 0x28                                  ; past the limit: #GP(0x28)
    ASSERT_EQ_MEM fault_vec, 13                   ; 13
    ASSERT_EQ_MEM fault_err, 0x28                 ; 14
    ASSERT_EQ esp, ebx                            ; 15
    xor eax, eax
    mov ax, cs
    ASSERT_EQ eax, 0x08                           ; 16

    ; far JMP to the data segment: #GP(0x10), CS unchanged
    mov dword [fault_vec], 0
    mov dword [recover], jmp_back
    jmp 0x10:jmp_back
jmp_back:
    ASSERT_EQ_MEM fault_vec, 13                   ; 17
    ASSERT_EQ_MEM fault_err, 0x10                 ; 18
    xor eax, eax
    mov ax, cs
    ASSERT_EQ eax, 0x08                           ; 19

    PASS

; #GP / #NP: [esp] = error code, [esp+4] = EIP of the faulting instruction.
isr_gp:
    mov dword [fault_vec], 13
    jmp isr_common
isr_np:
    mov dword [fault_vec], 11
isr_common:
    push eax
    mov eax, [esp + 4]
    mov [fault_err], eax
    mov eax, [recover]
    mov [esp + 8], eax                 ; go on at the recovery point
    pop eax
    add esp, 4                         ; the error code
    iretd

align 4
fault_vec: dd 0
fault_err: dd 0
recover:   dd 0
saved_cs:  dd 0
idt_desc:
    dw 0x07FF
    dd IDT_BASE
gdt_desc:
    dw 0x001F
    dd GDT_BASE
