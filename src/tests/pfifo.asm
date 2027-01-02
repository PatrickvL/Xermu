; ===========================================================================
; pfifo.asm — NV2A PFIFO DMA pusher command parsing tests (--xbox mode).
;
; Writes NV2A push buffer commands into guest RAM at a known address,
; programs the DMA pusher, spins until drained, and verifies command
; parsing stats via emulator extension registers.
;
; Tests:
;   1.  Single INCREASING method (1 data dword) — 1 method dispatched
;   2.  INCREASING method with count=3 — 3 methods dispatched
;   3.  NON_INCREASING method with count=2 — 2 methods dispatched
;   4.  NOP (all-zero dword) skipped correctly
;   5.  JUMP command redirects GET
;   6.  Total dwords consumed is correct
;   7.  Total methods dispatched is correct
;   8.  CALL/RETURN: subroutine dispatches method, GET resumes after CALL
;   9.  CALL count incremented
;  10.  Cumulative methods correct after CALL/RETURN
;  11.  Software method: Kelvin NO_OPERATION with a parameter raises the
;       PGRAPH ERROR interrupt (TRAPPED_ADDR/DATA_LOW, NSOURCE, PMC bit 12)
;       and stalls the pusher right behind it, until the interrupt is
;       cleared and PGRAPH FIFO access is on; then the run resumes.
;  15.  Flip counters (SET_FLIP_READ/WRITE/MODULO, FLIP_INCREMENT_WRITE) in
;       NV_PGRAPH_SURFACE; FLIP_STALL waits while READ_3D == WRITE_3D until
;       INCREMENT advances READ_3D.
; ===========================================================================

%include "harness.inc"

ORG 0x1000

NV2A equ 0xFD000000

; PFIFO DMA pusher registers
CACHE1_PUSH0      equ NV2A + 0x003200
CACHE1_DMA_PUSH   equ NV2A + 0x003220
CACHE1_DMA_PUT    equ NV2A + 0x003240
CACHE1_DMA_GET    equ NV2A + 0x003244

PMC_INTR_0        equ NV2A + 0x000100
PGRAPH_INTR       equ NV2A + 0x400100
PGRAPH_NSOURCE    equ NV2A + 0x400108
PGRAPH_INTR_EN    equ NV2A + 0x400140
PGRAPH_CTX_CONTROL equ NV2A + 0x400144
PGRAPH_CTX_USER   equ NV2A + 0x400148
PGRAPH_TRAP_ADDR  equ NV2A + 0x400704
PGRAPH_TRAP_DATA  equ NV2A + 0x400708
PGRAPH_SURFACE    equ NV2A + 0x400710
PGRAPH_INCREMENT  equ NV2A + 0x40071C
PGRAPH_FIFO       equ NV2A + 0x400720

; Emulator extension: PFIFO stats
FIFO_METHODS      equ NV2A + 0x003F00
FIFO_DWORDS       equ NV2A + 0x003F04
FIFO_JUMPS        equ NV2A + 0x003F08
FIFO_CALLS        equ NV2A + 0x003F0C

; Push buffer lives at PA 0x60000 (safe area, well within RAM).
PB_BASE equ 0x00060000

; ---------------------------------------------------------------------------
; Helper: Build an NV2A push buffer command header.
;   bits 31-29 = 000: INCREASING, 010: NON_INCREASING, 001: (old) JUMP
;   method is in bytes (e.g. 0x100), subchannel 0-7, count 1-2047.
; ---------------------------------------------------------------------------
%define PB_HDR_INC(method, subchan, count)  ((count) << 18) | ((subchan) << 13) | (method)
%define PB_HDR_NI(method, subchan, count)   0x40000000 | ((count) << 18) | ((subchan) << 13) | (method)
%define PB_JUMP(addr)                       (0x20000000 | (addr))
%define PB_CALL(addr)                       ((addr) | 2)
%define PB_RETURN                           0x00020000

; ===========================================================================
; Write push buffer commands into RAM at PB_BASE.
; ===========================================================================

    ; --- Command 0: INCREASING method 0x108 (nothing handles it), subchannel 0, count=1 ---
    ; Header (1 dword) + data (1 dword) = 2 dwords total
    mov dword [PB_BASE +  0], PB_HDR_INC(0x108, 0, 1)
    mov dword [PB_BASE +  4], 0xDEADBEEF       ; data for method 0x108

    ; --- Command 1: INCREASING method 0x200, subchannel 1, count=3 ---
    ; Header (1 dword) + data (3 dwords) = 4 dwords total
    mov dword [PB_BASE +  8], PB_HDR_INC(0x200, 1, 3)
    mov dword [PB_BASE + 12], 0x11111111       ; data for method 0x200
    mov dword [PB_BASE + 16], 0x22222222       ; data for method 0x204
    mov dword [PB_BASE + 20], 0x33333333       ; data for method 0x208

    ; --- Command 2: NON_INCREASING method 0x400, subchannel 2, count=2 ---
    ; Header (1 dword) + data (2 dwords) = 3 dwords total
    mov dword [PB_BASE + 24], PB_HDR_NI(0x400, 2, 2)
    mov dword [PB_BASE + 28], 0xAAAAAAAA       ; data for method 0x400 (1st)
    mov dword [PB_BASE + 32], 0xBBBBBBBB       ; data for method 0x400 (2nd)

    ; --- Command 3: NOP (zero dword, should be skipped) ---
    mov dword [PB_BASE + 36], 0x00000000

    ; Total so far: 10 dwords at PB_BASE+0 .. PB_BASE+36
    ; Methods dispatched: 1 + 3 + 2 = 6
    ; Total dwords consumed: 10 (4 headers + 6 data)

    ; -----------------------------------------------------------------------
    ; Program the DMA pusher.
    ; -----------------------------------------------------------------------
    ; PUT = PB_BASE + 40 (10 dwords * 4 bytes = 40)
    ; PGRAPH holds channel 0, as a driver's context load leaves it
    ; (CTX_USER CHID 0; CTX_CONTROL DEVICE_ENABLED | CHID_VALID): else
    ; the first method raises CONTEXT_SWITCH.
    mov dword [PGRAPH_CTX_USER], 0
    mov dword [PGRAPH_CTX_CONTROL], 0x10010000
    mov dword [CACHE1_DMA_PUT], PB_BASE + 40
    mov dword [CACHE1_DMA_GET], PB_BASE
    mov dword [CACHE1_DMA_PUSH], 1      ; enable DMA pusher
    mov dword [CACHE1_PUSH0], 1          ; enable CACHE1

    ; Spin until GET == PUT.
    mov ecx, 400000
.spin1:
    mov eax, [CACHE1_DMA_GET]
    cmp eax, PB_BASE + 40
    je .done1
    dec ecx
    jnz .spin1
    mov eax, 0xFF
    hlt
.done1:

    ; === 1. Methods dispatched = 6 (1 + 3 + 2) ===
    mov eax, [FIFO_METHODS]
    ASSERT_EQ eax, 6

    ; === 2. Dwords consumed = 10 (4 headers/NOPs + 6 data) ===
    mov eax, [FIFO_DWORDS]
    ASSERT_EQ eax, 10

    ; -----------------------------------------------------------------------
    ; Phase 2: Test JUMP command.
    ; Write commands at PB_BASE+0x100 with a JUMP in the middle.
    ; -----------------------------------------------------------------------

    ; Write a JUMP at PB_BASE+0x100 that jumps to PB_BASE+0x200.
    mov dword [PB_BASE + 0x100], PB_JUMP(PB_BASE + 0x200)

    ; At PB_BASE+0x200: one INCREASING method, count=1.
    mov dword [PB_BASE + 0x200], PB_HDR_INC(0x300, 0, 1)
    mov dword [PB_BASE + 0x204], 0x42424242

    ; Disable pusher before reprogramming GET/PUT to avoid a race where
    ; the thread processes from the old GET through uninitialised memory.
    mov dword [CACHE1_DMA_PUSH], 0

    ; Program pusher: GET = PB_BASE+0x100, PUT = PB_BASE+0x208.
    ; The JUMP at 0x100 redirects to 0x200, then 2 dwords (hdr+data) at 0x200.
    mov dword [CACHE1_DMA_GET], PB_BASE + 0x100
    mov dword [CACHE1_DMA_PUT], PB_BASE + 0x208

    ; Re-enable pusher — thread drains from the correct GET.
    mov dword [CACHE1_DMA_PUSH], 1

    ; Spin until GET == PUT.
    mov ecx, 400000
.spin2:
    mov eax, [CACHE1_DMA_GET]
    cmp eax, PB_BASE + 0x208
    je .done2
    dec ecx
    jnz .spin2
    mov eax, 0xFE
    hlt
.done2:

    ; === 3. JUMP count incremented ===
    mov eax, [FIFO_JUMPS]
    ASSERT_EQ eax, 1

    ; === 4. Cumulative methods = 6 + 1 = 7 ===
    mov eax, [FIFO_METHODS]
    ASSERT_EQ eax, 7

    ; === 5. Cumulative dwords consumed = 10 + 3 = 13 (1 JUMP hdr + 1 method hdr + 1 data) ===
    mov eax, [FIFO_DWORDS]
    ASSERT_EQ eax, 13

    ; -----------------------------------------------------------------------
    ; Phase 3: Test CALL/RETURN (single-level subroutine).
    ;
    ; Layout:
    ;   PB_BASE+0x300: CALL (PB_BASE+0x400)   — calls subroutine
    ;   PB_BASE+0x304: INC method 0x500, count=1, data 0x77777777  — after return
    ;   PB_BASE+0x30C: <end of main stream>
    ;
    ;   PB_BASE+0x400: INC method 0x600, count=1, data 0x88888888  — subroutine body
    ;   PB_BASE+0x408: RETURN
    ;   PB_BASE+0x40C: <never reached>
    ; -----------------------------------------------------------------------

    ; Main stream
    mov dword [PB_BASE + 0x300], PB_CALL(PB_BASE + 0x400)
    mov dword [PB_BASE + 0x304], PB_HDR_INC(0x500, 0, 1)
    mov dword [PB_BASE + 0x308], 0x77777777

    ; Subroutine at PB_BASE+0x400
    mov dword [PB_BASE + 0x400], PB_HDR_INC(0x600, 0, 1)
    mov dword [PB_BASE + 0x404], 0x88888888
    mov dword [PB_BASE + 0x408], PB_RETURN

    ; Disable pusher before reprogramming (same race avoidance as Phase 2).
    mov dword [CACHE1_DMA_PUSH], 0

    ; Program pusher: GET = 0x300, PUT = 0x30C
    mov dword [CACHE1_DMA_GET], PB_BASE + 0x300
    mov dword [CACHE1_DMA_PUT], PB_BASE + 0x30C

    ; Re-enable pusher.
    mov dword [CACHE1_DMA_PUSH], 1

    ; Spin until GET == PUT (PUT = 0x30C, after the post-return method)
    mov ecx, 400000
.spin3:
    mov eax, [CACHE1_DMA_GET]
    cmp eax, PB_BASE + 0x30C
    je .done3
    dec ecx
    jnz .spin3
    mov eax, 0xFD
    hlt
.done3:

    ; === 6. CALL count incremented ===
    mov eax, [FIFO_CALLS]
    ASSERT_EQ eax, 1

    ; === 7. Cumulative methods = 7 + 2 = 9 (subroutine method + post-return method) ===
    mov eax, [FIFO_METHODS]
    ASSERT_EQ eax, 9

    ; === 8. Cumulative dwords = 13 + 6 = 19 ===
    ; Phase 3: CALL hdr(1) + subr hdr(1) + subr data(1) + RETURN(1) + main hdr(1) + main data(1) = 6
    mov eax, [FIFO_DWORDS]
    ASSERT_EQ eax, 19


    ; -----------------------------------------------------------------------
    ; Phase 4: software method trap.
    ;   +0x500: INC 0x100 count 2: NO_OPERATION(5), NOTIFY(0)
    ;   +0x50C: INC 0x108 count 1
    ;   +0x514: <end>
    ; -----------------------------------------------------------------------
    mov dword [PB_BASE + 0x500], PB_HDR_INC(0x100, 0, 2)
    mov dword [PB_BASE + 0x504], 5
    mov dword [PB_BASE + 0x508], 0
    mov dword [PB_BASE + 0x50C], PB_HDR_INC(0x108, 0, 1)
    mov dword [PB_BASE + 0x510], 1

    mov dword [PGRAPH_INTR_EN], 0x00100000   ; ERROR enabled (PMC_INTR_0 shows it)
    mov dword [CACHE1_DMA_PUSH], 0
    mov dword [CACHE1_DMA_GET], PB_BASE + 0x500
    mov dword [CACHE1_DMA_PUT], PB_BASE + 0x514
    mov dword [CACHE1_DMA_PUSH], 1

    ; Spin until GET stops behind the NO_OPERATION's parameter.
    mov ecx, 400000
.spin4:
    mov eax, [CACHE1_DMA_GET]
    cmp eax, PB_BASE + 0x508
    je .done4
    dec ecx
    jnz .spin4
    mov eax, 0xFC
    hlt
.done4:
    ; === 11. The trap ===
    mov eax, [PGRAPH_INTR]
    and eax, 0x00100000
    ASSERT_EQ eax, 0x00100000
    mov eax, [PMC_INTR_0]
    and eax, 0x00001000
    ASSERT_EQ eax, 0x00001000
    mov eax, [PGRAPH_TRAP_ADDR]
    and eax, 0x0007FFFC                 ; method | subchannel
    ASSERT_EQ eax, 0x00000100
    mov eax, [PGRAPH_TRAP_DATA]
    ASSERT_EQ eax, 5
    mov eax, [PGRAPH_NSOURCE]
    ASSERT_EQ eax, 1

    ; === 12. Stalled while the interrupt is pending ... ===
    mov ecx, 20000
.stall1:
    dec ecx
    jnz .stall1
    mov eax, [CACHE1_DMA_GET]
    ASSERT_EQ eax, PB_BASE + 0x508

    ; === 13. ... and while FIFO access is off ===
    mov dword [PGRAPH_FIFO], 0
    mov dword [PGRAPH_INTR], 0x00100000 ; acknowledge (write 1 to clear)
    mov eax, [PMC_INTR_0]
    and eax, 0x00001000
    ASSERT_EQ eax, 0
    mov ecx, 20000
.stall2:
    dec ecx
    jnz .stall2
    mov eax, [CACHE1_DMA_GET]
    ASSERT_EQ eax, PB_BASE + 0x508

    ; === 14. FIFO access back on: the run resumes and the pusher drains ===
    mov dword [PGRAPH_FIFO], 1
    mov ecx, 400000
.spin5:
    mov eax, [CACHE1_DMA_GET]
    cmp eax, PB_BASE + 0x514
    je .done5
    dec ecx
    jnz .spin5
    mov eax, 0xFB
    hlt
.done5:
    ; Methods: 9 + NO_OPERATION + NOTIFY + 0x108 = 12
    mov eax, [FIFO_METHODS]
    ASSERT_EQ eax, 12
    mov eax, [PGRAPH_INTR]
    and eax, 0x00100000
    ASSERT_EQ eax, 0                    ; no second trap


    ; -----------------------------------------------------------------------
    ; Phase 5: flip counters and FLIP_STALL.
    ;   +0x600: INC 0x120 count 4: FLIP_READ 1, FLIP_WRITE 1, FLIP_MODULO 2,
    ;           FLIP_INCREMENT_WRITE  -> READ 1, WRITE 0, MODULO 2
    ;   +0x614: INC 0x12C count 1: FLIP_INCREMENT_WRITE -> WRITE 1
    ;   +0x61C: INC 0x130 count 1: FLIP_STALL (READ == WRITE: waits)
    ;   +0x624: <end>
    ; -----------------------------------------------------------------------
    mov dword [PB_BASE + 0x600], PB_HDR_INC(0x120, 0, 4)
    mov dword [PB_BASE + 0x604], 1
    mov dword [PB_BASE + 0x608], 1
    mov dword [PB_BASE + 0x60C], 2
    mov dword [PB_BASE + 0x610], 0
    mov dword [PB_BASE + 0x614], PB_HDR_INC(0x12C, 0, 1)
    mov dword [PB_BASE + 0x618], 0
    mov dword [PB_BASE + 0x61C], PB_HDR_INC(0x130, 0, 1)
    mov dword [PB_BASE + 0x620], 0

    mov dword [CACHE1_DMA_PUSH], 0
    mov dword [CACHE1_DMA_GET], PB_BASE + 0x600
    mov dword [CACHE1_DMA_PUT], PB_BASE + 0x624
    mov dword [CACHE1_DMA_PUSH], 1

    ; Spin until GET stops in front of FLIP_STALL's parameter.
    mov ecx, 400000
.spin6:
    mov eax, [CACHE1_DMA_GET]
    cmp eax, PB_BASE + 0x620
    je .done6
    dec ecx
    jnz .spin6
    mov eax, 0xFA
    hlt
.done6:
    ; === 15. READ 1, WRITE 1, MODULO 2; stalled ===
    ; (The counters' hardware positions: MODULO_3D 30:28, READ_3D 26:24,
    ; WRITE_3D 22:20 — nxdk_low_level_nv2a_tests #23, the flip stall suite's
    ; console run.)
    mov eax, [PGRAPH_SURFACE]
    and eax, 0x77700000
    ASSERT_EQ eax, 0x21100000
    mov ecx, 20000
.stall3:
    dec ecx
    jnz .stall3
    mov eax, [CACHE1_DMA_GET]
    ASSERT_EQ eax, PB_BASE + 0x620

    ; The vblank handler advances READ_3D (1 + 1 mod 2 = 0): the stall ends.
    mov dword [PGRAPH_INCREMENT], 2
    mov ecx, 400000
.spin7:
    mov eax, [CACHE1_DMA_GET]
    cmp eax, PB_BASE + 0x624
    je .done7
    dec ecx
    jnz .spin7
    mov eax, 0xF9
    hlt
.done7:
    mov eax, [PGRAPH_SURFACE]
    and eax, 0x77700000
    ASSERT_EQ eax, 0x20100000

    PASS
