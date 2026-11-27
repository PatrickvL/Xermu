; fpu — x87 arithmetic with memory operands.
%include "harness.inc"
ORG 0x1000
    mov ecx, 10000000
    fninit
    fld1
    fldz
.loop:
    fadd st0, st1
    fld dword [scale]
    fmulp st1, st0
    fst qword [0x8000]
    dec ecx
    jnz .loop
    fstp st0
    fstp st0
    PASS
align 4
scale: dd 0.999
