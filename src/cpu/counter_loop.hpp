#pragma once
// Exact fast-forward of a register counting loop (Executor's Xbox spin
// heuristics).
//
// A loop qualifies only when one trace is the whole loop and the loop
// touches nothing but one register and the flags:
//
//     top: [inc r | dec r | add r, imm | sub r, imm | nop | pause]...
//          [cmp r, imm]
//          jcc top                    ; the last instruction
//
// From r at the loop head, counter_loop_skip() finds the first iteration
// whose branch falls through and sets r to its value before that
// iteration.  Running that one iteration then leaves exactly the registers
// and flags the whole loop would have left.  Loops that never exit, and
// any other shape (memory operands, a second register, a branch elsewhere,
// JP/JNP, 16-bit forms), are left alone.
//
// (Setting r to the compared immediate, as before, overshot when the counter
// is updated before the compare: `inc eax; cmp eax, 32; je` then never met
// 32 again and ran ~2^32 iterations.)
#include "insn_dispatch.hpp"
#include <Zydis/Zydis.h>
#include <cstdint>

namespace counter_loop {

struct Op {             // one counter update: r = r + add (mod 2^32)
    ZydisMnemonic mn;   // INC, DEC, ADD, SUB
    uint32_t imm;       // ADD/SUB immediate (sign-extended)
};

struct Shape {
    ZydisRegister reg = ZYDIS_REGISTER_NONE;   // 32-bit counter register
    Op ops[4];
    int nops = 0;
    bool has_cmp = false;
    uint32_t cmp_imm = 0;
    ZydisMnemonic jcc = ZYDIS_MNEMONIC_INVALID;
    uint32_t step = 0;   // sum of the updates (mod 2^32)
};

// Decode `code` (len bytes at guest `eip`).  True if it is the loop shape
// above, branching back to `eip`.
inline bool match(const ZydisDecoder& dec, const uint8_t* code, uint32_t len, uint32_t eip, Shape& s) {
    s = Shape{};
    uint32_t off = 0;
    bool done = false;
    while (off < len) {
        ZydisDecodedInstruction in;
        ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT];
        if (decode_guest(dec, code + off, len - off, in, ops) != GuestDecode::ok) return false;  // incl. #UD
        if (done) return false;                         // anything after the branch
        const uint32_t next = off + in.length;
        auto is_reg32 = [&](const ZydisDecodedOperand& o) {
            return o.type == ZYDIS_OPERAND_TYPE_REGISTER && o.size == 32 &&
                   o.reg.value >= ZYDIS_REGISTER_EAX && o.reg.value <= ZYDIS_REGISTER_EDI &&
                   o.reg.value != ZYDIS_REGISTER_ESP;
        };
        auto counter = [&](ZydisRegister r) {
            if (s.reg == ZYDIS_REGISTER_NONE) s.reg = r;
            return s.reg == r;
        };
        switch (in.mnemonic) {
        case ZYDIS_MNEMONIC_NOP:
        case ZYDIS_MNEMONIC_PAUSE:
            if (in.operand_count_visible) return false;   // NOP r/m (multi-byte) reads nothing, but keep it simple
            break;
        case ZYDIS_MNEMONIC_INC:
        case ZYDIS_MNEMONIC_DEC:
            if (s.has_cmp || in.operand_count_visible != 1 || !is_reg32(ops[0]) || !counter(ops[0].reg.value) ||
                s.nops == 4) return false;
            s.ops[s.nops++] = { in.mnemonic, 0 };
            s.step += in.mnemonic == ZYDIS_MNEMONIC_INC ? 1u : ~0u;
            break;
        case ZYDIS_MNEMONIC_ADD:
        case ZYDIS_MNEMONIC_SUB:
            if (s.has_cmp || in.operand_count_visible != 2 || !is_reg32(ops[0]) || !counter(ops[0].reg.value) ||
                ops[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || s.nops == 4) return false;
            s.ops[s.nops++] = { in.mnemonic, uint32_t(ops[1].imm.value.u) };
            s.step += in.mnemonic == ZYDIS_MNEMONIC_ADD ? uint32_t(ops[1].imm.value.u)
                                                        : 0u - uint32_t(ops[1].imm.value.u);
            break;
        case ZYDIS_MNEMONIC_CMP:
            if (s.has_cmp || in.operand_count_visible != 2 || !is_reg32(ops[0]) || !counter(ops[0].reg.value) ||
                ops[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE) return false;
            s.has_cmp = true;
            s.cmp_imm = uint32_t(ops[1].imm.value.u);
            break;
        case ZYDIS_MNEMONIC_JB:  case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_JL:  case ZYDIS_MNEMONIC_JLE:
        case ZYDIS_MNEMONIC_JNB: case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_JNLE:
        case ZYDIS_MNEMONIC_JNO: case ZYDIS_MNEMONIC_JNS: case ZYDIS_MNEMONIC_JNZ: case ZYDIS_MNEMONIC_JO:
        case ZYDIS_MNEMONIC_JS:  case ZYDIS_MNEMONIC_JZ: {
            if (ops[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ops[0].imm.is_relative) return false;
            const uint32_t target = eip + next + uint32_t(ops[0].imm.value.u);
            if (target != eip) return false;            // the loop is this trace
            s.jcc = in.mnemonic;
            done = true;
            break;
        }
        default:
            return false;
        }
        off = next;
    }
    if (!done || s.nops == 0 || s.step == 0) return false;
    // Without a compare, a final INC/DEC leaves CF as it came: exact only if
    // no ADD/SUB earlier in the iteration set it.
    if (!s.has_cmp && (s.ops[s.nops - 1].mn == ZYDIS_MNEMONIC_INC || s.ops[s.nops - 1].mn == ZYDIS_MNEMONIC_DEC))
        for (int i = 0; i < s.nops - 1; ++i)
            if (s.ops[i].mn == ZYDIS_MNEMONIC_ADD || s.ops[i].mn == ZYDIS_MNEMONIC_SUB) return false;
    return true;
}

// The flags after one iteration that ends at counter value v.
struct Flags { bool zf, sf, cf, of; };
inline Flags iteration_flags(const Shape& s, uint32_t v, bool cf_in) {
    Flags f{};
    auto sub_flags = [&](uint32_t a, uint32_t b) {
        const uint32_t r = a - b;
        f = { r == 0, (r >> 31) != 0, a < b, (((a ^ b) & (a ^ r)) >> 31) != 0 };
    };
    if (s.has_cmp) { sub_flags(v, s.cmp_imm); return f; }
    // The last update set the flags; INC/DEC keep CF, which is then the
    // loop's incoming CF (match: no ADD/SUB before them).
    const Op& op = s.ops[s.nops - 1];
    const bool cf = cf_in;
    switch (op.mn) {
    case ZYDIS_MNEMONIC_INC: {
        const uint32_t a = v - 1;
        f = { v == 0, (v >> 31) != 0, cf, a == 0x7FFFFFFFu };
        break;
    }
    case ZYDIS_MNEMONIC_DEC: {
        const uint32_t a = v + 1;
        f = { v == 0, (v >> 31) != 0, cf, a == 0x80000000u };
        break;
    }
    case ZYDIS_MNEMONIC_ADD: {
        const uint32_t a = v - op.imm, b = op.imm;
        f = { v == 0, (v >> 31) != 0, v < b, ((~(a ^ b) & (a ^ v)) >> 31) != 0 };
        break;
    }
    default: {   // SUB
        const uint32_t a = v + op.imm;
        sub_flags(a, op.imm);
        break;
    }
    }
    return f;
}

// Whether the branch is taken (the loop continues).
inline bool taken(ZydisMnemonic jcc, const Flags& f) {
    switch (jcc) {
    case ZYDIS_MNEMONIC_JB:   return f.cf;
    case ZYDIS_MNEMONIC_JBE:  return f.cf || f.zf;
    case ZYDIS_MNEMONIC_JL:   return f.sf != f.of;
    case ZYDIS_MNEMONIC_JLE:  return f.zf || f.sf != f.of;
    case ZYDIS_MNEMONIC_JNB:  return !f.cf;
    case ZYDIS_MNEMONIC_JNBE: return !f.cf && !f.zf;
    case ZYDIS_MNEMONIC_JNL:  return f.sf == f.of;
    case ZYDIS_MNEMONIC_JNLE: return !f.zf && f.sf == f.of;
    case ZYDIS_MNEMONIC_JNO:  return !f.of;
    case ZYDIS_MNEMONIC_JNS:  return !f.sf;
    case ZYDIS_MNEMONIC_JNZ:  return !f.zf;
    case ZYDIS_MNEMONIC_JO:   return f.of;
    case ZYDIS_MNEMONIC_JS:   return f.sf;
    default:                  return f.zf;   // JZ
    }
}

// Iterations left from counter value r0 at the loop head: the k >= 1 whose
// branch falls through first.  0 if none within 2^32 iterations (the loop
// does not end by counting) or the search gives up.
//
// The branch depends on the counter only through its order relative to a
// few values (0, 2^31, the compared immediate, the update's immediate, each
// +-2^31, and the neighbours of each for equality), so it is the same for
// every iteration between two of them: the search evaluates one iteration
// per region it enters.
inline uint64_t iterations_left(const Shape& s, uint32_t r0, bool cf_in) {
    const Op& last = s.ops[s.nops - 1];
    const uint32_t c = (last.mn == ZYDIS_MNEMONIC_ADD || last.mn == ZYDIS_MNEMONIC_SUB) ? last.imm : 1u;
    const uint32_t base[] = { 0u, 0x80000000u, s.cmp_imm, s.cmp_imm + 0x80000000u, c, c + 0x80000000u,
                              0u - c, 0x80000000u - c };
    uint32_t b[3 * 8];
    int nb = 0;
    for (uint32_t x : base) { b[nb++] = x - 1; b[nb++] = x; b[nb++] = x + 1; }
    const bool up = int32_t(s.step) > 0;
    const uint32_t mag = up ? s.step : 0u - s.step;
    auto value = [&](uint64_t k) { return uint32_t(r0 + uint32_t(k) * s.step); };
    auto cont = [&](uint64_t k) { return taken(s.jcc, iteration_flags(s, value(k), cf_in)); };
    constexpr uint64_t PERIOD = uint64_t(1) << 32;
    uint64_t k = 1;
    if (!cont(k)) return k;
    for (int guard = 0; guard < 256; ++guard) {
        // The first iteration after k that reaches or passes a boundary.
        const uint32_t vk = value(k);
        uint64_t next = PERIOD + 1;
        for (int i = 0; i < nb; ++i) {
            const uint32_t dist = up ? b[i] - vk : vk - b[i];
            if (dist == 0) continue;
            const uint64_t n = (uint64_t(dist) + mag - 1) / mag;
            if (k + n < next) next = k + n;
        }
        // k may sit on a boundary: k + 1 starts the region before `next`.
        if (next > k + 1) {
            if (k + 1 > PERIOD) return 0;
            if (!cont(k + 1)) return k + 1;
        }
        if (next > PERIOD) return 0;
        k = next;
        if (!cont(k)) return k;
    }
    return 0;
}

} // namespace counter_loop
