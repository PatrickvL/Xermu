; ===========================================================================
; ac97.asm — MCPX AC'97 controller (ACI) register tests (--xbox mode).
;
;   1. Global Status reports the primary codec ready (bit 8)
;   2. Global Control write / readback
;   3. Codec access semaphore reads free (0)
;   4. Codec vendor ID (0x7C/0x7E) and master volume default (muted)
;   5. Codec master volume write / readback; vendor ID is read-only
;   6. Codec reset (write to register 0x00) restores the defaults
;   7. PCM out channel: control register reset bit clears itself, status
;      reports DMA halted, buffer descriptor base is cleared
;   8. S/PDIF out channel (0x170) resets the same way
;   9. Codec powerdown (0x26): the ready bits (0-3) are read-only status
;      that follows the PR0-PR3 power-down controls (Linux's ac97_codec
;      waits for them after its resume/reset writes)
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

; === 4. Codec defaults ===
    movzx eax, word [ACI + 0x7C]
    ASSERT_EQ eax, 0x414C
    movzx eax, word [ACI + 0x02]
    ASSERT_EQ eax, 0x8000

; === 5. Master volume write; vendor ID read-only ===
    mov word [ACI + 0x02], 0x0808
    movzx eax, word [ACI + 0x02]
    ASSERT_EQ eax, 0x0808
    mov word [ACI + 0x7C], 0x1234
    movzx eax, word [ACI + 0x7C]
    ASSERT_EQ eax, 0x414C

; === 6. Codec reset ===
    mov word [ACI + 0x00], 0
    movzx eax, word [ACI + 0x02]
    ASSERT_EQ eax, 0x8000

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

; === 9. Codec powerdown status ===
    mov word [ACI + 0x26], 0x0000      ; everything on: all four ready
    movzx eax, word [ACI + 0x26]
    ASSERT_EQ eax, 0x000F
    mov word [ACI + 0x26], 0x0300      ; PR0 + PR1: ADC and DAC off
    movzx eax, word [ACI + 0x26]
    ASSERT_EQ eax, 0x030C
    mov word [ACI + 0x26], 0x0400      ; PR2: mixer off, Vref on
    movzx eax, word [ACI + 0x26]
    ASSERT_EQ eax, 0x040B
    mov word [ACI + 0x26], 0x0800      ; PR3: mixer and Vref off
    movzx eax, word [ACI + 0x26]
    ASSERT_EQ eax, 0x0803
    mov byte [ACI + 0x27], 0x00        ; byte write of the control half
    movzx eax, word [ACI + 0x26]
    ASSERT_EQ eax, 0x000F

    PASS
