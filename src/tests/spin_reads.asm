; ===========================================================================
; spin_reads.asm — the Xbox spin heuristics must not cut short loops that
; read memory.  This is MSVC's %s length loop (DEC ECX at the top, exit on a
; zero byte); fast-forwarding its counter truncated sprintf strings.
; Runs in Xbox mode (the default), where the heuristics are active.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

    mov eax, text
    mov ecx, 0x7FFFFFFF
.len:
    dec ecx
    cmp byte [eax], 0
    je .done
    inc eax
    test ecx, ecx
    jne .len
.done:
    sub eax, text
    ASSERT_EQ eax, 40
    PASS

text: db "0123456789012345678901234567890123456789", 0
