; alu — register-only integer arithmetic in a tight loop.
%include "harness.inc"
ORG 0x1000
    mov ecx, 50000000
    xor eax, eax
    mov ebx, 1
    xor edx, edx
.loop:
    add eax, ebx
    xor edx, eax
    rol edx, 3
    lea ebx, [ebx + eax * 2 + 1]
    imul esi, edx, 13
    sub eax, esi
    dec ecx
    jnz .loop
    PASS
