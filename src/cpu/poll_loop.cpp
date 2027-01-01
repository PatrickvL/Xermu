// poll_loop.cpp — proof that one iteration of a timer polling loop leaves
// the guest exactly as it found it (Executor::poll_iteration_repeats).
//
// A delay loop that polls a timer port (Cromwell's PM-timer waits, oxkrnl's
// KeStallExecutionProcessor) reads the same value until the next device
// tick: every iteration within one tick does the same thing.  The run loop
// skips such iterations and counts their steps (executor.cpp, "Polling
// loops"), which needs a proof that an iteration changes nothing: that the
// registers, the flags and IF come back to what they were, and that every
// store writes the value already in memory.  The registers are checked on the
// real iterations; the stores cannot be seen there, so this interprets one
// iteration from the current state without changing anything: it reads
// memory, checks each store against it, and gives up (no skip) on anything
// it does not model.  ALU results and flags come from the host instructions
// themselves, as in the JIT (which runs them with the guest flags in RFLAGS),
// so undefined flags come out the same.

#include "executor.hpp"
#include "insn_dispatch.hpp"

#include <Zydis/Zydis.h>
#include <array>
#include <cstring>

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_MSC_VER)
#define XERMU_POLL_INTERP 1
#endif

void Executor::add_pure_io_read(uint16_t first, uint16_t count) {
    pure_io_.push_back({ first, count });
}

bool Executor::io_read_is_pure(uint16_t port) const {
    for (const auto& r : pure_io_)
        if (uint16_t(port - r.first) < r.count) return true;
    return false;
}

// Loop skip (executor.cpp): the state that decides an iteration, hashed:
// registers, flags, IF and the place.
uint64_t Executor::loop_state_key() const {
    uint64_t h = (uint64_t(ctx.eip) << 1 | (ctx.virtual_if ? 1u : 0u)) ^ (uint64_t(ctx.eflags) << 33);
    for (const uint32_t r : ctx.gp) h = (h ^ r) * 0x100000001B3ull;
    return h;
}

// The guest is at one of the proved iteration's points, in its state, and
// the memory the iteration touches holds what it did: from here the guest
// runs that iteration (turned to start here) over and over, until a device
// tick, a device thread or an interrupt changes something.
bool Executor::loop_skip_holds() const {
    const LoopSkip& ls = loop_skip_;
    if (ls.code_gen != code_gen_.load(std::memory_order_relaxed) || ls.fs_base != ctx.fs_base ||
        ls.gs_base != ctx.gs_base || ls.cr3 != ctx.cr3)
        return false;
    const LoopRecord& r = ls.rec;
    auto at = [&](const LoopPoint& pt) {
        return pt.eip == ctx.eip && pt.eflags == ctx.eflags && pt.vif == ctx.virtual_if &&
               std::memcmp(pt.gp, ctx.gp, sizeof pt.gp) == 0;
    };
    uint32_t i = 0;
    while (i < r.n_point && !at(r.point[i])) ++i;
    if (i == r.n_point) return false;
    for (uint32_t k = 0; k < r.n_access; ++k) {
        const LoopAccess& a = r.access[k];
        if (std::memcmp(phys + a.pa, &a.value, a.size) != 0) return false;
    }
    return true;
}

// At a state seen at one of the last device ticks too (a loop that came
// back to it): prove that the iteration from here repeats, then measure its
// cycles by running it once, a trace per dispatch (loop_skip_measure).
bool Executor::loop_skip_learn(uint64_t steps) {
    LoopSkip& ls = loop_skip_;
    const uint64_t key = loop_state_key();
    bool seen = false;
    for (const uint64_t k : ls.seen) seen |= k == key;
    ls.seen[ls.seen_next++ % 8] = key;
    if (!seen || int32_t(ff_tick_epoch_ - ls.retry_at) < 0) return false;
    ls.per = 0;
    if (!poll_iteration_repeats(ctx.eip, true, &ls.rec)) {
        ls.retry_at = ff_tick_epoch_ + 64;
        return false;
    }
    ls.anchor   = ctx.eip;
    ls.code_gen = code_gen_.load(std::memory_order_relaxed);
    ls.fs_base  = ctx.fs_base;
    ls.gs_base  = ctx.gs_base;
    ls.cr3      = ctx.cr3;
    ls.measuring       = true;
    ls.meas_dispatches = 0;
    ls.meas_epoch      = ff_epoch_;
    ls.meas_tick_epoch = ff_tick_epoch_;
    ls.meas_steps      = steps;
    return true;
}

// After each dispatch of the measured iteration: back at its start, in its
// state, with nothing but its own traces run, the steps it took are its
// cycles (the same linked or not: every trace exit charges its own).
void Executor::loop_skip_measure(uint64_t steps) {
    LoopSkip& ls = loop_skip_;
    if (ctx.stop_reason != StopReason::none || ff_epoch_ != ls.meas_epoch || ff_tick_epoch_ != ls.meas_tick_epoch ||
        ++ls.meas_dispatches > ls.rec.n_point) {
        ls.measuring = false;
        ls.retry_at  = ff_tick_epoch_ + 64;
        return;
    }
    if (ctx.eip != ls.anchor) return;
    ls.measuring = false;
    if (loop_skip_holds()) ls.per = steps - ls.meas_steps;
    else ls.retry_at = ff_tick_epoch_ + 64;
}

#ifndef XERMU_POLL_INTERP

bool Executor::poll_iteration_repeats(uint32_t, bool, LoopRecord*) { return false; }

#else

namespace {

// Host RFLAGS around one instruction: load the guest's, run it, read back.
// Below the red zone (the compiler may keep data there).
#define POLL_HOST_OP(body, ...)                                              \
    asm volatile("lea -128(%%rsp), %%rsp\n\t"                               \
                 "pushfq\n\t"                                                \
                 "push %[f]\n\t"                                             \
                 "popfq\n\t"                                                 \
                 body "\n\t"                                                 \
                 "pushfq\n\t"                                                \
                 "pop %[f]\n\t"                                              \
                 "popfq\n\t"                                                 \
                 "lea 128(%%rsp), %%rsp"                                     \
                 __VA_ARGS__ : "cc", "memory")

enum class Alu { add, adc, sub, sbb, cmp, and_, or_, xor_, test, inc, dec, neg, shl, shr, sar };

template <typename T>
T host_alu(Alu op, T a, T b, uint64_t& f) {
    switch (op) {
    case Alu::add:  POLL_HOST_OP("add %[b], %[a]", : [a] "+q"(a), [f] "+r"(f) : [b] "q"(b)); break;
    case Alu::adc:  POLL_HOST_OP("adc %[b], %[a]", : [a] "+q"(a), [f] "+r"(f) : [b] "q"(b)); break;
    case Alu::sub:
    case Alu::cmp:  POLL_HOST_OP("sub %[b], %[a]", : [a] "+q"(a), [f] "+r"(f) : [b] "q"(b)); break;
    case Alu::sbb:  POLL_HOST_OP("sbb %[b], %[a]", : [a] "+q"(a), [f] "+r"(f) : [b] "q"(b)); break;
    case Alu::and_:
    case Alu::test: POLL_HOST_OP("and %[b], %[a]", : [a] "+q"(a), [f] "+r"(f) : [b] "q"(b)); break;
    case Alu::or_:  POLL_HOST_OP("or %[b], %[a]",  : [a] "+q"(a), [f] "+r"(f) : [b] "q"(b)); break;
    case Alu::xor_: POLL_HOST_OP("xor %[b], %[a]", : [a] "+q"(a), [f] "+r"(f) : [b] "q"(b)); break;
    case Alu::inc:  POLL_HOST_OP("inc %[a]", : [a] "+q"(a), [f] "+r"(f) :); break;
    case Alu::dec:  POLL_HOST_OP("dec %[a]", : [a] "+q"(a), [f] "+r"(f) :); break;
    case Alu::neg:  POLL_HOST_OP("neg %[a]", : [a] "+q"(a), [f] "+r"(f) :); break;
    case Alu::shl:  POLL_HOST_OP("shl %%cl, %[a]", : [a] "+q"(a), [f] "+r"(f) : "c"(uint8_t(b))); break;
    case Alu::shr:  POLL_HOST_OP("shr %%cl, %[a]", : [a] "+q"(a), [f] "+r"(f) : "c"(uint8_t(b))); break;
    case Alu::sar:  POLL_HOST_OP("sar %%cl, %[a]", : [a] "+q"(a), [f] "+r"(f) : "c"(uint8_t(b))); break;
    }
    return a;
}

uint32_t alu_sized(Alu op, unsigned bits, uint32_t a, uint32_t b, uint64_t& f) {
    switch (bits) {
    case 8:  return host_alu<uint8_t>(op, uint8_t(a), uint8_t(b), f);
    case 16: return host_alu<uint16_t>(op, uint16_t(a), uint16_t(b), f);
    default: return host_alu<uint32_t>(op, a, b, f);
    }
}

// What POPFD leaves in the guest flags: the JIT loads the value into host
// RFLAGS with POPFQ and later saves RFLAGS whole.
uint32_t host_popf(uint32_t v) {
    uint64_t f = v;
    POLL_HOST_OP("", : [f] "+r"(f) :);
    return uint32_t(f);
}

bool is_setcc(ZydisMnemonic m) {
    return m >= ZYDIS_MNEMONIC_SETB && m <= ZYDIS_MNEMONIC_SETZ && m != ZYDIS_MNEMONIC_SETSSBSY;
}
bool is_cmovcc(ZydisMnemonic m) { return m >= ZYDIS_MNEMONIC_CMOVB && m <= ZYDIS_MNEMONIC_CMOVZ; }

// A general register: index into gp[], width, and whether it is AH..BH.
struct RegRef { int idx = -1; unsigned bits = 0; bool hi8 = false; };
RegRef reg_ref(ZydisRegister r) {
    if (r >= ZYDIS_REGISTER_EAX && r <= ZYDIS_REGISTER_EDI) return { int(r - ZYDIS_REGISTER_EAX), 32, false };
    if (r >= ZYDIS_REGISTER_AX && r <= ZYDIS_REGISTER_DI)   return { int(r - ZYDIS_REGISTER_AX), 16, false };
    if (r >= ZYDIS_REGISTER_AL && r <= ZYDIS_REGISTER_BL)   return { int(r - ZYDIS_REGISTER_AL), 8, false };
    if (r >= ZYDIS_REGISTER_AH && r <= ZYDIS_REGISTER_BH)   return { int(r - ZYDIS_REGISTER_AH), 8, true };
    return {};
}

} // namespace

// Interpret from the current state (just after the poll's IN at poll_eip)
// until the next IN at poll_eip, run that too, and report whether the state
// came back exactly: registers, flags, IF, EIP, and no store left memory changed.
// With at_head the guest is at poll_eip, the start of a loop that need not
// poll a port (one that waits on RAM): the iteration ends on coming back
// there.  Loads and stores outside RAM (MMIO) end the proof (no skip).
// CLI and STI set IF as they run; a CLI or STI at poll_eip ends the
// iteration as the IN does (an idle loop that opens an interrupt window
// and polls RAM: the 4627 kernel's).  With rec, an at_head proof also
// notes what the iteration touched and its state at each instruction (no
// proof when either does not fit).
bool Executor::poll_iteration_repeats(uint32_t poll_eip, bool at_head, LoopRecord* rec) {
    static const ZydisDecoder decoder = [] { ZydisDecoder d; init_guest_decoder(d); return d; }();
    if (stats) stats->add(CpuStats::POLL_PROOF);

    uint32_t gp[8];
    std::memcpy(gp, ctx.gp, sizeof gp);
    uint32_t fl  = ctx.eflags;
    bool     vif = ctx.virtual_if;
    uint32_t eip = ctx.eip;
    const bool paging = paging_enabled();
    if (rec) rec->n_access = rec->n_point = 0;
    auto note = [&](uint32_t pa, unsigned size, uint32_t v) {
        if (!rec) return true;
        if (rec->n_access == rec->access.size()) return false;
        rec->access[rec->n_access++] = { pa, v, uint8_t(size) };
        return true;
    };

    // Guest VA -> PA without side effects (a page walk, not the soft TLB,
    // whose contents depend on its size), within one page, in RAM.
    auto map = [&](uint32_t va, unsigned size, bool write, uint32_t& pa) {
        if (((va & 0xFFF) + size) > 0x1000) return false;
        if (paging) {
            pa = walk_va(va, write);
            if (pa == ~0u) return false;
        } else {
            pa = unpaged_alias(ctx, va);
        }
        return in_ram(pa, size);
    };
    // Stores the iteration undoes before it ends (a PUSH over the slot a
    // call's stdcall cleanup rewrites): kept here instead of in memory;
    // loads see them; at the end every one must hold what memory holds.
    // (Not while recording: the loop skip checks its accesses against
    // memory.)  An access that partly overlaps one: no proof.
    struct Pending { uint32_t pa, v; uint8_t size; };
    std::array<Pending, 16> pend;
    unsigned n_pend = 0;
    auto pending = [&](uint32_t pa, unsigned size, bool& partial) -> Pending* {
        partial = false;
        for (unsigned i = 0; i < n_pend; ++i) {
            Pending& s = pend[i];
            if (pa == s.pa && size == s.size) return &s;
            if (pa < s.pa + s.size && s.pa < pa + size) partial = true;
        }
        return nullptr;
    };
    auto load = [&](uint32_t va, unsigned size, uint32_t& v) {
        uint32_t pa;
        if (!map(va, size, false, pa)) return false;
        bool partial;
        if (const Pending* s = pending(pa, size, partial)) {
            v = s->v;
            return true;
        }
        if (partial) return false;
        v = 0;
        std::memcpy(&v, phys + pa, size);
        return note(pa, size, v);
    };
    // A store must leave memory as it is, by the end of the iteration.
    auto store = [&](uint32_t va, unsigned size, uint32_t v) {
        uint32_t pa;
        if (!map(va, size, true, pa)) return false;
        bool partial;
        if (Pending* s = pending(pa, size, partial)) {
            s->v = v;
            return true;
        }
        if (partial) return false;
        if (std::memcmp(phys + pa, &v, size) == 0) return note(pa, size, v);
        if (rec || n_pend == pend.size()) return false;
        pend[n_pend++] = { pa, v, uint8_t(size) };
        return true;
    };
    auto undone = [&] {
        for (unsigned i = 0; i < n_pend; ++i)
            if (std::memcmp(phys + pend[i].pa, &pend[i].v, pend[i].size) != 0) return false;
        return true;
    };
    auto get_reg = [&](const RegRef& r) -> uint32_t {
        const uint32_t v = gp[r.idx];
        if (r.bits == 32) return v;
        if (r.bits == 16) return v & 0xFFFF;
        return r.hi8 ? (v >> 8) & 0xFF : v & 0xFF;
    };
    auto set_reg = [&](const RegRef& r, uint32_t v) {
        uint32_t& d = gp[r.idx];
        if (r.bits == 32)      d = v;
        else if (r.bits == 16) d = (d & ~0xFFFFu) | (v & 0xFFFF);
        else if (r.hi8)        d = (d & ~0xFF00u) | ((v & 0xFF) << 8);
        else                   d = (d & ~0xFFu) | (v & 0xFF);
    };
    auto mem_addr = [&](const ZydisDecodedOperand& op, uint32_t& va) {
        uint32_t a = uint32_t(op.mem.disp.value);
        if (op.mem.base != ZYDIS_REGISTER_NONE) {
            const RegRef b = reg_ref(op.mem.base);
            if (b.bits != 32) return false;
            a += gp[b.idx];
        }
        if (op.mem.index != ZYDIS_REGISTER_NONE) {
            const RegRef x = reg_ref(op.mem.index);
            if (x.bits != 32) return false;
            a += gp[x.idx] * op.mem.scale;
        }
        switch (op.mem.segment) {
        case ZYDIS_REGISTER_FS: a += ctx.fs_base; break;
        case ZYDIS_REGISTER_GS: a += ctx.gs_base; break;
        case ZYDIS_REGISTER_DS: case ZYDIS_REGISTER_SS: case ZYDIS_REGISTER_ES:
        case ZYDIS_REGISTER_CS: case ZYDIS_REGISTER_NONE: break;
        default: return false;
        }
        va = a;
        return true;
    };
    auto read_op = [&](const ZydisDecodedOperand& op, uint32_t& v) {
        switch (op.type) {
        case ZYDIS_OPERAND_TYPE_REGISTER: {
            const RegRef r = reg_ref(op.reg.value);
            if (r.idx < 0) return false;
            v = get_reg(r);
            return true;
        }
        case ZYDIS_OPERAND_TYPE_IMMEDIATE:
            v = uint32_t(op.imm.value.u);
            if (op.size < 32) v &= (1u << op.size) - 1;
            return true;
        case ZYDIS_OPERAND_TYPE_MEMORY: {
            if (op.mem.type != ZYDIS_MEMOP_TYPE_MEM) return false;
            uint32_t va;
            return mem_addr(op, va) && load(va, op.size / 8, v);
        }
        default: return false;
        }
    };
    auto write_op = [&](const ZydisDecodedOperand& op, uint32_t v) {
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER) {
            const RegRef r = reg_ref(op.reg.value);
            if (r.idx < 0) return false;
            set_reg(r, v);
            return true;
        }
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY && op.mem.type == ZYDIS_MEMOP_TYPE_MEM) {
            uint32_t va;
            return mem_addr(op, va) && store(va, op.size / 8, v);
        }
        return false;
    };
    auto push32 = [&](uint32_t v) {
        if (!store(gp[GP_ESP] - 4, 4, v)) return false;
        gp[GP_ESP] -= 4;
        return true;
    };
    auto pop32 = [&](uint32_t& v) {
        if (!load(gp[GP_ESP], 4, v)) return false;
        gp[GP_ESP] += 4;
        return true;
    };
    auto pure_in = [&](uint8_t length, const ZydisDecodedOperand* ops) {
        const uint16_t port = ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? uint16_t(ops[1].imm.value.u)
                                                                          : uint16_t(gp[GP_EDX]);
        if (!io_read_is_pure(port)) return false;
        const RegRef r = reg_ref(ops[0].reg.value);
        if (r.idx != GP_EAX || r.hi8) return false;
        set_reg(r, io_read(port, r.bits / 8));
        eip += length;
        return true;
    };
    // An HLE call hle_pure_call takes: its result in EDX:EAX or through
    // its first stack argument, and its stdcall cleanup (the return address
    // moved up over the arguments), nothing else.
    auto pure_call = [&](uint8_t length, const ZydisDecodedOperand* ops) {
        HlePureResult r;
        if (!hle_handler || !hle_pure_call || uint8_t(ops[0].imm.value.u) != hle_vector ||
            !hle_pure_call(hle_user, gp[GP_EAX], r))
            return false;
        if (r.to_arg) {
            uint32_t p;
            if (!load(gp[GP_ESP] + 4, 4, p) || !store(p, 4, uint32_t(r.value)) || !store(p + 4, 4, uint32_t(r.value >> 32)))
                return false;
        } else {
            gp[GP_EAX] = uint32_t(r.value);
            gp[GP_EDX] = uint32_t(r.value >> 32);
        }
        if (r.pops) {
            uint32_t ret;
            if (!load(gp[GP_ESP], 4, ret)) return false;
            gp[GP_ESP] += 4u * r.pops;
            if (!store(gp[GP_ESP], 4, ret)) return false;
        }
        eip += length;
        return true;
    };

    poll_path_ = 0;
    for (int n = 0; n < 256; ++n) {
        poll_path_ = (poll_path_ ^ eip) * 0x100000001B3ull;
        // Fetch within the page (an instruction straddling one: no skip).
        uint32_t pa;
        if (!map(eip, 1, false, pa)) return false;
        const unsigned in_page = 0x1000 - (eip & 0xFFF);
        const unsigned avail = in_page < 15 ? in_page : 15;
        if (!in_ram(pa, avail)) return false;
        const uint8_t* code = phys + pa;
        // A wait loop runs the same few instructions proof after proof:
        // decode once into a slot by EIP and use it while the bytes there
        // are unchanged.  The decode depends on the bytes alone (one fixed
        // decoder), and one that fits in `avail` decodes the same from any
        // longer window, so a hit gives exactly what decoding again would.
        PollDecode& d = poll_decode_[((eip >> 3) ^ eip) % poll_decode_.size()];
        if (d.len && d.eip == eip && d.len <= avail && std::memcmp(d.bytes, code, d.len) == 0) {
            if (stats) stats->add(CpuStats::POLL_DECODE_HIT);
        } else {
            if (stats) stats->add(CpuStats::POLL_DECODE_MISS);
            d.len = 0;
            ZydisDecodedInstruction insn;
            ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
            if (decode_guest(decoder, code, avail, insn, ops) != GuestDecode::ok) return false;  // incl. #UD
            d.eip                   = eip;
            d.operand_width         = insn.operand_width;
            d.operand_count_visible = insn.operand_count_visible;
            d.mnemonic              = insn.mnemonic;
            d.attributes            = insn.attributes;
            for (unsigned i = 0; i < 2; ++i) d.ops[i] = i < insn.operand_count ? ops[i] : ZydisDecodedOperand{};
            std::memcpy(d.bytes, code, insn.length);
            d.len = insn.length;
        }
        const ZydisDecodedOperand* ops = d.ops;
        if (d.attributes & (ZYDIS_ATTRIB_HAS_LOCK | ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE |
                            ZYDIS_ATTRIB_HAS_REPNE))
            return false;
        const uint32_t next = eip + d.len;
        const ZydisMnemonic m = d.mnemonic;

        if (at_head && eip == poll_eip && n) {
            // Back at the loop's start.
            return fl == ctx.eflags && vif == ctx.virtual_if && std::memcmp(gp, ctx.gp, sizeof gp) == 0 && undone();
        }
        if (rec) {
            if (rec->n_point == rec->point.size()) return false;
            LoopPoint& pt = rec->point[rec->n_point++];
            pt.eip = eip;
            pt.eflags = fl;
            pt.vif = vif;
            std::memcpy(pt.gp, gp, sizeof gp);
        }
        if (!at_head && eip == poll_eip) {
            // Back at the poll: its IN (or CLI / STI) ends the iteration.
            if (m == ZYDIS_MNEMONIC_CLI || m == ZYDIS_MNEMONIC_STI) {
                vif = m == ZYDIS_MNEMONIC_STI;
                eip = next;
            } else if (m == ZYDIS_MNEMONIC_INT ? !pure_call(d.len, ops) : m != ZYDIS_MNEMONIC_IN || !pure_in(d.len, ops)) {
                return false;
            }
            return eip == ctx.eip && fl == ctx.eflags && vif == ctx.virtual_if &&
                   std::memcmp(gp, ctx.gp, sizeof gp) == 0 && undone();
        }

        uint32_t a = 0, b = 0;
        switch (m) {
        case ZYDIS_MNEMONIC_NOP:
            break;
        case ZYDIS_MNEMONIC_MOV:
            if (!read_op(ops[1], a) || !write_op(ops[0], a)) return false;
            break;
        case ZYDIS_MNEMONIC_MOVZX:
            if (!read_op(ops[1], a) || !write_op(ops[0], a)) return false;
            break;
        case ZYDIS_MNEMONIC_MOVSX:
            if (!read_op(ops[1], a)) return false;
            a = ops[1].size == 8 ? uint32_t(int32_t(int8_t(a))) : uint32_t(int32_t(int16_t(a)));
            if (!write_op(ops[0], a)) return false;
            break;
        case ZYDIS_MNEMONIC_LEA: {
            uint32_t va;
            if (ops[1].mem.segment != ZYDIS_REGISTER_DS && ops[1].mem.segment != ZYDIS_REGISTER_SS &&
                ops[1].mem.segment != ZYDIS_REGISTER_NONE)
                return false;
            if (!mem_addr(ops[1], va) || !write_op(ops[0], va)) return false;
            break;
        }
        case ZYDIS_MNEMONIC_ADD: case ZYDIS_MNEMONIC_ADC: case ZYDIS_MNEMONIC_SUB: case ZYDIS_MNEMONIC_SBB:
        case ZYDIS_MNEMONIC_CMP: case ZYDIS_MNEMONIC_AND: case ZYDIS_MNEMONIC_OR:  case ZYDIS_MNEMONIC_XOR:
        case ZYDIS_MNEMONIC_TEST: {
            const Alu op = m == ZYDIS_MNEMONIC_ADD ? Alu::add : m == ZYDIS_MNEMONIC_ADC ? Alu::adc
                         : m == ZYDIS_MNEMONIC_SUB ? Alu::sub : m == ZYDIS_MNEMONIC_SBB ? Alu::sbb
                         : m == ZYDIS_MNEMONIC_CMP ? Alu::cmp : m == ZYDIS_MNEMONIC_AND ? Alu::and_
                         : m == ZYDIS_MNEMONIC_OR  ? Alu::or_ : m == ZYDIS_MNEMONIC_XOR ? Alu::xor_ : Alu::test;
            if (!read_op(ops[0], a) || !read_op(ops[1], b)) return false;
            // An immediate narrower than the operand is sign-extended.
            if (ops[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) b = uint32_t(ops[1].imm.value.s);
            uint64_t f = fl;
            const uint32_t r = alu_sized(op, ops[0].size, a, b, f);
            fl = uint32_t(f);
            if (op != Alu::cmp && op != Alu::test && !write_op(ops[0], r)) return false;
            break;
        }
        case ZYDIS_MNEMONIC_INC: case ZYDIS_MNEMONIC_DEC: case ZYDIS_MNEMONIC_NEG: {
            if (!read_op(ops[0], a)) return false;
            uint64_t f = fl;
            const uint32_t r = alu_sized(m == ZYDIS_MNEMONIC_INC ? Alu::inc : m == ZYDIS_MNEMONIC_DEC ? Alu::dec
                                                                                                     : Alu::neg,
                                         ops[0].size, a, 0, f);
            fl = uint32_t(f);
            if (!write_op(ops[0], r)) return false;
            break;
        }
        case ZYDIS_MNEMONIC_NOT:
            if (!read_op(ops[0], a) || !write_op(ops[0], ~a)) return false;
            break;
        case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR: {
            // By an immediate or CL (the 1-form has the count as an operand too).
            if (!read_op(ops[0], a) || !read_op(ops[1], b)) return false;
            uint64_t f = fl;
            const uint32_t r = alu_sized(m == ZYDIS_MNEMONIC_SHL ? Alu::shl : m == ZYDIS_MNEMONIC_SHR ? Alu::shr
                                                                                                     : Alu::sar,
                                         ops[0].size, a, b, f);
            fl = uint32_t(f);
            if (!write_op(ops[0], r)) return false;
            break;
        }
        case ZYDIS_MNEMONIC_PUSH:
            if (d.operand_width != 32 || !read_op(ops[0], a)) return false;
            if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) a = uint32_t(ops[0].imm.value.s);
            if (!push32(a)) return false;
            break;
        case ZYDIS_MNEMONIC_POP:
            if (d.operand_width != 32 || ops[0].type != ZYDIS_OPERAND_TYPE_REGISTER) return false;
            if (!pop32(a) || !write_op(ops[0], a)) return false;
            break;
        case ZYDIS_MNEMONIC_PUSHFD:
            if (!push32((fl & ~0x200u) | (vif ? 0x200u : 0u))) return false;
            break;
        case ZYDIS_MNEMONIC_POPFD:
            if (!pop32(a)) return false;
            vif = (a & 0x200u) != 0;
            fl = host_popf(a & ~(0x100u | 0x40000u));
            break;
        case ZYDIS_MNEMONIC_CLI: vif = false; break;
        case ZYDIS_MNEMONIC_STI: vif = true;  break;
        case ZYDIS_MNEMONIC_IN:   // (a port's value is no memory the loop skip can check)
            if (rec || !pure_in(d.len, ops)) return false;
            continue;
        case ZYDIS_MNEMONIC_INT:  // (as IN: a call's result is no memory the loop skip can check)
            if (rec || !pure_call(d.len, ops)) return false;
            continue;
        case ZYDIS_MNEMONIC_JMP:
        case ZYDIS_MNEMONIC_CALL: {
            uint32_t target;
            if (ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && ops[0].imm.is_relative)
                target = next + uint32_t(ops[0].imm.value.s);
            else if (!read_op(ops[0], target) || ops[0].size != 32)
                return false;
            if (m == ZYDIS_MNEMONIC_CALL && !push32(next)) return false;
            eip = target;
            continue;
        }
        case ZYDIS_MNEMONIC_RET: {
            uint32_t target;
            if (!pop32(target)) return false;
            if (d.operand_count_visible && ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE)
                gp[GP_ESP] += uint32_t(ops[0].imm.value.u);
            eip = target;
            continue;
        }
        default:
            if (is_jcc(m)) {
                if (!(ops[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE && ops[0].imm.is_relative)) return false;
                eip = cond_true(m, fl) ? next + uint32_t(ops[0].imm.value.s) : next;
                continue;
            }
            if (is_setcc(m)) {
                if (!write_op(ops[0], cond_true(m, fl) ? 1 : 0)) return false;
                break;
            }
            if (is_cmovcc(m)) {
                // CMOV reads its source either way.
                if (!read_op(ops[1], a)) return false;
                if (cond_true(m, fl) && !write_op(ops[0], a)) return false;
                break;
            }
            return false;
        }
        eip = next;
    }
    return false;
}

#endif
