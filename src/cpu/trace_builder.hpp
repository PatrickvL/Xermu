#pragma once
#include <unordered_set>
#include "context.hpp"
#include "code_cache.hpp"
#include "trace.hpp"
#include "emitter.hpp"
#include "insn_dispatch.hpp"
#include <Zydis/Zydis.h>
#include <memory>

// Scratch arena for Trace objects themselves (not their emitted code).
// Trace records, allocated in the same order as their host code in the
// CodeCache (and reset together with it), so pool[0..used) is sorted by
// host_code.  Invalidated traces stay in the pool.
struct TraceArena {
    static constexpr size_t CAP = 65536;
    Trace  pool[CAP];
    size_t used = 0;
    Trace* alloc() { return (used < CAP) ? &pool[used++] : nullptr; }
    void   reset() { used = 0; }

    // The trace whose host code contains `host`, including invalidated ones
    // (their code may still be running).  Binary search: O(log n).
    Trace* containing(const uint8_t* host) {
        size_t lo = 0, hi = used;
        while (lo < hi) {  // first trace with host_code > host
            size_t mid = (lo + hi) / 2;
            if (pool[mid].host_code <= host) lo = mid + 1; else hi = mid;
        }
        if (lo == 0) return nullptr;
        Trace* t = &pool[lo - 1];
        return host < t->host_code + t->host_size ? t : nullptr;
    }
};


// Instruction trace (Executor::set_insn_trace), logged at LogLevel info.
enum class InsnTrace : uint8_t {
    off,
    translate,  // each instruction once, when a trace is built for it
    execute,    // every executed instruction, with the registers before it
                // (one-instruction traces, no linking: slow)
};

struct TraceBuilder {
    TraceBuilder();

    // Log each instruction as it is translated.
    bool log_insns = false;
    // At most this many guest instructions per trace (1 for the execute
    // trace), and whether a trace continues through direct JMP/CALL.
    uint32_t max_insns = 512;
    bool     follow    = true;
    // End the trace after every instruction that writes memory (self-check
    // traces: a store into the trace's own code is seen at the next entry).
    bool     end_after_store = false;

    // Hooked guest addresses (Executor::hooks_): a trace never continues
    // into one, by a followed jump or by falling through.
    const std::unordered_set<uint32_t>* hooks = nullptr;

    // Paged fastmem: guest instructions whose accesses go through the soft
    // TLB against the PA window (Executor::vwin_tlb_eips_).
    const std::unordered_set<uint32_t>* tlb_eips = nullptr;

    // Build and emit a trace starting at guest_eip.
    // `code` points to the instruction bytes at guest_eip.
    // `code_len` is the number of bytes available starting at `code`.
    // `ram` is the guest RAM base (needed for guest memory reads by C helpers).
    Trace* build(uint32_t           guest_eip,
                 const uint8_t*     code,
                 uint32_t           code_len,
                 const uint8_t*     ram,
                 CodeCache&         cc,
                 TraceArena&        arena,
                 GuestContext*      ctx);

    // has_mem_operand is used by emit handlers — needs to be accessible
    static bool has_mem_operand(const ZydisDecodedOperand* ops, uint8_t count,
                                 int& mem_op_idx);

    // XERMU_DECODE_VERIFY=1: the emit pass decodes each instruction the scan
    // pass decoded again and checks that both records match (a debug check
    // of the decode reuse; aborts on a mismatch).
    bool verify_decode = false;

private:
    ZydisDecoder        decoder_;

    // One guest instruction as decode_guest gave it.  The scan pass decodes
    // into these and the emit pass reads them back (instead of decoding
    // again) where it reaches the same code offset.  `bytes.raw` points at
    // `bytes.patched` or into the code buffer, both stable for one build.
    struct DecodedInsn {
        ZydisDecodedInstruction insn;
        ZydisDecodedOperand     ops[ZYDIS_MAX_OPERAND_COUNT];
        GuestBytes              bytes;
        uint32_t                off;   // offset into the code buffer
    };
    std::unique_ptr<DecodedInsn[]> decoded_;   // MAX_INSN_COUNT + 1 (the last: emit-pass scratch)
    std::vector<Trace::MemSite>    sites_;     // the emit pass's mem sites (Emitter::sites)
    void verify_reused_decode(const DecodedInsn& d, const uint8_t* code, size_t avail,
                              uint32_t guest_pc) const;

    // Maps Zydis conditional-jump mnemonic to the 1-byte short-Jcc opcode.
    static uint8_t jcc_short_opcode(ZydisMnemonic m);

    // Emit a conditional-branch trace exit.
    void emit_cond_exit(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, uint32_t pc_after);

    // Emit an unconditional-JMP trace exit.
    void emit_jmp_exit(Emitter& e, const ZydisDecodedInstruction& insn,
                       const ZydisDecodedOperand* ops, uint32_t pc_after,
                       GuestContext* ctx);

    // Emit a CALL trace exit (pushes return addr, jumps to target).
    void emit_call_exit(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, uint32_t pc_after,
                        GuestContext* ctx);

    // Emit a RET trace exit (reads return addr from guest stack).
    void emit_ret_exit(Emitter& e, GuestContext* ctx, uint16_t extra_pop = 0);
};

// ---------------------------------------------------------------------------
// Shared stubs, generated once into the helper page next to the code cache
// (within CALL/JMP rel32 reach of every trace): the MMIO slow-path helpers
// that patched fastmem sites call, the exception exit and the indirect
// branch cache lookup.
//
// 48 MMIO helpers (24 read + 24 write) indexed by [reg_enc][size_idx],
// plus 3 write_imm tails indexed by [size_idx].  All fit in one 4 KB page
// allocated alongside the JIT code cache (guaranteeing CALL rel32 reach).
//
// Each helper:  PUSHFQ → save_all_gp → setup_args → call mmio_fn →
//               load_all_gp → POPFQ → RET.
//
// The VEH decodes the faulting fastmem instruction to determine (direction,
// reg, size), looks up the helper address, and patches CALL rel32 in place.
//
// For write-imm sites: a tiny per-site thunk (MOV R15D,imm + JMP tail) is
// generated from the thunk slab; the shared write_imm tail reads R15D.
// ---------------------------------------------------------------------------
struct SharedStubs {
    uint8_t* read_helpers[8][3]  = {};  // [reg_enc][size_idx]  size_idx: 0=1B, 1=2B, 2=4B
    uint8_t* write_helpers[8][3] = {};  // [reg_enc][size_idx]
    uint8_t* write_imm_tails[3]  = {};  // [size_idx]  (thunks JMP here)
    uint8_t* read_ext_entries[2] = {};  // [size_idx]  MOVZX/MOVSX (thunks JMP here)
    uint8_t* exception_exit      = nullptr;  // save_all_gp + RET — VEH redirects here
    uint8_t* indirect_exit       = nullptr;  // indirect branch cache lookup (see context.hpp)

    uint8_t* lookup_read(uint8_t reg_enc, uint8_t size_bytes) const {
        int si = (size_bytes <= 1) ? 0 : (size_bytes == 2) ? 1 : 2;
        return read_helpers[reg_enc & 7][si];
    }
    uint8_t* lookup_write(uint8_t reg_enc, uint8_t size_bytes) const {
        int si = (size_bytes <= 1) ? 0 : (size_bytes == 2) ? 1 : 2;
        return write_helpers[reg_enc & 7][si];
    }
    uint8_t* lookup_write_imm(uint8_t size_bytes) const {
        int si = (size_bytes <= 1) ? 0 : (size_bytes == 2) ? 1 : 2;
        return write_imm_tails[si];
    }
};

// Emit all shared MMIO helpers into the code-cache helper page.
// Must be called once after CodeCache::init().
void generate_shared_stubs(uint8_t* page, size_t page_cap, SharedStubs& out,
                           bool cycle_time = false);
