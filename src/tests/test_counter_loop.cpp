// counter_loop.hpp: the exact fast-forward of counting loops.  Each case is
// checked against a brute-force run of the loop (its own x86 flag
// arithmetic, independent of counter_loop's): the iteration count and the
// final counter and flags must match, and shapes that are not one trace
// counting one register must not match.
#include "cpu/counter_loop.hpp"
#include "cpu/insn_dispatch.hpp"
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { ++failures; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

struct Insn { enum K { INC, DEC, ADD, SUB, CMP } k; uint32_t imm; };

struct Loop {
    unsigned reg;                 // 0..7 (not 4)
    std::vector<Insn> body;       // updates, then an optional CMP
    uint8_t cc;                   // Jcc condition (0x0-0xF, not 0xA/0xB)
};

// x86 bytes of the loop at offset 0, branching back to 0.
std::vector<uint8_t> encode(const Loop& l) {
    std::vector<uint8_t> b;
    for (const Insn& i : l.body) {
        switch (i.k) {
        case Insn::INC: b.push_back(uint8_t(0x40 + l.reg)); break;
        case Insn::DEC: b.push_back(uint8_t(0x48 + l.reg)); break;
        case Insn::ADD: case Insn::SUB: case Insn::CMP: {
            const uint8_t ext = i.k == Insn::ADD ? 0 : i.k == Insn::SUB ? 5 : 7;
            if (int32_t(i.imm) >= -128 && int32_t(i.imm) <= 127) {
                b.push_back(0x83); b.push_back(uint8_t(0xC0 | (ext << 3) | l.reg)); b.push_back(uint8_t(i.imm));
            } else {
                b.push_back(0x81); b.push_back(uint8_t(0xC0 | (ext << 3) | l.reg));
                for (int s = 0; s < 32; s += 8) b.push_back(uint8_t(i.imm >> s));
            }
            break;
        }
        }
    }
    const int rel = -int(b.size() + 2);
    b.push_back(uint8_t(0x70 + l.cc)); b.push_back(uint8_t(rel));
    return b;
}

struct F { bool cf, zf, sf, of; };

// One iteration from r (flags f in), x86 semantics.
void step(const Loop& l, uint32_t& r, F& f) {
    for (const Insn& i : l.body) {
        const uint32_t a = r;
        switch (i.k) {
        case Insn::INC: r = a + 1; f.zf = r == 0; f.sf = r >> 31; f.of = a == 0x7FFFFFFF; break;
        case Insn::DEC: r = a - 1; f.zf = r == 0; f.sf = r >> 31; f.of = a == 0x80000000; break;
        case Insn::ADD: {
            const uint64_t w = uint64_t(a) + i.imm; r = uint32_t(w);
            f.cf = w >> 32; f.zf = r == 0; f.sf = r >> 31;
            f.of = (int64_t(int32_t(a)) + int32_t(i.imm)) != int32_t(r); break;
        }
        case Insn::SUB: case Insn::CMP: {
            const uint32_t v = a - i.imm;
            f.cf = a < i.imm; f.zf = v == 0; f.sf = v >> 31;
            f.of = (int64_t(int32_t(a)) - int32_t(i.imm)) != int32_t(v);
            if (i.k == Insn::SUB) r = v;
            break;
        }
        }
    }
}

bool cond(uint8_t cc, const F& f) {
    bool t = false;
    switch (cc >> 1) {
    case 0: t = f.of; break;            // O
    case 1: t = f.cf; break;            // B
    case 2: t = f.zf; break;            // Z
    case 3: t = f.cf || f.zf; break;    // BE
    case 4: t = f.sf; break;            // S
    case 6: t = f.sf != f.of; break;    // L
    case 7: t = f.zf || f.sf != f.of; break;   // LE
    }
    return (cc & 1) ? !t : t;
}

// Brute force: iterations until the branch falls through (0: not within `limit`).
uint64_t brute(const Loop& l, uint32_t r0, bool cf0, uint64_t limit, uint32_t& r_end, F& f_end) {
    uint32_t r = r0;
    F f{cf0, false, false, false};
    for (uint64_t k = 1; k <= limit; ++k) {
        step(l, r, f);
        if (!cond(l.cc, f)) { r_end = r; f_end = f; return k; }
    }
    return 0;
}

ZydisDecoder decoder() { ZydisDecoder d; init_guest_decoder(d); return d; }

// Check one loop from r0: matched or not as expected, and exact.
void check_loop(const ZydisDecoder& dec, const Loop& l, uint32_t r0, bool cf0, bool expect_match = true) {
    const std::vector<uint8_t> code = encode(l);
    counter_loop::Shape s;
    const bool m = counter_loop::match(dec, code.data(), uint32_t(code.size()), 0x1000, s);
    // (Encoded at offset 0 but matched as if at 0x1000: the branch target is relative.)
    CHECK(m == expect_match);
    if (!m) return;
    CHECK(unsigned(s.reg - ZYDIS_REGISTER_EAX) == l.reg);
    const uint64_t left = counter_loop::iterations_left(s, r0, cf0);
    constexpr uint64_t LIMIT = 3'000'000;
    uint32_t r_end = 0; F f_end{};
    const uint64_t k = brute(l, r0, cf0, LIMIT, r_end, f_end);
    if (k) {
        if (left != k) printf("  r0=%08X: brute %llu, counter_loop %llu\n", r0, (unsigned long long)k,
                              (unsigned long long)left);
        CHECK(left == k);
        // Fast-forwarded: r before the last iteration, then that iteration.
        uint32_t r = r0 + uint32_t(left - 1) * s.step;
        F f{cf0, false, false, false};
        step(l, r, f);
        CHECK(!cond(l.cc, f));
        CHECK(r == r_end);
        CHECK(f.cf == f_end.cf && f.zf == f_end.zf && f.sf == f_end.sf && f.of == f_end.of);
    } else {
        // Not within the brute-force limit: counter_loop must not claim less.
        CHECK(left == 0 || left > LIMIT);
    }
}

}  // namespace

int main() {
    const ZydisDecoder dec = decoder();
    using I = Insn;
    enum : uint8_t { JO = 0, JNO, JB, JNB, JZ, JNZ, JBE, JA, JS, JNS, JL = 0xC, JGE, JLE, JG };

    // The mod_exp loop top: inc eax; cmp eax, 32; je <elsewhere> -- the
    // branch leaves, the loop is not this trace: no match.
    {
        const uint8_t code[] = { 0x40, 0x83, 0xF8, 0x20, 0x74, 0x10 };
        counter_loop::Shape s;
        CHECK(!counter_loop::match(dec, code, sizeof code, 0x8003B6B0, s));
    }
    // A loop with an instruction a Pentium III lacks (#UD there): no match.
    {
        const uint8_t popcnt[] = { 0x49, 0xF3, 0x0F, 0xB8, 0xC0, 0x75, 0xF9 };        // dec ecx; popcnt eax, eax; jnz
        const uint8_t sse2[]   = { 0x49, 0x66, 0x0F, 0x58, 0xC0, 0x75, 0xF9 };        // dec ecx; addpd xmm0, xmm0; jnz
        const uint8_t plain[]  = { 0x49, 0x75, 0xFD };                                 // dec ecx; jnz
        counter_loop::Shape s;
        CHECK(!counter_loop::match(dec, popcnt, sizeof popcnt, 0x1000, s));
        CHECK(!counter_loop::match(dec, sse2, sizeof sse2, 0x1000, s));
        CHECK(counter_loop::match(dec, plain, sizeof plain, 0x1000, s));
    }
    // Inc before the compare, the exits that overshot before.
    check_loop(dec, { 0, { {I::INC, 0}, {I::CMP, 32} }, JNZ }, 0, false);
    check_loop(dec, { 0, { {I::INC, 0}, {I::CMP, 32} }, JNZ }, 5, false);
    check_loop(dec, { 0, { {I::INC, 0}, {I::CMP, 50000} }, JB }, 0, false);
    check_loop(dec, { 1, { {I::INC, 0}, {I::CMP, 100000} }, JNZ }, 17, false);
    check_loop(dec, { 3, { {I::ADD, 3}, {I::CMP, 100000} }, JB }, 0, false);
    check_loop(dec, { 0, { {I::INC, 0}, {I::CMP, 10} }, JL }, uint32_t(-1000), false);
    check_loop(dec, { 1, { {I::DEC, 0}, {I::CMP, 5} }, JNZ }, 100000, false);   // dec; cmp; jne
    check_loop(dec, { 1, { {I::DEC, 0} }, JNZ }, 100000, false);               // dec; jnz
    check_loop(dec, { 1, { {I::SUB, 1} }, JNZ }, 70000, false);                // sub 1; jnz
    check_loop(dec, { 1, { {I::SUB, 2} }, JNZ }, 70000, false);
    check_loop(dec, { 1, { {I::SUB, 2} }, JNZ }, 70001, false);                // never 0: no exit
    check_loop(dec, { 1, { {I::SUB, 3} }, JA }, 70000, false);
    check_loop(dec, { 2, { {I::DEC, 0} }, JNS }, 1000, false);
    check_loop(dec, { 2, { {I::INC, 0} }, JNO }, 0x7FFF0000u, false);
    check_loop(dec, { 2, { {I::INC, 0} }, JB }, 5, true);                      // CF in, kept by INC: no exit
    check_loop(dec, { 2, { {I::INC, 0} }, JNB }, 5, true);                     // exits at once
    check_loop(dec, { 6, { {I::ADD, 0x10000}, {I::CMP, 0} }, JNZ }, 0x12340000u, false);   // wraps
    check_loop(dec, { 7, { {I::INC, 0}, {I::INC, 0}, {I::CMP, 1001} }, JLE }, 0, false);
    // Shapes that must not match: a CMP of another register, ADD after a CMP,
    // ESP as the counter, an ADD before a final INC with no CMP (CF).
    {
        const uint8_t other_cmp[] = { 0x40, 0x83, 0xF9, 0x20, 0x75, 0xFA };          // inc eax; cmp ecx,32; jne
        const uint8_t esp[] = { 0x44, 0x83, 0xFC, 0x20, 0x75, 0xFA };                // inc esp; cmp esp,32; jne
        const uint8_t add_inc[] = { 0x83, 0xC0, 0x02, 0x40, 0x72, 0xF9 };            // add eax,2; inc eax; jb
        const uint8_t mem[] = { 0xFF, 0x00, 0x83, 0x38, 0x20, 0x75, 0xF9 };          // inc [eax]; cmp [eax],32; jne
        counter_loop::Shape s;
        CHECK(!counter_loop::match(dec, other_cmp, sizeof other_cmp, 0x2000, s));
        CHECK(!counter_loop::match(dec, esp, sizeof esp, 0x2000, s));
        CHECK(!counter_loop::match(dec, add_inc, sizeof add_inc, 0x2000, s));
        CHECK(!counter_loop::match(dec, mem, sizeof mem, 0x2000, s));
    }

    // Random loops, counters near the boundaries.
    std::mt19937 rng(12345);
    const uint8_t ccs[] = { JO, JNO, JB, JNB, JZ, JNZ, JBE, JA, JS, JNS, JL, JGE, JLE, JG };
    const uint32_t interesting[] = { 0, 1, 2, 5, 100, 1000, 0x7FFFFFF0u, 0x7FFFFFFFu, 0x80000000u, 0x80000010u,
                                     0xFFFFFFF0u, 0xFFFFFFFFu, 50000, 1234567 };
    for (int n = 0; n < 4000; ++n) {
        Loop l;
        l.reg = rng() % 8; if (l.reg == 4) l.reg = 0;
        const int nups = 1 + int(rng() % 2);
        for (int i = 0; i < nups; ++i) {
            switch (rng() % 4) {
            case 0: l.body.push_back({I::INC, 0}); break;
            case 1: l.body.push_back({I::DEC, 0}); break;
            case 2: l.body.push_back({I::ADD, uint32_t(1 + rng() % 9)}); break;
            default: l.body.push_back({I::SUB, uint32_t(1 + rng() % 9)}); break;
            }
        }
        bool has_cmp = rng() % 3 != 0;
        if (!has_cmp) {   // INC/DEC last after ADD/SUB without CMP: not a match
            const auto lk = l.body.back().k;
            bool addsub_before = false;
            for (size_t i = 0; i + 1 < l.body.size(); ++i)
                addsub_before |= l.body[i].k == I::ADD || l.body[i].k == I::SUB;
            if ((lk == I::INC || lk == I::DEC) && addsub_before) has_cmp = true;
        }
        if (has_cmp) {
            const uint32_t base = interesting[rng() % (sizeof interesting / 4)];
            l.body.push_back({I::CMP, base + uint32_t(int32_t(rng() % 2001) - 1000)});
        }
        l.cc = ccs[rng() % (sizeof ccs)];
        uint32_t step = 0;
        for (const Insn& i : l.body)
            step += i.k == I::INC ? 1u : i.k == I::DEC ? ~0u : i.k == I::ADD ? i.imm : i.k == I::SUB ? 0u - i.imm : 0u;
        if (step == 0) continue;
        const uint32_t r0 = interesting[rng() % (sizeof interesting / 4)] + uint32_t(int32_t(rng() % 4001) - 2000);
        check_loop(dec, l, r0, rng() % 2 != 0);
    }

    if (failures) { printf("test_counter_loop: %d failures\n", failures); return 1; }
    printf("test_counter_loop: PASS\n");
    return 0;
}
