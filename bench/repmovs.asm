; repmovs — block copies and fills with REP MOVSD / STOSD.
%include "harness.inc"
ORG 0x1000
    mov edx, 20000
.loop:
    mov esi, 0x100000
    mov edi, 0x200000
    mov ecx, 4096                       ; 16 KB
    rep movsd
    mov edi, 0x300000
    mov ecx, 4096
    mov eax, edx
    rep stosd
    dec edx
    jnz .loop
    PASS
