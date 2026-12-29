; ===========================================================================
; flash.asm — Flash ROM / BIOS shadow read tests (6 assertions)
; ===========================================================================
%include "harness.inc"

org 0x1000

    ; ------------------------------------------------------------------
    ; 1. Read from BIOS shadow area (0xFF000000) — should be 0xFF (empty)
    ; ------------------------------------------------------------------
    mov eax, [0xFF000000]
    ASSERT_EQ eax, 0xFFFFFFFF

    ; ------------------------------------------------------------------
    ; 2. Read from the flash's top 1 MB mirror (0xFFF00000) — same content
    ; ------------------------------------------------------------------
    mov eax, [0xFFF00000]
    ASSERT_EQ eax, 0xFFFFFFFF

    ; ------------------------------------------------------------------
    ; 3. Byte read from BIOS area
    ; ------------------------------------------------------------------
    movzx eax, byte [0xFF000010]
    ASSERT_EQ eax, 0xFF

    ; ------------------------------------------------------------------
    ; 4. 16-bit read from flash area
    ; ------------------------------------------------------------------
    movzx eax, word [0xFFF00020]
    ASSERT_EQ eax, 0xFFFF

    ; ------------------------------------------------------------------
    ; 5. A GDT in ROM (a boot ROM's start state): MOV DS reads the
    ;    descriptor through the bus.  Erased flash makes every entry
    ;    present, readable conforming code, DPL 3: a valid data load.
    ; ------------------------------------------------------------------
    sgdt [0x3010]
    mov word  [0x3000], 0x000F     ; limit: entries 0 and 1
    mov dword [0x3002], 0xFF000000 ; base: the flash
    lgdt [0x3000]
    mov bx, ds
    mov ax, 0x0008
    mov ds, ax                     ; #GP here if the descriptor read misses ROM
    mov ax, ds
    movzx eax, ax
    lgdt [0x3010]
    mov ds, bx
    ASSERT_EQ eax, 0x0008
    movzx eax, bx
    mov cx, ds
    movzx ecx, cx
    ASSERT_EQ ecx, eax

    PASS
