; paged — memloop with paging enabled (identity 4 MB page): every access
; goes through the soft TLB.
%include "harness.inc"
ORG 0x1000
    mov edi, 0x10000
    mov ecx, 1024
    xor eax, eax
    rep stosd
    mov dword [0x10000], 0x83           ; PDE 0: 4 MB page at 0, present+RW
    mov eax, 0x10000
    mov cr3, eax
    mov eax, cr4
    or eax, 0x10                        ; PSE
    mov cr4, eax
    mov eax, cr0
    or eax, 0x80000000
    mov cr0, eax
    mov ecx, 3000000
    mov esi, 0x20000
.loop:
%assign off 0
%rep 16
    mov eax, [esi + off]
    mov [esi + off + 4], eax
%assign off off + 8
%endrep
    dec ecx
    jnz .loop
    PASS
