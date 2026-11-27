; ===========================================================================
; bounds.asm — host-side bounds checks must not wrap around 4 GB.
;
; 1. Run past 2^20 traces with EBP = 0: the run loop's periodic diagnostic
;    used to read [EBP-4] = 0xFFFFFFFC, whose `pa + 4` check wrapped to 0,
;    and crashed the host.
; 2. LGDT/SIDT with an operand just below 4 GB: `pa + 6` wrapped the same way
;    and the host read past the end of the fastmem window.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

    xor ebp, ebp
    mov ecx, 0x110000          ; > 2^20 loop iterations (one trace each)
.spin:
    nop                        ; keeps the Xbox spin shortcut out of the way
    dec ecx
    jnz .spin
    ASSERT_EQ ecx, 0

    sgdt [0x2000]              ; keep the real GDTR
    lgdt [0xFFFFFFFE]          ; operand straddles the top of the address space
    sidt [0xFFFFFFFC]
    lgdt [0x2000]

    PASS
