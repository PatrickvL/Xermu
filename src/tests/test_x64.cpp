// Checks x64.hpp against Zydis: every form is encoded with every register
// (and many base/index/scale/displacement combinations), decoded again, and
// the decoded instruction compared with what was asked for.

#include "x64.hpp"

#include <Zydis/Zydis.h>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

struct Sink {
    std::vector<uint8_t> bytes;
    void emit8(uint8_t v)   { bytes.push_back(v); }
    void emit32(uint32_t v) { for (int i = 0; i < 4; ++i) bytes.push_back(uint8_t(v >> (8 * i))); }
};

int g_checks = 0, g_failures = 0;
ZydisDecoder g_dec;

ZydisRegister zreg(x64::Gpr r) {
    const int n = static_cast<int>(r.reg);
    return ZydisRegister((r.wide ? ZYDIS_REGISTER_RAX : ZYDIS_REGISTER_EAX) + n);
}
ZydisRegister zreg64(x64::Reg r) { return ZydisRegister(ZYDIS_REGISTER_RAX + static_cast<int>(r)); }

struct Decoded {
    bool ok = false;
    ZydisDecodedInstruction insn{};
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
};

Decoded decode(const Sink& s) {
    Decoded d;
    d.ok = ZYAN_SUCCESS(ZydisDecoderDecodeFull(&g_dec, s.bytes.data(), s.bytes.size(), &d.insn, d.ops)) &&
           d.insn.length == s.bytes.size();  // exactly one instruction
    return d;
}

void expect(bool ok, const char* what, const Sink& s) {
    ++g_checks;
    if (ok) return;
    ++g_failures;
    if (g_failures <= 20) {
        std::printf("FAIL %s:", what);
        for (uint8_t b : s.bytes) std::printf(" %02X", b);
        std::printf("\n");
    }
}

bool mem_matches(const ZydisDecodedOperand& op, const x64::Mem& m) {
    return op.type == ZYDIS_OPERAND_TYPE_MEMORY &&
           op.mem.base == (m.has_base ? zreg64(m.base) : ZYDIS_REGISTER_NONE) &&
           op.mem.index == (m.has_index ? zreg64(m.index) : ZYDIS_REGISTER_NONE) &&
           (!m.has_index || op.mem.scale == m.scale) &&
           op.mem.disp.value == m.disp;
}

const x64::Reg ALL[16] = {
    x64::Reg::rax, x64::Reg::rcx, x64::Reg::rdx, x64::Reg::rbx, x64::Reg::rsp, x64::Reg::rbp,
    x64::Reg::rsi, x64::Reg::rdi, x64::Reg::r8,  x64::Reg::r9,  x64::Reg::r10, x64::Reg::r11,
    x64::Reg::r12, x64::Reg::r13, x64::Reg::r14, x64::Reg::r15,
};

std::vector<x64::Mem> memory_operands() {
    std::vector<x64::Mem> v;
    const int32_t disps[] = { 0, 8, -8, 127, -128, 0x1000, -0x12345 };
    for (x64::Reg b : ALL)
        for (int32_t d : disps) v.push_back(x64::Mem{b, false, x64::Reg::rax, 1, d});
    for (x64::Reg b : ALL)
        for (x64::Reg i : ALL) {
            if (i == x64::Reg::rsp) continue;  // not encodable as an index
            for (uint8_t sc : { 1, 2, 4, 8 })
                v.push_back(x64::Mem{b, true, i, sc, sc == 8 ? 0x100 : 0});
        }
    for (x64::Reg i : ALL) {  // no base: [index*scale + disp32]
        if (i == x64::Reg::rsp) continue;
        for (uint8_t sc : { 1, 2, 4, 8 })
            v.push_back(x64::Mem{x64::Reg::rbp, true, i, sc, -0x1234, false});
    }
    return v;
}

} // namespace

int main() {
    ZydisDecoderInit(&g_dec, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
    const auto mems = memory_operands();

    for (bool wide : { false, true }) {
        for (x64::Reg a : ALL) {
            const x64::Gpr ra{a, wide};
            for (x64::Reg b : ALL) {
                const x64::Gpr rb{b, wide};
                Sink s; x64::mov(s, ra, rb);
                Decoded d = decode(s);
                expect(d.ok && d.insn.mnemonic == ZYDIS_MNEMONIC_MOV &&
                       d.ops[0].reg.value == zreg(ra) && d.ops[1].reg.value == zreg(rb), "mov r,r", s);

                Sink x; x64::xchg(x, ra, rb);
                d = decode(x);
                bool regs = (d.ops[0].reg.value == zreg(ra) && d.ops[1].reg.value == zreg(rb)) ||
                            (d.ops[0].reg.value == zreg(rb) && d.ops[1].reg.value == zreg(ra));
                expect(d.ok && (d.insn.mnemonic == ZYDIS_MNEMONIC_XCHG ||
                                (a == b && a == x64::Reg::rax && d.insn.mnemonic == ZYDIS_MNEMONIC_NOP)) &&
                       (regs || a == b), "xchg r,r", x);

                for (x64::Alu op : { x64::Alu::add, x64::Alu::or_, x64::Alu::and_, x64::Alu::sub,
                                     x64::Alu::xor_, x64::Alu::cmp }) {
                    Sink t; x64::alu(t, op, ra, rb);
                    d = decode(t);
                    expect(d.ok && d.ops[0].reg.value == zreg(ra) && d.ops[1].reg.value == zreg(rb),
                           "alu r,r", t);
                }
            }
            for (int32_t imm : { 0, 1, -1, 127, -128, 128, 0xFFF, 0x7FFFFFFF }) {
                for (x64::Alu op : { x64::Alu::add, x64::Alu::and_, x64::Alu::sub, x64::Alu::cmp }) {
                    Sink s; x64::alu(s, op, ra, imm);
                    Decoded d = decode(s);
                    const int64_t want = wide ? int64_t(imm) : int64_t(int32_t(imm));
                    expect(d.ok && d.ops[0].reg.value == zreg(ra) &&
                           (d.ops[1].imm.value.s == want ||
                            (!wide && uint32_t(d.ops[1].imm.value.u) == uint32_t(imm))),
                           "alu r,imm", s);
                }
            }
            Sink mi; x64::mov(mi, x64::Gpr{a, false}, 0x89ABCDEFu);
            Decoded di = decode(mi);
            expect(di.ok && di.insn.mnemonic == ZYDIS_MNEMONIC_MOV &&
                   di.ops[0].reg.value == zreg(x64::Gpr{a, false}) &&
                   uint32_t(di.ops[1].imm.value.u) == 0x89ABCDEFu, "mov r32,imm32", mi);
            Sink ma; x64::movabs(ma, x64::Gpr{a, true}, 0x0123456789ABCDEFull);
            di = decode(ma);
            expect(di.ok && di.insn.mnemonic == ZYDIS_MNEMONIC_MOV &&
                   di.ops[0].reg.value == zreg(x64::Gpr{a, true}) &&
                   di.ops[1].imm.value.u == 0x0123456789ABCDEFull, "movabs r64,imm64", ma);
            Sink pu; x64::push(pu, x64::Gpr{a, true});
            di = decode(pu);
            expect(di.ok && di.insn.mnemonic == ZYDIS_MNEMONIC_PUSH &&
                   di.ops[0].reg.value == zreg64(a), "push r64", pu);
            Sink po; x64::pop(po, x64::Gpr{a, true});
            di = decode(po);
            expect(di.ok && di.insn.mnemonic == ZYDIS_MNEMONIC_POP &&
                   di.ops[0].reg.value == zreg64(a), "pop r64", po);
            Sink ca; x64::call(ca, x64::Gpr{a, true});
            di = decode(ca);
            expect(di.ok && di.insn.mnemonic == ZYDIS_MNEMONIC_CALL &&
                   di.ops[0].reg.value == zreg64(a), "call r64", ca);

            Sink jr; x64::jmp(jr, x64::Gpr{a, true});
            di = decode(jr);
            expect(di.ok && di.insn.mnemonic == ZYDIS_MNEMONIC_JMP &&
                   di.ops[0].reg.value == zreg64(a), "jmp r64", jr);
            Sink in; x64::inc(in, ra);
            di = decode(in);
            expect(di.ok && di.insn.mnemonic == ZYDIS_MNEMONIC_INC && di.ops[0].reg.value == zreg(ra), "inc r", in);
            Sink de; x64::dec(de, ra);
            di = decode(de);
            expect(di.ok && di.insn.mnemonic == ZYDIS_MNEMONIC_DEC && di.ops[0].reg.value == zreg(ra), "dec r", de);
            Sink sl; x64::shl(sl, ra, 4);
            di = decode(sl);
            expect(di.ok && di.insn.mnemonic == ZYDIS_MNEMONIC_SHL && di.ops[0].reg.value == zreg(ra) &&
                   di.ops[1].imm.value.u == 4, "shl r,imm", sl);
            for (x64::Reg b : ALL) {
                Sink te; x64::test(te, ra, x64::Gpr{b, wide});
                di = decode(te);
                const bool regs = (di.ops[0].reg.value == zreg(ra) && di.ops[1].reg.value == zreg(x64::Gpr{b, wide})) ||
                                  (di.ops[1].reg.value == zreg(ra) && di.ops[0].reg.value == zreg(x64::Gpr{b, wide}));
                expect(di.ok && di.insn.mnemonic == ZYDIS_MNEMONIC_TEST && regs, "test r,r", te);
            }

            Sink sh; x64::shr(sh, ra, 12);
            Decoded d = decode(sh);
            expect(d.ok && d.insn.mnemonic == ZYDIS_MNEMONIC_SHR && d.ops[0].reg.value == zreg(ra) &&
                   d.ops[1].imm.value.u == 12, "shr r,imm", sh);

            for (const x64::Mem& m : mems) {
                Sink l; x64::mov(l, ra, m);
                d = decode(l);
                expect(d.ok && d.insn.mnemonic == ZYDIS_MNEMONIC_MOV &&
                       d.ops[0].reg.value == zreg(ra) && mem_matches(d.ops[1], m), "mov r,[m]", l);
                Sink st; x64::mov(st, m, ra);
                d = decode(st);
                expect(d.ok && d.insn.mnemonic == ZYDIS_MNEMONIC_MOV &&
                       mem_matches(d.ops[0], m) && d.ops[1].reg.value == zreg(ra), "mov [m],r", st);
                Sink le; x64::lea(le, ra, m);
                d = decode(le);
                expect(d.ok && d.insn.mnemonic == ZYDIS_MNEMONIC_LEA &&
                       d.ops[0].reg.value == zreg(ra) && mem_matches(d.ops[1], m), "lea r,[m]", le);
                Sink c; x64::cmp(c, ra, m);
                d = decode(c);
                expect(d.ok && d.insn.mnemonic == ZYDIS_MNEMONIC_CMP &&
                       d.ops[0].reg.value == zreg(ra) && mem_matches(d.ops[1], m), "cmp r,[m]", c);
            }
        }
    }
    for (const x64::Mem& m : mems) {
        Sink a; x64::cmp_byte(a, m, 0x5A);
        Decoded d = decode(a);
        expect(d.ok && d.insn.mnemonic == ZYDIS_MNEMONIC_CMP && mem_matches(d.ops[0], m) &&
               d.ops[0].size == 8 && d.ops[1].imm.value.u == 0x5A, "cmp byte [m],imm", a);
        Sink b; x64::cmp_dword(b, m, -2);
        d = decode(b);
        expect(d.ok && d.insn.mnemonic == ZYDIS_MNEMONIC_CMP && mem_matches(d.ops[0], m) &&
               d.ops[0].size == 32 && d.ops[1].imm.value.s == -2, "cmp dword [m],imm8", b);
        for (x64::Alu op : { x64::Alu::add, x64::Alu::sub }) {
            Sink t; x64::alu_dword(t, op, m, 4);
            d = decode(t);
            expect(d.ok && d.insn.mnemonic == (op == x64::Alu::add ? ZYDIS_MNEMONIC_ADD : ZYDIS_MNEMONIC_SUB) &&
                   mem_matches(d.ops[0], m) && d.ops[0].size == 32 && d.ops[1].imm.value.s == 4,
                   "alu dword [m],imm8", t);
        }
        Sink c; x64::mov_imm32(c, m, 0xDEADBEEF);
        d = decode(c);
        expect(d.ok && d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && mem_matches(d.ops[0], m) &&
               d.ops[0].size == 32 && uint32_t(d.ops[1].imm.value.u) == 0xDEADBEEF, "mov [m],imm32", c);
    }

    static const ZydisRegister byte_regs[16] = {
        ZYDIS_REGISTER_AL, ZYDIS_REGISTER_CL, ZYDIS_REGISTER_DL, ZYDIS_REGISTER_BL,
        ZYDIS_REGISTER_SPL, ZYDIS_REGISTER_BPL, ZYDIS_REGISTER_SIL, ZYDIS_REGISTER_DIL,
        ZYDIS_REGISTER_R8B, ZYDIS_REGISTER_R9B, ZYDIS_REGISTER_R10B, ZYDIS_REGISTER_R11B,
        ZYDIS_REGISTER_R12B, ZYDIS_REGISTER_R13B, ZYDIS_REGISTER_R14B, ZYDIS_REGISTER_R15B };
    for (int r = 0; r < 16; ++r)
        for (const x64::Mem& m : mems) {
            Sink b; x64::mov_byte(b, m, x64::Gpr{ALL[r], false});
            Decoded d = decode(b);
            expect(d.ok && d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && mem_matches(d.ops[0], m) &&
                   d.ops[0].size == 8 && d.ops[1].reg.value == byte_regs[r], "mov byte [m],r8", b);
        }
    for (int c = 0; c < 16; ++c) {
        static const ZydisMnemonic jcc[16] = {
            ZYDIS_MNEMONIC_JO, ZYDIS_MNEMONIC_JNO, ZYDIS_MNEMONIC_JB, ZYDIS_MNEMONIC_JNB,
            ZYDIS_MNEMONIC_JZ, ZYDIS_MNEMONIC_JNZ, ZYDIS_MNEMONIC_JBE, ZYDIS_MNEMONIC_JNBE,
            ZYDIS_MNEMONIC_JS, ZYDIS_MNEMONIC_JNS, ZYDIS_MNEMONIC_JP, ZYDIS_MNEMONIC_JNP,
            ZYDIS_MNEMONIC_JL, ZYDIS_MNEMONIC_JNL, ZYDIS_MNEMONIC_JLE, ZYDIS_MNEMONIC_JNLE };
        Sink j32; x64::jcc32(j32, x64::Cond(c), 0x1234);
        Decoded d = decode(j32);
        expect(d.ok && d.insn.mnemonic == jcc[c] && d.ops[0].imm.value.s == 0x1234, "jcc rel32", j32);
        Sink j8; x64::jcc8(j8, x64::Cond(c), -5);
        d = decode(j8);
        expect(d.ok && d.insn.mnemonic == jcc[c] && d.ops[0].imm.value.s == -5, "jcc rel8", j8);
    }
    for (uint8_t x = 0; x < 16; ++x)
        for (const x64::Mem& m : mems) {
            Sink st; x64::movups(st, m, x);
            Decoded d = decode(st);
            expect(d.ok && d.insn.mnemonic == ZYDIS_MNEMONIC_MOVUPS && mem_matches(d.ops[0], m) &&
                   d.ops[1].reg.value == ZydisRegister(ZYDIS_REGISTER_XMM0 + x), "movups [m],xmm", st);
            Sink ld; x64::movups(ld, x, m);
            d = decode(ld);
            expect(d.ok && d.insn.mnemonic == ZYDIS_MNEMONIC_MOVUPS && mem_matches(d.ops[1], m) &&
                   d.ops[0].reg.value == ZydisRegister(ZYDIS_REGISTER_XMM0 + x), "movups xmm,[m]", ld);
        }
    Sink jm; x64::jmp32(jm, -100);
    Decoded dj = decode(jm);
    expect(dj.ok && dj.insn.mnemonic == ZYDIS_MNEMONIC_JMP && dj.ops[0].imm.value.s == -100, "jmp rel32", jm);
    Sink jc; x64::jrcxz(jc, 7);
    dj = decode(jc);
    expect(dj.ok && dj.insn.mnemonic == ZYDIS_MNEMONIC_JRCXZ && dj.ops[0].imm.value.s == 7, "jrcxz", jc);

    std::printf("x64 encoder: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
