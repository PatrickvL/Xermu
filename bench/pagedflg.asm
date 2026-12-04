; pagedflg — paging on (identity 4 MB page), with the guest flags live across
; every access: a carry chain (ADC) over memory operands, so each soft-TLB
; lookup has to preserve CF, as in checksum and bignum code.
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
    xor eax, eax
    xor edx, edx
.loop:
    clc
%assign off 0
%rep 16
    adc eax, [esi + off]
    adc [esi + off + 4], edx
%assign off off + 8
%endrep
    dec ecx
    jnz .loop
    PASS
