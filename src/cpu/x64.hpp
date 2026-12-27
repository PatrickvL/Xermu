#pragma once
// ---------------------------------------------------------------------------
// x64 — a small typed encoder for the x86-64 instructions the JIT emits.
//
// Instead of hand-assembled byte sequences (emit8(0x45); emit8(0x89); ...),
// emitter code names registers and operands and the REX/ModRM/SIB bytes are
// derived in one place:
//
//     x64::mov(e, x64::R9d, x64::R14d);
//     x64::cmp(e, x64::R9d, 0x1000 - size);
//     x64::mov(e, x64::ECX, x64::mem(x64::R13, offsetof(GuestContext, x)));
//
// Functions are templates over the byte sink (anything with emit8/emit32),
// so they can be tested without an Emitter.  Encodings are the standard
// ones (imm8 forms where the immediate fits); code whose exact bytes matter
// (the patchable fastmem sites decoded by the fault handler) keeps its own
// encoders.
// ---------------------------------------------------------------------------

#include <cstdint>

namespace x64 {

enum class Reg : uint8_t {
    rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi,
    r8, r9, r10, r11, r12, r13, r14, r15,
};

// A register used at a given width (32 or 64 bits).
struct Gpr {
    Reg  reg;
    bool wide;  // 64-bit
    uint8_t code() const { return static_cast<uint8_t>(reg); }
};

inline constexpr Gpr RAX{Reg::rax, true},  RCX{Reg::rcx, true},  RDX{Reg::rdx, true},
                     RBX{Reg::rbx, true},  RSP{Reg::rsp, true},  RBP{Reg::rbp, true},
                     RSI{Reg::rsi, true},  RDI{Reg::rdi, true},  R8{Reg::r8, true},
                     R9{Reg::r9, true},    R10{Reg::r10, true},  R11{Reg::r11, true},
                     R12{Reg::r12, true},  R13{Reg::r13, true},  R14{Reg::r14, true},
                     R15{Reg::r15, true};
inline constexpr Gpr EAX{Reg::rax, false}, ECX{Reg::rcx, false}, EDX{Reg::rdx, false},
                     EBX{Reg::rbx, false}, ESP{Reg::rsp, false}, EBP{Reg::rbp, false},
                     ESI{Reg::rsi, false}, EDI{Reg::rdi, false}, R8d{Reg::r8, false},
                     R9d{Reg::r9, false},  R10d{Reg::r10, false}, R11d{Reg::r11, false},
                     R12d{Reg::r12, false}, R13d{Reg::r13, false}, R14d{Reg::r14, false},
                     R15d{Reg::r15, false};

// Memory operand [base + index * scale + disp], or [index * scale + disp32]
// without a base.
struct Mem {
    Reg     base;
    bool    has_index = false;
    Reg     index     = Reg::rax;
    uint8_t scale     = 1;      // 1, 2, 4 or 8
    int32_t disp      = 0;
    bool    has_base  = true;
};

inline Mem mem(Gpr base, int32_t disp = 0) { return Mem{base.reg, false, Reg::rax, 1, disp}; }
inline Mem mem(Gpr base, Gpr index, uint8_t scale, int32_t disp = 0) {
    return Mem{base.reg, true, index.reg, scale, disp};
}
inline Mem mem_index(Gpr index, uint8_t scale, int32_t disp) {  // no base
    return Mem{Reg::rbp, true, index.reg, scale, disp, false};
}

// Condition codes (Jcc/SETcc/CMOVcc low nibble).
enum class Cond : uint8_t { o, no, b, ae, e, ne, be, a, s, ns, p, np, l, ge, le, g };

// ALU operations of the 81/83 /n group.
enum class Alu : uint8_t { add = 0, or_ = 1, adc = 2, sbb = 3, and_ = 4, sub = 5, xor_ = 6, cmp = 7 };

namespace detail {

inline uint8_t low3(uint8_t r) { return r & 7; }
inline bool    ext(uint8_t r)  { return r >= 8; }

template <class Sink>
void rex(Sink& s, bool w, uint8_t reg, uint8_t index, uint8_t base, bool force = false) {
    uint8_t b = uint8_t(0x40 | (w ? 8 : 0) | (ext(reg) ? 4 : 0) | (ext(index) ? 2 : 0) | (ext(base) ? 1 : 0));
    if (b != 0x40 || force) s.emit8(b);
}

// ModRM (+ SIB + displacement) for `regfield` and a memory operand.
template <class Sink>
void modrm_mem(Sink& s, uint8_t regfield, const Mem& m) {
    if (!m.has_base) {  // mod=00 rm=100, SIB base=101: [index*scale + disp32]
        const uint8_t ss = m.scale == 8 ? 3 : m.scale == 4 ? 2 : m.scale == 2 ? 1 : 0;
        s.emit8(uint8_t((low3(regfield) << 3) | 4));
        s.emit8(uint8_t((ss << 6) | (low3(static_cast<uint8_t>(m.index)) << 3) | 5));
        s.emit32(uint32_t(m.disp));
        return;
    }
    const uint8_t base = static_cast<uint8_t>(m.base);
    const bool need_sib = m.has_index || low3(base) == 4;          // RSP/R12 base
    uint8_t mod;
    if (m.disp == 0 && low3(base) != 5)       mod = 0;              // RBP/R13 need a disp
    else if (m.disp >= -128 && m.disp <= 127) mod = 1;
    else                                      mod = 2;
    s.emit8(uint8_t((mod << 6) | (low3(regfield) << 3) | (need_sib ? 4 : low3(base))));
    if (need_sib) {
        const uint8_t ss = m.scale == 8 ? 3 : m.scale == 4 ? 2 : m.scale == 2 ? 1 : 0;
        const uint8_t idx = m.has_index ? low3(static_cast<uint8_t>(m.index)) : 4;  // 4: none
        s.emit8(uint8_t((ss << 6) | (idx << 3) | low3(base)));
    }
    if (mod == 1) s.emit8(uint8_t(int8_t(m.disp)));
    if (mod == 2) s.emit32(uint32_t(m.disp));
}

template <class Sink>
void op_mem(Sink& s, bool w, uint8_t opcode, uint8_t regfield, const Mem& m, bool two_byte = false) {
    rex(s, w, regfield, m.has_index ? static_cast<uint8_t>(m.index) : 0,
        m.has_base ? static_cast<uint8_t>(m.base) : 0);
    if (two_byte) s.emit8(0x0F);
    s.emit8(opcode);
    modrm_mem(s, regfield, m);
}

// opcode with ModRM mod=11: `reg` in the reg field, `rm` in r/m.
template <class Sink>
void op_rr(Sink& s, bool w, uint8_t opcode, uint8_t reg, uint8_t rm) {
    rex(s, w, reg, 0, rm);
    s.emit8(opcode);
    s.emit8(uint8_t(0xC0 | (low3(reg) << 3) | low3(rm)));
}

} // namespace detail

// ---- moves ------------------------------------------------------------------

template <class Sink> void mov(Sink& s, Gpr dst, Gpr src) {         // 89 /r
    detail::op_rr(s, dst.wide, 0x89, src.code(), dst.code());
}
template <class Sink> void mov(Sink& s, Gpr dst, const Mem& src) {  // 8B /r
    detail::op_mem(s, dst.wide, 0x8B, dst.code(), src);
}
template <class Sink> void mov(Sink& s, const Mem& dst, Gpr src) {  // 89 /r
    detail::op_mem(s, src.wide, 0x89, src.code(), dst);
}
template <class Sink> void mov(Sink& s, Gpr dst, uint32_t imm) {      // B8+r id (32-bit)
    detail::rex(s, false, 0, 0, dst.code());
    s.emit8(uint8_t(0xB8 | detail::low3(dst.code())));
    s.emit32(imm);
}
template <class Sink> void movabs(Sink& s, Gpr dst, uint64_t imm) {   // REX.W B8+r io
    detail::rex(s, true, 0, 0, dst.code());
    s.emit8(uint8_t(0xB8 | detail::low3(dst.code())));
    s.emit32(uint32_t(imm));
    s.emit32(uint32_t(imm >> 32));
}
template <class Sink> void mov_imm32(Sink& s, const Mem& dst, uint32_t imm) {  // C7 /0 id (dword)
    detail::op_mem(s, false, 0xC7, 0, dst);
    s.emit32(imm);
}
template <class Sink> void mov_imm8(Sink& s, const Mem& dst, uint8_t imm) {    // C6 /0 ib (byte)
    detail::op_mem(s, false, 0xC6, 0, dst);
    s.emit8(imm);
}
template <class Sink> void lea(Sink& s, Gpr dst, const Mem& src) {  // 8D /r
    detail::op_mem(s, dst.wide, 0x8D, dst.code(), src);
}
template <class Sink> void xchg(Sink& s, Gpr a, Gpr b) {            // 90+r or 87 /r
    if (a.reg == Reg::rax || b.reg == Reg::rax) {
        const uint8_t other = a.reg == Reg::rax ? b.code() : a.code();
        detail::rex(s, a.wide, 0, 0, other);
        s.emit8(uint8_t(0x90 | detail::low3(other)));
    } else {
        detail::op_rr(s, a.wide, 0x87, b.code(), a.code());
    }
}

// ---- arithmetic -------------------------------------------------------------

template <class Sink> void alu(Sink& s, Alu op, Gpr dst, int32_t imm) {   // 83 /n ib | 81 /n id
    const bool small = imm >= -128 && imm <= 127;
    detail::op_rr(s, dst.wide, small ? 0x83 : 0x81, static_cast<uint8_t>(op), dst.code());
    if (small) s.emit8(uint8_t(int8_t(imm))); else s.emit32(uint32_t(imm));
}
template <class Sink> void alu(Sink& s, Alu op, Gpr dst, Gpr src) {       // 01/09/.../39 /r
    detail::op_rr(s, dst.wide, uint8_t(static_cast<uint8_t>(op) * 8 + 1), src.code(), dst.code());
}
template <class Sink> void and_(Sink& s, Gpr dst, int32_t imm) { alu(s, Alu::and_, dst, imm); }
template <class Sink> void or_(Sink& s, Gpr dst, Gpr src)      { alu(s, Alu::or_, dst, src); }
template <class Sink> void cmp(Sink& s, Gpr dst, int32_t imm)  { alu(s, Alu::cmp, dst, imm); }
// CMP r32, dword [mem]  (3B /r)
template <class Sink> void cmp(Sink& s, Gpr a, const Mem& b) {
    detail::op_mem(s, a.wide, 0x3B, a.code(), b);
}
// ADD r32, dword [mem]  (03 /r)
template <class Sink> void add(Sink& s, Gpr a, const Mem& b) {
    detail::op_mem(s, a.wide, 0x03, a.code(), b);
}
// <op> dword [mem], imm8 sign-extended  (83 /n ib)
template <class Sink> void alu_dword(Sink& s, Alu op, const Mem& m, int8_t imm) {
    detail::op_mem(s, false, 0x83, static_cast<uint8_t>(op), m);
    s.emit8(uint8_t(imm));
}
// CMP byte [mem], imm8  (80 /7 ib)
template <class Sink> void cmp_byte(Sink& s, const Mem& m, uint8_t imm) {
    detail::op_mem(s, false, 0x80, 7, m);
    s.emit8(imm);
}
// CMP dword [mem], imm8 sign-extended  (83 /7 ib)
template <class Sink> void cmp_dword(Sink& s, const Mem& m, int8_t imm) {
    detail::op_mem(s, false, 0x83, 7, m);
    s.emit8(uint8_t(imm));
}
template <class Sink> void shr(Sink& s, Gpr dst, uint8_t count) {        // C1 /5 ib
    detail::op_rr(s, dst.wide, 0xC1, 5, dst.code());
    s.emit8(count);
}
template <class Sink> void shl(Sink& s, Gpr dst, uint8_t count) {        // C1 /4 ib
    detail::op_rr(s, dst.wide, 0xC1, 4, dst.code());
    s.emit8(count);
}
template <class Sink> void imul(Sink& s, Gpr dst, Gpr src, int32_t imm) {  // 69 /r id
    detail::op_rr(s, dst.wide, 0x69, dst.code(), src.code());
    s.emit32(uint32_t(imm));
}
template <class Sink> void inc(Sink& s, Gpr r) { detail::op_rr(s, r.wide, 0xFF, 0, r.code()); }  // FF /0
template <class Sink> void inc_qword(Sink& s, const Mem& m) { detail::op_mem(s, true, 0xFF, 0, m); }  // REX.W FF /0
// The flag-neutral forms below serve the soft-TLB lookup with live guest flags.
// NOT r32  (F7 /2)
template <class Sink> void not_(Sink& s, Gpr r) { detail::op_rr(s, r.wide, 0xF7, 2, r.code()); }
// MOVZX r32, r16  (0F B7 /r)
template <class Sink> void movzx_w(Sink& s, Gpr dst, Gpr src) {
    detail::rex(s, false, dst.code(), 0, src.code());
    s.emit8(0x0F); s.emit8(0xB7);
    s.emit8(uint8_t(0xC0 | (detail::low3(dst.code()) << 3) | detail::low3(src.code())));
}
// SHRX r32, r32, r32 (BMI2; VEX.LZ.F2.0F38.W0 F7 /r): dst = src >> (cnt & 31), flags kept.
template <class Sink> void shrx(Sink& s, Gpr dst, Gpr src, Gpr cnt) {
    s.emit8(0xC4);
    s.emit8(uint8_t((detail::ext(dst.code()) ? 0 : 0x80) | 0x40 | (detail::ext(src.code()) ? 0 : 0x20) | 0x02));
    s.emit8(uint8_t(((~cnt.code() & 0xF) << 3) | 0x03));   // W0, vvvv = ~cnt, L0, pp = F2
    s.emit8(0xF7);
    s.emit8(uint8_t(0xC0 | (detail::low3(dst.code()) << 3) | detail::low3(src.code())));
}
// RORX r64, r64, imm8 (BMI2; VEX.LZ.F2.0F3A.W1 F0 /r ib): dst = src rotated
// right by imm, flags kept.
template <class Sink> void rorx64(Sink& s, Gpr dst, Gpr src, uint8_t imm) {
    s.emit8(0xC4);
    s.emit8(uint8_t((detail::ext(dst.code()) ? 0 : 0x80) | 0x40 | (detail::ext(src.code()) ? 0 : 0x20) | 0x03));
    s.emit8(uint8_t(0x80 | (0xF << 3) | 0x03));            // W1, vvvv = 1111, L0, pp = F2
    s.emit8(0xF0);
    s.emit8(uint8_t(0xC0 | (detail::low3(dst.code()) << 3) | detail::low3(src.code())));
    s.emit8(imm);
}
// JRCXZ rel8  (E3 cb)
template <class Sink> void jrcxz8(Sink& s, int8_t rel) { s.emit8(0xE3); s.emit8(uint8_t(rel)); }
template <class Sink> void dec(Sink& s, Gpr r) { detail::op_rr(s, r.wide, 0xFF, 1, r.code()); }  // FF /1
template <class Sink> void test(Sink& s, Gpr a, Gpr b) {                  // 85 /r
    detail::op_rr(s, a.wide, 0x85, b.code(), a.code());
}
// MOV byte [mem], r8: the low byte of `src` (with a REX prefix for codes 4-7,
// i.e. SPL/BPL/SIL/DIL rather than AH..BH).
template <class Sink> void mov_byte(Sink& s, const Mem& dst, Gpr src) {   // 88 /r
    detail::rex(s, false, src.code(), dst.has_index ? static_cast<uint8_t>(dst.index) : 0,
                dst.has_base ? static_cast<uint8_t>(dst.base) : 0, src.code() >= 4);
    s.emit8(0x88);
    detail::modrm_mem(s, src.code(), dst);
}

// ---- SSE ------------------------------------------------------------------------

// MOVUPS [mem], xmm  (0F 11 /r)  and  MOVUPS xmm, [mem]  (0F 10 /r);
// `xmm` is the register number (0-15).
template <class Sink> void movups(Sink& s, const Mem& dst, uint8_t xmm) {
    detail::op_mem(s, false, 0x11, xmm, dst, /*two_byte=*/true);
}
template <class Sink> void movups(Sink& s, uint8_t xmm, const Mem& src) {
    detail::op_mem(s, false, 0x10, xmm, src, /*two_byte=*/true);
}

// ---- stack and calls ------------------------------------------------------------

template <class Sink> void push(Sink& s, Gpr r) {                  // 50+r (64-bit)
    detail::rex(s, false, 0, 0, r.code());
    s.emit8(uint8_t(0x50 | detail::low3(r.code())));
}
template <class Sink> void pop(Sink& s, Gpr r) {                   // 58+r (64-bit)
    detail::rex(s, false, 0, 0, r.code());
    s.emit8(uint8_t(0x58 | detail::low3(r.code())));
}
template <class Sink> void call(Sink& s, Gpr target) {             // FF /2
    detail::op_rr(s, false, 0xFF, 2, target.code());
}
template <class Sink> void jmp(Sink& s, Gpr target) {              // FF /4
    detail::op_rr(s, false, 0xFF, 4, target.code());
}
// Relative jumps; the displacement is usually patched once the target is
// known (Emitter::patch_rel32, or a rel8 byte).
template <class Sink> void jmp32(Sink& s, int32_t rel = 0) { s.emit8(0xE9); s.emit32(uint32_t(rel)); }
template <class Sink> void jcc32(Sink& s, Cond c, int32_t rel = 0) {
    s.emit8(0x0F); s.emit8(uint8_t(0x80 | static_cast<uint8_t>(c))); s.emit32(uint32_t(rel));
}
template <class Sink> void jcc8(Sink& s, Cond c, int8_t rel = 0) {
    s.emit8(uint8_t(0x70 | static_cast<uint8_t>(c))); s.emit8(uint8_t(rel));
}
template <class Sink> void jrcxz(Sink& s, int8_t rel = 0) { s.emit8(0xE3); s.emit8(uint8_t(rel)); }
template <class Sink> void pushfq(Sink& s) { s.emit8(0x9C); }
template <class Sink> void popfq(Sink& s)  { s.emit8(0x9D); }

// ---- flags --------------------------------------------------------------------

template <class Sink> void lahf(Sink& s)   { s.emit8(0x9F); }
template <class Sink> void sahf(Sink& s)   { s.emit8(0x9E); }
template <class Sink> void seto_al(Sink& s) { s.emit8(0x0F); s.emit8(0x90); s.emit8(0xC0); }
template <class Sink> void add_al(Sink& s, uint8_t imm) { s.emit8(0x04); s.emit8(imm); }
template <class Sink> void cld(Sink& s)    { s.emit8(0xFC); }
template <class Sink> void ret(Sink& s)    { s.emit8(0xC3); }

} // namespace x64
