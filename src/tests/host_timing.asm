; ===========================================================================
; host_timing.asm — guest timing must not depend on the host code.
;
; With cycle time, where a device tick (and the interrupt it raises) lands
; and what RDTSC or a timer reads in a trace must be a function of the guest
; instructions run alone: not of how the JIT split them into traces, linked
; them, flushed them or how many host bytes their code took.
;
; Runs on the Xbox machine without HLE (as under a guest kernel), paging on
; (the soft-TLB lookups, whose host code varies), the PIT at about 12 kHz.
; Each round calls functions on separate code pages, joined by forward jumps
; and calls (links), each reading RDTSC and an MMIO timer (OHCI
; HcFmRemaining, an access that costs device time) in the trace; one long straight-line
; block has many memory accesses (a large trace); a delay loop counts down.  Two
; functions on pages of their own are rewritten in place every round (the first
; dword stored over itself: a store into code, which drops their traces) and then
; run; after a code-cache flush, which drops all traces, such a store must still
; count as one into code, not as a data store next to code (64 of those make a
; page a self-check page, whose traces split at every store).  Another function
; runs every round on the page before one that turns self-check after 64 rounds
; (data stored next to its code each round): its traces must be built as they
; would be after that, whether or not they were built before it.  The timer interrupt mixes
; the interrupted EIP and RDTSC into a hash, so a tick moved by even one
; instruction changes it.  Results at RESULTS:
;   +0  work checksum   +4  interrupt hash   +8  interrupts   +12 TSC low
; On its own the program only checks that interrupts came and work was done;
; test_determinism --host-variants runs it with host-code variants (linking
; off, NOP padding, a small code cache) and requires the same results,
; device time and steps.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

RESULTS      equ 0x3000
IDT_BASE     equ 0x3800
isr_hash     equ 0x3100         ; data off the code pages
isr_count    equ 0x3104
PAGE_DIR     equ 0x40000
PAGE_TABLE_0 equ 0x41000        ; identity map of 0..4 MB in 4 KB pages
PAGE_TABLE_D equ 0x42000        ; identity map of 0xFEC00000..0xFEFFFFFF (USB)
USB0         equ 0xFED00000     ; OHCI: MMIO with an access cost
DATA         equ 0x100000
ROUNDS       equ 3000
FUNCS        equ 6

start:
    cli
    ; Page directory: PDE 0 only.
    mov  edi, PAGE_DIR
    xor  eax, eax
    mov  ecx, 1024
    rep  stosd
    mov  dword [PAGE_DIR], PAGE_TABLE_0 | 3
    mov  dword [PAGE_DIR + (0xFEC00000 >> 22) * 4], PAGE_TABLE_D | 3
    mov  edi, PAGE_TABLE_0
    mov  eax, 3
    mov  ecx, 1024
.pt:
    stosd
    add  eax, 0x1000
    dec  ecx
    jnz  .pt
    mov  edi, PAGE_TABLE_D
    mov  eax, 0xFEC00000 | 0x13  ; present, writable, cache disabled
    mov  ecx, 1024
.ptd:
    stosd
    add  eax, 0x1000
    dec  ecx
    jnz  .ptd
    mov  eax, PAGE_DIR
    mov  cr3, eax
    mov  eax, cr0
    or   eax, 0x80000000
    mov  cr0, eax

    ; IDT: vector 0x40 = the timer.
    mov  eax, timer_isr
    mov  word [IDT_BASE + 0x40*8 + 0], ax
    mov  word [IDT_BASE + 0x40*8 + 2], 0x0008
    mov  byte [IDT_BASE + 0x40*8 + 4], 0
    mov  byte [IDT_BASE + 0x40*8 + 5], 0x8E
    shr  eax, 16
    mov  word [IDT_BASE + 0x40*8 + 6], ax
    lidt [idt_desc]
    ; PIC: vectors 0x40-0x47, IRQ 0 only.
    mov  al, 0x11
    out  0x20, al
    mov  al, 0x40
    out  0x21, al
    mov  al, 0x04
    out  0x21, al
    mov  al, 0x01
    out  0x21, al
    mov  al, 0xFE
    out  0x21, al
    ; PIT channel 0, mode 2, count 100 (about 11.9 kHz).
    mov  al, 0x34
    out  0x43, al
    mov  al, 100
    out  0x40, al
    xor  al, al
    out  0x40, al

    mov  dword [isr_hash], 0x811C9DC5
    mov  dword [isr_count], 0
    xor  esi, esi               ; checksum
    mov  ebp, ROUNDS
    sti
.round:
%assign k 0
%rep FUNCS
    call func %+ k
%assign k k + 1
%endrep
    call long_block
    mov  eax, [smc_func0]       ; rewrite the first bytes with themselves
    mov  [smc_func0], eax
    call smc_func0
    mov  eax, [smc_func1]
    mov  [smc_func1], eax
    call smc_func1
    call before_sc
    mov  [sc_data], esi         ; data next to code: sc_page turns self-check
    call sc_func
    mov  ecx, 300               ; a delay loop (the counting-loop skip)
.delay:
    dec  ecx
    jnz  .delay
    dec  ebp
    jnz  .round
    cli

    mov  [RESULTS + 0], esi
    mov  eax, [isr_hash]
    mov  [RESULTS + 4], eax
    mov  eax, [isr_count]
    mov  [RESULTS + 8], eax
    rdtsc
    mov  [RESULTS + 12], eax
    mov  al, 0xFF
    out  0x21, al
    cmp  dword [isr_count], 0
    jne  .irqs
    mov  eax, 1                 ; no interrupts
    hlt
.irqs:
    cmp  esi, 0
    jne  .ok
    mov  eax, 2                 ; no work done
    hlt
.ok:
    PASS

timer_isr:
    push eax
    push edx
    mov  eax, [isr_hash]
    imul eax, eax, 0x01000193
    xor  eax, [esp + 8]         ; the interrupted EIP
    mov  [isr_hash], eax
    rdtsc
    xor  [isr_hash], eax
    inc  dword [isr_count]
    mov  al, 0x20               ; EOI
    out  0x20, al
    pop  edx
    pop  eax
    iretd

align 4
idt_desc:
    dw 256*8 - 1
    dd IDT_BASE

; Function k on code page 0x5000 + k * 0x1000: data accesses, forward jumps,
; RDTSC in the trace, a call to a helper on another page.
%macro FUNC 1
    times (0x4000 + (%1 + 1) * 0x1000) - ($ - $$) db 0x90
func%1:
    mov  eax, [DATA + (2 * %1 + 0) * 0x1000]
    add  eax, ebp
    test eax, 1
    jz   %%a
    add  esi, eax
%%a:
    mov  [DATA + (2 * %1 + 1) * 0x1000], eax
    rdtsc
    xor  esi, eax
    jmp  %%b
    nop
%%b:
    imul esi, esi, 31
    mov  ecx, [DATA + (2 * %1 + 1) * 0x1000 + 4]
    add  ecx, esi
    mov  [DATA + (2 * %1 + 1) * 0x1000 + 4], ecx
    call helper
    rdtsc
    add  esi, eax
    mov  eax, [USB0 + 0x38]     ; HcFmRemaining: a timer, and MMIO time
    xor  esi, eax
    ret
%endmacro
%assign k 0
%rep FUNCS
    FUNC k
%assign k k + 1
%endrep

    times (0x4000 + (FUNCS + 1) * 0x1000) - ($ - $$) db 0x90
helper:
    add  esi, 0x9E3779B9
    ret

; Straight-line code with many memory accesses: a trace as long as the
; guest limits allow, whatever its host code takes.
long_block:
%assign i 0
%rep 240
    mov  eax, [DATA + 0x20000 + (i % 64) * 4]
    add  eax, esi
    mov  [DATA + 0x20000 + ((i * 7) % 64) * 4], eax
    xor  esi, eax
%assign i i + 1
%endrep
    rdtsc
    add  esi, eax
    ret

; On pages of their own: rewritten (unchanged) before each call.  A store and
; a followed jump, so a self-check page would split them differently.
%macro SMC_FUNC 1
    times (0x4000 + (FUNCS + 4 + %1) * 0x1000) - ($ - $$) db 0x90
smc_func%1:
    push ebx
    mov  ebx, esi
    imul ebx, ebx, 0x9E3779B1
    jmp  %%a
    nop
%%a:
    add  esi, ebx
    rol  esi, 5 + %1
    pop  ebx
    ret
%endmacro
    SMC_FUNC 0
    SMC_FUNC 1

; before_sc on the page before sc_page: stores and a followed jump, so it
; splits differently once the next page is a self-check page.
    times (0x4000 + (FUNCS + 6) * 0x1000) - ($ - $$) db 0x90
before_sc:
    push ebx
    mov  ebx, [DATA + 0x30000]
    add  ebx, esi
    mov  [DATA + 0x30000], ebx
    jmp  .a
    nop
.a:
    imul esi, esi, 13
    xor  esi, ebx
    pop  ebx
    ret
; sc_page: a function, and data stored every round next to it.
    times (0x4000 + (FUNCS + 7) * 0x1000) - ($ - $$) db 0x90
sc_func:
    add  esi, 7
    ret
    times (0x4000 + (FUNCS + 7) * 0x1000 + 0x800) - ($ - $$) db 0x90
sc_data:
    dd 0
