; ===========================================================================
; tlb.asm — soft-TLB behaviour with paging enabled.
;
; JIT code looks translations up in the soft TLB inline and only calls the
; page walker on a miss.  This checks that path: aliased mappings, flags
; across translated accesses, remapping after a CR3 reload, and the dirty
; bit set by a store that follows a load (read TLB hit, write TLB miss).
;
; Page directory at 0x10000, 4 MB pages:
;   PDE[0]  VA 0x00000000 -> PA 0x00000000  (identity, code/data/stack)
;   PDE[1]  VA 0x00400000 -> PA 0x00000000  (alias), later -> PA 0x00400000
; ===========================================================================

%include "harness.inc"

ORG 0x1000

PD       equ 0x10000
ALIAS    equ 0x00400000
DATA     equ 0x2000
STATUS   equ 0x8D5
PDE_BITS equ 0x83                      ; present | writable | 4 MB

    ; Distinct values at PA DATA and PA 0x400000 + DATA (before paging).
    mov dword [DATA], 0x11111111
    mov dword [0x400000 + DATA], 0x22222222

    ; Page directory.
    mov edi, PD
    mov ecx, 1024
    xor eax, eax
    rep stosd
    mov dword [PD + 0], 0x00000000 | PDE_BITS
    mov dword [PD + 4], 0x00000000 | PDE_BITS
    mov eax, PD
    mov cr3, eax
    mov eax, cr0
    or eax, 0x80000000
    mov cr0, eax

    ; 1. The alias and the identity mapping reach the same physical page.
    mov eax, [ALIAS + DATA]
    ASSERT_EQ eax, 0x11111111
    mov dword [ALIAS + DATA], 0x33333333
    mov eax, [DATA]
    ASSERT_EQ eax, 0x33333333

    ; 2. Translated loads and stores keep every status flag (TLB hit path).
    push dword STATUS | 0x2
    popfd
    mov eax, [DATA]
    mov [DATA + 4], eax
    pushfd
    pop edx
    and edx, STATUS
    ASSERT_EQ edx, STATUS
    push dword 0x2
    popfd
    mov eax, [ALIAS + DATA]
    pushfd
    pop edx
    and edx, STATUS
    ASSERT_EQ edx, 0

    ; 3. Remap PDE[1] to PA 0x400000; after a CR3 reload the alias must
    ;    see the other physical page.
    mov dword [PD + 4], 0x00400000 | PDE_BITS
    mov eax, cr3
    mov cr3, eax
    mov eax, [ALIAS + DATA]
    ASSERT_EQ eax, 0x22222222

    ; 4. Load first (fills the read TLB only), then store: the store must
    ;    still walk the tables and set the dirty bit of PDE[1].
    and dword [PD + 4], ~0x60          ; clear accessed + dirty
    mov eax, cr3
    mov cr3, eax
    mov eax, [ALIAS + DATA]
    mov eax, [PD + 4]
    and eax, 0x60
    ASSERT_EQ eax, 0x20                ; accessed, not dirty
    mov dword [ALIAS + DATA + 8], 0x44444444
    mov eax, [PD + 4]
    and eax, 0x60
    ASSERT_EQ eax, 0x60                ; accessed and dirty

    PASS
