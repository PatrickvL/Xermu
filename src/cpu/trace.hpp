#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>

// A compiled trace: a run of guest instructions from guest_eip up to (but not
// including) the first branch/call/ret, emitted into the code cache.
//
// Link slots: each trace can have up to 2 exit edges (e.g. Jcc taken +
// fallthrough).  A link slot records the JMP rel32 patch site and the target
// guest EIP.  When the target trace is compiled, the JMP is patched to go
// directly to the target's host_code, bypassing the run loop.
struct Trace {
    uint32_t  guest_eip   = 0;
    uint32_t  code_pa     = 0;         // guest physical address of code (for rebuild)
    uint32_t  guest_len   = 0;         // guest code bytes covered by the trace
    uint8_t*  host_code   = nullptr;   // pointer into CodeCache slab
    size_t    host_size   = 0;         // emitted host code size in bytes
    bool      valid       = false;
    // Self-checking trace (code on a page that is not write-protected, see
    // Executor::note_data_write_fault): its guest code bytes, saved at build
    // time at check_off in Executor::check_pool_, are compared on every entry.
    // Nothing links into it.  spill_pa: the physical page its last
    // instruction continues on (~0u: none).
    bool      self_check  = false;
    uint32_t  check_off   = 0;
    uint32_t  spill_pa    = ~0u;
    // Xbox spin heuristics: evaluations in a row that found this loop
    // computing (neither waiting nor a delay loop).  At COMPUTE_STREAK it
    // runs linked between evaluations (Executor::run).
    static constexpr uint8_t COMPUTE_STREAK = 4;
    uint8_t   compute_streak = 0;
    // Which memory the trace's code reads and writes (decoded on demand).
    bool      mem_use_known = false;
    bool      mem_reads = false;
    bool      mem_writes = false;
    bool      loop_computes() const { return compute_streak >= COMPUTE_STREAK; }

    // A countdown delay loop on a stack slot (Executor::stack_countdown):
    // 0 = not checked yet, 1 = no, 2 = yes, with its slot offset from ESP.
    uint8_t   countdown = 0;
    int8_t    countdown_disp = 0;
    // Cycle time: the cycles an exit back to this trace's start charges
    // (one iteration of a loop of this trace alone), 0 if none.
    uint32_t  loop_cycles = 0;

    bool links_to_self() const {
        for (int i = 0; i < num_links; ++i)
            if (links[i].target_eip == guest_eip) return true;
        return false;
    }

    // Block linking: up to 2 exit edges.
    static constexpr int MAX_LINKS = 2;
    struct LinkSlot {
        uint8_t* jmp_rel32 = nullptr;  // address of the rel32 field in the JMP
        uint32_t target_eip = 0;       // guest EIP this edge targets
        bool     linked     = false;   // true if patched to a real target
        bool     budgeted   = false;   // preceded by a link-budget check, so
                                       // it may be linked even backwards
    };
    LinkSlot links[MAX_LINKS] = {};
    int      num_links = 0;

    void add_link(uint8_t* patch_site, uint32_t target, bool budgeted) {
        if (num_links < MAX_LINKS)
            links[num_links++] = { patch_site, target, false, budgeted };
    }

    // Memory-op site table: maps host code offset → guest EIP for VEH lookup.
    // Patchable sites have patch_len ≥ 5: the VEH decodes the intact fastmem
    // instruction bytes to derive (direction, reg, size), selects a pre-generated
    // helper, and overwrites the region with CALL rel32 + NOP fill.
    // Non-patchable sites (ALU/FPU/SSE) have patch_len == 0.
    static constexpr int MAX_MEM_SITES = 256;
    struct MemOpSite {
        uint32_t host_offset;   // offset of patchable region from host_code
        uint32_t guest_eip;     // guest instruction EIP
        uint8_t  patch_len;     // patchable bytes (≥5) or 0 if not patchable
        bool     rmw = false;   // generic site padded to patch_len: on its first
                                // MMIO fault it jumps to a resolve thunk
    };
    MemOpSite mem_sites[MAX_MEM_SITES] = {};
    int       num_mem_sites = 0;

    void add_mem_site(uint32_t host_off, uint32_t geip, uint8_t plen = 0, bool rmw = false) {
        if (num_mem_sites < MAX_MEM_SITES)
            mem_sites[num_mem_sites++] = { host_off, geip, plen, rmw };
    }

    // Where each guest instruction's host code starts, in guest order:
    // host offset in the low 32 bits, guest offset (from guest_eip) in the
    // high 32 bits.  Stored in the code cache right after host_code.
    const uint64_t* insn_map  = nullptr;
    uint32_t        num_insns = 0;

    // Guest EIP of the instruction whose host code contains `host_addr`
    // (the last one starting at or before it), or ~0u outside the trace.
    uint32_t guest_eip_at(const uint8_t* host_addr) const {
        if (host_addr < host_code || host_addr >= host_code + host_size || num_insns == 0)
            return ~0u;
        const uint32_t off = uint32_t(host_addr - host_code);
        uint32_t lo = 0, hi = num_insns;  // first entry starting after off
        while (lo < hi) {
            const uint32_t mid = (lo + hi) / 2;
            if (uint32_t(insn_map[mid]) <= off) lo = mid + 1; else hi = mid;
        }
        return lo == 0 ? ~0u : guest_eip + uint32_t(insn_map[lo - 1] >> 32);
    }

    // Lookup guest EIP by host code address. Returns 0 on miss.
    uint32_t lookup_guest_eip(const uint8_t* host_addr) const {
        uint32_t off = (uint32_t)(host_addr - host_code);
        for (int i = 0; i < num_mem_sites; ++i)
            if (mem_sites[i].host_offset == off)
                return mem_sites[i].guest_eip;
        return 0;
    }

    // Lookup host code offset by guest EIP. Returns ~0u on miss.
    uint32_t lookup_host_offset(uint32_t eip) const {
        for (int i = 0; i < num_mem_sites; ++i)
            if (mem_sites[i].guest_eip == eip)
                return mem_sites[i].host_offset;
        return ~0u;
    }
};

// Two-level direct-mapped trace cache: page_map[eip >> 12][eip & 0xFFF].
// Level 1: fixed array indexed by (guest_page & L1_MASK).
// Level 2: per-page array of 4096 Trace* slots (one per byte), allocated on demand.
// Full guest_eip is verified on lookup to handle L1 aliasing.
struct TraceCache {
    static constexpr size_t L1_BITS = 15;                 // 32768 pages (128 MB)
    static constexpr size_t L1_SIZE = 1u << L1_BITS;
    static constexpr size_t L1_MASK = L1_SIZE - 1;
    // One slot per byte offset: traces may start at adjacent bytes (e.g.
    // after one-byte instructions, or one instruction per trace), and a
    // shared slot made them evict each other and be rebuilt over and over.
    static constexpr size_t L2_SIZE = 4096;

    struct PageTable {
        Trace* slots[L2_SIZE] = {};
    };

    PageTable* page_map[L1_SIZE] = {};

    TraceCache() = default;
    ~TraceCache() { destroy(); }

    // Free all page tables (destructor only — after this the cache is unusable).
    void destroy() {
        for (size_t i = 0; i < L1_SIZE; ++i) {
            delete page_map[i];
            page_map[i] = nullptr;
        }
    }

    // Mark every cached trace invalid and null all slots.
    // Page tables are kept allocated for reuse.
    void clear() {
        for (size_t i = 0; i < L1_SIZE; ++i) {
            if (!page_map[i]) continue;
            for (size_t j = 0; j < L2_SIZE; ++j) {
                Trace* t = page_map[i]->slots[j];
                if (t) { t->valid = false; page_map[i]->slots[j] = nullptr; }
            }
        }
    }

    void insert(Trace* t) {
        size_t l1 = (t->guest_eip >> 12) & L1_MASK;
        size_t l2 = t->guest_eip & 0xFFF;
        if (!page_map[l1]) page_map[l1] = new PageTable{};
        page_map[l1]->slots[l2] = t;
    }

    Trace* lookup(uint32_t eip) const {
        size_t l1 = (eip >> 12) & L1_MASK;
        if (!page_map[l1]) return nullptr;
        Trace* t = page_map[l1]->slots[eip & 0xFFF];
        return (t && t->guest_eip == eip) ? t : nullptr;
    }

    void invalidate(uint32_t eip) {
        size_t l1 = (eip >> 12) & L1_MASK;
        if (!page_map[l1]) return;
        size_t l2 = eip & 0xFFF;
        Trace* t = page_map[l1]->slots[l2];
        if (t && t->guest_eip == eip) {
            t->valid = false;
            page_map[l1]->slots[l2] = nullptr;
        }
    }
};
