; mmio — device register accesses (the test runner's register file at
; 0x08000000): patched loads and stores plus a read-modify-write.
%include "harness.inc"
ORG 0x1000
MMIO equ 0x08000000
    mov ecx, 1000000
.loop:
    mov [MMIO + 4], ecx
    mov eax, [MMIO + 4]
    or dword [MMIO + 8], 1
    dec ecx
    jnz .loop
    PASS
