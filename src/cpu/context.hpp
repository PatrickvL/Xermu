#pragma once
#include <cstdint>
#include <cstddef>
#include "mmio.hpp"

struct CpuStats;

// ---------------------------------------------------------------------------
// Software TLB for VA→PA translation when paging (CR0.PG) is enabled.
// Direct-mapped, indexed by VPN & MASK. Separate read/write arrays so that
// write permission is checked only on stores.  JIT code reads it directly
// (emit_tlb_lookup_r14), so the layout matters.
// ---------------------------------------------------------------------------
struct SoftTlb {
    // 65536 entries: the JIT code's flag-free lookup takes the index with a
    // MOVZX of 16 bits (emit_tlb_lookup_r14).  1 MB in all; a full flush
    // (CR3 load) is rare under the Xbox kernels.
    static constexpr int BITS = 16;
    static constexpr int SIZE = 1 << BITS;
    static constexpr uint32_t INVALID_TAG = 0xFFFFFFFF;

    struct Entry {
        uint32_t tag;       // VPN (VA >> 12), INVALID_TAG = empty
        uint32_t pa_delta;  // PA - VA of the page (mod 2^32): PA = VA + pa_delta,
                            // one ADD in the JIT code
    };

    Entry read_tlb[SIZE];
    Entry write_tlb[SIZE];
    // Index mask: SIZE - 1, or that of a smaller TLB (set_entries, for the
    // tests that check guest time does not depend on the TLB size).  Traces
    // bake it in: set it before any are built.
    uint32_t mask = SIZE - 1;
    // Hits counted by JIT code built with XERMU_CPU_STATS on (cpu_stats.hpp):
    // [0] reads, [1] writes; [2], [3] those with the guest flags live
    // across the lookup (parked, or kept by the flag-free lookup).
    uint64_t hits[4] = {};
    // Flushes (cpu_stats.hpp); counted always, they are rare.
    uint64_t flushes = 0, va_flushes = 0;

    void flush() {
        ++flushes;
        for (auto& e : read_tlb)  e.tag = INVALID_TAG;
        for (auto& e : write_tlb) e.tag = INVALID_TAG;
    }
    void flush_va(uint32_t va) {
        ++va_flushes;
        uint32_t vpn = va >> 12;
        uint32_t idx = vpn & mask;
        if (read_tlb[idx].tag == vpn)  read_tlb[idx].tag = INVALID_TAG;
        if (write_tlb[idx].tag == vpn) write_tlb[idx].tag = INVALID_TAG;
    }
    // The PA of `va` if `e` (its entry) maps it.
    static bool lookup(const Entry& e, uint32_t va, uint32_t& pa) {
        if (e.tag != (va >> 12)) return false;
        pa = va + e.pa_delta;
        return true;
    }
    // A walk's result for `va` (pa = its PA): into the write TLB too for a
    // write walk (the dirty bit is then set), always into the read TLB.
    void fill(uint32_t va, uint32_t pa, bool is_write) {
        const uint32_t vpn = va >> 12, idx = vpn & mask;
        const Entry e = { vpn, (pa & ~0xFFFu) - (va & ~0xFFFu) };
        read_tlb[idx] = e;
        if (is_write) write_tlb[idx] = e;
    }
    // Use only the first `n` entries (a power of two, 1..SIZE).
    void set_entries(uint32_t n) {
        mask = (n >= 1 && n <= uint32_t(SIZE) && (n & (n - 1)) == 0) ? n - 1 : SIZE - 1;
        flush();
    }
};

// Why a trace stopped: written by JIT code (as a dword) into
// ctx->stop_reason, read by the run loop.
enum class StopReason : uint32_t {
    none           = 0,  // normal trace exit
    privileged     = 1,  // a privileged instruction (HLT/IN/OUT/...) for the run loop
    page_fault     = 2,  // VA->PA translation failed; CR2 set, run loop delivers #PF
    divide_error   = 3,  // DIV/IDIV #DE caught by the fault handler
    invalid_opcode = 4,  // #UD: untranslatable, or rejected by the host CPU
    device_not_available = 5,  // #NM: an x87/MMX/SSE instruction with CR0.TS set
    gpu_flush      = 6,  // a store into a RAM-watched page while GPU work is pending: the run
                         // loop runs Executor::gpu_flush, then the store again (fault handler)
    protection     = 7,  // #GP/#NP/#SS from a helper (IRET to CPL 3): GuestContext::fault_code
};

// Host reserved registers during trace execution:

// IA32 MSR indices used by RDMSR/WRMSR emulation.
inline constexpr uint32_t MSR_TSC              = 0x10;
// EBL_CR_POWERON: bits 25:22 and 27 give the core/bus ratio (the Pentium III
// power-on configuration; nxdk's QueryPerformanceFrequency decodes it).
inline constexpr uint32_t MSR_EBL_CR_POWERON   = 0x2A;
// P6 performance monitoring: two 40-bit counters and their event selects.
inline constexpr uint32_t MSR_PERFCTR0         = 0xC1;
inline constexpr uint32_t MSR_PERFCTR1         = 0xC2;
inline constexpr uint32_t MSR_PERFEVTSEL0      = 0x186;
inline constexpr uint32_t MSR_PERFEVTSEL1      = 0x187;
inline constexpr uint32_t MSR_SYSENTER_CS      = 0x174;
inline constexpr uint32_t MSR_SYSENTER_ESP     = 0x175;
inline constexpr uint32_t MSR_SYSENTER_EIP     = 0x176;
inline constexpr uint32_t MSR_MTRR_PHYSBASE0   = 0x200;
inline constexpr uint32_t MSR_MTRR_PHYSMASK0   = 0x201;
inline constexpr uint32_t MSR_MTRR_FIX64K      = 0x250;
inline constexpr uint32_t MSR_MTRR_FIX16K_80000 = 0x258;
inline constexpr uint32_t MSR_MTRR_FIX16K_A0000 = 0x259;
inline constexpr uint32_t MSR_MTRR_FIX4K_BASE  = 0x268;
inline constexpr uint32_t MSR_MTRR_FIX4K_END   = 0x26F;
inline constexpr uint32_t MSR_MTRRCAP          = 0xFE;    // IA32_MTRRCAP (SDM Vol. 4)
inline constexpr uint32_t MSR_MTRR_DEF_TYPE    = 0x2FF;   // IA32_MTRR_DEF_TYPE
inline constexpr uint32_t MSR_PAT              = 0x277;   // IA32_PAT (CPUID.1:EDX bit 16)

// The P6 family MSRs not modelled above (SDM Vol. 4, table "MSRs in the P6
// Family Processors"): they read 0 and ignore writes.  Every other address the
// Pentium III does not implement raises #GP(0) on RDMSR and WRMSR, as do the
// MCA registers that table marks "not implemented" (MCi_MISC, MC4_ADDR).
constexpr bool p6_unmodelled_msr(uint32_t msr) {
    switch (msr) {
    case 0x00: case 0x01:                    // P5_MC_ADDR, P5_MC_TYPE
    case 0x17: case 0x1B: case 0x33: case 0x79:  // PLATFORM_ID, APIC_BASE, TEST_CTL, BIOS_UPDT_TRIG
    case 0x88: case 0x89: case 0x8A: case 0x8B:  // BBL_CR_D0-D3 / BIOS_SIGN
    case 0x116: case 0x118: case 0x119: case 0x11A: case 0x11B: case 0x11E:  // BBL_CR_*
    case 0x179: case 0x17A: case 0x17B:      // MCG_CAP, MCG_STATUS, MCG_CTL
    case 0x1D9: case 0x1DB: case 0x1DC: case 0x1DD: case 0x1DE:  // DEBUGCTL, last branch/interrupt IPs
        return true;
    default:   // MC0-MC4 CTL/STATUS/ADDR (0x400-0x413), without MISC and MC4_ADDR
        return msr >= 0x400 && msr <= 0x413 && (msr & 3) != 3 && msr != 0x40E;
    }
}

// Host reserved registers during trace execution:
//   R12 = fastmem_base   (uint8_t* to guest PA 0)
//   R13 = GuestContext*
//   R14 = EA scratch     (clobbered freely; not callee-saved within a trace)
//   R15 = parks guest RAX while flags are saved (LAHF/SETO)
//   R8  = guest ESP for instructions naming ESP; R9-R11 = scratch
//
// Guest general-purpose registers are live in host EAX–EDI throughout the trace.
// Guest ESP is NOT mapped to host RSP; it lives in ctx->gp[GP_ESP] and is
// accessed inline by emitted PUSH/POP/CALL/RET sequences.

// IMPORTANT: field offsets are referenced from JIT code and asm trampolines
// via CTX_* / CTX_ASM_* constants below.  Adding, removing, or reordering
// fields will shift offsets and break the static_asserts — fix those first,
// then rebuild.
struct Executor;

// The EFLAGS bits GuestContext::guest_vflags holds: IOPL (13:12), AC (18).
constexpr uint32_t GUEST_VFLAGS = 0x43000u;
inline unsigned guest_iopl(uint32_t vflags) { return (vflags >> 12) & 3u; }

struct alignas(16) GuestContext {
    // GP registers [offsets 0..28], in x86 ModRM encoding order.
    uint32_t  gp[8];         // [0]  EAX ECX EDX EBX ESP EBP ESI EDI

    uint32_t  eip;           // [32]
    uint32_t  eflags;        // [36]
    uint32_t  next_eip;      // [40]  written by every trace exit stub
    StopReason stop_reason;  // [44]  set by JIT code and the fault handler

    uint64_t  fastmem_base;  // host pointer to guest PA 0

    MmioMap*  mmio;          // MMIO dispatch table

    // Emulated privileged state (never live in host registers)
    uint32_t  cr0, cr2, cr3, cr4;
    uint32_t  gdtr_base; uint16_t gdtr_limit; uint16_t _p1;
    uint32_t  idtr_base; uint16_t idtr_limit; uint16_t _p2;
    bool      virtual_if;
    bool      halted;
    uint8_t   irq_window;    // POPFD set IF with an IRQ pending: the trace
                             // ends after it so the run loop delivers it
    uint8_t   _pad_vif[1];   // alignment padding

    // Segment base addresses (only FS/GS are typically non-zero in protected mode)
    uint32_t  fs_base;        // FS segment base (kernel KPCR)
    uint32_t  gs_base;        // GS segment base

    // Page-fault error code computed by translate_va / translate_va_jit.
    // Bits: 0=P (present), 1=W/R (write), 2=U/S (user), 4=I/D (instr fetch).
    uint32_t  pf_error_code = 0;

    // FPU/SSE state in FXSAVE format (512 bytes, 16-byte aligned).
    // Saved/restored by the dispatch_trace trampoline on trace entry/exit.
    alignas(16) uint8_t guest_fpu[512];  // [128] guest x87/MMX/SSE state
    alignas(16) uint8_t host_fpu[512];   // [640] saved host state

    // SYSENTER/SYSEXIT MSRs (IA32_SYSENTER_CS/EIP/ESP)
    // Placed after FPU state to avoid shifting hardcoded offsets.
    uint32_t  sysenter_cs  = 0;   // MSR_SYSENTER_CS
    uint32_t  sysenter_esp = 0;   // MSR_SYSENTER_ESP
    uint32_t  sysenter_eip = 0;   // MSR_SYSENTER_EIP

    // MTRR MSRs — Memory Type Range Registers
    uint64_t  mtrr_physbase[8] = {};  // MSR_MTRR_PHYSBASE0 + 2*i
    uint64_t  mtrr_physmask[8] = {};  // MSR_MTRR_PHYSMASK0 + 2*i
    uint64_t  mtrr_fix64k      = 0;   // MSR_MTRR_FIX64K
    uint64_t  mtrr_fix16k[2]   = {};  // MSR_MTRR_FIX16K_80000, _A0000
    uint64_t  mtrr_fix4k[8]    = {};  // MSR_MTRR_FIX4K_BASE–END
    uint64_t  mtrr_def_type    = 0x00000006; // MSR_MTRR_DEF_TYPE (default = WB)


    // Debug registers (DR0–DR3 = breakpoint addresses, DR6 = status, DR7 = control)
    uint32_t  dr[8] = {};  // DR0–DR7

    // Task register and LDT selector (set by LTR / LLDT, read by STR / SLDT)
    uint16_t  tr_sel   = 0;  // Task Register selector
    uint16_t  ldtr_sel = 0;  // LDT Register selector

    // Segment selectors (set by MOV sreg,r or far JMP/CALL/RET/IRET)
    uint16_t  es_sel = 0;
    uint16_t  cs_sel = 0;
    uint16_t  ss_sel = 0;
    uint16_t  ds_sel = 0;
    uint16_t  fs_sel = 0;
    uint16_t  gs_sel = 0;

    // Software TLB pointer (owned by Executor, set during init).
    SoftTlb*  soft_tlb = nullptr;

    // Configuration copied from the Executor by init().
    uint32_t  ram_size     = 0;      // guest RAM bytes (RAM is PA [0, ram_size))
    bool      mem_handlers = false;  // resolve every guest access through
                                     // mem_resolve() instead of fastmem
    bool      ram_aliases  = false;  // page walks map PA 0x80000000 and
                                     // 0xF0000000 (+RAM size) onto RAM
    bool      unpaged_aliases = false; // Executor::unpaged_aliases
    uint32_t  overlay_va   = 0;        // Executor::set_unpaged_overlay
    uint32_t  overlay_size = 0;        //   (0: no overlay)
    uint32_t  overlay_ram  = 0;
    uint32_t  remap_va     = 0;        // Executor::set_identity_remap
    uint32_t  remap_size   = 0;        //   (0: none; its pages: remap_map)
    uint32_t  cache_flushes = 0;       // INVD/WBINVD count (CachedStores)
    bool      link_back_edges = false; // budgeted linking of loop back-edges
                                       // (off while the spin heuristics,
                                       // which need loops to exit, are on)
    // Linked back-edges the current dispatch may still take before exiting
    // to the run loop (set by the run loop before each dispatch).
    uint32_t  link_budget = 0;

    // Holds a value between two guest accesses of one instruction (PUSH
    // [mem], POP [mem]); the accesses may call C, which clobbers R8-R11.
    uint32_t  scratch = 0;

    // While JIT code calls into C (emit_call_abs, the shared MMIO helpers):
    // a stack pointer whose [jit_call_rsp - 8] is the return address into
    // the trace; 0 otherwise.  Lets the fault handler attribute a fault in
    // a C helper to the calling trace.
    uint64_t  jit_call_rsp = 0;

    // Guest XMM0-7 while JIT code calls into C (all are caller-saved in
    // the System V ABI, XMM0-5 on Windows).
    alignas(16) uint8_t xmm_spill[8 * 16] = {};

    // Indirect branch cache (generic machines): dynamic exits (RET, JMP/CALL
    // through a register or memory) jump to `indirect_exit`, which looks the
    // target up in `ibtc` and jumps straight to its trace.
    // Sets of two entries, so that two targets taken in turn (a return to
    // two callers, copies of one routine in other pages) both stay; sets by
    // a multiplicative hash (copies sit at near offsets in their pages, which
    // a fold of the page number into the offset still puts in one set).
    // `victim`, in a set's first entry: the way its next fill takes.
    struct IbtcEntry { uint32_t eip; uint32_t victim; const uint8_t* host; };
    static constexpr uint32_t IBTC_BITS = 11, IBTC_SETS = 1u << IBTC_BITS, IBTC_WAYS = 2;
    static constexpr uint32_t IBTC_HASH = 0x9E3779B1u;
    static constexpr uint32_t ibtc_set(uint32_t eip) { return (eip * IBTC_HASH) >> (32 - IBTC_BITS); }
    IbtcEntry* ibtc          = nullptr;   // IBTC_SETS * IBTC_WAYS entries, set by set
    uint8_t*   indirect_exit = nullptr;

    // Handler-mode bounce buffer: a non-RAM access runs against this buffer;
    // mem_resolve() fills it from MMIO before a read, mem_commit() writes it
    // back after a write.  The access sits at bounce + bounce_off, the guest
    // address's offset in 16 bytes, so an alignment check (a misaligned
    // MOVAPS's #GP) acts on it as on the guest address.
    bool      bounce_pending = false;  // a write to bounce_pa is outstanding
    bool      bounce_split   = false;  // straddles two physical pages:
    uint32_t  bounce_pa      = 0;      //   [bounce_pa, + split_at) and
    uint32_t  bounce_pa2     = 0;      //   [bounce_pa2, + size - split_at)
    uint32_t  bounce_split_at = 0;
    uint32_t  bounce_size    = 0;
    uint32_t  bounce_off     = 0;      // the access's offset in `bounce` (address & 15)
    static constexpr uint32_t BOUNCE_MAX = 512;   // FXSAVE is the largest access
    alignas(16) uint8_t bounce[BOUNCE_MAX + 16];
    // The bounce buffer for an access at guest address `addr`.
    uint8_t* bounce_for(uint32_t addr) { bounce_off = addr & 15u; return bounce + bounce_off; }

    // The link slot (rel32 address) of the static exit the last dispatch
    // left through, or nullptr (a dynamic or other exit).  Written by the
    // exit path itself, so the run loop links exactly the exit taken, also
    // in a trace reached through links (Executor::link_slot_to).
    uint8_t*  exit_slot = nullptr;

    // Host pointer to guest physical RAM (offset == PA): fastmem_base,
    // unless an identity remap moves part of the window's PA-0 view
    // (Executor::phys).  For accesses by physical address.
    uint64_t  phys_base = 0;

    // The Executor this context belongs to (set by init()): JIT helpers that
    // need machine hooks reach them here (rdtsc_helper: Executor::read_tsc).
    Executor* owner = nullptr;

    // HLE system memory (Executor::map_system_page): one entry per
    // page of [SYSTEM_VA_BASE, + SYSTEM_VA_SIZE), the RAM page it maps
    // (| 1), 0 if none; nullptr until a page is mapped.  Read by
    // unpaged_alias only, never by the JIT's RAM fast path.
    const uint32_t* sysmap = nullptr;
    // The same for the paged user range [USER_PAGED_BASE, + USER_PAGED_SIZE)
    // (Executor::map_user_page).
    const uint32_t* usermap = nullptr;

    // #NM (CR0.TS), read by the check the trace builder puts before a
    // trace's first x87/MMX/SSE instruction (and its first WAIT) once
    // nm_checks is on.  Executor::sync_nm keeps them equal to CR0:
    // nm_trap = TS, nm_wait = TS and MP.  nm_checks turns on the first time
    // the guest sets TS (lazy FPU switching, nboxkrnl), so kernels that never
    // set it (HLE, oxkrnl) run traces without the checks.
    uint32_t  nm_trap   = 0;
    uint32_t  nm_wait   = 0;
    bool      nm_checks = false;

    // Cycle time (Executor::cycle_time_default: on under guest kernels and HLE;
    // XERMU_CYCLE_TIME=1/0 overrides): every trace exit, taken
    // or linked, subtracts the estimated Pentium III cycles of the guest
    // instructions it ran (cycle_cost.hpp) from cycles_left; budget-checked
    // back edges and the indirect branch cache follow a link only while
    // cycles_left is not negative.  The run loop sets cycles_left before a
    // dispatch and counts what it went down as steps and device ticks.
    // Without it a dispatch counts one step, plus one per linked loop
    // iteration (link_budget).
    bool      cycle_time  = false;
    int64_t   cycles_left = 0;
    int64_t   cycles_start = 0;   // cycles_left at the dispatch's start

    // CLI/STI in the trace (if_inline_helper) instead of a privileged stop,
    // with cycle time only.  The run loop sets inline_if_ok for a dispatch
    // whose budget the next device tick bounds (so a stop would have done
    // nothing else there).
    uint8_t   inline_if_ok = 0;
    // Tests (XERMU_HOST_PAD): NOPs in front of each guest instruction's host
    // code, so that host code size changes and guest state must not.
    uint8_t   host_pad = 0;
    // Paged fastmem (Executor::vwin_): traces built with paging on address
    // guest memory by virtual address in a second window, whose base R12
    // then holds (jit_base); else jit_base == fastmem_base.  The dispatcher
    // loads R12 from here.
    bool      paged_fastmem = false;
    uint64_t  jit_base = 0;
    // fastmem_base - jit_base: an access a paged-window trace resolves
    // through the soft TLB (Executor::vwin_tlb_eips_) adds it to R14, so
    // that [R12+R14] lands in the PA window.
    uint64_t  pa_window_from_jit = 0;

    // XERMU_CPU_STATS counters (cpu_stats.hpp), or nullptr when off.
    CpuStats* stats = nullptr;

    // P6 performance-monitoring MSRs.  They hold what is written (a counter:
    // 40 bits, WRMSR sets bits 31:0 and sign-extends bit 31 into 39:32);
    // counting events is not modelled.
    uint64_t  perfctr[2]       = {};  // MSR_PERFCTR0, MSR_PERFCTR1
    uint32_t  perfevtsel[2]    = {};  // MSR_PERFEVTSEL0, MSR_PERFEVTSEL1
    // HLE: per page of the identity remap [remap_va, + remap_size) the RAM
    // page it maps (| 1), 0 if none (Executor::set_identity_remap,
    // map_image_pages); set while remap_size is.  Read by unpaged_alias only.
    const uint32_t* remap_map = nullptr;

    // The guest's trap flag (EFLAGS.TF): kept apart from the host flags
    // (host single-step), like virtual_if.  Set, the run loop executes one
    // instruction at a time and raises #DB after each (Executor::boundary_flags_).
    uint8_t   guest_tf         = 0;
    // EFLAGS.IOPL and AC, also virtual (host user mode cannot hold IOPL, and
    // AC would check the host's alignment): GUEST_VFLAGS bits.  IOPL is what
    // CPL 3 code is checked against (Executor::user_may_run).
    uint32_t  guest_vflags     = 0;
    // StopReason::protection: the vector (bits 23:16) and error code (15:0).
    uint32_t  fault_code       = 0;
    // The guest EIP of the store a page-straddling cold stub runs a copy of
    // (emit_cold_stubs), while it runs; 0 otherwise.  A #GP there takes it.
    uint32_t  cold_store_eip   = 0;
    // A dynamic exit whose inline cache is not armed yet went to the IBTC
    // lookup (emit_exit_dynamic): its slot and target, for the run loop to
    // arm it with; null when none since the run loop last looked.
    uint8_t*  ic_site          = nullptr;
    uint32_t  ic_eip           = 0;

    uint64_t  pat              = 0x0007040600070406ULL; // MSR_PAT (power-up value, SDM Vol. 3 "PAT")
};

static_assert(GuestContext::ibtc_set(0) == 0 && GuestContext::ibtc_set(1) != 0);  // (ibtc_clear)
static_assert(offsetof(GuestContext, gp)           ==  0);
static_assert(offsetof(GuestContext, eip)          == 32);
static_assert(offsetof(GuestContext, next_eip)     == 40);
static_assert(offsetof(GuestContext, fastmem_base) == 48);
static_assert(offsetof(GuestContext, mmio)         == 56);
static_assert(offsetof(GuestContext, guest_fpu)    == 112);
static_assert(offsetof(GuestContext, irq_window) == offsetof(GuestContext, halted) + 1);
static_assert(offsetof(GuestContext, host_fpu)     == 624);

// Access descriptor passed to mem_resolve() (MemoryMode::handlers).
inline constexpr uint32_t MEM_ACCESS_SIZE_MASK = 0xFFFFu;  // bytes
inline constexpr uint32_t MEM_ACCESS_READ      = 1u << 16;
inline constexpr uint32_t MEM_ACCESS_WRITE     = 1u << 17;

// Flags ORed into mmio_dispatch_read's destination for extending loads.
inline constexpr uint32_t MMIO_READ_ZERO_EXTEND = 1u << 8;   // MOVZX
inline constexpr uint32_t MMIO_READ_SIGN_EXTEND = 1u << 9;   // MOVSX
inline constexpr uint32_t MMIO_READ_DST16       = 1u << 10;  // 16-bit destination

// GP register indices (match x86 ModRM/SIB encoding order)
enum : int {
    GP_EAX = 0, GP_ECX = 1, GP_EDX = 2, GP_EBX = 3,
    GP_ESP = 4, GP_EBP = 5, GP_ESI = 6, GP_EDI = 7
};

// Byte offset of gp[i] within GuestContext.
inline constexpr uint8_t gp_offset(int i) {
    return static_cast<uint8_t>(offsetof(GuestContext, gp) + i * sizeof(uint32_t));
}

// Named offsets for scalar GuestContext fields accessed from JIT code / asm.
inline constexpr int CTX_GP            = (int)offsetof(GuestContext, gp);
inline constexpr int CTX_EIP           = (int)offsetof(GuestContext, eip);
inline constexpr int CTX_EFLAGS        = (int)offsetof(GuestContext, eflags);
inline constexpr int CTX_NEXT_EIP      = (int)offsetof(GuestContext, next_eip);
inline constexpr int CTX_STOP_REASON   = (int)offsetof(GuestContext, stop_reason);
inline constexpr int CTX_NM_TRAP       = (int)offsetof(GuestContext, nm_trap);
inline constexpr int CTX_NM_WAIT       = (int)offsetof(GuestContext, nm_wait);
inline constexpr int CTX_FASTMEM_BASE  = (int)offsetof(GuestContext, fastmem_base);
inline constexpr int CTX_PA_WINDOW_FROM_JIT = (int)offsetof(GuestContext, pa_window_from_jit);
inline constexpr int CTX_MMIO          = (int)offsetof(GuestContext, mmio);
inline constexpr int CTX_FS_BASE       = (int)offsetof(GuestContext, fs_base);
inline constexpr int CTX_GS_BASE       = (int)offsetof(GuestContext, gs_base);
inline constexpr int CTX_GUEST_FPU     = (int)offsetof(GuestContext, guest_fpu);
inline constexpr int CTX_HOST_FPU      = (int)offsetof(GuestContext, host_fpu);

// Stringification helpers for GCC naked inline asm (cannot use C++ constexpr).
// Values are verified against offsetof by static_assert above.
#define CTX_XSTR_(x) #x
#define CTX_STR_(x)  CTX_XSTR_(x)

#define CTX_ASM_GP_EAX       0
#define CTX_ASM_GP_ECX       4
#define CTX_ASM_GP_EDX       8
#define CTX_ASM_GP_EBX      12
#define CTX_ASM_GP_ESP      16
#define CTX_ASM_GP_EBP      20
#define CTX_ASM_GP_ESI      24
#define CTX_ASM_GP_EDI      28
#define CTX_ASM_EFLAGS      36
#define CTX_ASM_FASTMEM_BASE 48
#define CTX_ASM_JIT_BASE   2272
#define CTX_ASM_GUEST_FPU  112
#define CTX_ASM_HOST_FPU   624
// In the FXSAVE images: MXCSR at +24, XMM0-7 at +160 (16 bytes each).
#define CTX_ASM_GUEST_MXCSR 136
#define CTX_ASM_HOST_MXCSR  648
#define CTX_ASM_GUEST_XMM0  272
#define CTX_ASM_GUEST_XMM1  288
#define CTX_ASM_GUEST_XMM2  304
#define CTX_ASM_GUEST_XMM3  320
#define CTX_ASM_GUEST_XMM4  336
#define CTX_ASM_GUEST_XMM5  352
#define CTX_ASM_GUEST_XMM6  368
#define CTX_ASM_GUEST_XMM7  384

static_assert(CTX_ASM_GP_EAX  == (int)offsetof(GuestContext, gp[0]));
static_assert(CTX_ASM_GP_ECX  == (int)offsetof(GuestContext, gp[1]));
static_assert(CTX_ASM_GP_EDX  == (int)offsetof(GuestContext, gp[2]));
static_assert(CTX_ASM_GP_EBX  == (int)offsetof(GuestContext, gp[3]));
static_assert(CTX_ASM_GP_ESP  == (int)offsetof(GuestContext, gp[4]));
static_assert(CTX_ASM_GP_EBP  == (int)offsetof(GuestContext, gp[5]));
static_assert(CTX_ASM_GP_ESI  == (int)offsetof(GuestContext, gp[6]));
static_assert(CTX_ASM_GP_EDI  == (int)offsetof(GuestContext, gp[7]));
static_assert(CTX_ASM_EFLAGS       == (int)offsetof(GuestContext, eflags));
static_assert(CTX_ASM_FASTMEM_BASE == (int)offsetof(GuestContext, fastmem_base));
static_assert(CTX_ASM_JIT_BASE     == (int)offsetof(GuestContext, jit_base));
static_assert(CTX_ASM_GUEST_FPU    == (int)offsetof(GuestContext, guest_fpu));
static_assert(CTX_ASM_HOST_FPU     == (int)offsetof(GuestContext, host_fpu));
static_assert(CTX_ASM_GUEST_MXCSR  == CTX_ASM_GUEST_FPU + 24);
static_assert(CTX_ASM_HOST_MXCSR   == CTX_ASM_HOST_FPU + 24);
static_assert(CTX_ASM_GUEST_XMM0   == CTX_ASM_GUEST_FPU + 160);
static_assert(CTX_ASM_GUEST_XMM7   == CTX_ASM_GUEST_FPU + 160 + 7 * 16);

// Save states: an FXSAVE image (guest_fpu, an HLE thread's) without its
// last x87 instruction pointer and selector (bytes 8-15).  The host's FXSAVE
// stores the host code address of the x87 instruction that ran last (the
// JIT runs guest x87 code natively), so it differs between runs and
// processes; a state holds zero there.
template<class Ar> void state_fxsave_image(Ar& ar, uint8_t (&img)[512]) {
    constexpr size_t FIP = 8, FIP_END = 16;
    alignas(16) uint8_t copy[512];
    for (size_t i = 0; i < sizeof copy; ++i) copy[i] = (i >= FIP && i < FIP_END) ? 0 : img[i];
    ar(copy);
    if (ar.stores())
        for (size_t i = 0; i < sizeof copy; ++i) img[i] = copy[i];
}
