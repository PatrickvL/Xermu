; dispatch_trace.asm — MASM x64 trampoline for Windows
;
; void dispatch_trace(GuestContext* ctx, void* host_code)
; Windows x64 calling convention: RCX = ctx, RDX = host_code
;
; Pinned registers inside a trace:
;   R12 = jit_base       (callee-saved)
;   R13 = GuestContext*   (callee-saved)
;   R14 = EA scratch      (callee-saved — we push/pop it ourselves)
;   R15 = parks guest RAX while flags are saved (callee-saved: pushed here)
;
; Guest GP registers live in host EAX–EDI while a trace runs.
; ESP is NOT mapped to host RSP; it stays in ctx->gp[GP_ESP].
;
; The x87 state is switched once per run() (Executor::FpuScope); per dispatch
; only MXCSR and XMM0-7 are switched.

; GuestContext field offsets (must match offsetof values in context.hpp)
CTX_GP_EAX      EQU 0
CTX_GP_ECX      EQU 4
CTX_GP_EDX      EQU 8
CTX_GP_EBX      EQU 12
CTX_GP_ESP      EQU 16
CTX_GP_EBP      EQU 20
CTX_GP_ESI      EQU 24
CTX_GP_EDI      EQU 28
CTX_EIP         EQU 32
CTX_EFLAGS      EQU 36
CTX_NEXT_EIP    EQU 40
CTX_STOP_REASON EQU 44
CTX_FASTMEM_BASE EQU 48
CTX_JIT_BASE    EQU 2256
CTX_GUEST_FPU   EQU 112
CTX_HOST_FPU    EQU 624
CTX_GUEST_MXCSR EQU 136     ; CTX_GUEST_FPU + 24
CTX_HOST_MXCSR  EQU 648     ; CTX_HOST_FPU + 24
CTX_GUEST_XMM0  EQU 272     ; CTX_GUEST_FPU + 160

.code

dispatch_trace PROC
    ; Save callee-saved registers
    push    rbx
    push    rbp
    push    r12
    push    r13
    push    r14
    push    r15
    push    rdi
    push    rsi

    ; Windows x64 args: RCX = ctx, RDX = host_code
    mov     rdi, rcx            ; normalise: ctx -> RDI
    mov     rsi, rdx            ; host_code -> RSI

    ; Set up pinned executor registers
    mov     r13, rdi                        ; R13 = ctx
    mov     r12, QWORD PTR [r13+CTX_JIT_BASE]      ; R12 = ctx->jit_base
    mov     r14, rsi                        ; Stash host_code in R14

    ; XMM6-15 are callee-saved on Windows: keep the host's (160 bytes keep
    ; RSP = 0 mod 16 inside the trace).  XMM8-15 too: a guest FXRSTOR runs
    ; as the host's 64-bit form and loads them.
    sub     rsp, 160
    movups  XMMWORD PTR [rsp],       xmm6
    movups  XMMWORD PTR [rsp + 16],  xmm7
    movups  XMMWORD PTR [rsp + 32],  xmm8
    movups  XMMWORD PTR [rsp + 48],  xmm9
    movups  XMMWORD PTR [rsp + 64],  xmm10
    movups  XMMWORD PTR [rsp + 80],  xmm11
    movups  XMMWORD PTR [rsp + 96],  xmm12
    movups  XMMWORD PTR [rsp + 112], xmm13
    movups  XMMWORD PTR [rsp + 128], xmm14
    movups  XMMWORD PTR [rsp + 144], xmm15

    ; Guest MXCSR and XMM0-7
    ldmxcsr DWORD PTR [r13 + CTX_GUEST_MXCSR]
    movups  xmm0, XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 0]
    movups  xmm1, XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 16]
    movups  xmm2, XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 32]
    movups  xmm3, XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 48]
    movups  xmm4, XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 64]
    movups  xmm5, XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 80]
    movups  xmm6, XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 96]
    movups  xmm7, XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 112]

    ; Load guest GP registers into host registers
    ; (ESP intentionally skipped — stays in ctx->gp[GP_ESP])
    mov     eax, DWORD PTR [r13+CTX_GP_EAX]
    mov     ecx, DWORD PTR [r13+CTX_GP_ECX]
    mov     edx, DWORD PTR [r13+CTX_GP_EDX]
    mov     ebx, DWORD PTR [r13+CTX_GP_EBX]
    mov     ebp, DWORD PTR [r13+CTX_GP_EBP]
    mov     esi, DWORD PTR [r13+CTX_GP_ESI]
    mov     edi, DWORD PTR [r13+CTX_GP_EDI]

    ; Restore guest EFLAGS into host RFLAGS.
    ; R14 still holds host_code, so use the stack.
    push    r14                             ; save host_code
    mov     r14d, DWORD PTR [r13+CTX_EFLAGS] ; R14D = ctx->eflags
    push    r14
    popfq                                   ; load guest EFLAGS
    pop     r14                             ; restore host_code

    ; Dispatch into trace (ends with RET back here)
    call    r14

    ; Save guest EFLAGS from host RFLAGS.
    pushfq
    pop     r14                             ; R14 = guest EFLAGS
    mov     DWORD PTR [r13+CTX_EFLAGS], r14d ; ctx->eflags = R14D
    cld                                     ; the C++ ABI requires DF = 0

    ; Save guest GP registers back to context
    mov     DWORD PTR [r13+CTX_GP_EAX],  eax
    mov     DWORD PTR [r13+CTX_GP_ECX],  ecx
    mov     DWORD PTR [r13+CTX_GP_EDX],  edx
    mov     DWORD PTR [r13+CTX_GP_EBX],  ebx
    mov     DWORD PTR [r13+CTX_GP_EBP],  ebp
    mov     DWORD PTR [r13+CTX_GP_ESI],  esi
    mov     DWORD PTR [r13+CTX_GP_EDI],  edi

    ; Save guest XMM0-7 and MXCSR, restore the host MXCSR
    movups  XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 0],   xmm0
    movups  XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 16],  xmm1
    movups  XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 32],  xmm2
    movups  XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 48],  xmm3
    movups  XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 64],  xmm4
    movups  XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 80],  xmm5
    movups  XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 96],  xmm6
    movups  XMMWORD PTR [r13 + CTX_GUEST_XMM0 + 112], xmm7
    stmxcsr DWORD PTR [r13 + CTX_GUEST_MXCSR]
    ldmxcsr DWORD PTR [r13 + CTX_HOST_MXCSR]
    movups  xmm6, XMMWORD PTR [rsp]
    movups  xmm7, XMMWORD PTR [rsp + 16]
    movups  xmm8, XMMWORD PTR [rsp + 32]
    movups  xmm9, XMMWORD PTR [rsp + 48]
    movups  xmm10, XMMWORD PTR [rsp + 64]
    movups  xmm11, XMMWORD PTR [rsp + 80]
    movups  xmm12, XMMWORD PTR [rsp + 96]
    movups  xmm13, XMMWORD PTR [rsp + 112]
    movups  xmm14, XMMWORD PTR [rsp + 128]
    movups  xmm15, XMMWORD PTR [rsp + 144]
    add     rsp, 160

    ; Restore callee-saved registers
    pop     rsi
    pop     rdi
    pop     r15
    pop     r14
    pop     r13
    pop     r12
    pop     rbp
    pop     rbx
    ret

dispatch_trace ENDP

END
