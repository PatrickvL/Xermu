; ===========================================================================
; dflag.asm — the direction flag across host code.
;
; The C/C++ ABI requires DF = 0 on every call, so the core must clear it
; before entering host code (run loop, JIT helpers) and give the guest its
; own DF back afterwards.  Guest code with DF = 1 used to crash the host.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

SRC equ 0x2000
DST equ 0x2100
DF  equ 0x400

%macro EXPECT_DF 1
    pushfd
    pop edx
    and edx, DF
    ASSERT_EQ edx, %1
%endmacro

    mov dword [SRC], 0x44332211

    ; 1. Backward string copy (REP MOVSB with DF = 1).
    std
    mov esi, SRC + 3
    mov edi, DST + 3
    mov ecx, 4
    rep movsb
    ASSERT_EQ_MEM DST, 0x44332211
    EXPECT_DF DF

    ; 2. DF survives instructions implemented by JIT helpers.
    push dword [SRC]                ; push_mem_helper
    EXPECT_DF DF
    pop eax
    pushad
    popad
    EXPECT_DF DF

    ; 3. DF survives a trip through the run loop (trace exit + re-entry).
    jmp next_trace
    times 64 nop
next_trace:
    EXPECT_DF DF

    ; 4. Run-loop host code (memcpy/memset) stays correct while the guest
    ;    has DF set: a self-modifying store invalidates translated code,
    ;    which goes through host code.  (The patched instruction is in the
    ;    next trace: rewriting the running trace itself is not detected.)
    mov byte [patch + 1], 7
    jmp patch
    times 16 nop
patch:
    mov eax, 1
    ASSERT_EQ eax, 7
    EXPECT_DF DF

    cld
    EXPECT_DF 0
    PASS
