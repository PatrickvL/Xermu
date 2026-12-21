; ===========================================================================
; ide_dma_timing.asm — an IDE bus-master transfer completes after its bus
; time (io_timing.hpp ide_dma_word_ns): INTRQ / bus master IRQ and the end
; of BSY come when the words have crossed the bus.
;
; Requires --xbox mode.  READ DMA of 128 sectors (64 KB, 32768 words) from
; the hard disk (no image: zeros), PM timer (3.375 MHz) from the bus master
; start to its IRQ bit.  The reads follow each other (LBA 0, 128, 256), so
; the drive's mechanics (ide.hpp: half a revolution before the first, the
; media's 1.43 ms each) stay below the bus time:
;   1. no DMA mode selected: multiword DMA mode 0 paces (480 ns a word;
;      the boot's drive timing, 120 ns, is faster): 15.7 ms  52000..54500
;   2. after SET FEATURES Ultra DMA mode 2 (60 ns a word): 1.97 ms
;                                                            6400..6900
;   3. the controller's UDMA timing for drive 0 (config 0x63) set to mode 0
;      (0xC2, pata_amd's encoding): the slower one paces, 120 ns a word:
;      3.93 ms                                              12900..13700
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

    xor ebx, ebx
    call read_dma
    ASSERT_RANGE esi, 52000, 54500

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

    mov ebx, 128
    call read_dma
    ASSERT_RANGE esi, 6400, 6900

    mov dx, 0xCF8
    mov eax, 0x80004860     ; bus 0, device 9, function 0, register 0x60
    out dx, eax
    mov dx, 0xCFF           ; 0x63: primary master
    mov al, 0xC2
    out dx, al
    mov ebx, 256
    call read_dma
    ASSERT_RANGE esi, 12900, 13700

    PASS

; READ DMA of 128 sectors at LBA ebx (< 64K); PM ticks from the start to
; the bus master's IRQ bit in esi.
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
    mov al, bl
    mov dx, 0x1F3
    out dx, al
    inc dx
    mov al, bh
    out dx, al
    inc dx
    xor al, al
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
