; ===========================================================================
; ac97.asm — MCPX AC'97 controller (ACI) register tests (--xbox mode).
;
;   1. Global Status reports the primary codec ready (bit 8)
;   2. Global Control write / readback
;   3. Codec access semaphore reads free (0)
;   4. Codec vendor ID (0x7C/0x7E): Wolfson WM9709; the other registers 0
;   5. Codec registers take no writes (the WM9709 has none to set)
;   6. Codec reset (write to register 0x00) changes nothing
;   7. PCM out channel: control register reset bit clears itself, status
;      reports DMA halted, buffer descriptor base is cleared
;   8. S/PDIF out channel (0x170) resets the same way
;   9. Codec powerdown (0x26) reads 0 whatever is written (a console:
;      Emusyne hardware research, raddad772: sy_ac97)
; ===========================================================================

%include "harness.inc"

ORG 0x1000

ACI        equ 0xFEC00000
GLOB_CNT   equ ACI + 0x12C
GLOB_STA   equ ACI + 0x130
CAS        equ ACI + 0x134
PO_BDBAR   equ ACI + 0x110            ; PCM out: buffer descriptor list base
PO_SR      equ ACI + 0x116            ; PCM out: status
PO_CR      equ ACI + 0x11B            ; PCM out: control

; === 1. Primary codec ready ===
    mov eax, [GLOB_STA]
    and eax, 0x100
    ASSERT_EQ eax, 0x100

; === 2. Global Control ===
    mov dword [GLOB_CNT], 0x00000002   ; cold reset de-asserted
    mov eax, [GLOB_CNT]
    ASSERT_EQ eax, 0x00000002

; === 3. Codec access semaphore free ===
    movzx eax, byte [CAS]
    ASSERT_EQ eax, 0

; === 4. Codec registers: the vendor ID, else 0 ===
    movzx eax, word [ACI + 0x7C]
    ASSERT_EQ eax, 0x574D
    movzx eax, word [ACI + 0x7E]
    ASSERT_EQ eax, 0x4C09
    movzx eax, word [ACI + 0x02]
    ASSERT_EQ eax, 0

; === 5. No writes taken ===
    mov word [ACI + 0x02], 0x0808
    movzx eax, word [ACI + 0x02]
    ASSERT_EQ eax, 0
    mov word [ACI + 0x7C], 0x1234
    movzx eax, word [ACI + 0x7C]
    ASSERT_EQ eax, 0x574D

; === 6. Codec reset ===
    mov word [ACI + 0x00], 0
    movzx eax, word [ACI + 0x7E]
    ASSERT_EQ eax, 0x4C09

; === 7. Channel reset ===
    mov dword [PO_BDBAR], 0x00123000
    mov byte [PO_CR], 0x02             ; reset registers
    movzx eax, byte [PO_CR]
    ASSERT_EQ eax, 0
    movzx eax, word [PO_SR]
    ASSERT_EQ eax, 1                   ; DMA controller halted
    mov eax, [PO_BDBAR]
    ASSERT_EQ eax, 0

; === 8. S/PDIF out channel reset ===
    mov byte [ACI + 0x17B], 0x02
    movzx eax, byte [ACI + 0x17B]
    ASSERT_EQ eax, 0

; === 9. Codec powerdown: reads 0 ===
    mov word [ACI + 0x26], 0x0300
    movzx eax, word [ACI + 0x26]
    ASSERT_EQ eax, 0

    PASS
