; ===========================================================================
; privileged.asm — Privileged instruction emulation tests.
;
; Tests:  CLI/STI    — interrupt flag toggling
;         CPUID      — vendor string and feature flags
;         RDTSC      — timestamp counter (monotonic, non-zero)
;         RDMSR/WRMSR— MSR read/write (SYSENTER CS/ESP/EIP)
;         LGDT/LIDT  — descriptor table base/limit loading
;         SYSENTER/SYSEXIT — fast ring transition via MSRs
;
; Convention:  EAX=0 + HLT = pass.  EAX=N + HLT = assertion N failed.
; ===========================================================================

%include "harness.inc"
[ORG 0x1000]

; ========================= CLI / STI =======================================
; These toggle ctx->virtual_if. We can't directly read virtual_if from guest
; code, but we can verify they don't crash and execution continues.
    cli                                      ; should not crash
    sti                                      ; should not crash
    ; If we get here, both were handled. Mark as assertion 1 by checking EAX=0.
    ASSERT_EQ eax, 0                         ; 1 — CLI/STI didn't crash

; ========================= CPUID ==========================================
; Leaf 0: vendor string "GenuineIntel"
    mov  eax, 0
    cpuid
    ; EBX = "Genu" = 0x756E6547
    ASSERT_EQ ebx, 0x756E6547               ; 2 — CPUID leaf 0 EBX
    ; EDX = "ineI" = 0x49656E69
    ASSERT_EQ edx, 0x49656E69               ; 3 — CPUID leaf 0 EDX
    ; ECX = "ntel" = 0x6C65746E
    ASSERT_EQ ecx, 0x6C65746E               ; 4 — CPUID leaf 0 ECX
    ; EAX = max standard leaf >= 1
    ASSERT_NE eax, 0                         ; 5 — CPUID leaf 0 EAX non-zero
    mov  eax, 0

; Leaf 1: processor info — Family 6, Model 8 (Pentium III Coppermine)
    mov  eax, 1
    cpuid
    ; EAX: family=6 model=8 stepping=0Ah → signature 0x68A (an Xbox's)
    mov  ebx, eax
    and  ebx, 0xFFF                          ; mask family/model/stepping
    ASSERT_EQ ebx, 0x68A                     ; 6 — CPUID leaf 1 signature

    ; EDX bit 0 (FPU), bit 23 (MMX), bit 25 (SSE) should all be set
    mov  ebx, edx
    and  ebx, 0x02800001                     ; FPU + MMX + SSE bits
    ASSERT_EQ ebx, 0x02800001               ; 7 — CPUID leaf 1 feature flags
    mov  eax, 0

; ========================= RDTSC ==========================================
; RDTSC returns 64-bit TSC in EDX:EAX. Should be non-zero.
    rdtsc
    ; At least one of EAX or EDX should be non-zero
    mov  ecx, eax
    or   ecx, edx
    ASSERT_NE ecx, 0                         ; 8 — RDTSC non-zero

    ; Two consecutive RDTSC — second should be >= first
    rdtsc
    mov  ebx, eax                            ; save first low
    mov  esi, edx                            ; save first high
    rdtsc
    ; Compare: (edx:eax) >= (esi:ebx)
    ; If edx > esi, definitely >=
    ; If edx == esi, eax >= ebx
    cmp  edx, esi
    ja   .rdtsc_ok
    jb   .rdtsc_fail
    cmp  eax, ebx
    jae  .rdtsc_ok
.rdtsc_fail:
    mov  eax, 9
    hlt
.rdtsc_ok:
    mov  eax, 0
    ; Assertion 9 passed (RDTSC monotonic)
    ASSERT_EQ eax, 0                         ; 9 (placeholder — we already verified)

; ========================= LGDT / LIDT ====================================
; Set up a fake GDT/IDT descriptor in memory and load it.
; Format: [limit:16] [base:32] = 6 bytes.

    ; LGDT test: set GDT base=0x10000, limit=0x1FF
    mov  word  [0x3100], 0x01FF              ; limit
    mov  dword [0x3102], 0x00010000          ; base
    lgdt [0x3100]
    ; Can't directly verify ctx fields from guest, but it shouldn't crash.
    ASSERT_EQ eax, 0                         ; 10 — LGDT didn't crash

    ; LIDT test: set IDT base=0x20000, limit=0x7FF
    mov  word  [0x3108], 0x07FF              ; limit
    mov  dword [0x310A], 0x00020000          ; base
    lidt [0x3108]
    ASSERT_EQ eax, 0                         ; 11 — LIDT didn't crash

; ========================= MOV CRn ========================================
; MOV CR0, EAX / MOV EAX, CR0 — read/write control registers.
; We write a value to CR0 then read it back.

    ; Read current CR0 into EAX
    mov  eax, cr0
    mov  ebx, eax                            ; save original CR0

    ; Write a known value to CR0 (keep PE, ET bits set to avoid issues)
    ; Just write back what we read — verifies the round-trip works.
    mov  cr0, eax

    ; Read back and verify it matches
    mov  ecx, cr0
    ASSERT_EQ ecx, ebx                      ; 12 — CR0 round-trip

    ; Test CR3 (page directory base) — write and read back
    mov  eax, 0x00100000                     ; fake page dir at 1MB
    mov  cr3, eax
    mov  ecx, cr3
    ASSERT_EQ ecx, 0x00100000               ; 13 — CR3 round-trip

    ; Test CR4
    mov  eax, 0x00000200                     ; OSFXSR bit
    mov  cr4, eax
    mov  ecx, cr4
    ASSERT_EQ ecx, 0x00000200               ; 14 — CR4 round-trip
    mov  eax, 0

; ========================= INVLPG =========================================
    invlpg [0x1000]                          ; should not crash
    ASSERT_EQ eax, 0                         ; 15 — INVLPG didn't crash

; ========================= WBINVD =========================================
    wbinvd                                   ; should not crash
    ASSERT_EQ eax, 0                         ; 16 — WBINVD didn't crash

; ========================= IRETD ==========================================
; Build a fake interrupt frame on the stack: push EFLAGS, CS, EIP of .iret_ok
; then execute IRET which should pop them and jump to .iret_ok.

    pushfd                                   ; save current EFLAGS
    pop  ebx                                 ; EBX = current EFLAGS

    push dword ebx                           ; push EFLAGS
    push dword 0x0008                        ; push CS (flat, value doesn't matter)
    push dword .iret_ok                      ; push return EIP
    iretd                                    ; should pop EIP=.iret_ok, CS=8, EFLAGS=ebx
    ; If IRETD fails, we'll fall through here:
    mov  eax, 17
    hlt

.iret_ok:
    ASSERT_EQ eax, 0                         ; 17 — IRETD jumped correctly

; ========================= SYSENTER MSRs ==================================
; WRMSR/RDMSR for SYSENTER_CS (0x174), SYSENTER_ESP (0x175), SYSENTER_EIP (0x176).

    ; Write SYSENTER_CS = 0x0008
    mov  ecx, 0x174
    xor  edx, edx
    mov  eax, 0x0008
    wrmsr
    ; Read back SYSENTER_CS
    xor  eax, eax
    rdmsr
    ASSERT_EQ eax, 0x0008                    ; 18 — SYSENTER_CS round-trip

    ; Write SYSENTER_ESP = 0x80000
    mov  ecx, 0x175
    xor  edx, edx
    mov  eax, 0x00080000
    wrmsr
    xor  eax, eax
    rdmsr
    ASSERT_EQ eax, 0x00080000               ; 19 — SYSENTER_ESP round-trip

    ; Write SYSENTER_EIP = .sysenter_handler
    mov  ecx, 0x176
    xor  edx, edx
    mov  eax, .sysenter_handler
    wrmsr
    xor  eax, eax
    rdmsr
    ASSERT_EQ eax, .sysenter_handler         ; 20 — SYSENTER_EIP round-trip

; ========================= SYSENTER / SYSEXIT ==============================
; Set up SYSENTER MSRs, execute SYSENTER, then SYSEXIT back.

    ; SYSENTER_CS = 0x0008 (already set above)
    ; SYSENTER_ESP = 0x70000 (separate stack for kernel entry)
    mov  ecx, 0x175
    xor  edx, edx
    mov  eax, 0x00070000
    wrmsr

    ; SYSENTER_EIP = .sysenter_handler
    mov  ecx, 0x176
    xor  edx, edx
    mov  eax, .sysenter_handler
    wrmsr

    ; Save current ESP and a return address for SYSEXIT.
    mov  ebp, esp                            ; save original ESP
    mov  edx, .sysexit_return                ; SYSEXIT target EIP → EDX
    mov  ecx, ebp                            ; SYSEXIT target ESP → ECX
    sysenter                                 ; → .sysenter_handler
    ; Should not reach here.
    mov  eax, 21
    hlt

.sysenter_handler:
    ; SYSENTER arrived here. ESP = SYSENTER_ESP (0x70000).
    ; Verify ESP changed.
    cmp  esp, 0x00070000
    je   .sysenter_esp_ok
    mov  eax, 21
    hlt
.sysenter_esp_ok:
    ; SYSEXIT: EIP = EDX (.sysexit_return), ESP = ECX (original ESP)
    sysexit
    ; Should not reach here.
    mov  eax, 22
    hlt

.sysexit_return:
    ; Verify ESP was restored by SYSEXIT.
    cmp  esp, ebp
    je   .sysexit_esp_ok
    mov  eax, 22
    hlt
.sysexit_esp_ok:
    ; Both SYSENTER and SYSEXIT worked.
    %assign __test_num __test_num + 2        ; consumed assertions 21 + 22 inline
    xor  eax, eax

; ========================= CR0.TS / CLTS ===================================
; Lazy-FPU kernels (nboxkrnl) set TS on every switch and clear it with CLTS or
; a MOV CR0.  TS must read back, and CLTS must clear only TS.
    mov  eax, cr0
    mov  ebx, eax
    or   eax, 0x00000008
    mov  cr0, eax                            ; TS=1 (no translation reset)
    mov  ecx, cr0
    and  ecx, 0x00000008
    ASSERT_EQ ecx, 0x00000008               ; 23 — TS reads back set
    clts
    mov  ecx, cr0
    ASSERT_EQ ecx, ebx                      ; 24 — CLTS cleared only TS
    xor  eax, eax

; ========================= CPUID leaf 2 / CR0.ET ===========================
; Leaf 2 as an Xbox's (Emusyne hardware research, raddad772: sy_cpuid); CR0.ET
; reads 1 after a write that clears it (hardwired on the P6 family).
    mov  eax, 2
    cpuid
    ASSERT_EQ eax, 0x03020101               ; 25 — leaf 2 EAX
    ASSERT_EQ edx, 0x0C040841               ; 26 — leaf 2 EDX
    mov  eax, cr0
    mov  ebx, eax
    and  eax, ~0x10
    mov  cr0, eax
    mov  ecx, cr0
    and  ecx, 0x10
    ASSERT_EQ ecx, 0x10                     ; 27 — CR0.ET stays set
    xor  eax, eax

; ========================= ALL PASSED =====================================
    PASS
