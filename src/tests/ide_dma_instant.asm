; ===========================================================================
; ide_dma_instant.asm — XboxOptions::ide_timing = instant (test_runner
; --ide-timing instant): IDE transfers take no bus time.  The same reads as
; ide_dma_timing.asm (which checks the default, accurate timing), PM timer
; (3.375 MHz) ticks:
;   1. READ DMA of 64 KB, power-up timing (accurate: 19.7 ms)       <= 100
;   2. the same after SET FEATURES Ultra DMA mode 2 (accurate: 1.97 ms)
;                                                                  <= 100
;   3. 256 reads of the data port 0x1F0 at the power-up drive timing
;      (accurate: 600 ns of bus cycles each, ~620): only the PCI
;      transaction (~120 ns each, ~105)                             <= 200
; ===========================================================================

%include "harness.inc"

PM_TMR    equ 0x8008
BM        equ 0xFF60        ; primary channel bus master: cmd +0, status +2, PRDT +4
PRDT      equ 0x8000
BUF       equ 0x100000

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

section .text
org 0x1000

start:
    cli
    mov dword [PRDT], BUF
    mov dword [PRDT + 4], 0x80000000    ; 64 KB (count 0), end of table

    call read_dma
    ASSERT_RANGE esi, 0, 100

    ; SET FEATURES, transfer mode: Ultra DMA mode 2.
    mov dx, 0x1F6
    mov al, 0xE0
    out dx, al
    mov dx, 0x1F1
    mov al, 0x03
    out dx, al
    mov dx, 0x1F2
    mov al, 0x42
    out dx, al
    mov dx, 0x1F7
    mov al, 0xEF
    out dx, al
.wait:
    in al, dx
    test al, 0x80
    jnz .wait

    call read_dma
    ASSERT_RANGE esi, 0, 100

    ; 256 data port reads (no command: the cost is the access's).
    mov dx, PM_TMR
    in eax, dx
    mov edi, eax
    mov ecx, 256
    mov dx, 0x1F0
.pio:
    in ax, dx
    dec ecx
    jnz .pio
    mov dx, PM_TMR
    in eax, dx
    sub eax, edi
    ASSERT_RANGE eax, 0, 200

    PASS

; READ DMA of 128 sectors at LBA 0; PM ticks from the start to the bus
; master's IRQ bit in esi.
read_dma:
    mov dx, BM + 2
    mov al, 0x06            ; clear IRQ and error
    out dx, al
    mov dx, BM + 4
    mov eax, PRDT
    out dx, eax
    mov dx, BM
    mov al, 0x08            ; direction: to memory, stopped
    out dx, al
    mov dx, 0x1F6
    mov al, 0xE0            ; master, LBA
    out dx, al
    mov dx, 0x1F2
    mov al, 128
    out dx, al
    xor al, al
    mov dx, 0x1F3
    out dx, al
    inc dx
    out dx, al
    inc dx
    out dx, al
    mov dx, 0x1F7
    mov al, 0xC8            ; READ DMA
    out dx, al
    mov dx, PM_TMR
    in eax, dx
    mov edi, eax
    mov dx, BM
    mov al, 0x09            ; start, to memory
    out dx, al
    mov dx, BM + 2
.poll:
    in al, dx
    test al, 0x04
    jz .poll
    mov dx, PM_TMR
    in eax, dx
    sub eax, edi
    mov esi, eax
    mov dx, BM
    xor al, al              ; stop
    out dx, al
    mov dx, 0x1F7
    in al, dx               ; status: clears the interrupt
    ret
