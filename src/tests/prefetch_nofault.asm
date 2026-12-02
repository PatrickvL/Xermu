; ===========================================================================
; prefetch_nofault.asm — PREFETCHh never faults.
;
; PREFETCHNTA/T0/T1/T2 are hints: on a Pentium III they do not raise #PF for
; an unmapped address (Intel SDM: "does not affect program behaviour").
; Linux patches PREFETCHNTA over NOPs on SSE CPUs and prefetches through
; possibly-NULL list pointers (rcu_process_callbacks in 5.8); a #PF there
; makes its AMD prefetch-erratum check (is_prefetch) retry the instruction
; forever.  The page at VA 0 and VA 0x501000 are unmapped here; any #PF
; counts and fails the test.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

PD     equ 0x10000
PT0    equ 0x11000           ; 0-4 MB
PT1    equ 0x12000           ; 4-8 MB
IDT    equ 0x3000

    mov edi, PD
    mov ecx, 3 * 1024
    xor eax, eax
    rep stosd
    mov dword [PD + 0], PT0 | 3
    mov dword [PD + 4], PT1 | 3
    mov ecx, 1                            ; PT0: identity 4 KB-4 MB, page 0 absent
.id:
    mov eax, ecx
    shl eax, 12
    or eax, 3
    mov [PT0 + ecx * 4], eax
    inc ecx
    cmp ecx, 1024
    jne .id
    mov dword [PT1 + 0x100 * 4], 0x500003 ; VA 0x500000 mapped, 0x501000 absent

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

    xor ebx, ebx
    mov ecx, 3
.loop:                                    ; in a loop: the trace path as well
    prefetchnta [ebx]
    prefetcht0 [ebx + 0x40]
    prefetcht1 [0x501000]
    prefetcht2 [ebx + ecx * 4 + 0x501100]
    dec ecx
    jnz .loop
    ASSERT_EQ dword [pf_count], 0

    ; A real access to VA 0x501000 still faults (the handler skips it).
    mov eax, [0x501000]
    ASSERT_EQ dword [pf_count], 1

    PASS

; #PF: count it and return past the 5-byte MOV EAX,[moffs32] (A1 imm32).
pf_handler:
    inc dword [pf_count]
    add dword [esp + 4], 5                ; return past MOV EAX,[0x501000]
    add esp, 4                            ; error code
    iretd

align 4
pf_count:  dd 0
idt_desc:  dw 256*8 - 1
           dd IDT
