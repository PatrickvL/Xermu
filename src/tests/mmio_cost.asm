; ===========================================================================
; mmio_cost.asm — MMIO accesses to the MCPX's PCI functions take bus time
; (io_timing.hpp MMIO_COST_PCI_*): a read 0.25 us, a posted write 0.06 us.
;
; Requires --xbox mode.  PM timer (3.375 MHz) ticks over 1000 accesses:
;   1. reads of USB0 HcRevision (0xFED00000):        ~250 us   820..890
;   2. writes of 0 to USB0 HcInterruptDisable (+0x14): ~59 us   180..230
;   3. reads of the NV2A's PMC_BOOT_0 (0xFD000000): not charged (the north
;      bridge's own registers; no latency figure yet): < 40
; ===========================================================================

%include "harness.inc"

PM_TMR    equ 0x8008
USB0      equ 0xFED00000

%macro ASSERT_RANGE 3
    %assign __test_num __test_num + 1
    cmp %1, %2
    jb %%bad
    cmp %1, %3
    jbe %%ok
%%bad:
    mov eax, __test_num
    hlt
%%ok:
%endmacro

%macro PM_START 0
    mov dx, PM_TMR
    in eax, dx
    mov edi, eax
%endmacro
%macro PM_END 0
    mov dx, PM_TMR
    in eax, dx
    sub eax, edi
    mov esi, eax
%endmacro

section .text
org 0x1000

start:
    cli

    PM_START
    mov ecx, 1000
.l1:
    mov eax, [USB0]
    dec ecx
    jnz .l1
    PM_END
    ASSERT_RANGE esi, 820, 890

    PM_START
    mov ecx, 1000
    xor ebx, ebx
.l2:
    mov [USB0 + 0x14], ebx
    dec ecx
    jnz .l2
    PM_END
    ASSERT_RANGE esi, 180, 230

    PM_START
    mov ecx, 1000
.l3:
    mov eax, [0xFD000000]
    dec ecx
    jnz .l3
    PM_END
    ASSERT_RANGE esi, 0, 40

    PASS
