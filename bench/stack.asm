; stack — PUSH/POP and a leaf call in a loop.
%include "harness.inc"
ORG 0x1000
    mov ecx, 10000000
    xor eax, eax
.loop:
    push eax
    push ecx
    call leaf
    pop ecx
    pop eax
    add eax, edx
    dec ecx
    jnz .loop
    PASS
leaf:
    mov edx, [esp + 4]
    xor edx, [esp + 8]
    ret
