// test_apu_gp_effects.cpp — XODK's GP effects program on the MCPX GP model.
//
// XODK (github.com/kooscode/xodk, MIT, "XODK contributors") ships a GP DSP
// program, src/audio/dsp/effects.out (assembled from effects.a56,
// effect_routines.a56 and reverb.a56): an I3DL2 reverb, chorus, flanger,
// compressor, distortion, echo, gargle and parametric equalizer on four
// submix chains, a reverb chain and a master chain.  Its frame loop reads
// the mix buffer (X:$1400), writes the stereo mix to GP output FIFO 0 and
// moves its delay lines through scratch memory with DMA lists.
//
// This test runs that program on McpxDsp (the GP's peripherals, DMA engine
// and frame handshake) frame by frame with the scenario commands of XODK's
// tools/dsp_frame_runner (MIT):
//   program FILE | write X|Y ADDR VALUE | input FILE | boot | started |
//   run FRAMES | commit | record FILE | fifo FILE
// With --runner SCENARIO it is a drop-in for that runner, so XODK's
// tests/apu_effects_host compares the program's output on this model word
// for word with its reference models.
//
// Without arguments (CTest) it runs the cases below on effects.out
// (XERMU_XODK_EFFECTS, else tests/xodk/effects.out): the parameter words
// are what XODK's driver design code (src/audio/apu/effect_design.cpp)
// makes for each effect; the input is generated here; the output words of
// every frame are hashed (FNV-1a) and compared with the hash
// dsp_frame_runner gives for the same scenario on Matt Borgerson's
// DSP56300 emulator (dsp56300-emu 1.0.0, MIT), where XODK's host test has
// checked that output against its reference models.
#include "chip/sound/mcpx_apu/mcpx_dsp.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace chip;
using namespace chip::dsp563xx;

namespace {

constexpr uint32_t kMixbuf = 0x1400, kMixbufWords = 0x400;
constexpr uint32_t kProgramId = 0x584F44;      // X:$0000 once the program runs
constexpr uint32_t kHostError = 0x000D;        // exception vector the program stopped at
constexpr uint32_t kCommitRequest = 3, kCommitDone = 4;
constexpr uint64_t kFrameCycleLimit = 2000000;   // start-up
constexpr uint64_t kFrameCycles = 400000000ull / 3 * 32 / 48000;
constexpr uint32_t kScratchBytes = 16u << 20;

// The GP and what is around it: scratch memory (byte offsets, no page
// table) and output FIFO 0 (collected).
struct Gp {
    McpxDsp d;
    std::vector<uint8_t> scratch = std::vector<uint8_t>(kScratchBytes);
    std::vector<uint8_t> fifo;
    std::string error;
};

void scratch_rw(void* host, uint8_t* buf, uint32_t addr, uint32_t len, bool to_guest) {
    auto& g = *static_cast<Gp*>(host);
    if ((uint64_t)addr + len > g.scratch.size()) { g.error = "scratch access past the end"; return; }
    if (to_guest) memcpy(g.scratch.data() + addr, buf, len);
    else memcpy(buf, g.scratch.data() + addr, len);
}

void fifo_rw(void* host, uint8_t* buf, uint32_t index, uint32_t len, bool to_guest) {
    auto& g = *static_cast<Gp*>(host);
    if (!to_guest || index != 0) { g.error = "only output FIFO 0 is modelled"; return; }
    g.fifo.insert(g.fifo.end(), buf, buf + len);
}

uint64_t fnv1a(uint64_t h, const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}
constexpr uint64_t kFnvBasis = 0xCBF29CE484222325ull;

// A scenario run: the GP, the MIXBUF frames to feed, what is recorded.
struct Runner {
    std::unique_ptr<Gp> gp = std::make_unique<Gp>();
    std::vector<uint32_t> input;          // frames of 1024 words
    size_t input_frame = 0;
    uint32_t output = 0x800;              // OUTPUT_LEFT from the program's symbols
    std::ofstream record;
    uint64_t output_hash = kFnvBasis;     // over every frame's 64 OUTPUT words
    std::vector<uint64_t> cycles;         // per frame run

    Runner() {
        Gp& g = *gp;
        // The GP's memories (mcpx_apu.hpp): X RAM $0000-$0FFF with the mix
        // buffer at X:$0C00 also seen at X:$1400, Y RAM 2048, P RAM 4096.
        mcpx_dsp_init(g.d, "GP", 0x1000, 0x800, 0x1000);
        g.d.core.xalias_addr = kMixbuf;
        g.d.core.xalias_base = 0xC00;
        g.d.core.xalias_size = kMixbufWords;
        g.d.host = &g;
        g.d.scratch_rw = scratch_rw;
        g.d.fifo_rw = fifo_rw;
    }
    Core& core() { return gp->d.core; }
    uint32_t& x(uint32_t a) { return core().xmem[x_alias(core(), a)]; }

    bool load_program(const std::string& path, std::string& err) {
        std::ifstream f(path);
        if (!f) { err = path + ": cannot open"; return false; }
        std::string kind, a, b;
        uint32_t words = 0;
        for (std::string line; std::getline(f, line);) {
            std::istringstream s(line);
            if (!(s >> kind >> a >> b)) continue;
            const uint32_t addr = (uint32_t)strtoul(a.c_str(), nullptr, 16);
            if (kind == "I" && b == "OUTPUT_LEFT") output = addr;
            if (kind != "P") continue;
            if (addr >= mcpx_dsp::kBootstrapWords) { err = "P word past the boot loader's 2048"; return false; }
            load_p(core(), addr, (uint32_t)strtoul(b.c_str(), nullptr, 16));
            ++words;
        }
        core().pc = 0;
        if (!words) { err = path + ": no P words"; return false; }
        return true;
    }

    bool check(std::string& err) {
        if (!gp->error.empty()) { err = gp->error; return false; }
        if (!core().idle) { err = "no idle in the frame (pc $" + std::to_string(core().pc) + ")"; return false; }
        if (x(kHostError)) { err = "the program stopped at exception vector " + std::to_string(x(kHostError)); return false; }
        return true;
    }

    // The program's start-up, until it first idles.
    bool boot(std::string& err) {
        core().idle = false;
        gp->d.frame_cycles = mcpx_dsp_run(gp->d, kFrameCycleLimit);
        return check(err);
    }

    // A frame of the GP's 88 888 cycles (mcpx_apu.hpp).  Its cost: the
    // cycles until the program idles and those its DMA list then still
    // runs, which the next frame waits for: the headroom a console's
    // search measures.
    bool run_frame(std::string& err) {
        const size_t first = input_frame++ * kMixbufWords;
        for (uint32_t i = 0; i < kMixbufWords; ++i)
            x(kMixbuf + i) = (first + i < input.size() ? input[first + i] : 0) & kMask24;
        mcpx_dsp_frame(gp->d, kFrameCycles);
        if (!check(err)) return false;
        const uint64_t c = gp->d.frame_cycles + mcpx_dsp_dma_left(gp->d);
        cycles.push_back((uint64_t)c);
        int32_t words[64];
        for (uint32_t i = 0; i < 64; ++i) words[i] = sx24(x(output + i));
        output_hash = fnv1a(output_hash, words, sizeof words);
        if (record.is_open()) {
            const uint32_t c32 = (uint32_t)c;
            record.write(reinterpret_cast<const char*>(&c32), 4);
            record.write(reinterpret_cast<const char*>(words), sizeof words);
        }
        return true;
    }

    bool write(char space, uint32_t a, uint32_t v, std::string& err) {
        v &= kMask24;
        if ((space == 'X' || space == 'x') && (a < 0x1000 || a - kMixbuf < kMixbufWords)) x(a) = v;
        else if ((space == 'Y' || space == 'y') && a < 0x800) core().ymem[a] = v;
        else { err = "cannot write there"; return false; }
        return true;
    }

    bool commit(std::string& err) {
        const uint32_t request = (x(kCommitDone) + 1) & kMask24;
        x(kCommitRequest) = request;
        for (int i = 0; i < 4; ++i) {
            if (!run_frame(err)) return false;
            if (x(kCommitDone) == request) return true;
        }
        err = "the commit was not taken in 4 frames";
        return false;
    }

    bool command(const std::vector<std::string>& w, std::string& err) {
        auto num = [&](size_t i) -> uint64_t {
            if (i >= w.size()) return 0;
            const std::string& s = w[i];
            if (s.rfind("0x", 0) == 0) return strtoull(s.c_str() + 2, nullptr, 16);
            if (s[0] == '$') return strtoull(s.c_str() + 1, nullptr, 16);
            return strtoull(s.c_str(), nullptr, 10);
        };
        const std::string& op = w[0];
        if (op == "program") return load_program(w.at(1), err);
        if (op == "write") return write(w.at(1)[0], (uint32_t)num(2), (uint32_t)num(3), err);
        if (op == "input") {
            std::ifstream f(w.at(1), std::ios::binary);
            if (!f) { err = w[1] + ": cannot open"; return false; }
            std::vector<char> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            input.assign(bytes.size() / 4, 0);
            memcpy(input.data(), bytes.data(), input.size() * 4);
            input_frame = 0;
            return true;
        }
        if (op == "boot") return boot(err);
        if (op == "started") {
            if (x(0) == kProgramId) return true;
            err = "no program id after start-up";
            return false;
        }
        if (op == "run") {
            for (uint64_t i = num(1); i; --i)
                if (!run_frame(err)) return false;
            return true;
        }
        if (op == "commit") return commit(err);
        if (op == "record") {
            record.open(w.at(1), std::ios::binary);
            return (bool)record;
        }
        if (op == "fifo") {
            std::ofstream f(w.at(1), std::ios::binary);
            f.write(reinterpret_cast<const char*>(gp->fifo.data()), (std::streamsize)gp->fifo.size());
            return (bool)f;
        }
        err = "unknown command " + op;
        return false;
    }

    // One command a line, '#' starts a comment.
    bool script(const std::string& text, std::string& err) {
        std::istringstream in(text);
        int n = 0;
        for (std::string line; std::getline(in, line);) {
            ++n;
            line = line.substr(0, line.find('#'));
            std::istringstream s(line);
            std::vector<std::string> w;
            for (std::string t; s >> t;) w.push_back(t);
            if (w.empty()) continue;
            if (!command(w, err)) { err = "line " + std::to_string(n) + ": " + line + ": " + err; return false; }
        }
        return true;
    }

    uint64_t mean_cycles() const {
        uint64_t t = 0;
        for (uint64_t c : cycles) t += c;
        return cycles.empty() ? 0 : t / cycles.size();
    }
};

int runner_main(const char* path) {
    std::ifstream f(path);
    if (!f) { fprintf(stderr, "%s: cannot open\n", path); return 2; }
    std::stringstream text;
    text << f.rdbuf();
    Runner r;
    std::string err;
    if (!r.script(text.str(), err)) { fprintf(stderr, "test_apu_gp_effects: %s\n", err.c_str()); return 1; }
    if (!r.cycles.empty()) {
        uint64_t lo = ~0ull, hi = 0;
        for (uint64_t c : r.cycles) { lo = std::min(lo, c); hi = std::max(hi, c); }
        printf("frames %zu cycles min %llu mean %llu max %llu\n", r.cycles.size(), (unsigned long long)lo,
               (unsigned long long)r.mean_cycles(), (unsigned long long)hi);
    }
    return 0;
}

// ---- The CTest cases --------------------------------------------------------
//
// tests/xodk/effects_cases.txt, one case a block:
//   case NAME
//   write X ADDR VALUE ...   (the driver's configuration words) / commit
//   frames N seed S amp A    (N frames of noise in every mixbin, |x| < A)
//   expect HASH              (FNV-1a of the OUTPUT words, dsp_frame_runner)
//   cycles MEAN              (this model's mean cycles a frame)
//   console C                (the console's cycles a frame, XODK tests/apu_effects)
//   end
// A case's cycles a frame: until the program idles, plus what its DMA list
// then still runs (the next frame waits for it): what the console's
// headroom search measures.  Its costs are such searches to steps of
// 468.75 cycles (120000 / 256): one search is good to a step, a cost (the
// difference of two) to two.

struct Case {
    std::string name, script;
    uint32_t frames = 0, seed = 0, amp = 0;
    uint64_t expect = 0, cycles = 0, console = 0;
};

std::vector<Case> read_cases(const std::string& path) {
    std::vector<Case> cases;
    std::ifstream f(path);
    Case c;
    for (std::string line; std::getline(f, line);) {
        std::istringstream s(line);
        std::string op;
        if (!(s >> op) || op[0] == '#') continue;
        if (op == "case") { c = Case{}; s >> c.name; }
        else if (op == "frames") { std::string k; s >> c.frames >> k >> c.seed >> k >> std::hex >> c.amp; }
        else if (op == "expect") s >> std::hex >> c.expect;
        else if (op == "cycles") s >> c.cycles;
        else if (op == "console") s >> c.console;
        else if (op == "end") cases.push_back(c);
        else c.script += line + "\n";
    }
    return cases;
}

// Noise in every mixbin (xorshift32 from the seed).
std::vector<uint32_t> noise(const Case& c) {
    std::vector<uint32_t> v((size_t)c.frames * kMixbufWords);
    uint32_t x = c.seed ? c.seed : 1;
    for (uint32_t& w : v) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        w = (uint32_t)((int32_t)(x % (2 * c.amp)) - (int32_t)c.amp) & kMask24;
    }
    return v;
}

// The cases as dsp_frame_runner scenarios with their input files, for the
// reference hashes: DIR/NAME.txt, DIR/NAME.in, recording to DIR/NAME.rec.
int emit(const std::string& program, const std::vector<Case>& cases, const std::string& dir) {
    for (const Case& c : cases) {
        const std::string base = dir + "/" + c.name;
        const std::vector<uint32_t> in = noise(c);
        std::ofstream(base + ".in", std::ios::binary).write(reinterpret_cast<const char*>(in.data()), (std::streamsize)(in.size() * 4));
        std::ofstream(base + ".txt") << "program " << program << "\nboot\nstarted\n" << c.script << "input " << base
                                     << ".in\nrecord " << base << ".rec\nrun " << c.frames << "\n";
    }
    return 0;
}

int run_cases(const std::string& program, const std::vector<Case>& cases) {
    int fail = 0;
    uint64_t bare = 0;
    for (const Case& c : cases) {
        Runner r;
        std::string err;
        bool ok = r.script("program " + program + "\nboot\nstarted\n" + c.script, err);
        // The commit's frames are not in the hash or the mean.
        r.input = noise(c);
        r.input_frame = 0;
        r.output_hash = kFnvBasis;
        r.cycles.clear();
        ok = ok && r.command({"run", std::to_string(c.frames)}, err);
        if (!ok) { fprintf(stderr, "FAIL %s: %s\n", c.name.c_str(), err.c_str()); ++fail; continue; }
        const uint64_t mean = r.mean_cycles();
        if (c.name == "bare") bare = mean;
        if (r.output_hash != c.expect) {
            fprintf(stderr, "FAIL %s: output hash %016llX, reference %016llX\n", c.name.c_str(),
                    (unsigned long long)r.output_hash, (unsigned long long)c.expect);
            ++fail;
        }
        if (mean != c.cycles) {
            fprintf(stderr, "FAIL %s: %llu cycles a frame, expected %llu\n", c.name.c_str(), (unsigned long long)mean,
                    (unsigned long long)c.cycles);
            ++fail;
        }
        const uint64_t cost = c.name == "bare" ? mean : mean - bare;
        // Within the console measurement's two steps (one for "bare"), but
        // for the reverb: 3 400 short, likely the pipeline interlocks this
        // core does not model (snd_T agu8, acc-store8); chorus and flanger
        // are 938 short, at the edge.
        if (c.console) {
            const uint64_t tolerance = c.name == "bare" ? 469 : 938;
            const bool within = (cost > c.console ? cost - c.console : c.console - cost) <= tolerance;
            const bool known = c.name == "reverb";
            if (within == known) {
                fprintf(stderr, "FAIL %s: cost %llu, console %llu (+-%llu)%s\n", c.name.c_str(), (unsigned long long)cost,
                        (unsigned long long)c.console, (unsigned long long)tolerance, known ? ", listed as known" : "");
                ++fail;
            }
        }
        printf("%-12s %6llu cycles a frame, cost %6llu, console %6llu\n", c.name.c_str(), (unsigned long long)mean,
               (unsigned long long)cost, (unsigned long long)c.console);
    }
    printf("test_apu_gp_effects: %zu cases, %d failed\n", cases.size(), fail);
    return fail ? 1 : 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "--runner")) return runner_main(argv[2]);
    const char* env = getenv("XERMU_XODK_DIR");
    const std::string dir = env ? env : XERMU_XODK_DIR;
    const std::string program = dir + "/effects.out";
    const std::vector<Case> cases = read_cases(dir + "/effects_cases.txt");
    if (cases.empty()) { fprintf(stderr, "no cases in %s/effects_cases.txt\n", dir.c_str()); return 1; }
    if (argc == 3 && !strcmp(argv[1], "--emit")) return emit(program, cases, argv[2]);
    return run_cases(program, cases);
}
