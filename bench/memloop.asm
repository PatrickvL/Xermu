; memloop — 32 loads and stores per iteration to a cache-resident buffer.
%include "harness.inc"
ORG 0x1000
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
