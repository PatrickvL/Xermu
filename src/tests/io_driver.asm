; ===========================================================================
; io_driver.asm — the HLE kernel's driver interface (--xbox mode), with a
; driver written here (DRIVER_OBJECT: DriverStartIo, DriverDeleteDevice,
; DriverDismountVolume, MajorFunction[]):
;
;   1. IoCreateDevice: the device object (extension after it, StackSize 1).
;   2. IoSynchronousFsdRequest: a read the driver completes at once
;      (IofCompleteRequest); the data and status come back.
;   3. IoSynchronousDeviceIoControlRequest: the driver marks the IRP
;      pending and starts it with IoStartPacket; DriverStartIo completes it
;      and calls IoStartNextPacket; the caller gets the final status and
;      the returned length.
;   4. The device queue: IoStartPacket on a busy device queues the IRP,
;      IoStartNextPacket starts it, and with nothing queued leaves the device
;      idle.
;   5. Layered: an upper dispatch routine sets a completion routine and
;      passes the IRP down (IofCallDriver); the lower one marks it
;      must-complete and completes it; the completion routine runs with the
;      upper device, and the IRP's event and status block are set.
;   6. IoInvalidDeviceRequest completes the IRP with
;      STATUS_INVALID_DEVICE_REQUEST and returns it.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

%define HLE_BASE 0x00080000
%define HLE_STUB(ord) (HLE_BASE + (ord) * 8)
%define IoBuildSynchronousFsdRequest        HLE_STUB(62)
%define IoCreateDevice                      HLE_STUB(65)
%define IoInvalidDeviceRequest              HLE_STUB(74)
%define IoStartNextPacket                   HLE_STUB(81)
%define IoStartPacket                       HLE_STUB(83)
%define IoSynchronousDeviceIoControlRequest HLE_STUB(84)
%define IoSynchronousFsdRequest             HLE_STUB(85)
%define IofCallDriver                       HLE_STUB(86)
%define IofCompleteRequest                  HLE_STUB(87)
%define IoMarkIrpMustComplete               HLE_STUB(359)

; IRP and IO_STACK_LOCATION fields
%define IRP_STATUS   0x10
%define IRP_INFO     0x14
%define IRP_BUFFER   0x2C
%define IRP_CSL      0x58
%define SL_SIZE      0x24
%define SL_CONTROL   0x03
%define SL_P0        0x04
%define SL_P1        0x08
%define SL_P2        0x0C
%define SL_P3        0x10
%define SL_COMPLETION 0x1C
%define SL_CONTEXT   0x20
%define DEV_CURRENT_IRP 0x10
%define DEV_EXTENSION   0x18
%define DEV_STACK_SIZE  0x1E
%define DEV_QUEUE_BUSY  0x2B

; === 1. IoCreateDevice ===
    push device
    push 0                                ; Exclusive
    push 0x22                             ; FILE_DEVICE_UNKNOWN
    push 0                                ; no name
    push 16                               ; extension
    push driver_object
    call IoCreateDevice
    ASSERT_EQ eax, 0
    mov ebx, [device]
    ASSERT_NE ebx, 0
    lea ecx, [ebx + 0x48]
    cmp [ebx + DEV_EXTENSION], ecx
    je .ext_ok
    mov eax, 100
    hlt
.ext_ok:
    movzx eax, byte [ebx + DEV_STACK_SIZE]
    ASSERT_EQ eax, 1

; === 2. a read completed at once ===
    push offset_8
    push 8
    push buffer
    push dword [device]
    push 0x02                             ; IRP_MJ_READ
    call IoSynchronousFsdRequest
    ASSERT_EQ eax, 0
    ASSERT_EQ_MEM buffer, 'READ'
    ASSERT_EQ_MEM buffer + 4, 'DATA'
    ASSERT_EQ_MEM read_length, 8
    ASSERT_EQ_MEM read_offset, 0x1000

; === 3. an IOCTL completed through DriverStartIo ===
    push 0                                ; not internal
    push returned
    push 4
    push out_buf
    push 4
    push in_buf
    push dword [device]
    push 0x00071234                       ; IoControlCode
    call IoSynchronousDeviceIoControlRequest
    ASSERT_EQ eax, 0
    ASSERT_EQ_MEM out_buf, 0xCAFEBABE
    ASSERT_EQ_MEM returned, 4
    ASSERT_EQ_MEM ioctl_code, 0x00071234
    ASSERT_EQ_MEM start_io_calls, 1
    mov ebx, [device]
    movzx eax, byte [ebx + DEV_QUEUE_BUSY]
    ASSERT_EQ eax, 0                      ; idle again
    ASSERT_EQ_MEM ebx + DEV_CURRENT_IRP, 0

; === 4. the device queue ===
    mov dword [start_io_defer], 1         ; DriverStartIo only notes the IRP
    push iosb1
    push event1
    push offset_8
    push 4
    push buffer
    push dword [device]
    push 0x02
    call IoBuildSynchronousFsdRequest
    ASSERT_NE eax, 0
    mov [irp1], eax
    push iosb2
    push event2
    push offset_8
    push 4
    push buffer
    push dword [device]
    push 0x02
    call IoBuildSynchronousFsdRequest
    mov [irp2], eax
    push 0
    push dword [irp1]
    push dword [device]
    call IoStartPacket                    ; idle: started
    ASSERT_EQ_MEM start_io_calls, 2
    mov ebx, [device]
    mov eax, [irp1]
    cmp [ebx + DEV_CURRENT_IRP], eax
    je .cur1
    mov eax, 101
    hlt
.cur1:
    push key_7
    push dword [irp2]
    push dword [device]
    call IoStartPacket                    ; busy: queued
    ASSERT_EQ_MEM start_io_calls, 2
    push dword [device]
    call IoStartNextPacket                ; starts irp2
    ASSERT_EQ_MEM start_io_calls, 3
    mov eax, [irp2]
    cmp [last_started], eax
    je .cur2
    mov eax, 102
    hlt
.cur2:
    push dword [device]
    call IoStartNextPacket                ; nothing queued: idle
    ASSERT_EQ_MEM start_io_calls, 3
    mov ebx, [device]
    ASSERT_EQ_MEM ebx + DEV_CURRENT_IRP, 0
    movzx eax, byte [ebx + DEV_QUEUE_BUSY]
    ASSERT_EQ eax, 0
    mov dword [start_io_defer], 0

; === 5. layered: completion routine ===
    mov ebx, [device]
    mov byte [ebx + DEV_STACK_SIZE], 2    ; two drivers' worth of stack locations
    push iosb3
    push event3
    push offset_8
    push 4
    push buffer
    push ebx
    push 0x05                             ; major 5: the upper dispatch routine
    call IoBuildSynchronousFsdRequest
    mov [irp3], eax
    mov ecx, [device]
    mov edx, eax
    call IofCallDriver                    ; FASTCALL
    ASSERT_EQ eax, 0
    ASSERT_EQ_MEM completion_calls, 1
    ASSERT_EQ_MEM completion_context, 0x55
    mov eax, [device]
    cmp [completion_device], eax          ; the upper driver's device
    je .cdev
    mov eax, 103
    hlt
.cdev:
    ASSERT_EQ_MEM must_complete_count, 1
    ASSERT_EQ_MEM iosb3, 0
    ASSERT_EQ_MEM iosb3 + 4, 4
    ASSERT_EQ_MEM event3 + 4, 1           ; signaled

; === 6. IoInvalidDeviceRequest ===
    mov ebx, [device]
    mov byte [ebx + DEV_STACK_SIZE], 1
    push iosb4
    push event4
    push offset_8
    push 4
    push buffer
    push ebx
    push 0x02
    call IoBuildSynchronousFsdRequest
    mov esi, eax
    mov ecx, [device]
    mov edx, esi
    push esi
    push ecx
    call IoInvalidDeviceRequest
    ASSERT_EQ eax, 0xC0000010
    ASSERT_EQ_MEM iosb4, 0xC0000010
    ASSERT_EQ_MEM event4 + 4, 1

    xor eax, eax                          ; PASS
    hlt

; ---------------------------------------------------------------------------
; NTSTATUS Dispatch(PDEVICE_OBJECT, PIRP) — stdcall
dispatch_read:                            ; IRP_MJ_READ: data at once
    mov edx, [esp + 8]                    ; IRP
    mov ecx, [edx + IRP_CSL]
    mov eax, [ecx + SL_P0]
    mov [read_length], eax                ; Read.Length
    mov eax, [ecx + SL_P2]
    mov [read_offset], eax                ; Read.ByteOffset (low)
    mov eax, [edx + IRP_BUFFER]
    mov dword [eax], 'READ'
    mov dword [eax + 4], 'DATA'
    mov dword [edx + IRP_STATUS], 0
    mov dword [edx + IRP_INFO], 8
    mov ecx, edx
    xor edx, edx
    call IofCompleteRequest
    xor eax, eax
    ret 8

dispatch_ioctl:                           ; IRP_MJ_DEVICE_CONTROL: pending, via StartIo
    mov edx, [esp + 8]
    mov ecx, [edx + IRP_CSL]
    mov eax, [ecx + SL_P3]
    mov [ioctl_code], eax                 ; DeviceIoControl.IoControlCode
    or byte [ecx + SL_CONTROL], 1         ; IoMarkIrpPending
    push 0
    push edx
    push dword [esp + 12]                 ; the device
    call IoStartPacket
    mov eax, 0x103                        ; STATUS_PENDING
    ret 8

dispatch_upper:                           ; major 5: completion routine, then down
    mov edx, [esp + 8]
    mov ecx, [edx + IRP_CSL]
    sub ecx, SL_SIZE                      ; the next (lower) location
    mov byte [ecx], 0x03                  ; its major function: dispatch_lower
    mov dword [ecx + SL_COMPLETION], completion
    mov dword [ecx + SL_CONTEXT], 0x55
    mov byte [ecx + SL_CONTROL], 0xE0     ; on success, error, cancel
    mov ecx, [esp + 4]
    call IofCallDriver                    ; (ECX device, EDX IRP)
    ret 8

dispatch_lower:                           ; major 3: must-complete, completed
    mov edx, [esp + 8]
    push edx
    call IoMarkIrpMustComplete
    movzx eax, al
    mov [must_complete_count], eax
    mov edx, [esp + 8]
    mov dword [edx + IRP_STATUS], 0
    mov dword [edx + IRP_INFO], 4
    mov ecx, edx
    xor edx, edx
    call IofCompleteRequest
    xor eax, eax
    ret 8

; VOID DriverStartIo(PDEVICE_OBJECT, PIRP)
start_io:
    inc dword [start_io_calls]
    mov edx, [esp + 8]
    mov [last_started], edx
    cmp dword [start_io_defer], 0
    jne .done
    mov eax, [edx + IRP_BUFFER]
    mov dword [eax], 0xCAFEBABE
    mov dword [edx + IRP_STATUS], 0
    mov dword [edx + IRP_INFO], 4
    mov ecx, edx
    xor edx, edx
    call IofCompleteRequest
    push dword [esp + 4]
    call IoStartNextPacket
.done:
    ret 8

; NTSTATUS CompletionRoutine(PDEVICE_OBJECT, PIRP, PVOID Context)
completion:
    inc dword [completion_calls]
    mov eax, [esp + 4]
    mov [completion_device], eax
    mov eax, [esp + 12]
    mov [completion_context], eax
    xor eax, eax
    ret 12

; ---------------------------------------------------------------------------
align 4
driver_object:
    dd start_io, 0, 0                     ; DriverStartIo, DriverDeleteDevice, DriverDismountVolume
    dd 0, 0, dispatch_read, dispatch_lower, 0, dispatch_upper, 0, 0   ; MajorFunction[0..7]
    dd 0, 0, 0, 0, 0, 0, dispatch_ioctl, 0                            ; MajorFunction[8..15]
device:              dd 0
offset_8:            dd 0x1000, 0
key_7:               dd 7
buffer:              dd 0, 0
in_buf:              dd 0x11111111
out_buf:             dd 0
returned:            dd 0
read_length:         dd 0
read_offset:         dd 0
ioctl_code:          dd 0
start_io_calls:      dd 0
start_io_defer:      dd 0
last_started:        dd 0
irp1:                dd 0
irp2:                dd 0
irp3:                dd 0
completion_calls:    dd 0
completion_device:   dd 0
completion_context:  dd 0
must_complete_count: dd 0
iosb1: dd 0, 0
iosb2: dd 0, 0
iosb3: dd 0x5A5A5A5A, 0
iosb4: dd 0x5A5A5A5A, 0
; KEVENTs: {Type (synchronization), Absolute, Size, Inserted; SignalState; WaitListHead}
event1: dd 0x00040001, 0, 0, 0
event2: dd 0x00040001, 0, 0, 0
event3: dd 0x00040001, 0, 0, 0
event4: dd 0x00040001, 0, 0, 0
