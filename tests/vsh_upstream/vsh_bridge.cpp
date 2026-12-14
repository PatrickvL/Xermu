// ---------------------------------------------------------------------------
// vsh_bridge.cpp -- runs abaire/nv2a_vsh_cpu's exceptional-value tests on
// Xermu's vertex shader interpreter (nv2a_vsh.glsl, compiled as C++).
//
// The upstream test file is linked unchanged; this file supplies
// nv2a_vsh_emu_execute(), which encodes each upstream step into the NV2A
// transform-program words that nv2a_vsh.glsl decodes, runs the interpreter
// and copies the registers back. Encoding limits (one constant index and one
// input index per instruction, one output per instruction) are reported as
// unsupported rather than guessed around.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <cstdlib>
#include <cstdint>

extern "C" {
#include "nv2a_vsh_disassembler.h"
#include "nv2a_vsh_emulator.h"
#include "nv2a_vsh_emulator_execution_state.h"
}

#include "gpu/nv2a_glsl_cpp.hpp"
#include "vsh_job.h"

#if defined(__clang__)
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-variable"
#elif defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#endif

namespace systems::inline microsoft::xbox {
namespace {
using namespace glsl;
using uint = uint32_t;

#define NV2A_CPP
#define CONST static constexpr
#define INOUT(T) T&
#define OUT(T) T&
#define CONST_ARRAY(T, name, n) static constexpr T name[n] = {
#define CONST_ARRAY_END }
#define XYZ(v) xyz_(v)
#define XY(v) xy_(v)
#define ZW(v) zw_(v)
#define YYYY(v) yyyy_(v)
#define ZYXW(v) zyxw_(v)
#define SET_XY(v, e) set_xy_(v, e)
#define SET_XYZ(v, e) set_xyz_(v, e)
#define PROF_ZONE(category)
#define PROF_COUNT(expr)
#define PROF_METHOD(kelvin, method)

// The interpreter's state: program words in gpu.data, constants in ctx.
struct Vsh {
    struct Data {
        uint* s;
        uint& operator[](uint i) const { return s[i]; }
    };
    struct Gpu { Data data; } gpu;
    struct RamData {
        uint* d; uint mask;
        uint& operator[](uint i) const { return d[i & mask]; }
    };
    struct Ram { RamData d; } ram;
    std::vector<uint> ram_words = std::vector<uint>(1u << 10, 0u);
    vec4 ctx[192];

    vec4 vsh_const(uint i) { return ctx[i < 191u ? i : 191u]; }
    void vsh_const_write(uint i, vec4 v, uint mask) { write_masked(ctx[i < 191u ? i : 191u], v, mask); }

#include "gpu/shaders/nv2a_common.glsl"
#include "gpu/shaders/nv2a_vsh.glsl"
};

// Absolute dword addresses as nv2a_vsh.glsl reads them (VS_PROGRAM_DW = 0xA0000 / 4).
constexpr uint kProgBase = 0xA0000u / 4u;
uint g_split_count = 0;
std::vector<uint> g_prog_words(kProgBase + 136u * 4u + 16u, 0u);

// ---- Encoder: upstream step -> transform program words (xemu layout) ------

struct Enc {
    uint w[4] = {0u, 0u, 0u, 0u};
    bool ok = true;
    const char* why = "";
    uint vidx = 0, cidx = 0;
    bool have_v = false, have_c = false;
};

uint mux_of(Nv2aVshRegisterType t) {
    switch (t) {
    case NV2ART_TEMPORARY: return 1u;
    case NV2ART_INPUT: return 2u;
    case NV2ART_CONTEXT: return 3u;
    default: return 0u;
    }
}

uint mac_code(Nv2aVshOpcode op) { return (op >= NV2AOP_MOV && op <= NV2AOP_ARL) ? uint(op) : 0u; }
// ILU codes: 1 MOV (the ILU slot has its own MOV), 2-7 RCP, RCC, RSQ, EXP, LOG, LIT.
uint ilu_code(Nv2aVshOpcode op) {
    if (op == NV2AOP_MOV) return 1u;
    return (op >= NV2AOP_RCP && op <= NV2AOP_LIT) ? uint(op) - 12u : 0u;
}

// Places an input operand in slot `which` (0 = A, 1 = B, 2 = C).
void put_operand(Enc& e, const Nv2aVshInput& in, int which) {
    uint mux = mux_of(in.type);
    uint swz = (in.swizzle[0] & 3u) << 6 | (in.swizzle[1] & 3u) << 4 | (in.swizzle[2] & 3u) << 2 | (in.swizzle[3] & 3u);
    if (in.is_relative) e.w[3] |= 1u << 1;
    if (in.type == NV2ART_INPUT) {
        if (e.have_v && e.vidx != in.index) { e.ok = false; e.why = "two input indices"; }
        e.vidx = in.index; e.have_v = true;
    } else if (in.type == NV2ART_CONTEXT) {
        if (e.have_c && e.cidx != in.index) { e.ok = false; e.why = "two constant indices"; }
        e.cidx = in.index; e.have_c = true;
    }
    uint r = (in.type == NV2ART_TEMPORARY) ? in.index : 0u;
    if (which == 0) {
        e.w[1] |= swz | (in.is_negated ? 1u << 8 : 0u);
        e.w[2] |= mux << 26 | (r & 15u) << 28;
    } else if (which == 1) {
        e.w[2] |= mux << 11 | (r & 15u) << 13 | (uint(swz) << 17) | (in.is_negated ? 1u << 25 : 0u);
    } else {
        e.w[2] |= (uint(swz) << 2) | (in.is_negated ? 1u << 10 : 0u) | ((r >> 2) & 3u);
        e.w[3] |= mux << 28 | (r & 3u) << 30;
    }
}

void put_mac_or_ilu(Enc& e, const Nv2aVshOperation& op, bool is_ilu) {
    if (op.opcode == NV2AOP_NOP) return;
    // Input routing: which operand slot each upstream input feeds.
    int slot[3] = {0, 1, 2};
    if (is_ilu) {
        slot[0] = 2;   // ILU ops read C
    } else if (op.opcode == NV2AOP_MOV || op.opcode == NV2AOP_ARL) {
        slot[0] = 0;
    } else if (op.opcode == NV2AOP_ADD) {
        slot[0] = 0; slot[1] = 2;   // ADD = A + C
    }
    int n = 0;
    for (int i = 0; i < 3; i++) {
        if (op.inputs[i].type == NV2ART_NONE) continue;
        put_operand(e, op.inputs[i], slot[i]);
        n++;
    }
    (void)n;
}

bool encode(const Nv2aVshStep& s, bool final_step, uint* w) {
    Enc e;
    uint mac = mac_code(s.mac.opcode), ilu = ilu_code(s.ilu.opcode);
    if (s.mac.opcode != NV2AOP_NOP && mac == 0u) { e.ok = false; e.why = "bad mac opcode"; }
    if (s.ilu.opcode != NV2AOP_NOP && ilu == 0u) { e.ok = false; e.why = "bad ilu opcode"; }
    put_mac_or_ilu(e, s.mac, false);
    put_mac_or_ilu(e, s.ilu, true);
    e.w[1] |= mac << 21 | ilu << 25 | (e.cidx << 13) | (e.vidx << 9);
    // Outputs. The MAC and ILU results share one output-address field: a
    // constant/output write comes from whichever op asks for it.
    uint mac_mask = 0, ilu_mask = 0, out_r = 0, o_mask = 0, o_addr = 0, o_sel = 0, o_const = 0;
    bool o_used = false;
    for (int k = 0; k < 2; k++) {
        const Nv2aVshOutput& o = s.mac.outputs[k];
        if (o.type == NV2ART_TEMPORARY && mac != 0u) { mac_mask = o.writemask; out_r = o.index; }
        else if ((o.type == NV2ART_OUTPUT || o.type == NV2ART_CONTEXT) && mac != 0u && o.writemask) {
            o_used = true; o_mask = o.writemask; o_addr = o.index; o_sel = 0; o_const = o.type == NV2ART_OUTPUT;
        }
    }
    for (int k = 0; k < 2; k++) {
        const Nv2aVshOutput& o = s.ilu.outputs[k];
        if (o.type == NV2ART_TEMPORARY && ilu != 0u) {
            ilu_mask = o.writemask;
            if (mac != 0u) { if (o.index != 1u) { e.ok = false; e.why = "ilu temp needs r1 with mac"; } }
            else out_r = o.index;
        } else if ((o.type == NV2ART_OUTPUT || o.type == NV2ART_CONTEXT) && ilu != 0u && o.writemask) {
            if (o_used) { e.ok = false; e.why = "two output writes"; }
            o_used = true; o_mask = o.writemask; o_addr = o.index; o_sel = 1; o_const = o.type == NV2ART_OUTPUT;
        }
    }
    e.w[3] |= mac_mask << 24 | ilu_mask << 16 | out_r << 20 | o_mask << 12 | (o_const << 11) | (o_sel << 2) |
              ((o_addr & 0xFFu) << 3) | (final_step ? 1u : 0u);
    for (int i = 0; i < 4; i++) w[i] = e.w[i];
    if (!e.ok) std::fprintf(stderr, "vsh_bridge: unsupported encoding: %s\n", e.why);
    return e.ok;
}

// ---- Execution -------------------------------------------------------------

Vsh& vm() {
    static Vsh v;
    static bool init = false;
    if (!init) {
        v.gpu.data.s = g_prog_words.data();
        v.ram.d = {v.ram_words.data(), uint(v.ram_words.size()) - 1u};
        init = true;
    }
    return v;
}

vec4 load4(const float* p) { return vec4(p[0], p[1], p[2], p[3]); }
void store4(float* p, vec4 v) { p[0] = v.x; p[1] = v.y; p[2] = v.z; p[3] = v.w; }

} // namespace
} // namespace systems::xbox

// The encoding has one input index and one constant index per instruction
// (upstream's own parser reads them the same way), so an op whose operands
// need a second input or constant is split: a MOV of that operand into a
// temporary comes first, and the op reads the temporary. The MOV keeps its
// source's bits, relative addressing and an identity swizzle; the op keeps its
// swizzle and negation. Temporaries the step does not use are taken from r11 down.
// Set while the state is upstream's XSS state (vertex-state shader): one input
// register, 11 temporaries, no output registers.
bool g_xss = false;

void split_constants(const Nv2aVshStep& s, std::vector<Nv2aVshStep>* out) {
    Nv2aVshStep op = s;
    Nv2aVshOperation* oo = (s.mac.opcode != NV2AOP_NOP) ? &op.mac : &op.ilu;
    const Nv2aVshOperation* o = (s.mac.opcode != NV2AOP_NOP) ? &s.mac : &s.ilu;
    bool used[13] = {};
    if (g_xss) used[11] = used[12] = true;
    for (const Nv2aVshOperation* x : {&s.mac, &s.ilu}) {
        for (const Nv2aVshInput& in : x->inputs)
            if (in.type == NV2ART_TEMPORARY && in.index < 13) used[in.index] = true;
        for (const Nv2aVshOutput& out_ : x->outputs)
            if (out_.type == NV2ART_TEMPORARY && out_.index < 13) used[out_.index] = true;
    }
    int first_v = -1, first_c = -1;
    for (int i = 0; i < 3; i++) {
        const Nv2aVshInput& in = o->inputs[i];
        bool is_v = in.type == NV2ART_INPUT, is_c = in.type == NV2ART_CONTEXT;
        if (!is_v && !is_c) continue;
        int& first = is_v ? first_v : first_c;
        if (first < 0) { first = i; continue; }
        if (in.index == o->inputs[first].index) continue;
        int spare = g_xss ? 10 : 11;
        while (spare >= 0 && used[spare]) spare--;
        if (spare < 0) { std::fprintf(stderr, "vsh_bridge: no free temporary for a split\n"); std::abort(); }
        used[spare] = true;
        Nv2aVshStep pre;
        std::memset(&pre, 0, sizeof pre);
        pre.mac.opcode = NV2AOP_MOV;
        pre.mac.inputs[0] = in;
        pre.mac.inputs[0].swizzle[0] = NV2ASW_X;
        pre.mac.inputs[0].swizzle[1] = NV2ASW_Y;
        pre.mac.inputs[0].swizzle[2] = NV2ASW_Z;
        pre.mac.inputs[0].swizzle[3] = NV2ASW_W;
        pre.mac.inputs[0].is_negated = false;
        pre.mac.outputs[0].type = NV2ART_TEMPORARY;
        pre.mac.outputs[0].index = uint32_t(spare);
        pre.mac.outputs[0].writemask = NV2AWM_XYZW;
        out->push_back(pre);
        oo->inputs[i].type = NV2ART_TEMPORARY;
        oo->inputs[i].index = uint32_t(spare);
        oo->inputs[i].is_relative = false;
        systems::xbox::g_split_count++;
    }
    out->push_back(op);
}

// VSH_RECORD=<file>: every call is appended to <file> as a job (vsh_job.h).
// VSH_REPLAY=<file>: the results the GPU computed for those jobs are read back;
// the C++ run still happens and every differing dword is reported, and the
// GPU results are what the upstream checks see.
FILE* g_record = nullptr;
FILE* g_replay = nullptr;
uint32_t g_calls = 0, g_mismatched_calls = 0, g_mismatched_words = 0;

void io_setup() {
    static bool done = false;
    if (done) return;
    done = true;
    if (const char* p = getenv("VSH_RECORD")) g_record = fopen(p, "wb");
    if (const char* p = getenv("VSH_REPLAY")) g_replay = fopen(p, "rb");
    if (g_replay == nullptr && getenv("VSH_REPLAY")) std::abort();
}

void put4(uint32_t* dst, systems::xbox::glsl::vec4 v) {
    float f[4] = {v.x, v.y, v.z, v.w};
    memcpy(dst, f, sizeof f);
}
void get4(const uint32_t* src, float* dst) { memcpy(dst, src, 4 * sizeof(float)); }

extern "C" void nv2a_vsh_emu_execute(Nv2aVshExecutionState* state, const Nv2aVshProgram* program) {
    using namespace systems::xbox;
    using systems::xbox::glsl::vec4;
    io_setup();
    Vsh& v = vm();
    std::vector<Nv2aVshStep> steps;
    for (const Nv2aVshStep* s = program->steps;; ++s) {
        std::vector<Nv2aVshStep> parts;
        split_constants(*s, &parts);
        for (Nv2aVshStep& p : parts) p.is_final = false;
        parts.back().is_final = s->is_final;
        steps.insert(steps.end(), parts.begin(), parts.end());
        if (s->is_final) break;
    }
    memset(&g_prog_words[kProgBase], 0, 136 * 4 * sizeof(uint32_t));
    uint32_t slot = 0;
    for (const Nv2aVshStep& s : steps) {
        uint32_t w[4];
        if (!encode(s, s.is_final, w)) std::abort();
        for (int k = 0; k < 4; k++) g_prog_words[kProgBase + slot * 4 + k] = w[k];
        slot++;
        if (s.is_final) break;
    }
    // Job: the state as the GPU will see it.
    uint32_t job[kJobWords] = {};
    uint32_t a0_bits;
    float a0f = state->address_reg[0];
    memcpy(&a0_bits, &a0f, 4);
    job[kJobA0] = a0_bits;
    g_xss = state->output_regs == nullptr;
    if (g_xss) {
        memcpy(&job[kJobV], state->input_regs, 4 * sizeof(float));
        memcpy(&job[kJobR], state->temp_regs, 11 * 4 * sizeof(float));
    } else {
        memcpy(&job[kJobV], state->input_regs, 16 * 4 * sizeof(float));
        memcpy(&job[kJobR], state->temp_regs, 12 * 4 * sizeof(float));
        memcpy(&job[kJobO], state->output_regs, 13 * 4 * sizeof(float));
    }
    memcpy(&job[kJobC], state->context_regs, 192 * 4 * sizeof(float));
    memcpy(&job[kJobProg], &g_prog_words[kProgBase], 136 * 4 * sizeof(uint32_t));
    if (g_record) fwrite(job, sizeof job, 1, g_record);

    // The C++ run.
    for (uint32_t i = 0; i < 16; i++) get4(&job[kJobV + i * 4], &v.v_regs[i].x);
    for (uint32_t i = 0; i < 12; i++) get4(&job[kJobR + i * 4], &v.r_regs[i].x);
    v.r_regs[12] = vec4(0.0f);
    for (uint32_t i = 0; i < 13; i++) get4(&job[kJobO + i * 4], &v.o_regs[i].x);
    for (uint32_t i = 0; i < 192; i++) get4(&job[kJobC + i * 4], &v.ctx[i].x);
    v.a0 = int(a0f);
    v.run_program(0u);
    uint32_t cpu[kResWords] = {};
    float a0out = float(v.a0);
    memcpy(&cpu[kResA0], &a0out, 4);
    for (uint32_t i = 0; i < 12; i++) put4(&cpu[kResR + i * 4], v.r_regs[i]);
    for (uint32_t i = 0; i < 13; i++) put4(&cpu[kResO + i * 4], v.o_regs[i]);
    for (uint32_t i = 0; i < 192; i++) put4(&cpu[kResC + i * 4], v.ctx[i]);

    // The result the upstream checks see: the GPU's when replaying.
    uint32_t res[kResWords];
    memcpy(res, cpu, sizeof res);
    if (g_replay) {
        uint32_t gpu[kResWords];
        if (fread(gpu, sizeof gpu, 1, g_replay) != 1) {
            std::fprintf(stderr, "vsh_bridge: replay ended at call %u\n", g_calls);
            std::abort();
        }
        uint32_t bad = 0;
        for (uint32_t k = 0; k < kResWords; k++) {
            if (gpu[k] != cpu[k]) {
                if (bad++ < 4)
                    std::fprintf(stderr, "vsh_bridge: call %u word %u: cpu %08x gpu %08x\n", g_calls, k, cpu[k], gpu[k]);
            }
        }
        if (bad) { g_mismatched_calls++; g_mismatched_words += bad; }
        memcpy(res, gpu, sizeof res);
    }
    g_calls++;

    for (uint32_t i = 0; i < (g_xss ? 11u : 12u); i++) memcpy(state->temp_regs + i * 4, &res[kResR + i * 4], 16);
    if (!g_xss)
        for (uint32_t i = 0; i < 13; i++) memcpy(state->output_regs + i * 4, &res[kResO + i * 4], 16);
    for (uint32_t i = 0; i < 192; i++) memcpy(state->context_regs + i * 4, &res[kResC + i * 4], 16);
    memcpy(&state->address_reg[0], &res[kResA0], 4);
}

// Reports the replay totals at exit (only when VSH_REPLAY or VSH_RECORD is set).
namespace {
struct Report {
    ~Report() {
        if (g_record) fclose(g_record);
        if (g_replay)
            std::fprintf(stderr, "vsh_bridge: %u calls replayed, %u differ from the C++ run (%u words); %u split constants\n",
                         g_calls, g_mismatched_calls, g_mismatched_words, systems::xbox::g_split_count);
    }
} g_report;
} // namespace

// One step, run as a one-step program (the step is final on its own).
extern "C" void nv2a_vsh_emu_apply(Nv2aVshExecutionState* state, const Nv2aVshStep* step) {
    Nv2aVshStep copy = *step;
    copy.is_final = true;
    Nv2aVshProgram program;
    program.steps = &copy;
    nv2a_vsh_emu_execute(state, &program);
}

// Upstream's rule: a context output marks its entry dirty whatever its write mask.
extern "C" void nv2a_vsh_emu_execute_track_context_writes(Nv2aVshExecutionState* state,
                                                          const Nv2aVshProgram* program, bool* context_dirty) {
    for (const Nv2aVshStep* s = program->steps;; ++s) {
        for (const Nv2aVshOperation* op : {&s->mac, &s->ilu}) {
            if (op->opcode == NV2AOP_NOP) continue;
            if (op->outputs[0].type == NV2ART_CONTEXT) context_dirty[op->outputs[0].index] = true;
            else if (op->outputs[1].type == NV2ART_CONTEXT) context_dirty[op->outputs[1].index] = true;
        }
        nv2a_vsh_emu_apply(state, s);
        if (s->is_final) break;
    }
}
