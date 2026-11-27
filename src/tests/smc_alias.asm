; ===========================================================================
; smc_alias.asm — self-modifying code written through the Xbox RAM mirror.
;
; The mirror at 0x0C000000 aliases the first 64 MB of RAM.  Translated code
; must be invalidated when its page is written through the alias too, not
; only through the main RAM mapping.  Run with --xbox.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

MIRROR equ 0x0C000000

    call target
    ASSERT_EQ eax, 1                    ; translated and executed once

    mov byte [MIRROR + target + 1], 2   ; patch "mov eax, 1" through the mirror
    call target
    ASSERT_EQ eax, 2                    ; the new code must run

    mov byte [MIRROR + 0x04000000 + target + 1], 3   ; second mirror copy
    call target
    ASSERT_EQ eax, 3

    PASS

    align 16
target:
    mov eax, 1
    ret
