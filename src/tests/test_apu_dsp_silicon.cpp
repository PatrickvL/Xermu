// Optional check of the DSP56300 interpreter against MCPX silicon results.
//
// The dsp56300 project (github.com/xemu-project/dsp56300) captured the
// register/memory state after each case of its difftest programs on a real
// MCPX GP core (tools/difftest/goldens/b*/: a .lod program, a .meta case
// list, results_hw.txt).  Nothing of it is in this tree: point
// XERMU_DSP56300_GOLDENS at a local clone's goldens directory to run this
// test; without it the test is skipped (exit 77).
//
// Every case starts from the silicon state after the previous case (so one
// difference does not cascade), runs from its start to its end address on
// the interpreter and compares every register, the memory words that differ
// from the bank's fill pattern and the stack slots.  kKnown lists the cases
// that still differ; a known case that now matches fails the test too, so
// the list only shrinks.
#include "chip/sound/mcpx_apu/mcpx_dsp.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace chip::dsp563xx;
using namespace chip;

namespace {

// Still different from silicon: core faults (stack errors, SSH reads at
// SP = 0, the REP/fault interaction probes) and one stack-slot residue.
const char* const kKnown[] = {
    "enddo_fv_restore",
    "fault_btst_ssh_sp0", "fault_read_ssh_sp0", "fault_bset_ssh_sp0", "fault_sr_mask", "fault_straddle",
    "fault_push_overflow", "fault_pop_mem", "fault_jsr_overflow", "fault_sp_write_se", "fault_sp_write_se_2w",
    "fault_rts_underflow", "fault_rti_underflow", "fault_se_fastvec", "fault_do_overflow", "fault_enddo_underflow",
    "fault_sp_bset_se", "fault_jsr_ovf_slot0", "fault_rep_after_budget", "fault_rep_shadow_mid",
    "fault_rep_shadow_edge", "fault_rep_shadow_big", "fault_rep_shadow_zero", "fault_rep_probe_base",
    "fault_rep_probe_d0", "fault_rep_probe_d1", "fault_rep_probe_d2", "fault_rep_probe_d3", "fault_rep_probe_d4",
    "fault_rep_probe_d5", "fault_rep_probe_d6", "fault_rep_probe_d7", "fault_rep_probe_d1c1",
    "fault_rep_probe_d1c0", "fault_rep_reader",
};

uint32_t pr(void*, uint32_t) { return 0; }
void pw(void*, uint32_t, uint32_t) {}

using Dump = std::map<std::string, std::string>;
uint32_t hex(const std::string& s) { return (uint32_t)strtoul(s.c_str(), nullptr, 16); }

struct Bank {
    bool has_fill = false;
    uint32_t fill[6] = {};
    uint32_t fx(uint32_t a) const { return has_fill ? (uint32_t)(((uint64_t)fill[0] * a + fill[1]) & kMask24) : 0; }
    uint32_t fy(uint32_t a) const { return has_fill ? (uint32_t)(((uint64_t)fill[2] * a + fill[3]) & kMask24) : 0; }
    uint32_t fsh(uint32_t j) const { return has_fill ? (fill[4] + j - 1) & kMask24 : 0; }
    uint32_t fsl(uint32_t j) const { return has_fill ? (fill[5] + j - 1) & kMask24 : 0; }
    // The default of a memory/stack key absent from a dump.
    std::string dflt(const std::string& k) const {
        char b[8];
        const uint32_t n = hex(k.substr(2));
        const uint32_t v = k[0] == 'p' ? 0 : k[0] == 'x' ? fx(n) : k[0] == 'y' ? fy(n) : k[1] == 'h' ? fsh(n) : fsl(n);
        snprintf(b, sizeof b, "%06x", v);
        return b;
    }
};

bool is_mem_key(const std::string& k) {
    return (k.size() == 6 && (k.rfind("xm", 0) == 0 || k.rfind("ym", 0) == 0 || k.rfind("pm", 0) == 0)) ||
           (k.size() == 4 && (k.rfind("sh", 0) == 0 || k.rfind("sl", 0) == 0));
}

void put(Dump& d, const std::string& k, uint32_t v) {
    char b[8];
    snprintf(b, sizeof b, "%06x", v & kMask24);
    d[k] = b;
}

Dump snapshot(const Core& c, const Bank& bk, bool mem, bool stack) {
    Dump d;
    const uint32_t sp = c.sp & 0xF;
    put(d, "pc", c.pc); put(d, "sr", c.sr); put(d, "omr", c.omr); put(d, "la", c.la); put(d, "lc", c.lc);
    put(d, "sp", c.sp); put(d, "ssh", c.ssh[sp]); put(d, "ssl", c.ssl[sp]); put(d, "ep", c.ep); put(d, "sz", c.sz);
    put(d, "sc", c.sc); put(d, "vba", c.vba);
    put(d, "x0", c.xy[0]); put(d, "x1", c.xy[1]); put(d, "y0", c.xy[2]); put(d, "y1", c.xy[3]);
    for (int i = 0; i < 2; ++i) {
        const uint64_t v = (uint64_t)c.acc[i];
        const std::string a(1, "ab"[i]);
        put(d, a + "0", (uint32_t)v); put(d, a + "1", (uint32_t)(v >> 24)); put(d, a + "2", (uint32_t)(v >> 48) & 0xFF);
    }
    for (int i = 0; i < 8; ++i) {
        put(d, "r" + std::to_string(i), c.r[i]); put(d, "n" + std::to_string(i), c.n[i]); put(d, "m" + std::to_string(i), c.m[i]);
    }
    char k[8];
    if (mem) {
        for (uint32_t a = 0; a < 0xC00; ++a)
            if ((a < 0x400 || a >= 0x500) && c.xmem[a] != bk.fx(a)) { snprintf(k, sizeof k, "xm%04x", a); put(d, k, c.xmem[a]); }
        for (uint32_t a = 0; a < 0x800; ++a)
            if (c.ymem[a] != bk.fy(a)) { snprintf(k, sizeof k, "ym%04x", a); put(d, k, c.ymem[a]); }
        for (uint32_t a = 0x7C0; a < 0x800; ++a)
            if (c.pmem[a]) { snprintf(k, sizeof k, "pm%04x", a); put(d, k, c.pmem[a]); }
    }
    if (stack) {
        for (uint32_t j = 1; j < 16; ++j) {
            if (c.ssh[j] != bk.fsh(j)) { snprintf(k, sizeof k, "sh%02x", j); put(d, k, c.ssh[j]); }
            if (c.ssl[j] != bk.fsl(j)) { snprintf(k, sizeof k, "sl%02x", j); put(d, k, c.ssl[j]); }
        }
    }
    return d;
}

// Load the silicon state `g` (the previous case's result) into the core.
void resync(Core& c, const Dump& g, const Bank& bk, bool mem, bool stack) {
    auto h = [&](const char* k, uint32_t& dst) {
        const auto it = g.find(k);
        if (it != g.end() && it->second != "-") dst = hex(it->second);
    };
    h("sr", c.sr); h("omr", c.omr); h("la", c.la); h("lc", c.lc); h("sp", c.sp); h("ep", c.ep); h("sz", c.sz);
    h("sc", c.sc); h("vba", c.vba);
    h("ssh", c.ssh[c.sp & 15]); h("ssl", c.ssl[c.sp & 15]);
    h("x0", c.xy[0]); h("x1", c.xy[1]); h("y0", c.xy[2]); h("y1", c.xy[3]);
    for (int i = 0; i < 2; ++i) {
        uint32_t a0 = 0, a1 = 0, a2 = 0;
        const std::string a(1, "ab"[i]);
        h((a + "0").c_str(), a0); h((a + "1").c_str(), a1); h((a + "2").c_str(), a2);
        c.acc[i] = (int64_t)((uint64_t)(a2 & 0xFF) << 56 | (uint64_t)a1 << 32 | (uint64_t)a0 << 8) >> 8;
    }
    for (int i = 0; i < 8; ++i) {
        h(("r" + std::to_string(i)).c_str(), c.r[i]);
        h(("n" + std::to_string(i)).c_str(), c.n[i]);
        h(("m" + std::to_string(i)).c_str(), c.m[i]);
    }
    if (mem) {
        for (uint32_t a = 0; a < 0xC00; ++a) if (a < 0x400 || a >= 0x500) c.xmem[a] = bk.fx(a);
        for (uint32_t a = 0; a < 0x800; ++a) c.ymem[a] = bk.fy(a);
    }
    if (stack) for (uint32_t j = 1; j < 16; ++j) { c.ssh[j] = bk.fsh(j); c.ssl[j] = bk.fsl(j); }
    for (const auto& [k, v] : g) {
        if (!is_mem_key(k)) continue;
        const uint32_t n = hex(k.substr(2)), w = hex(v);
        if (mem && k[0] == 'x') c.xmem[n] = w;
        if (mem && k[0] == 'y') c.ymem[n] = w;
        if (stack && k[1] == 'h') c.ssh[n] = w;
        if (stack && k[1] == 'l') c.ssl[n] = w;
    }
}

std::vector<std::string> lines_of(const std::filesystem::path& p) {
    std::vector<std::string> v;
    std::ifstream f(p);
    for (std::string l; std::getline(f, l);) v.push_back(l);
    return v;
}

// The bank's one file with this extension (empty path: none).
std::filesystem::path with_ext(const std::filesystem::path& dir, const char* ext) {
    for (const auto& e : std::filesystem::directory_iterator(dir))
        if (e.path().extension() == ext) return e.path();
    return {};
}

}  // namespace

int main() {
    const char* root = std::getenv("XERMU_DSP56300_GOLDENS");
    if (!root || !*root || !std::filesystem::is_directory(root)) {
        printf("test_apu_dsp_silicon: XERMU_DSP56300_GOLDENS not set (a dsp56300 tools/difftest/goldens dir): skipped\n");
        return 77;
    }
    const std::set<std::string> known(std::begin(kKnown), std::end(kKnown));
    std::vector<std::filesystem::path> banks;
    for (const auto& e : std::filesystem::directory_iterator(root))
        if (e.is_directory() && std::filesystem::exists(e.path() / "results_hw.txt")) banks.push_back(e.path());
    std::sort(banks.begin(), banks.end());
    int total = 0, same = 0, unexpected = 0, fixed = 0;
    for (const auto& dir : banks) {
        auto c = std::make_unique<Core>();                    // fresh memories per bank
        // Goldens: case -> key -> value.
        std::map<std::string, Dump> gold;
        bool mem = false, stack = false;
        {
            std::string cur;
            for (const std::string& l : lines_of(dir / "results_hw.txt")) {
                std::istringstream ss(l);
                std::string k, v;
                ss >> k >> v;
                if (k == "case") cur = v;
                else if (k == "end") cur.clear();
                else if (!cur.empty() && !v.empty()) {
                    gold[cur][k] = v;
                    if (is_mem_key(k)) (k[0] == 's' ? stack : mem) = true;
                }
            }
        }
        reset(*c);
        c->periph_read = pr;
        c->periph_write = pw;
        c->warn_budget = 0;
        c->la = kMask24; c->omr = 0x30F; c->vba = 0xFF0000;
        for (const std::string& l : lines_of(with_ext(dir, ".lod"))) {
            std::istringstream ss(l);
            std::string sp, a, w;
            if (!(ss >> sp >> a >> w)) continue;
            if (sp == "P") load_p(*c, hex(a), hex(w));
            else if (sp == "X") c->xmem[hex(a)] = hex(w);
            else if (sp == "Y") c->ymem[hex(a)] = hex(w);
        }
        Bank bk;
        const std::vector<std::string> meta = lines_of(with_ext(dir, ".meta"));
        for (const std::string& l : meta) {
            std::istringstream ss(l);
            std::string k;
            ss >> k;
            if (k != "fill") continue;
            for (uint32_t& f : bk.fill) { std::string v; ss >> v; f = hex(v); }
            bk.has_fill = true;
        }
        if (bk.has_fill) {
            for (uint32_t a = 0; a < 0xC00; ++a) c->xmem[a] = bk.fx(a);
            for (uint32_t a = 0; a < 0x800; ++a) c->ymem[a] = bk.fy(a);
            for (uint32_t j = 1; j < 16; ++j) { c->ssh[j] = bk.fsh(j); c->ssl[j] = bk.fsl(j); }
        }
        std::string prev;
        for (const std::string& l : meta) {
            std::istringstream ss(l);
            std::string k, name, s, e;
            uint64_t max_steps = 0;
            if (!(ss >> k >> name >> s >> e >> max_steps) || k != "case" || !gold.count(name)) continue;
            if (!prev.empty()) resync(*c, gold[prev], bk, mem, stack);
            prev = name;
            c->halted = false; c->exc_pending = 0; c->rep_count = 0; c->idle = false;
            c->pc = hex(s);
            const uint32_t end = hex(e);
            for (uint64_t n = 0; c->pc != end && n < max_steps && !c->halted; ++n) step(*c);
            const Dump ours = snapshot(*c, bk, mem, stack);
            const Dump& g = gold[name];
            std::set<std::string> keys;
            for (const auto& kv : ours) keys.insert(kv.first);
            for (const auto& kv : g) keys.insert(kv.first);
            std::string diffs;
            for (const std::string& key : keys) {
                if (key == "cyc" || key == "steps" || key == "ictr") continue;
                auto get = [&](const Dump& d) {
                    const auto it = d.find(key);
                    return it != d.end() ? it->second : is_mem_key(key) ? bk.dflt(key) : std::string();
                };
                const std::string a = get(ours), b = get(g);
                if (a == "-" || b == "-" || b.empty() || a == b) continue;
                diffs += "    " + key + " " + a + " (silicon " + b + ")\n";
            }
            ++total;
            const bool is_known = known.count(name) != 0;
            if (diffs.empty()) {
                ++same;
                if (is_known) { ++fixed; printf("%s/%s: matches silicon now; remove it from kKnown\n", dir.filename().string().c_str(), name.c_str()); }
            } else if (!is_known) {
                ++unexpected;
                printf("%s/%s: differs from silicon\n%s", dir.filename().string().c_str(), name.c_str(), diffs.c_str());
            }
        }
    }
    printf("test_apu_dsp_silicon: %d/%d cases match silicon, %zu known differences, %d unexpected, %d newly matching\n",
           same, total, known.size(), unexpected, fixed);
    if (total == 0) return 1;
    return unexpected || fixed ? 1 : 0;
}
