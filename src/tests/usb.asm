; ===========================================================================
; usb.asm — USB OHCI controller register tests (--xbox mode).
;
; Tests:
;   1. USB0 HcRevision = 0x0110 (OHCI 1.1)
;   2. USB0 HcControl initial = 0 (USBReset)
;   3. USB0 HcRhDescriptorA NDP = 4 (4 downstream ports)
;   4. USB0 HcFmInterval = default (0x27782EDF)
;   5. USB1 HcRevision = 0x0110
;   6. USB1 HcRhDescriptorA NDP = 4
;   7. USB0 HcCommandStatus reset: controller re-inits, in USBSUSPEND
;   8. USB0 HcInterruptStatus W1C
;   9. USB0 HcInterruptEnable / HcInterruptDisable
;  10. PCI config: USB0 vendor ID = 0x10DE
;  11. PCI config: USB0 device ID = 0x01C2
;  12. PCI config: USB0 BAR0 = 0xFED00000
; ===========================================================================

%include "harness.inc"

ORG 0x1000

; USB0 base = 0xFED00000, USB1 base = 0xFED08000

; === 1. USB0 HcRevision ===
    mov eax, [0xFED00000]       ; HcRevision
    ASSERT_EQ eax, 0x00000110

; === 2. USB0 HcControl initial ===
    mov eax, [0xFED00004]       ; HcControl
    ASSERT_EQ eax, 0x00000000

; === 3. USB0 HcRhDescriptorA NDP ===
    mov eax, [0xFED00048]       ; HcRhDescriptorA
    and eax, 0xFF               ; NDP = low byte
    ASSERT_EQ eax, 4

; === 4. USB0 HcFmInterval ===
    mov eax, [0xFED00034]       ; HcFmInterval (offset 0x34 per OHCI spec)
    ASSERT_EQ eax, 0x27782EDF

; === 5. USB1 HcRevision ===
    mov eax, [0xFED08000]       ; USB1 HcRevision
    ASSERT_EQ eax, 0x00000110

; === 6. USB1 HcRhDescriptorA NDP ===
    mov eax, [0xFED08048]       ; USB1 HcRhDescriptorA
    and eax, 0xFF
    ASSERT_EQ eax, 4

; === 7. USB0 HcCommandStatus reset ===
    ; Write a known value to HcControl, then reset via HcCommandStatus bit 0.
    mov dword [0xFED00004], 0x00000080  ; set HCFS=operational
    mov dword [0xFED00008], 0x00000001  ; HostControllerReset
    mov eax, [0xFED00004]               ; HCFS = USBSUSPEND after a reset (OHCI 7.1.2)
    ASSERT_EQ eax, 0x000000C0

; === 8. USB0 HcInterruptStatus W1C ===
    ; HcInterruptStatus is 0 after the reset; writing a 1 clears, never sets.
    mov dword [0xFED0000C], 0x00000004  ; bit 2 (SF)
    mov eax, [0xFED0000C]
    ASSERT_EQ eax, 0x00000000           ; should be 0 (W1C of 0 = 0)

; === 9. USB0 HcInterruptEnable / Disable ===
    mov dword [0xFED00010], 0x0000003F  ; enable bits
    mov eax, [0xFED00010]
    ASSERT_EQ eax, 0x0000003F
    mov dword [0xFED00014], 0x0000000A  ; disable bits 1,3
    mov eax, [0xFED00010]
    ASSERT_EQ eax, 0x00000035           ; 0x3F & ~0x0A = 0x35

; === 10. PCI config: USB0 vendor ID ===
    ; PCI config address for Bus 0, Dev 2, Fn 0, offset 0
    ;   bit 31 = enable, bits 23:16 = bus, bits 15:11 = dev, bits 10:8 = fn, bits 7:0 = off
    ;   Dev 2 = 2 << 11 = 0x1000
    mov dx, 0xCF8
    mov eax, 0x80001000
    out dx, eax
    mov dx, 0xCFC
    in eax, dx
    and eax, 0xFFFF                     ; vendor ID = low 16 bits
    ASSERT_EQ eax, 0x10DE

; === 11. PCI config: USB0 device ID ===
    mov dx, 0xCF8
    mov eax, 0x80001000
    out dx, eax
    mov dx, 0xCFC
    in eax, dx
    shr eax, 16                         ; device ID = high 16 bits
    ASSERT_EQ eax, 0x01C2

; === 12. PCI config: USB0 BAR0 ===
    mov dx, 0xCF8
    mov eax, 0x80001010                 ; offset 0x10 = BAR0
    out dx, eax
    mov dx, 0xCFC
    in eax, dx
    ASSERT_EQ eax, 0xFED00000

; === 13. PCI config: USB0 BAR0 sizing (all ones -> 4 KB mask), restore ===
    mov eax, 0xFFFFFFFF
    out dx, eax
    in eax, dx
    ASSERT_EQ eax, 0xFFFFF000
    mov eax, 0xFED00000
    out dx, eax
    in eax, dx
    ASSERT_EQ eax, 0xFED00000

; === PASS ===
    xor eax, eax
    hlt
