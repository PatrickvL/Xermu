// SingleStepTests 80386 real-mode suite (github.com/SingleStepTests/80386,
// v1_ex_real_mode: hardware captures from a 386EX; data public domain) run
// against the CPU core.
//
// The core runs flat 32-bit protected mode only (CS/DS/ES/SS base 0, no
// 16-bit addressing, no real mode), so each test is transposed into an
// equivalent flat 32-bit test:
//   - code sits at linear address IP (a CS base of 0), so 16-bit operand
//     size keeps 16-bit IP semantics (66h on a branch truncates EIP); the
//     transposed instruction ends where the original ends, so relative
//     branch targets are unchanged;
//   - the operand-size prefix is toggled (16-bit is the real-mode default);
//   - physical memory is moved up by OFF (16 MB and a bit: OFF + SS base is
//     a multiple of 64 KB, so a relocated SP keeps its low word);
//   - a ModRM or moffs memory operand addresses FS:, FS base = the real-mode
//     segment base + OFF; a 16-bit address becomes [disp32] (its offset
//     computed here), a 32-bit one keeps its ModRM/SIB;
//   - the stack: ESP = SS base + OFF + SP; string operands: ESI/EDI =
//     segment base + OFF + SI/DI; XLAT: EBX likewise; ENTER/LEAVE: EBP;
//     mapped back after the run (16-bit forms keep the upper words);
//   - exceptions and INT n go through an IDT whose gates lead to one HLT
//     per vector; the vector, the pushed return IP and the pushed flags
//     are compared with the real-mode frame.
// Tests that cannot be transposed are counted as n/a with a reason (see
// not_applicable()), never as passes.  Undefined flags and results are
// masked (flag_mask(), dest_mask()), each with its reason.
//
// Usage: test_sst386 [-v] [-q] <80386.csv> <file.MOO.gz>...
//        test_sst386 [-v] [-q] <dir>      (80386.csv, revocation_list.txt
//                                          and v1_ex_real_mode/*.MOO.gz)
// Without arguments: $XERMU_SST386_DIR, else exit 77 (skip).

#include "executor.hpp"

#include <Zydis/Zydis.h>
#include <zlib.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// MOO reader (github.com/dbalsom/moo, doc/moo_format_v1.md)
// ---------------------------------------------------------------------------
enum Reg { R_CR0, R_CR3, R_EAX, R_EBX, R_ECX, R_EDX, R_ESI, R_EDI, R_EBP, R_ESP,
           R_CS, R_DS, R_ES, R_FS, R_GS, R_SS, R_EIP, R_EFLAGS, R_DR6, R_DR7, R_COUNT };

struct State {
    uint32_t r[R_COUNT] = {};
    uint32_t present = 0;
    std::vector<std::pair<uint32_t, uint8_t>> ram;
};

struct Test {
    uint32_t idx = 0;
    std::string name;
    std::vector<uint8_t> bytes;
    State init, fin;
    bool exc = false;
    uint8_t exc_vec = 0;
    uint32_t flag_addr = 0;
    std::string hash;
};

uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

bool read_gz(const std::string& path, std::vector<uint8_t>& out) {
    gzFile f = gzopen(path.c_str(), "rb");
    if (!f) return false;
    uint8_t buf[1 << 16];
    int n;
    while ((n = gzread(f, buf, sizeof buf)) > 0) out.insert(out.end(), buf, buf + n);
    gzclose(f);
    return n == 0;
}

void parse_state(const uint8_t* p, uint32_t len, State& s) {
    for (uint32_t o = 0; o + 8 <= len;) {
        const uint8_t* c = p + o + 8;
        const uint32_t n = rd32(p + o + 4);
        if (!std::memcmp(p + o, "RG32", 4)) {
            s.present = rd32(c);
            uint32_t q = 4;
            for (int i = 0; i < R_COUNT; ++i)
                if (s.present >> i & 1) { s.r[i] = rd32(c + q); q += 4; }
        } else if (!std::memcmp(p + o, "RAM ", 4)) {
            const uint32_t cnt = rd32(c);
            for (uint32_t i = 0; i < cnt; ++i) s.ram.emplace_back(rd32(c + 4 + 5 * i), c[8 + 5 * i]);
        }
        o += 8 + n;
    }
}

bool parse_moo(const std::vector<uint8_t>& b, std::vector<Test>& tests) {
    if (b.size() < 8 || std::memcmp(b.data(), "MOO ", 4)) return false;
    for (size_t o = 0; o + 8 <= b.size();) {
        const uint32_t n = rd32(&b[o + 4]);
        if (!std::memcmp(&b[o], "TEST", 4)) {
            Test t;
            const uint8_t* p = &b[o + 8];
            t.idx = rd32(p);
            for (uint32_t q = 4; q + 8 <= n;) {
                const uint8_t* c = p + q + 8;
                const uint32_t m = rd32(p + q + 4);
                if (!std::memcmp(p + q, "NAME", 4)) t.name.assign((const char*)c + 4, rd32(c));
                else if (!std::memcmp(p + q, "BYTS", 4)) t.bytes.assign(c + 4, c + 4 + rd32(c));
                else if (!std::memcmp(p + q, "INIT", 4)) parse_state(c, m, t.init);
                else if (!std::memcmp(p + q, "FINA", 4)) parse_state(c, m, t.fin);
                else if (!std::memcmp(p + q, "EXCP", 4)) { t.exc = true; t.exc_vec = c[0]; t.flag_addr = rd32(c + 1); }
                else if (!std::memcmp(p + q, "HASH", 4)) {
                    char h[41];
                    for (int i = 0; i < 20; ++i) std::snprintf(h + 2 * i, 3, "%02x", c[i]);
                    t.hash = h;
                }
                q += 8 + m;
            }
            // BYTS ends with the HLT that ends the test.
            if (t.bytes.size() > 1 && t.bytes.back() == 0xF4) t.bytes.pop_back();
            tests.push_back(std::move(t));
        }
        o += 8 + n;
    }
    return true;
}

// ---------------------------------------------------------------------------
// The suite's flag masks (80386.csv f_umask: 1 = defined), by "op" or "op.ex"
// ---------------------------------------------------------------------------
std::map<std::string, uint16_t> g_umask;
std::set<std::string> g_revoked;

void load_csv(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return;
    char line[4096];
    int c_op = -1, c_ex = -1, c_um = -1;
    bool header = true;
    while (std::fgets(line, sizeof line, f)) {
        std::vector<std::string> col;
        std::string cur;
        for (char* p = line; *p && *p != '\n' && *p != '\r'; ++p) {
            if (*p == ',') { col.push_back(cur); cur.clear(); } else cur += *p;
        }
        col.push_back(cur);
        if (header) {
            for (int i = 0; i < (int)col.size(); ++i) {
                if (col[i] == "op") c_op = i;
                if (col[i] == "ex") c_ex = i;
                if (col[i] == "f_umask") c_um = i;
            }
            header = false;
            continue;
        }
        if (c_op < 0 || c_um < 0 || (int)col.size() <= c_um || col[c_um].empty()) continue;
        std::string key = col[c_op];
        if (c_ex >= 0 && !col[c_ex].empty()) key += "." + col[c_ex];
        g_umask[key] = (uint16_t)std::strtoul(col[c_um].c_str(), nullptr, 16);
    }
    std::fclose(f);
}

void load_revoked(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return;
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
        if (s.size() == 40) g_revoked.insert(s);
    }
    std::fclose(f);
}

// ---------------------------------------------------------------------------
// Flat layout
// ---------------------------------------------------------------------------
constexpr uint32_t CODE_FILL  = 0x10100;      // [0, CODE_FILL): HLT everywhere but the test
constexpr uint32_t DATA_BASE  = 0x01000000;   // OFF = DATA_BASE + (-SS base & 0xFFFF)
constexpr uint32_t IDT_BASE   = 0x03000000;
constexpr uint32_t HND_BASE   = 0x03001000;   // vector v: a HLT at HND_BASE + 4 * v
constexpr uint32_t GDT_BASE   = 0x03002000;

uint32_t io_open_bus(uint16_t, unsigned size, void*) { return size == 4 ? ~0u : (1u << (8 * size)) - 1; }
void io_ignore(uint16_t, unsigned, uint32_t, void*) {}

// ---------------------------------------------------------------------------
// Transposition
// ---------------------------------------------------------------------------
bool is_sp(ZydisRegister r) { return r == ZYDIS_REGISTER_SP || r == ZYDIS_REGISTER_ESP; }

uint32_t seg_value(const Test& t, ZydisRegister s) {
    switch (s) {
    case ZYDIS_REGISTER_ES: return t.init.r[R_ES] & 0xFFFF;
    case ZYDIS_REGISTER_CS: return t.init.r[R_CS] & 0xFFFF;
    case ZYDIS_REGISTER_SS: return t.init.r[R_SS] & 0xFFFF;
    case ZYDIS_REGISTER_FS: return t.init.r[R_FS] & 0xFFFF;
    case ZYDIS_REGISTER_GS: return t.init.r[R_GS] & 0xFFFF;
    default:                return t.init.r[R_DS] & 0xFFFF;
    }
}

uint32_t reg16(const Test& t, ZydisRegister r) {
    switch (r) {
    case ZYDIS_REGISTER_BX: return t.init.r[R_EBX] & 0xFFFF;
    case ZYDIS_REGISTER_BP: return t.init.r[R_EBP] & 0xFFFF;
    case ZYDIS_REGISTER_SI: return t.init.r[R_ESI] & 0xFFFF;
    case ZYDIS_REGISTER_DI: return t.init.r[R_EDI] & 0xFFFF;
    default:                return 0;
    }
}

bool is_string(ZydisMnemonic m) {
    switch (m) {
    case ZYDIS_MNEMONIC_MOVSB: case ZYDIS_MNEMONIC_MOVSW: case ZYDIS_MNEMONIC_MOVSD:
    case ZYDIS_MNEMONIC_CMPSB: case ZYDIS_MNEMONIC_CMPSW: case ZYDIS_MNEMONIC_CMPSD:
    case ZYDIS_MNEMONIC_STOSB: case ZYDIS_MNEMONIC_STOSW: case ZYDIS_MNEMONIC_STOSD:
    case ZYDIS_MNEMONIC_LODSB: case ZYDIS_MNEMONIC_LODSW: case ZYDIS_MNEMONIC_LODSD:
    case ZYDIS_MNEMONIC_SCASB: case ZYDIS_MNEMONIC_SCASW: case ZYDIS_MNEMONIC_SCASD:
    case ZYDIS_MNEMONIC_INSB:  case ZYDIS_MNEMONIC_INSW:  case ZYDIS_MNEMONIC_INSD:
    case ZYDIS_MNEMONIC_OUTSB: case ZYDIS_MNEMONIC_OUTSW: case ZYDIS_MNEMONIC_OUTSD:
        return true;
    default:
        return false;
    }
}

// Real-mode behaviour the flat protected-mode core does not model at all.
const char* system_na(const ZydisDecodedInstruction& in, const ZydisDecodedOperand* ops) {
    switch (in.mnemonic) {
    case ZYDIS_MNEMONIC_LDS: case ZYDIS_MNEMONIC_LES: case ZYDIS_MNEMONIC_LSS:
    case ZYDIS_MNEMONIC_LFS: case ZYDIS_MNEMONIC_LGS:
        return "segment load (real-mode base = selector << 4)";
    case ZYDIS_MNEMONIC_IRET: case ZYDIS_MNEMONIC_IRETD:
        return "far transfer (real-mode CS load)";
    case ZYDIS_MNEMONIC_CLTS: case ZYDIS_MNEMONIC_LGDT: case ZYDIS_MNEMONIC_LIDT:
    case ZYDIS_MNEMONIC_SGDT: case ZYDIS_MNEMONIC_SIDT: case ZYDIS_MNEMONIC_SMSW:
    case ZYDIS_MNEMONIC_LMSW:
        return "system register (initial CR0/GDTR not in the test state)";
    default:
        break;
    }
    if (in.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR) return "far transfer (real-mode CS load)";
    if (in.mnemonic == ZYDIS_MNEMONIC_RET && in.opcode != 0xC2 && in.opcode != 0xC3) return "far transfer (real-mode CS load)";
    for (int i = 0; i < in.operand_count_visible; ++i)
        if (ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER && (ops[i].actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) &&
            ZydisRegisterGetClass(ops[i].reg.value) == ZYDIS_REGCLASS_SEGMENT)
            return "segment load (real-mode base = selector << 4)";
    return nullptr;
}

struct Plan {
    std::vector<uint8_t> code;    // the flat instruction
    bool decoded = false;
    ZydisDecodedInstruction in{};
    ZydisDecodedOperand ops[ZYDIS_MAX_OPERAND_COUNT]{};
    bool addr32 = false, op32 = false;
    bool use_fs = false;  uint32_t fs_phys = 0;   // FS base - OFF
    uint32_t ea = 0;                              // the memory operand's offset
    bool reloc_sp = true;
    bool sp_written = false;                      // POP SP: the popped value, not a relocated one
    bool reloc_bp = false;
    bool str = false;  uint32_t si_phys = 0, di_phys = 0;
    bool uses_si = false, uses_di = false;
    bool reloc_bx = false; uint32_t bx_phys = 0;
    const char* na = nullptr;
};

void plan_test(const Test& t, ZydisDecoder& dec16, Plan& p) {
    const auto& b = t.bytes;
    p.decoded = ZYAN_SUCCESS(ZydisDecoderDecodeFull(&dec16, b.data(), b.size(), &p.in, p.ops));
    bool has66 = false, has67 = false;
    size_t np = 0;
    std::vector<uint8_t> keep;    // LOCK / REP, in order
    while (np < b.size()) {
        const uint8_t x = b[np];
        if (x == 0x66) has66 = true;
        else if (x == 0x67) has67 = true;
        else if (x == 0xF0 || x == 0xF2 || x == 0xF3) keep.push_back(x);
        else if (x != 0x26 && x != 0x2E && x != 0x36 && x != 0x3E && x != 0x64 && x != 0x65) break;
        ++np;
    }
    p.op32 = has66;
    p.addr32 = has67;
    auto& c = p.code;
    c = keep;
    if (!has66) c.push_back(0x66);
    if (!p.decoded) {
        // #UD expected (illegal LOCK, ...): the same bytes with both sizes
        // toggled and the segment prefixes dropped.
        if (!has67) c.push_back(0x67);
        c.insert(c.end(), b.begin() + (long)np, b.end());
        return;
    }
    const auto& in = p.in;
    if ((p.na = system_na(in, p.ops))) return;
    // 16-bit default stack: every stack access of the test is SS:SP.
    bool stack_op = false, explicit_sp = false, esp_ea = false;
    for (int i = 0; i < in.operand_count; ++i) {
        const auto& o = p.ops[i];
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && is_sp(o.reg.value)) {
            if (o.visibility == ZYDIS_OPERAND_VISIBILITY_EXPLICIT) {
                explicit_sp = true;
                if (o.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) p.sp_written = true;
            } else stack_op = true;
        }
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.visibility == ZYDIS_OPERAND_VISIBILITY_EXPLICIT &&
            (is_sp(o.mem.base) || is_sp(o.mem.index)))
            esp_ea = true;
    }
    if (explicit_sp && !stack_op) p.reloc_sp = false;      // MOV SP, ADD SP...: the value itself
    if (esp_ea) {
        if (stack_op) { p.na = "stack op with an ESP-based operand (relocated ESP)"; return; }
        p.reloc_sp = false;
    }
    if (!stack_op) p.sp_written = false;
    if (in.mnemonic == ZYDIS_MNEMONIC_ENTER || in.mnemonic == ZYDIS_MNEMONIC_LEAVE) p.reloc_bp = true;
    // LOOP / JCXZ: the counter is CX unless 67h; a flat CX counter needs 67h.
    const bool counter = in.mnemonic == ZYDIS_MNEMONIC_LOOP || in.mnemonic == ZYDIS_MNEMONIC_LOOPE ||
                         in.mnemonic == ZYDIS_MNEMONIC_LOOPNE || in.mnemonic == ZYDIS_MNEMONIC_JCXZ ||
                         in.mnemonic == ZYDIS_MNEMONIC_JECXZ;
    if (counter && !has67) c.push_back(0x67);
    if (is_string(in.mnemonic)) {
        p.str = true;
        ZydisRegister src = ZYDIS_REGISTER_DS;
        for (int i = 0; i < in.operand_count; ++i) {
            if (p.ops[i].type != ZYDIS_OPERAND_TYPE_MEMORY) continue;
            if (p.ops[i].mem.base == ZYDIS_REGISTER_SI || p.ops[i].mem.base == ZYDIS_REGISTER_ESI) {
                src = p.ops[i].mem.segment;
                p.uses_si = true;
            }
            if (p.ops[i].mem.base == ZYDIS_REGISTER_DI || p.ops[i].mem.base == ZYDIS_REGISTER_EDI) p.uses_di = true;
        }
        p.si_phys = seg_value(t, src) << 4;
        p.di_phys = seg_value(t, ZYDIS_REGISTER_ES) << 4;
    }
    if (in.mnemonic == ZYDIS_MNEMONIC_XLAT) {
        ZydisRegister s = ZYDIS_REGISTER_DS;
        for (int i = 0; i < in.operand_count; ++i)
            if (p.ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY) s = p.ops[i].mem.segment;
        p.reloc_bx = true;
        p.bx_phys = seg_value(t, s) << 4;
        if (!has67 && (t.init.r[R_EBX] & 0xFFFF) + (t.init.r[R_EAX] & 0xFF) > 0xFFFF) { p.na = "16-bit offset wrap"; return; }
    }
    const bool modrm_mem = (in.attributes & ZYDIS_ATTRIB_HAS_MODRM) && in.raw.modrm.mod != 3;
    const bool moffs = in.opcode_map == ZYDIS_OPCODE_MAP_DEFAULT && in.opcode >= 0xA0 && in.opcode <= 0xA3;
    if (!modrm_mem && !moffs) {
        c.insert(c.end(), b.begin() + (long)np, b.end());
        return;
    }
    const ZydisDecodedOperand* mo = nullptr;
    for (int i = 0; i < in.operand_count_visible; ++i)
        if (p.ops[i].type == ZYDIS_OPERAND_TYPE_MEMORY) mo = &p.ops[i];
    if (!mo) { p.na = "memory operand not found"; return; }
    p.use_fs = true;
    p.fs_phys = seg_value(t, mo->mem.segment) << 4;
    c.push_back(0x64);
    if (moffs) {
        c.push_back(in.opcode);
        uint32_t off = (uint32_t)mo->mem.disp.value;
        if (!has67) off &= 0xFFFF;
        p.ea = off;
        for (int i = 0; i < 4; ++i) c.push_back(uint8_t(off >> (8 * i)));
        return;
    }
    if (has67) {
        // 32-bit addressing: the ModRM/SIB form as it is.  The 386 scales the
        // base when SIB has no index (index 100b) and scale != 0 (README,
        // "Undefined Behavior"); a P6 ignores the scale then.
        if ((in.attributes & ZYDIS_ATTRIB_HAS_SIB) && in.raw.sib.index == 4 && in.raw.sib.scale != 0) {
            p.na = "386 SIB quirk: scaled base without index";
            return;
        }
        static const int r32[] = { R_EAX, R_ECX, R_EDX, R_EBX, R_ESP, R_EBP, R_ESI, R_EDI };
        auto val = [&](ZydisRegister r) -> uint32_t {
            if (r == ZYDIS_REGISTER_NONE) return 0;
            const int i = r - ZYDIS_REGISTER_EAX;
            return i >= 0 && i < 8 ? t.init.r[r32[i]] : 0;
        };
        p.ea = val(mo->mem.base) + val(mo->mem.index) * (mo->mem.scale ? mo->mem.scale : 1) +
               (uint32_t)mo->mem.disp.value;
        c.insert(c.end(), b.begin() + (long)np, b.end());
        return;
    }
    // 16-bit addressing: [disp32] with the offset computed here.
    uint32_t off = reg16(t, mo->mem.base) + reg16(t, mo->mem.index);
    if (mo->mem.disp.has_displacement) off += (uint32_t)mo->mem.disp.value;
    off &= 0xFFFF;
    p.ea = off;
    c.insert(c.end(), b.begin() + (long)np, b.begin() + in.raw.modrm.offset);
    c.push_back(uint8_t((in.raw.modrm.reg << 3) | 5));
    for (int i = 0; i < 4; ++i) c.push_back(uint8_t(off >> (8 * i)));
    size_t imm_at = in.raw.modrm.offset + 1u + in.raw.disp.size / 8u;
    c.insert(c.end(), b.begin() + (long)imm_at, b.end());
}

// ---------------------------------------------------------------------------
// Undefined flags (1 = compare).  The suite's masks (80386.csv), and for the
// shifts and rotates masks by count from the Intel SDM, which the csv cannot
// express (its OF mask also hides count 1).
// ---------------------------------------------------------------------------
constexpr uint16_t F_CF = 0x001, F_PF = 0x004, F_AF = 0x010, F_ZF = 0x040, F_SF = 0x080, F_OF = 0x800;

uint16_t flag_mask(const std::string& key, const Plan& p, const Test& t) {
    auto it = g_umask.find(key);
    uint16_t m = it != g_umask.end() ? it->second : 0xFFFF;
    if (!p.decoded) return m;
    const auto& in = p.in;
    const unsigned size = in.operand_width;
    unsigned count = 0;
    auto count_of = [&]() -> unsigned {
        for (int i = 1; i < in.operand_count_visible; ++i) {
            if (p.ops[i].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) return (unsigned)p.ops[i].imm.value.u & 31;
            if (p.ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER && p.ops[i].reg.value == ZYDIS_REGISTER_CL)
                return t.init.r[R_ECX] & 31;
        }
        return 1;
    };
    switch (in.mnemonic) {
    case ZYDIS_MNEMONIC_ROL: case ZYDIS_MNEMONIC_ROR: case ZYDIS_MNEMONIC_RCL: case ZYDIS_MNEMONIC_RCR:
        count = count_of();
        m = 0xFFFF;
        if (count > 1) m &= ~F_OF;                       // OF: 1-bit rotates only
        break;
    case ZYDIS_MNEMONIC_SHL: case ZYDIS_MNEMONIC_SHR: case ZYDIS_MNEMONIC_SAR:
        count = count_of();
        m = 0xFFFF;
        if (count) m &= ~F_AF;                           // AF undefined
        if (count > 1) m &= ~F_OF;                       // OF: 1-bit shifts only
        if (count >= size && in.mnemonic != ZYDIS_MNEMONIC_SAR) m &= ~F_CF;   // SHL/SHR CF, count >= size
        break;
    case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD:
        count = count_of();
        m = 0xFFFF;
        if (count) m &= ~F_AF;
        if (count > 1) m &= ~F_OF;
        if (count > size) m &= ~(F_CF | F_PF | F_AF | F_ZF | F_SF | F_OF);    // result undefined
        break;
    default:
        break;
    }
    return m;
}

// Undefined destination bits (1 = compare) for the register `r`.
uint32_t dest_mask(const Plan& p, const Test& t, int r) {
    if (!p.decoded) return ~0u;
    const auto& in = p.in;
    const auto& o0 = p.ops[0];
    auto names = [&](ZydisRegister reg) {
        const ZydisRegister e = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LEGACY_32, reg);
        static const ZydisRegister map[] = { ZYDIS_REGISTER_NONE, ZYDIS_REGISTER_NONE, ZYDIS_REGISTER_EAX,
            ZYDIS_REGISTER_EBX, ZYDIS_REGISTER_ECX, ZYDIS_REGISTER_EDX, ZYDIS_REGISTER_ESI, ZYDIS_REGISTER_EDI,
            ZYDIS_REGISTER_EBP, ZYDIS_REGISTER_ESP };
        return r < 10 && map[r] == e && e != ZYDIS_REGISTER_NONE;
    };
    if (o0.type != ZYDIS_OPERAND_TYPE_REGISTER || !names(o0.reg.value)) return ~0u;
    const uint32_t width = o0.size == 32 ? ~0u : 0xFFFFu;
    switch (in.mnemonic) {
    case ZYDIS_MNEMONIC_BSF: case ZYDIS_MNEMONIC_BSR: {
        // Source 0: destination undefined.
        uint32_t src = 0;
        const auto& o1 = p.ops[1];
        if (o1.type != ZYDIS_OPERAND_TYPE_REGISTER) return ~0u;   // memory source: the dest is compared
        static const ZydisRegister e32[] = { ZYDIS_REGISTER_EAX, ZYDIS_REGISTER_ECX, ZYDIS_REGISTER_EDX,
            ZYDIS_REGISTER_EBX, ZYDIS_REGISTER_ESP, ZYDIS_REGISTER_EBP, ZYDIS_REGISTER_ESI, ZYDIS_REGISTER_EDI };
        static const int ri[] = { R_EAX, R_ECX, R_EDX, R_EBX, R_ESP, R_EBP, R_ESI, R_EDI };
        const ZydisRegister e = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LEGACY_32, o1.reg.value);
        for (int i = 0; i < 8; ++i) if (e32[i] == e) src = t.init.r[ri[i]];
        if ((src & width) == 0) return ~width;
        return ~0u;
    }
    case ZYDIS_MNEMONIC_SHLD: case ZYDIS_MNEMONIC_SHRD: {
        unsigned count = 0;
        const auto& o2 = p.ops[2];
        if (o2.type == ZYDIS_OPERAND_TYPE_IMMEDIATE) count = (unsigned)o2.imm.value.u & 31;
        else count = t.init.r[R_ECX] & 31;
        if (count > o0.size) return ~width;
        return ~0u;
    }
    case ZYDIS_MNEMONIC_MOV:
        // MOV r32, Sreg: the upper word is undefined on a 386 (a P6 zeroes it).
        if (p.ops[1].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ZydisRegisterGetClass(p.ops[1].reg.value) == ZYDIS_REGCLASS_SEGMENT && o0.size == 32)
            return 0xFFFFu;
        return ~0u;
    default:
        return ~0u;
    }
}

// ---------------------------------------------------------------------------
// Tests whose result is a 386 (or 386EX board) property a P6 does not share,
// or that the transposition cannot express (decided before the run).
// ---------------------------------------------------------------------------
int32_t sext(uint32_t v, unsigned bits) { return int32_t(v << (32 - bits)) >> (32 - bits); }

uint32_t reg_value(const Test& t, ZydisRegister r) {
    static const int r32[] = { R_EAX, R_ECX, R_EDX, R_EBX, R_ESP, R_EBP, R_ESI, R_EDI };
    const ZydisRegister e = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LEGACY_32, r);
    const int i = e - ZYDIS_REGISTER_EAX;
    if (i < 0 || i >= 8) return 0;
    uint32_t v = t.init.r[r32[i]];
    if (r >= ZYDIS_REGISTER_AH && r <= ZYDIS_REGISTER_BH) v >>= 8;
    return v;
}

const char* known_difference(const Plan& p, const Test& t) {
    if (!(t.fin.present >> R_EIP & 1) && !t.exc) return "no final IP recorded";
    if (!p.decoded) return nullptr;
    const auto& in = p.in;
    const auto& o = p.ops;
    // The core takes the CPL from CS's RPL; the test's CS is any value.
    if ((t.init.r[R_CS] & 3) && in.operand_count_visible >= 1) {
        for (int i = 0; i < in.operand_count_visible; ++i)
            if (o[i].type == ZYDIS_OPERAND_TYPE_REGISTER && o[i].reg.value == ZYDIS_REGISTER_CS)
                return "CS selector with RPL != 0 (the flat model's CPL)";
    }
    // BT/BTS/BTR/BTC m, r: the bit offset moves the address; with 16-bit
    // addressing the 386 wraps the offset at 64K.
    if ((in.mnemonic == ZYDIS_MNEMONIC_BT || in.mnemonic == ZYDIS_MNEMONIC_BTS || in.mnemonic == ZYDIS_MNEMONIC_BTR ||
         in.mnemonic == ZYDIS_MNEMONIC_BTC) && o[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
        o[1].type == ZYDIS_OPERAND_TYPE_REGISTER && !p.addr32) {
        const unsigned w = o[0].size;
        const int64_t at = (int64_t)p.ea + (int64_t)(sext(reg_value(t, o[1].reg.value), w) >> (w == 16 ? 4 : 5)) * (w / 8);
        if (at < 0 || at + w / 8 - 1 > 0xFFFF) return "16-bit offset wrap";
    }
    // ENTER with nesting: the outer frame pointers come from [BP - n], which
    // a 16-bit stack wraps below 0 (the flat model's EBP does not).
    if (in.mnemonic == ZYDIS_MNEMONIC_ENTER) {
        const uint32_t level = o[1].imm.value.u & 31, size = in.operand_width / 8;
        if (level > 1 && (t.init.r[R_EBP] & 0xFFFF) < (level - 1) * size) return "16-bit BP wrap";
    }
    // The 386EX's on-chip peripherals answer some ports (the board's open
    // bus reads all ones).
    if (in.mnemonic == ZYDIS_MNEMONIC_IN && !t.exc) {
        const uint32_t w = o[0].size == 32 ? ~0u : (1u << o[0].size) - 1;
        const uint32_t got = ((t.fin.present >> R_EAX & 1) ? t.fin.r[R_EAX] : t.init.r[R_EAX]) & w;
        if (got != w) return "386EX on-chip peripheral port";
    }
    // IDIV with a quotient out of range: a P6 raises #DE; the 386 did not
    // for these (it stores a wrong quotient).
    if (in.mnemonic == ZYDIS_MNEMONIC_IDIV && !t.exc) {
        const unsigned w = o[0].size;
        uint32_t d = 0;
        if (o[0].type == ZYDIS_OPERAND_TYPE_REGISTER) d = reg_value(t, o[0].reg.value);
        else {
            const uint32_t a = p.fs_phys + p.ea;
            for (unsigned i = 0; i < w / 8; ++i)
                for (auto& [ad, v] : t.init.ram) if (ad == a + i) d |= uint32_t(v) << (8 * i);
        }
        const int64_t dv = sext(d, w);
        int64_t dd;
        if (w == 8) dd = sext(t.init.r[R_EAX], 16);
        else if (w == 16) dd = sext((t.init.r[R_EDX] << 16) | (t.init.r[R_EAX] & 0xFFFF), 32);
        else dd = (int64_t)(((uint64_t)t.init.r[R_EDX] << 32) | t.init.r[R_EAX]);
        if (dv != 0) {
            const int64_t q = dd / dv;
            if (q > (int64_t(1) << (w - 1)) - 1 || q < -(int64_t(1) << (w - 1)))
                return "386 IDIV overflow without #DE (P6: #DE)";
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Runner
// ---------------------------------------------------------------------------
struct FileResult {
    std::string name;
    int total = 0, pass = 0, fail = 0, na = 0, revoked = 0;
    std::map<std::string, int> na_why, fail_why;
    std::vector<std::string> examples;
};

bool g_verbose = false;
std::set<int> g_only;     // -t <idx>[,<idx>...]: those tests only, with their state

struct Runner {
    std::unique_ptr<Executor> e;
    ZydisDecoder dec16{};

    // HLT over the whole code area (again after a failure: a wrong store may
    // have landed there).
    void fill_code() {
        std::vector<uint8_t> hlt(CODE_FILL, 0xF4);
        e->load_guest(0, hlt.data(), hlt.size());
    }

    // A run that left the test's code (a wrong branch into garbage) may
    // leave the code cache in a state later tests trip over: a fresh core.
    bool strayed = false;

    bool init() {
        if (e) e->destroy();
        e = std::make_unique<Executor>();
        if (!e->init()) return false;
        ZydisDecoderInit(&dec16, ZYDIS_MACHINE_MODE_LEGACY_16, ZYDIS_STACK_WIDTH_16);
        ZydisDecoderEnableMode(&dec16, ZYDIS_DECODER_MODE_CET, ZYAN_FALSE);   // 3E is DS, not NOTRACK
        e->register_io_range(0, 0x10000, io_open_bus, io_ignore);
        fill_code();
        // IDT: an interrupt gate per vector to its HLT; a flat GDT.
        std::vector<uint8_t> idt(256 * 8), h(256 * 4, 0xF4);
        for (int v = 0; v < 256; ++v) {
            const uint32_t off = HND_BASE + 4u * v;
            uint8_t* d = &idt[8 * v];
            d[0] = uint8_t(off); d[1] = uint8_t(off >> 8); d[2] = 0x08; d[3] = 0;
            d[4] = 0; d[5] = 0x8E; d[6] = uint8_t(off >> 16); d[7] = uint8_t(off >> 24);
        }
        e->load_guest(IDT_BASE, idt.data(), idt.size());
        e->load_guest(HND_BASE, h.data(), h.size());
        const uint8_t gdt[24] = { 0, 0, 0, 0, 0, 0, 0, 0,
                                  0xFF, 0xFF, 0, 0, 0, 0x9A, 0xCF, 0,
                                  0xFF, 0xFF, 0, 0, 0, 0x92, 0xCF, 0 };
        e->load_guest(GDT_BASE, gdt, sizeof gdt);
        e->ctx.gdtr_base = GDT_BASE; e->ctx.gdtr_limit = sizeof gdt - 1;
        return true;
    }

    // Returns "" on pass, else the reason; `na` set for not-applicable.
    std::string run_one(const std::string& key, const Test& t, const char*& na) {
        na = nullptr;
        if (g_revoked.count(t.hash)) { na = "revoked"; return "na"; }
        if (t.exc && (t.exc_vec == 12 || t.exc_vec == 13)) {
            na = "#SS/#GP: real-mode segment limit (no limits in the flat model)";
            return "na";
        }
        Plan p;
        plan_test(t, dec16, p);
        if (p.na) { na = p.na; return "na"; }
        if (t.exc && p.reloc_sp == false) { na = "exception with unrelocated SP"; return "na"; }
        if ((na = known_difference(p, t))) return "na";
        const uint32_t ip = t.init.r[R_EIP] & 0xFFFF;
        const uint32_t L = (uint32_t)t.bytes.size();
        if (p.code.size() > ip + L) { na = "code below 0"; return "na"; }
        const uint32_t S = ip + L - (uint32_t)p.code.size();
        if (ip + L + 1 > CODE_FILL) { na = "code past 64K"; return "na"; }
        const uint32_t ss_base = (t.init.r[R_SS] & 0xFFFF) << 4;
        const uint32_t OFF = DATA_BASE + ((0u - ss_base) & 0xFFFF);
        const uint32_t B = ss_base + OFF;   // low word 0

        auto exp_reg = [&](int r) { return (t.fin.present >> r & 1) ? t.fin.r[r] : t.init.r[r]; };
        const uint32_t exp_eip = exp_reg(R_EIP);   // 0x10000 after a HLT at FFFF
        const bool hlt = p.decoded && p.in.mnemonic == ZYDIS_MNEMONIC_HLT;   // stops at itself
        const bool taken = !t.exc && !hlt && exp_eip != ip + L + 1;
        if (taken) {
            const uint32_t tgt = exp_eip - 1;
            if (tgt + 1 > S && tgt < ip + L + 1) { na = "branch into its own bytes"; return "na"; }
            if (tgt >= CODE_FILL) { na = "branch target past 64K"; return "na"; }
        }

        // State.
        uint8_t* ram = e->ram;
        for (auto& [a, v] : t.init.ram) ram[a + OFF] = v;
        auto& c = e->ctx;
        const uint32_t* ir = t.init.r;
        c.gp[GP_EAX] = ir[R_EAX]; c.gp[GP_ECX] = ir[R_ECX]; c.gp[GP_EDX] = ir[R_EDX]; c.gp[GP_EBX] = ir[R_EBX];
        c.gp[GP_ESP] = ir[R_ESP]; c.gp[GP_EBP] = ir[R_EBP]; c.gp[GP_ESI] = ir[R_ESI]; c.gp[GP_EDI] = ir[R_EDI];
        if (p.reloc_sp) c.gp[GP_ESP] = B + (ir[R_ESP] & 0xFFFF);
        if (p.reloc_bp) c.gp[GP_EBP] = B + (ir[R_EBP] & 0xFFFF);
        const uint32_t si0 = p.addr32 ? ir[R_ESI] : ir[R_ESI] & 0xFFFF;
        const uint32_t di0 = p.addr32 ? ir[R_EDI] : ir[R_EDI] & 0xFFFF;
        if (p.str) {
            if ((p.uses_si && si0 > 0x10000) || (p.uses_di && di0 > 0x10000)) { na = "string offset past the limit"; return "na"; }
            if (p.uses_si) c.gp[GP_ESI] = p.si_phys + OFF + si0;
            if (p.uses_di) c.gp[GP_EDI] = p.di_phys + OFF + di0;
            if (!p.addr32) c.gp[GP_ECX] = ir[R_ECX] & 0xFFFF;
        }
        if (p.reloc_bx) c.gp[GP_EBX] = p.bx_phys + OFF + (p.addr32 ? ir[R_EBX] : ir[R_EBX] & 0xFFFF);
        const uint32_t fl0 = ir[R_EFLAGS];
        c.eflags = (fl0 & 0x4CD5u) | 2u;
        c.virtual_if = (fl0 & 0x200) != 0;
        c.guest_tf = 0;
        c.guest_vflags = fl0 & 0x3000u;
        c.fs_base = p.use_fs ? p.fs_phys + OFF : 0;
        c.gs_base = 0;
        c.cs_sel = uint16_t(ir[R_CS] & 0xFFFC);
        c.ds_sel = uint16_t(ir[R_DS]); c.es_sel = uint16_t(ir[R_ES]); c.ss_sel = uint16_t(ir[R_SS]);
        c.fs_sel = uint16_t(ir[R_FS]); c.gs_sel = uint16_t(ir[R_GS]);
        c.idtr_base = IDT_BASE; c.idtr_limit = 0x7FF;
        c.halted = false;
        c.stop_reason = StopReason::none;
        e->load_guest(S, p.code.data(), p.code.size());   // (a taken branch's target: the HLT fill)
        const RunExit why = e->run(S, 64);
        std::string fail;
        auto add = [&](const char* what, uint32_t got, uint32_t want) {
            char buf[96];
            std::snprintf(buf, sizeof buf, "%s%s got %08X want %08X", fail.empty() ? "" : "; ", what, got, want);
            fail += buf;
        };
        // Restore the code area.
        {
            std::vector<uint8_t> h(p.code.size(), 0xF4);
            e->load_guest(S, h.data(), h.size());
        }
        if (!g_only.empty()) {
            std::printf("  code @%05X:", S);
            for (uint8_t x : p.code) std::printf(" %02X", x);
            std::printf("\n  init:");
            for (int r = R_EAX; r <= R_EFLAGS; ++r) std::printf(" %08X", ir[r]);
            std::printf("\n  fin present %05X:", t.fin.present);
            for (int r = R_EAX; r <= R_EFLAGS; ++r) std::printf(" %08X", exp_reg(r));
            std::printf("\n  got: eip %08X eflags %08X gp", c.eip, c.eflags);
            for (int g = 0; g < 8; ++g) std::printf(" %08X", c.gp[g]);
            std::printf("\n  OFF %08X exc %d vec %d flag_addr %05X\n", OFF, t.exc, t.exc_vec, t.flag_addr);
        }
        const uint32_t eip = c.eip;
        int vec = -1;
        if (eip > HND_BASE && eip <= HND_BASE + 4 * 256) vec = int((eip - HND_BASE - 1) / 4);
        strayed = vec < 0 && eip > CODE_FILL;
        if (why != RunExit::halted) { strayed = true; return "no halt (step limit)"; }

        const uint16_t umask = flag_mask(key, p, t);
        // Full memory image the test knows: initial bytes, final overlaid.
        std::map<uint32_t, uint8_t> mem;
        for (auto& [a, v] : t.init.ram) mem[a] = v;
        for (auto& [a, v] : t.fin.ram) mem[a] = v;
        auto mem16 = [&](uint32_t a) { return uint32_t(mem[a] | mem[a + 1] << 8); };

        uint32_t esp_flat = c.gp[GP_ESP];
        uint32_t skip_lo = 1, skip_hi = 0;    // real-mode frame bytes not compared
        if (t.exc) {
            if (vec != t.exc_vec) {
                char buf[64];
                std::snprintf(buf, sizeof buf, "exception: got %s%d want vector %d",
                              vec < 0 ? "none, eip " : "vector ", vec < 0 ? (int)eip : vec, t.exc_vec);
                return buf;
            }
            uint32_t pushed_eip, pushed_fl;
            std::memcpy(&pushed_eip, &ram[esp_flat], 4);
            std::memcpy(&pushed_fl, &ram[esp_flat + 8], 4);
            const uint32_t want_ip = mem16(t.flag_addr - 4), want_fl = mem16(t.flag_addr);
            const uint32_t got_ip = pushed_eip == S ? ip : pushed_eip;
            if (got_ip != want_ip) add("pushed IP", got_ip, want_ip);
            uint16_t fm = umask & 0x0FD5;   // pushed flags: arithmetic, DF, IF, TF, OF
            // AAM 0: the 386 sets SF/ZF/PF (of AL = 0) before its #DE; a
            // fault leaves them on a P6.
            if (p.decoded && p.in.mnemonic == ZYDIS_MNEMONIC_AAM) fm &= ~(F_SF | F_ZF | F_PF);
            if ((pushed_fl & fm) != (want_fl & fm)) add("pushed FLAGS", pushed_fl & 0xFFFF, want_fl);
            esp_flat += 12 - 6;
            skip_lo = t.flag_addr - 4; skip_hi = t.flag_addr + 1;
        } else {
            if (vec >= 0) {
                char buf[64];
                std::snprintf(buf, sizeof buf, "exception: got vector %d want none", vec);
                return buf;
            }
            if (eip - 1 != exp_eip - 1) add("EIP", eip - 1, exp_eip - 1);
        }

        // Registers.
        static const int gmap[8] = { R_EAX, R_ECX, R_EDX, R_EBX, R_ESP, R_EBP, R_ESI, R_EDI };
        static const char* gname[8] = { "EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI" };
        for (int g = 0; g < 8; ++g) {
            const int r = gmap[g];
            uint32_t got = c.gp[g];
            const uint32_t init = ir[r];
            if (g == GP_ESP) {
                got = esp_flat;
                if (p.reloc_sp) {
                    if (p.sp_written && p.op32) {
                        // POP ESP: the popped value
                    } else {
                        const int64_t d = (int64_t)got - B;
                        if (!p.sp_written && (d < 0 || d > 0x10000)) { na = "16-bit SP wrap"; return "na"; }
                        got = (init & 0xFFFF0000u) | (uint32_t(d) & 0xFFFF);
                    }
                }
            } else if (g == GP_EBP && p.reloc_bp) {
                // ENTER: BP = SP (16-bit), EBP = ESP (32-bit: ESP's upper word)
                if (p.in.mnemonic == ZYDIS_MNEMONIC_ENTER)
                    got = ((p.op32 ? ir[R_ESP] : init) & 0xFFFF0000u) | (got & 0xFFFF);
                else if (!p.op32) got = (init & 0xFFFF0000u) | (got & 0xFFFF);
            } else if (p.str && ((g == GP_ESI && p.uses_si) || (g == GP_EDI && p.uses_di))) {
                const uint32_t base = (g == GP_ESI ? p.si_phys : p.di_phys) + OFF;
                const uint32_t start = g == GP_ESI ? si0 : di0;
                const int64_t d = (int64_t)got - base;
                const unsigned sz = p.in.operand_width / 8;
                int64_t lo, hi;
                if (d >= (int64_t)start) { lo = start; hi = d - 1; } else { lo = d + sz; hi = (int64_t)start + sz - 1; }
                if (d != (int64_t)start && (lo < 0 || hi > 0xFFFF)) { na = "16-bit offset wrap"; return "na"; }
                got = p.addr32 ? uint32_t(d) : (init & 0xFFFF0000u) | (uint32_t(d) & 0xFFFF);
            } else if (p.str && g == GP_ECX && !p.addr32) {
                got = (init & 0xFFFF0000u) | (got & 0xFFFF);
            } else if (p.reloc_bx && g == GP_EBX) {
                got = got - p.bx_phys - OFF;
                if (!p.addr32) got = (init & 0xFFFF0000u) | (got & 0xFFFF);
            }
            uint32_t m = dest_mask(p, t, r);
            // POPAD on a 16-bit stack: the 386 loads ESP's upper word from the
            // ESP slot (a P6 discards the slot).
            if (g == GP_ESP && p.decoded && p.in.mnemonic == ZYDIS_MNEMONIC_POPAD) m = 0xFFFF;
            const uint32_t want = exp_reg(r);
            if ((got & m) != (want & m)) add(gname[g], got, want);
        }
        // Flags (low word: arithmetic, TF, IF, DF, OF, IOPL, NT).
        if (!t.exc) {
            const uint32_t got = (c.eflags & ~(0x300u | GUEST_VFLAGS)) | (c.virtual_if ? 0x200u : 0u) |
                                 (c.guest_tf ? 0x100u : 0u) | c.guest_vflags | 2u;
            const uint32_t want = exp_reg(R_EFLAGS);
            const uint32_t m = umask & 0x7FD5u;
            if ((got & m) != (want & m)) add("FLAGS", got & 0xFFFF, want & 0xFFFF);
        }
        // Memory.  PUSH ESP / PUSHAD / ENTER in a 32-bit form store the
        // relocated ESP or EBP: the upper word of such a slot is the
        // relocation's, compared as the original register's.
        struct HiSlot { uint32_t a = ~0u; uint32_t reg = 0; } hi[2];
        if (p.decoded && p.op32 && p.reloc_sp) {
            const uint32_t sp = ir[R_ESP] & 0xFFFF;
            auto slot = [&](uint32_t off) { return ss_base + ((sp - off) & 0xFFFF) + 2; };
            if (p.in.mnemonic == ZYDIS_MNEMONIC_PUSHAD) hi[0] = { slot(20), ir[R_ESP] };
            if (p.in.mnemonic == ZYDIS_MNEMONIC_PUSH && p.ops[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                is_sp(p.ops[0].reg.value))
                hi[0] = { slot(4), ir[R_ESP] };
            if (p.in.mnemonic == ZYDIS_MNEMONIC_ENTER) {
                const uint32_t level = p.ops[1].imm.value.u & 31;
                hi[0] = { slot(4), ir[R_EBP] };
                if (level) hi[1] = { slot(4 + 4 * level), ir[R_ESP] };
            }
        }
        // SHLD/SHRD with a count above the operand size: the result is
        // undefined (its memory destination too).
        const bool dest_undef = p.decoded && (p.in.mnemonic == ZYDIS_MNEMONIC_SHLD || p.in.mnemonic == ZYDIS_MNEMONIC_SHRD) &&
                                p.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY &&
                                ((p.ops[2].type == ZYDIS_OPERAND_TYPE_IMMEDIATE ? (unsigned)p.ops[2].imm.value.u : ir[R_ECX]) & 31) > p.ops[0].size;
        for (auto& [a, v] : t.fin.ram) {
            if (a >= skip_lo && a <= skip_hi) continue;
            if (dest_undef) break;
            uint8_t got = ram[a + OFF];
            for (const HiSlot& h : hi)
                if (h.a != ~0u && a - h.a < 2) got = uint8_t(h.reg >> (a == h.a ? 16 : 24));
            if (got != v) {
                char what[32];
                std::snprintf(what, sizeof what, "mem[%05X]", a);
                add(what, got, v);
                break;
            }
        }
        return fail;
    }

    FileResult run_file(const std::string& path) {
        FileResult fr;
        std::string base = fs::path(path).filename().string();
        fr.name = base.substr(0, base.find(".MOO"));
        std::string key = fr.name;
        while (key.size() > 2 && (key.compare(0, 2, "66") == 0 || key.compare(0, 2, "67") == 0)) key.erase(0, 2);
        std::vector<uint8_t> raw;
        std::vector<Test> tests;
        if (!read_gz(path, raw) || !parse_moo(raw, tests)) {
            fr.fail = 1; fr.fail_why["unreadable file"] = 1; return fr;
        }
        for (const Test& t : tests) {
            if (!g_only.empty() && !g_only.count((int)t.idx)) continue;
            ++fr.total;
            const char* na = nullptr;
            const std::string r = run_one(key, t, na);
            if (na) {
                if (!std::strcmp(na, "revoked")) ++fr.revoked;
                else { ++fr.na; ++fr.na_why[na]; }
            } else if (r.empty()) {
                ++fr.pass;
            } else {
                ++fr.fail;
                if (strayed) init();
                else fill_code();
                // Cluster by the kinds of mismatch ("EAX+FLAGS", "mem", ...).
                std::string kinds;
                for (size_t at = 0; at < r.size();) {
                    size_t end = r.find("; ", at);
                    if (end == std::string::npos) end = r.size();
                    std::string k = r.substr(at, std::min(r.find(" got", at), end) - at);
                    if (k.compare(0, 4, "mem[") == 0) k = "mem";
                    if (k.compare(0, 9, "exception") == 0) k = r.substr(at, end - at);
                    kinds += (kinds.empty() ? "" : "+") + k;
                    at = end + 2;
                }
                ++fr.fail_why[kinds];
                if ((int)fr.examples.size() < (g_verbose ? 1000 : 3)) {
                    char hdr[160];
                    std::snprintf(hdr, sizeof hdr, "#%u %s [", t.idx, t.name.c_str());
                    std::string ex = hdr;
                    for (uint8_t x : t.bytes) { char h[4]; std::snprintf(h, sizeof h, "%02X", x); ex += h; }
                    ex += "]: " + r;
                    fr.examples.push_back(ex);
                }
            }
        }
        return fr;
    }
};

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args;
    bool quiet = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "-v")) g_verbose = true;
        else if (!std::strcmp(argv[i], "-t") && i + 1 < argc)
            for (char* q = argv[++i]; *q; q += *q == ',') g_only.insert((int)std::strtol(q, &q, 10));
        else if (!std::strcmp(argv[i], "-q")) quiet = true;
        else args.push_back(argv[i]);
    }
    if (args.empty()) {
        const char* d = std::getenv("XERMU_SST386_DIR");
        if (!d || !fs::is_directory(d)) { std::printf("SKIP: no SingleStepTests 80386 data (XERMU_SST386_DIR)\n"); return 77; }
        args.push_back(d);
    }
    std::vector<std::string> files;
    if (args.size() == 1 && fs::is_directory(args[0])) {
        const fs::path d = args[0];
        load_csv((d / "80386.csv").string());
        load_revoked((d / "revocation_list.txt").string());
        fs::path data = d / "v1_ex_real_mode";
        if (!fs::is_directory(data)) data = d;
        for (auto& f : fs::directory_iterator(data))
            if (f.path().string().size() > 7 && f.path().string().ends_with(".MOO.gz")) files.push_back(f.path().string());
        std::sort(files.begin(), files.end());
    } else {
        load_csv(args[0]);
        load_revoked((fs::path(args[0]).parent_path() / "revocation_list.txt").string());
        files.assign(args.begin() + 1, args.end());
    }
    if (files.empty()) { std::printf("SKIP: no test files\n"); return 77; }
    Runner r;
    if (!r.init()) { std::printf("FAIL: executor init\n"); return 1; }
    int total = 0, pass = 0, fail = 0, na = 0;
    for (const auto& f : files) {
        FileResult fr = r.run_file(f);
        total += fr.total; pass += fr.pass; fail += fr.fail; na += fr.na;
        std::printf("%-8s total %4d pass %4d fail %4d na %4d revoked %d\n", fr.name.c_str(), fr.total, fr.pass, fr.fail,
                    fr.na, fr.revoked);
        if (!quiet) {
            for (auto& [k, n] : fr.na_why) std::printf("    na   %5d %s\n", n, k.c_str());
            for (auto& [k, n] : fr.fail_why) std::printf("    fail %5d %s\n", n, k.c_str());
            for (auto& ex : fr.examples) std::printf("      %s\n", ex.c_str());
        }
        std::fflush(stdout);
    }
    std::printf("TOTAL %d pass %d fail %d na %d\n", total, pass, fail, na);
    r.e->destroy();
    return fail ? 1 : 0;
}
