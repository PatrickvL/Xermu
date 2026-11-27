; switch — indirect jumps through a table (an interpreter's dispatch loop).
%include "harness.inc"
ORG 0x1000
    mov ecx, 20000000
    xor eax, eax
    xor ebx, ebx
loop:
    mov edx, ecx
    and edx, 3
    jmp [table + edx * 4]
case0: add eax, 1
       jmp next
case1: add ebx, eax
       jmp next
case2: xor eax, ebx
       jmp next
case3: rol ebx, 1
next:
    dec ecx
    jnz loop
    PASS
align 4
table: dd case0, case1, case2, case3
