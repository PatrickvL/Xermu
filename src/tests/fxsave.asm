; ===========================================================================
; fxsave.asm — FXSAVE/FXRSTOR with absolute memory operands.
;
; These instructions have no dedicated handler in the trace builder.  They
; used to be copied verbatim, so their [disp32] operand became RIP-relative
; in 64-bit mode and addressed the host code cache (crash).  They now go
; through the generic [R12+R14] rewrite.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

AREA  equ 0x4000                ; 16-byte aligned, 512 bytes
AREA2 equ 0x4400

    ; Put recognisable state in MXCSR and XMM0.
    mov dword [0x3000], 0x1F80 | 0x6000   ; round toward zero
    ldmxcsr [0x3000]
    mov dword [0x3010], 0x11223344
    mov dword [0x3014], 0x55667788
    mov dword [0x3018], 0x99AABBCC
    mov dword [0x301C], 0xDDEEFF00
    movups xmm0, [0x3010]

    fxsave [AREA]
    ; MXCSR is at offset 24, XMM0 at offset 160.
    mov eax, [AREA + 24]
    ASSERT_EQ eax, 0x7F80
    ; MXCSR_MASK: the Pentium III's (no DAZ), whatever the host's.
    mov eax, [AREA + 28]
    ASSERT_EQ eax, 0xFFBF
    mov eax, [AREA + 160]
    ASSERT_EQ eax, 0x11223344
    mov eax, [AREA + 172]
    ASSERT_EQ eax, 0xDDEEFF00

    ; Change the state, then restore the saved copy.
    xorps xmm0, xmm0
    mov dword [0x3000], 0x1F80
    ldmxcsr [0x3000]
    fxrstor [AREA]
    stmxcsr [0x3000]
    mov eax, [0x3000]
    ASSERT_EQ eax, 0x7F80
    movups [0x3020], xmm0
    mov eax, [0x3020]
    ASSERT_EQ eax, 0x11223344

    ; Save again through a register base: same image.
    mov esi, AREA2
    fxsave [esi]
    mov eax, [AREA2 + 160]
    ASSERT_EQ eax, 0x11223344

    ; The last x87 instruction / operand pointers: zeros (not faithful:
    ; hardware stores the guest's; the JIT would leak host addresses).
    fld dword [0x3040]
    fxsave [AREA2]
    mov eax, [AREA2 + 8]        ; FIP
    ASSERT_EQ eax, 0
    mov eax, [AREA2 + 12]       ; FCS
    ASSERT_EQ eax, 0
    mov eax, [AREA2 + 16]       ; FDP
    ASSERT_EQ eax, 0
    mov eax, [AREA2 + 20]       ; FDS
    ASSERT_EQ eax, 0
    fld dword [0x3040]
    fnstenv [0x4800]            ; 28 bytes: FIP +12, FCS +16, FDP +20, FDS +24
    mov eax, [0x4800 + 12]
    ASSERT_EQ eax, 0
    mov eax, [0x4800 + 16]
    and eax, 0xFFFF
    ASSERT_EQ eax, 0
    mov eax, [0x4800 + 20]
    ASSERT_EQ eax, 0
    mov eax, [0x4800 + 24]      ; (the upper word is reserved)
    and eax, 0xFFFF
    ASSERT_EQ eax, 0
    fld dword [0x3040]
    fnsave [0x4900]             ; the same header, then the registers
    mov eax, [0x4900 + 12]
    ASSERT_EQ eax, 0
    mov eax, [0x4900 + 20]
    ASSERT_EQ eax, 0

    PASS
