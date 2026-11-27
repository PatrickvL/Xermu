; calls — recursive Fibonacci: call/return and stack heavy.
%include "harness.inc"
ORG 0x1000
    mov eax, 30
    call fib
    ASSERT_EQ eax, 832040
    PASS
fib:                                    ; eax = fib(eax)
    cmp eax, 2
    jb .done
    push ebx
    push eax
    dec eax
    call fib
    mov ebx, eax
    pop eax
    sub eax, 2
    call fib
    add eax, ebx
    pop ebx
.done:
    ret
