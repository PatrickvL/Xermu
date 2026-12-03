; ===========================================================================
; smbus.asm — SMBus controller tests (--xbox mode).
;
; Tests the I/O port interface at 0xC000-0xC00F:
;   1. Read EEPROM game region (offset 0x2C) = 0x01 (NTSC-NA)
;   2. Read EEPROM serial number byte (offset 0x34) = '0' (0x30)
;   3. Read EEPROM language (offset 0x90, user section) = 0x01 (English)
;   4. Read SMC version (device 0x10, command 0x01) = 'P' ("P01")
;   5. Read SMC CPU temperature (device 0x10, command 0x09) = 40
;   6. Write EEPROM byte: not acknowledged during the 5 ms write cycle, then read back
;   7. Status register W1C (write-1-to-clear)
;   8. EEPROM MAC address byte 0 (offset 0x40) = 0x00
;   9. EEPROM MAC address byte 1 (offset 0x41) = 0x50
;  10. EEPROM video standard (offset 0x58)
;  11. EEPROM DVD region (offset 0xBC, user section) = 0x01
;  12. EEPROM time zone bias (offset 0x64) = 0x00
;  13. SMC AV pack = 0x01 (HDTV)
;  14. Conexant encoder (0x45) registers read back
;  15. Focus (0x6A) and Xcalibur (0x70) absent: protocol error, no done
;
; SMBus I/O protocol:
;   Port+0x04 (ADDRESS): device address byte (7-bit addr << 1 | R/W bit)
;   Port+0x08 (COMMAND): register/offset byte
;   Port+0x06 (DATA):    data byte (read result or write value)
;   Port+0x02 (CONTROL): write to trigger transaction
;   Port+0x00 (STATUS):  bit 4 = done, W1C
; ===========================================================================

%include "harness.inc"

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

ORG 0x1000

%define SMBUS 0xC000

; Macro: SMBus read byte from device/command, result in AL.
; Clobbers EAX, EDX.
%macro SMBUS_READ 2 ; %1=device_addr_7bit, %2=command_byte
    mov dx, SMBUS + 0x04
    mov al, ((%1) << 1) | 1    ; address byte: addr<<1 | READ bit
    out dx, al
    mov dx, SMBUS + 0x08
    mov al, %2                  ; command/offset
    out dx, al
    mov dx, SMBUS + 0x02
    mov al, 0x0A                ; trigger read-byte protocol
    out dx, al
    ; Read result
    mov dx, SMBUS + 0x06
    in  al, dx
    movzx eax, al
%endmacro

; Macro: SMBus write byte to device/command.
; Clobbers EDX.
%macro SMBUS_WRITE 3 ; %1=device_addr_7bit, %2=command_byte, %3=data_byte
    mov dx, SMBUS + 0x04
    mov al, ((%1) << 1)        ; address byte: addr<<1 | WRITE bit
    out dx, al
    mov dx, SMBUS + 0x08
    mov al, %2                  ; command/offset
    out dx, al
    mov dx, SMBUS + 0x06
    mov al, %3                  ; data to write
    out dx, al
    mov dx, SMBUS + 0x02
    mov al, 0x0A                ; trigger write-byte protocol
    out dx, al
%endmacro

; === 1. EEPROM game region (offset 0x2C) = 0x01 ===
    SMBUS_READ 0x54, 0x2C
    ASSERT_EQ eax, 0x01         ; NTSC-NA region

; === 2. EEPROM serial number first byte (offset 0x34) = '0' = 0x30 ===
    SMBUS_READ 0x54, 0x34
    ASSERT_EQ eax, 0x30         ; ASCII '0'

; === 3. EEPROM language (offset 0x90) = 0x01 (English) ===
    SMBUS_READ 0x54, 0x90
    ASSERT_EQ eax, 0x01

; === 4. SMC version (device 0x10, cmd 0x01): first character of "P01" ===
    SMBUS_READ 0x10, 0x01
    ASSERT_EQ eax, 'P'

; === 5. SMC CPU temperature (device 0x10, cmd 0x09) = 40 ===
    SMBUS_READ 0x10, 0x09
    ASSERT_EQ eax, 40

; === 6. Write EEPROM byte, read it back ===
; Write 0x42 to EEPROM offset 0xF0 (unused, past the user section).  The
; chip's internal write cycle (5 ms, the 24C02 datasheets' maximum) keeps
; it from acknowledging: the first read gets a protocol error (no done),
; acknowledge polling gets the byte back 5 ms (16875 PM ticks) later.
    SMBUS_WRITE 0x54, 0xF0, 0x42
    mov dx, 0x8008
    in  eax, dx
    mov edi, eax
    mov dx, SMBUS
    mov al, 0xFF
    out dx, al
    SMBUS_READ 0x54, 0xF0
    mov dx, SMBUS
    in  al, dx
    movzx ecx, al
    ASSERT_EQ ecx, 0x04         ; no acknowledge
.ack_poll:
    mov dx, SMBUS
    mov al, 0xFF
    out dx, al
    SMBUS_READ 0x54, 0xF0
    mov ebx, eax
    mov dx, SMBUS
    in  al, dx
    test al, 0x04
    jnz .ack_poll
    mov dx, 0x8008
    in  eax, dx
    sub eax, edi
    ASSERT_RANGE eax, 16500, 17500
    ASSERT_EQ ebx, 0x42

; === 7. Status register W1C ===
; After a transaction, status bit 4 (0x10) should be set (done).
; Reading status should return 0x10.
    mov dx, SMBUS
    in  al, dx
    movzx ecx, al
    ASSERT_EQ ecx, 0x10         ; done bit set
; Write 0x10 to clear the done bit.
    mov al, 0x10
    out dx, al
    in  al, dx
    movzx ecx, al
    ASSERT_EQ ecx, 0x00         ; done bit cleared

; === 8. EEPROM MAC address byte 0 (offset 0x40) ===
    SMBUS_READ 0x54, 0x40
    ASSERT_EQ eax, 0x00

; === 9. EEPROM MAC address byte 1 (offset 0x41) ===
    SMBUS_READ 0x54, 0x41
    ASSERT_EQ eax, 0x50

; === 10. EEPROM video standard (offset 0x58) ===
    SMBUS_READ 0x54, 0x58
    ASSERT_EQ eax, 0x00         ; NTSC-M low byte

; === 11. EEPROM DVD region (offset 0xBC) ===
    SMBUS_READ 0x54, 0xBC
    ASSERT_EQ eax, 0x01         ; region 1

; === 12. EEPROM time zone bias (offset 0x64) = 0 ===
    SMBUS_READ 0x54, 0x64
    ASSERT_EQ eax, 0x00

; === 13. SMC AV pack (device 0x10, cmd 0x04) = 0x01 (HDTV) ===
    SMBUS_READ 0x10, 0x04
    ASSERT_EQ eax, 0x01

; === 14. Conexant (0x45): registers read back, zero until written ===
    SMBUS_READ 0x45, 0xA2
    ASSERT_EQ eax, 0x00
    SMBUS_WRITE 0x45, 0xA2, 0x5A
    SMBUS_WRITE 0x45, 0xA4, 0xE5
    SMBUS_READ 0x45, 0xA2
    ASSERT_EQ eax, 0x5A
    SMBUS_READ 0x45, 0xA4
    ASSERT_EQ eax, 0xE5
    mov dx, SMBUS
    in  al, dx
    movzx ecx, al
    ASSERT_EQ ecx, 0x10         ; done, acknowledged
    mov al, 0xFF
    out dx, al

; === 15. Focus (0x6A) and Xcalibur (0x70) are absent: no acknowledge ===
    SMBUS_READ 0x6A, 0x00
    mov dx, SMBUS
    in  al, dx
    movzx ecx, al
    ASSERT_EQ ecx, 0x04         ; protocol error, not done
    mov al, 0xFF
    out dx, al
    SMBUS_WRITE 0x70, 0x00, 0x12
    mov dx, SMBUS
    in  al, dx
    movzx ecx, al
    ASSERT_EQ ecx, 0x04
    mov al, 0xFF
    out dx, al

    PASS
