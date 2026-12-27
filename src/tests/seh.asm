; ===========================================================================
; seh.asm — structured exception handling in the HLE kernel (--xbox mode):
; RtlRaiseException, RtlUnwind and CPU exceptions dispatched to the FS:[0]
; chain of EXCEPTION_REGISTRATION_RECORDs {Prev, Handler}.
;
;   1. A C++-style throw / catch: RtlRaiseException; the inner handler
;      continues the search, the outer one unwinds to its own frame with
;      RtlUnwind (the inner handler sees the unwind) and jumps to its catch
;      block; RtlUnwind returns its ReturnValue.
;   2. A handler continues execution with a changed CONTEXT.
;   3. A divide error (#DE) reaches the handler as
;      STATUS_INTEGER_DIVIDE_BY_ZERO at the faulting instruction; it skips it.
;   4. Continuing a non-continuable exception raises
;      STATUS_NONCONTINUABLE_EXCEPTION, chained to the first.
;   5. An exception raised inside a handler is a nested exception: the
;      handler's frame sees it again with EXCEPTION_NESTED_CALL.
;   6. RtlCaptureContext keeps the caller's EAX and takes EBP, EIP and ESP
;      from the caller's EBP frame: [EBP], [EBP + 4] and EBP + 8.
;
; Handlers: EXCEPTION_DISPOSITION __cdecl (EXCEPTION_RECORD*, Establisher,
; CONTEXT*, DispatcherContext*).  The Xbox CONTEXT keeps Ebx at 0x210, Eax
; at 0x21C, Eip at 0x224.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

%define HLE_BASE 0x00080000
%define HLE_STUB(ord) (HLE_BASE + (ord) * 8)
%define RtlRaiseException HLE_STUB(302)
%define RtlUnwind         HLE_STUB(312)
%define RtlCaptureContext HLE_STUB(265)

%define CTX_EBX 0x210
%define CTX_EAX 0x21C
%define CTX_EBP 0x220
%define CTX_EIP 0x224
%define CTX_ESP 0x230

    mov dword [fs:0], 0xFFFFFFFF          ; empty chain
    mov [saved_ebp], ebp

; === 1. throw / catch ===
    push handler_a                        ; frame A
    push dword [fs:0]
    mov [fs:0], esp
    mov [frame_a], esp
    push handler_b                        ; frame B, inside A
    push dword [fs:0]
    mov [fs:0], esp
    push record1
    call RtlRaiseException
    mov eax, 100                          ; not reached
    hlt
catch1:
    ASSERT_EQ_MEM b_calls, 2              ; searched, then unwound
    ASSERT_EQ_MEM b_unwound, 1
    ASSERT_EQ_MEM a_calls, 1
    ASSERT_EQ_MEM unwind_ret, 0x1234
    mov eax, [fs0_after_unwind]
    cmp eax, [frame_a]                    ; B came off the chain, A stays
    je .chain_ok
    mov eax, 101
    hlt
.chain_ok:
    pop dword [fs:0]                      ; A off
    add esp, 4
    mov eax, [fs:0]
    ASSERT_EQ eax, 0xFFFFFFFF

; === 2. continue execution with a changed CONTEXT ===
    push handler_c
    push dword [fs:0]
    mov [fs:0], esp
    mov [esp_before], esp
    mov ebx, 0x11111111
    push record2
    call RtlRaiseException                ; goes on here, EBX from the CONTEXT
    ASSERT_EQ ebx, 0x22222222
    cmp esp, [esp_before]                 ; the argument popped
    je .esp_ok
    mov eax, 102
    hlt
.esp_ok:
    pop dword [fs:0]
    add esp, 4

; === 3. divide error ===
    push handler_d
    push dword [fs:0]
    mov [fs:0], esp
    mov eax, 7
    xor edx, edx
    xor ecx, ecx
de_insn:
    div ecx                               ; 2 bytes; the handler skips it
    ASSERT_EQ eax, 0x77
    ASSERT_EQ_MEM d_calls, 1
    pop dword [fs:0]
    add esp, 4

; === 4. non-continuable ===
    push handler_e
    push dword [fs:0]
    mov [fs:0], esp
    mov [frame_e], esp
    push record3
    call RtlRaiseException
    mov eax, 103                          ; not reached
    hlt
catch4:
    ASSERT_EQ_MEM e_calls, 2
    ASSERT_EQ_MEM e_second_code, 0xC0000025
    ASSERT_EQ_MEM e_second_chained, record3
    pop dword [fs:0]
    add esp, 4

; === 5. nested exception ===
    push handler_f
    push dword [fs:0]
    mov [fs:0], esp
    push record4
    call RtlRaiseException                ; F continues execution
    ASSERT_EQ_MEM f_calls, 2
    ASSERT_EQ_MEM f_nested_seen, 1
    pop dword [fs:0]
    add esp, 4
    mov eax, [fs:0]
    ASSERT_EQ eax, 0xFFFFFFFF

; === 6. RtlCaptureContext ===
    push ebp
    push 0x5A5A0000                       ; a caller's frame: return address,
    push 0x00C0FFEE                       ; then its saved EBP
    mov ebp, esp
    push capture_ctx
    mov eax, 0x336699CC
    call RtlCaptureContext
    ASSERT_EQ eax, 0x336699CC             ; EAX kept
    cmp esp, ebp                          ; the argument popped
    je .popped
    mov eax, 601
    hlt
.popped:
    lea edx, [ebp + 8]
    add esp, 8
    pop ebp
    ASSERT_EQ_MEM capture_ctx + CTX_EAX, 0x336699CC
    ASSERT_EQ_MEM capture_ctx + CTX_EBP, 0x00C0FFEE
    ASSERT_EQ_MEM capture_ctx + CTX_EIP, 0x5A5A0000
    cmp [capture_ctx + CTX_ESP], edx
    je .esp_ok
    mov eax, 600
    hlt
.esp_ok:

    xor eax, eax                          ; PASS
    hlt

; ---------------------------------------------------------------------------
handler_a:
    inc dword [a_calls]
    mov eax, [esp + 4]                    ; EXCEPTION_RECORD
    test dword [eax + 4], 6               ; unwinding: nothing to do
    jnz .search
    push 0x1234                           ; RtlUnwind(A, 0, record, 0x1234)
    push eax
    push 0
    push dword [frame_a]
    call RtlUnwind
    mov [unwind_ret], eax
    mov ecx, [fs:0]
    mov [fs0_after_unwind], ecx
    mov esp, [frame_a]                    ; into the catch block
    mov ebp, [saved_ebp]
    jmp catch1
.search:
    mov eax, 1
    ret

handler_b:
    inc dword [b_calls]
    mov eax, [esp + 4]
    test dword [eax + 4], 6               ; EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND
    jz .search
    mov dword [b_unwound], 1
.search:
    mov eax, 1                            ; ExceptionContinueSearch
    ret

handler_c:
    mov eax, [esp + 12]                   ; CONTEXT
    mov dword [eax + CTX_EBX], 0x22222222
    xor eax, eax                          ; ExceptionContinueExecution
    ret

handler_d:
    inc dword [d_calls]
    mov eax, [esp + 4]
    cmp dword [eax], 0xC0000094           ; STATUS_INTEGER_DIVIDE_BY_ZERO
    jne .bad
    cmp dword [eax + 12], de_insn         ; ExceptionAddress
    jne .bad
    mov eax, [esp + 12]
    cmp dword [eax + CTX_EIP], de_insn
    jne .bad
    add dword [eax + CTX_EIP], 2          ; skip DIV ECX
    mov dword [eax + CTX_EAX], 0x77
    xor eax, eax
    ret
.bad:
    mov eax, 1                            ; continue search: unhandled
    ret

handler_e:
    inc dword [e_calls]
    mov eax, [esp + 4]
    test dword [eax + 4], 6
    jnz .search
    cmp dword [e_calls], 1
    jne .second
    xor eax, eax                          ; continue a non-continuable exception
    ret
.second:
    mov ecx, [eax]
    mov [e_second_code], ecx
    mov ecx, [eax + 8]                    ; ExceptionRecord: the first one
    mov [e_second_chained], ecx
    push 0                                ; unwind to E and catch
    push eax
    push 0
    push dword [frame_e]
    call RtlUnwind
    mov esp, [frame_e]
    mov ebp, [saved_ebp]
    jmp catch4
.search:
    mov eax, 1
    ret

handler_f:
    inc dword [f_calls]
    mov eax, [esp + 4]
    cmp dword [eax], 0xAAAA0002           ; the nested one
    je .nested
    push record5                          ; raise inside the handler
    call RtlRaiseException
    xor eax, eax                          ; then continue the first
    ret
.nested:
    test dword [eax + 4], 0x10            ; EXCEPTION_NESTED_CALL
    jz .done
    mov dword [f_nested_seen], 1
.done:
    xor eax, eax
    ret

; ---------------------------------------------------------------------------
align 4
saved_ebp:        dd 0
frame_a:          dd 0
frame_e:          dd 0
esp_before:       dd 0
a_calls:          dd 0
b_calls:          dd 0
b_unwound:        dd 0
d_calls:          dd 0
e_calls:          dd 0
e_second_code:    dd 0
e_second_chained: dd 0
f_calls:          dd 0
f_nested_seen:    dd 0
unwind_ret:       dd 0
fs0_after_unwind: dd 0

; EXCEPTION_RECORDs {Code, Flags, Record, Address, NumberParameters, Information[15]}
record1: dd 0xE06D7363, 0, 0, 0, 0
         times 15 dd 0
record2: dd 0x12345678, 0, 0, 0, 0
         times 15 dd 0
record3: dd 0xBAD00001, 1, 0, 0, 0       ; EXCEPTION_NONCONTINUABLE
         times 15 dd 0
record4: dd 0xAAAA0001, 0, 0, 0, 0
         times 15 dd 0
record5: dd 0xAAAA0002, 0, 0, 0, 0
         times 15 dd 0
capture_ctx: times 0x2D0 db 0
