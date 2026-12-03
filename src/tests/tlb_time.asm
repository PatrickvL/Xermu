; ===========================================================================
; tlb_time.asm — guest time must not depend on the soft TLB's size.
;
; Runs on the Xbox machine (--xbox) with paging on: code on ten pages and
; data on 32, so that a small soft TLB keeps losing its entries.  Each
; round calls eight functions, one per code page, each with forward jumps
; (links), accesses on four data pages and a call to a helper on a page of
; its own.  At the end it stores RDTSC
; (which follows device time) and a checksum of the work.  Results at
; RESULTS:
;   +0   TSC (low)   +4   TSC (high)   +8   checksum
; On its own the program only checks the checksum; test_determinism
; --tlb-sizes runs it with the TLB cut down to 1, 16 and all its entries
; and requires the same device time, steps and TSC from each.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

RESULTS      equ 0x3000
PAGE_DIR     equ 0x40000
PAGE_TABLE_0 equ 0x41000        ; identity map of 0..4 MB in 4 KB pages
DATA         equ 0x100000       ; 32 data pages from here
ROUNDS       equ 3000
FUNCS        equ 8

start:
    ; Page directory: PDE 0 only.
    mov  edi, PAGE_DIR
    xor  eax, eax
    mov  ecx, 1024
    rep  stosd
    mov  dword [PAGE_DIR], PAGE_TABLE_0 | 3
    mov  edi, PAGE_TABLE_0
    mov  eax, 3
    mov  ecx, 1024
.pt:
    stosd
    add  eax, 0x1000
    dec  ecx
    jnz  .pt
    mov  eax, PAGE_DIR
    mov  cr3, eax
    mov  eax, cr0
    or   eax, 0x80000000
    mov  cr0, eax

    xor  esi, esi               ; checksum
    mov  ebp, ROUNDS
    call helper                 ; built before the functions that call it
.round:
%assign k 0
%rep FUNCS
    call func %+ k
%assign k k + 1
%endrep
    dec  ebp
    jnz  .round

    mov  [RESULTS + 8], esi
    rdtsc
    mov  [RESULTS + 0], eax
    mov  [RESULTS + 4], edx
    cmp  esi, 0
    jne  .ok
    mov  eax, 1                 ; no work done
    hlt
.ok:
    PASS

; Function k on code page 0x4000 + k * 0x1000: touches data pages
; 4k .. 4k+3, with forward jumps between the accesses.
%macro FUNC 1
    times (0x3000 + (%1 + 1) * 0x1000) - ($ - $$) db 0x90
func%1:
    mov  eax, [DATA + (4 * %1 + 0) * 0x1000]
    add  eax, ebp
    test eax, 1
    jz   %%a
    add  esi, eax
%%a:
    mov  [DATA + (4 * %1 + 1) * 0x1000], eax
    imul eax, eax, 31
    jmp  %%b
    nop
%%b:
    xor  esi, eax
    mov  ecx, [DATA + (4 * %1 + 2) * 0x1000]
    add  ecx, esi
    test ecx, 2
    jnz  %%c
    rol  esi, 5
%%c:
    mov  [DATA + (4 * %1 + 3) * 0x1000], ecx
    add  esi, ecx
    call helper
    ret
%endmacro
%assign k 0
%rep FUNCS
    FUNC k
%assign k k + 1
%endrep

; On the page after the functions, built first: a function's trace that
; calls it is built later, on another page, and links to it at once if
; the mapping of its page is known (by the page tables, not the TLB).
    times (0x3000 + (FUNCS + 1) * 0x1000) - ($ - $$) db 0x90
helper:
    add  esi, 0x9E3779B9
    ret
