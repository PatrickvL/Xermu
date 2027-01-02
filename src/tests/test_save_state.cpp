// Save states (systems/microsoft/xbox/save_state.hpp, doc/design/save-states.md):
// step 1, the CPU, RAM, PIC, PIT, CMOS, the device clock and event queue;
// step 2, the HLE kernel and its hard disk (namespace hle, at the end).
//
// The guest, assembled below (no NASM needed): paging on, the PIT at about
// 11 kHz through the PIC into an ISR that hashes the interrupted EIP and
// RDTSC, and a loop of memory work, RDTSC, RTC reads and a delay loop; at
// the end it stores its results and halts.  Two device events of a kind the
// test registers are queued at boot, one due between M and N and one after
// N; their commits write into guest RAM.
//
// Per memory mode:
//   - A: boot, run to M, save S_M, run to N, save S_A, run to the end;
//   - B: boot, load S_M, run to N, save S_B, run to the end;
//   - C: boot, run to N, save S_C;
//   S_A, S_B and S_C must be byte-identical (the timestamp is fixed), and
//   A and B must end with the results of a run that was never stopped.
// Then: corrupt files (a flipped byte, a truncated file, a body whose
// section runs past its end behind a valid checksum) and states from other
// machines (RTC boot time, program, AV pack) are refused with a message
// naming what failed, and the machine is left as it was; a machine whose
// unserialised devices were used refuses to save, naming them.
#include "systems/microsoft/xbox/save_state.hpp"
#include "systems/microsoft/xbox/xbox_system.hpp"
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/sha1.hpp"
#include "systems/microsoft/xbox/tracked_disk.hpp"
#include "core/save_state_format.hpp"
#include "log.hpp"
#include "test_executor.hpp"

#include <zstd.h>

#include <algorithm>
#include <iterator>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace {

namespace xb = systems::xbox;

int g_failures = 0;
void check(bool ok, const std::string& what) {
    std::printf("  %-100s %s\n", what.c_str(), ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}
// check() whose message reads what the condition wrote (err): the
// condition first (a call's arguments are unsequenced).
#define CHECK(cond, what)          \
    do {                           \
        const bool ok_ = (cond);   \
        check(ok_, what);          \
    } while (0)

// ---------------------------------------------------------------------------
// The guest program.
constexpr uint32_t ORG = 0x1000, ISR = 0x1400, IDT_DESC = 0x1500;
constexpr uint32_t RESULTS = 0x3000, HASH = 0x3100, COUNT = 0x3104, IDT_BASE = 0x3800;
constexpr uint32_t PD = 0x40000, PT = 0x41000, STACK_TOP = 0xA0000, DATA = 0x100000, MARK = 0x200000;
constexpr uint32_t ROUNDS = 20000;
constexpr uint64_t BOOT_TIME = 0x01D9C5A7B0000000ull;   // 2023-08, fixed: the RTC is in the state

struct Asm {
    std::vector<uint8_t> b;
    uint32_t here() const { return ORG + uint32_t(b.size()); }
    Asm& o(std::initializer_list<uint8_t> v) { b.insert(b.end(), v); return *this; }
    Asm& d(uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i))); return *this; }
    void pad_to(uint32_t addr) { while (here() < addr) b.push_back(0x90); }
    void jnz8(uint32_t target) { o({0x75, uint8_t(int8_t(int32_t(target) - int32_t(here() + 2)))}); }
    void jnz32(uint32_t target) { o({0x0F, 0x85}).d(uint32_t(int32_t(target) - int32_t(here() + 4))); }
    void mov_mem_imm(uint32_t addr, uint32_t v) { o({0xC7, 0x05}).d(addr).d(v); }
    void out(uint8_t port, uint8_t al) { o({0xB0, al, 0xE6, port}); }
};

std::vector<uint8_t> guest_program() {
    Asm a;
    a.o({0xFA});                                              // cli
    // Page tables: 0-4 MB identity mapped.
    a.o({0xBF}).d(PD);                                        // mov edi, PD
    a.o({0x31, 0xC0});                                        // xor eax, eax
    a.o({0xB9}).d(1024);                                      // mov ecx, 1024
    a.o({0xF3, 0xAB});                                        // rep stosd
    a.mov_mem_imm(PD, PT | 3);
    a.o({0xBF}).d(PT);                                        // mov edi, PT
    a.o({0xB8}).d(3);                                         // mov eax, 3
    a.o({0xB9}).d(1024);                                      // mov ecx, 1024
    const uint32_t pt = a.here();
    a.o({0xAB});                                              // stosd
    a.o({0x05}).d(0x1000);                                    // add eax, 0x1000
    a.o({0x49});                                              // dec ecx
    a.jnz8(pt);
    a.o({0xB8}).d(PD);                                        // mov eax, PD
    a.o({0x0F, 0x22, 0xD8});                                  // mov cr3, eax
    a.o({0x0F, 0x20, 0xC0});                                  // mov eax, cr0
    a.o({0x0D}).d(0x80000000u);                               // or eax, 0x80000000
    a.o({0x0F, 0x22, 0xC0});                                  // mov cr0, eax
    // IDT: vector 0x40, the timer.
    a.mov_mem_imm(IDT_BASE + 0x40 * 8, (ISR & 0xFFFF) | (0x0008u << 16));
    a.mov_mem_imm(IDT_BASE + 0x40 * 8 + 4, (ISR & 0xFFFF0000u) | 0x8E00);
    a.o({0x0F, 0x01, 0x1D}).d(IDT_DESC);                      // lidt [IDT_DESC]
    // PIC: vectors 0x40-0x47, IRQ 0 only.  PIT channel 0, mode 2, count 100.
    a.out(0x20, 0x11); a.out(0x21, 0x40); a.out(0x21, 0x04); a.out(0x21, 0x01); a.out(0x21, 0xFE);
    a.out(0x43, 0x34); a.out(0x40, 100); a.out(0x40, 0);
    a.mov_mem_imm(HASH, 0x811C9DC5u);
    a.mov_mem_imm(COUNT, 0);
    a.o({0x31, 0xF6});                                        // xor esi, esi
    a.o({0xBD}).d(ROUNDS);                                    // mov ebp, ROUNDS
    a.o({0xFB});                                              // sti
    const uint32_t round = a.here();
    a.o({0x89, 0xEF});                                        // mov edi, ebp
    a.o({0x81, 0xE7}).d(0xFFF);                               // and edi, 0xFFF
    a.o({0x8B, 0x04, 0xBD}).d(DATA);                          // mov eax, [DATA + edi*4]
    a.o({0x01, 0xF0});                                        // add eax, esi
    a.o({0x89, 0x04, 0xBD}).d(DATA);                          // mov [DATA + edi*4], eax
    a.o({0x0F, 0x31});                                        // rdtsc
    a.o({0x31, 0xC6});                                        // xor esi, eax
    a.o({0x6B, 0xF6, 0x1F});                                  // imul esi, esi, 31
    a.out(0x70, 0x00);                                        // RTC seconds
    a.o({0xE4, 0x71});                                        // in al, 0x71
    a.o({0x0F, 0xB6, 0xC0});                                  // movzx eax, al
    a.o({0x01, 0xC6});                                        // add esi, eax
    a.o({0xB9}).d(200);                                       // mov ecx, 200
    const uint32_t delay = a.here();
    a.o({0x49});                                              // dec ecx
    a.jnz8(delay);
    a.o({0x4D});                                              // dec ebp
    a.jnz32(round);
    a.o({0xFA});                                              // cli
    a.o({0x89, 0x35}).d(RESULTS);                             // mov [RESULTS], esi
    a.o({0xA1}).d(HASH);  a.o({0xA3}).d(RESULTS + 4);
    a.o({0xA1}).d(COUNT); a.o({0xA3}).d(RESULTS + 8);
    a.o({0x0F, 0x31});    a.o({0xA3}).d(RESULTS + 12);
    a.out(0x21, 0xFF);
    a.o({0x31, 0xC0});                                        // xor eax, eax
    a.o({0xF4});                                              // hlt
    a.pad_to(ISR);
    a.o({0x50, 0x52});                                        // push eax; push edx
    a.o({0xA1}).d(HASH);                                      // mov eax, [HASH]
    a.o({0x69, 0xC0}).d(0x01000193);                          // imul eax, eax, 0x01000193
    a.o({0x33, 0x44, 0x24, 0x08});                            // xor eax, [esp + 8]: the interrupted EIP
    a.o({0xA3}).d(HASH);                                      // mov [HASH], eax
    a.o({0x0F, 0x31});                                        // rdtsc
    a.o({0x31, 0x05}).d(HASH);                                // xor [HASH], eax
    a.o({0xFF, 0x05}).d(COUNT);                               // inc dword [COUNT]
    a.out(0x20, 0x20);                                        // EOI
    a.o({0x5A, 0x58});                                        // pop edx; pop eax
    a.o({0xCF});                                              // iretd
    a.pad_to(IDT_DESC);
    a.o({0xFF, 0x07}).d(IDT_BASE);                            // limit, base
    return a.b;
}

std::string sha1_of(const std::vector<uint8_t>& v) {
    sha1_detail::SHA1_CTX c;
    uint8_t d[20];
    sha1_detail::sha1_init(&c);
    sha1_detail::sha1_update(&c, v.data(), v.size());
    sha1_detail::sha1_final(&c, d);
    char s[41];
    for (int i = 0; i < 20; ++i) std::snprintf(s + 2 * i, 3, "%02x", d[i]);
    return s;
}

// ---------------------------------------------------------------------------
// A device event kind of the test's: its commit mixes its arg and the
// device time into a word of guest RAM.
void mark_commit(void* user, uint64_t arg) {
    auto* hw = static_cast<xb::XboxHardware*>(user);
    uint32_t v;
    std::memcpy(&v, hw->ram + MARK, 4);
    v = v * 31 + uint32_t(arg) + uint32_t(hw->device_time);
    std::memcpy(hw->ram + MARK, &v, 4);
}

struct Machine {
    std::unique_ptr<Executor> exec = make_test_executor();
    std::unique_ptr<xb::XboxHardware> hw;
    xb::XboxOptions opts;
    xb::SaveStateIdentity id;

    Machine(MemoryMode mode, const std::vector<uint8_t>& prog, const xb::XboxOptions& o, uint64_t boot_time = BOOT_TIME,
            bool mark = true)
        : opts(o) {
        exec->memory_mode = mode;
        xb::apply_ram_size(*exec, opts);
        hw.reset(xb::xbox_setup(*exec, opts));
        exec->load_guest(ORG, prog.data(), prog.size());
        exec->ctx.gp[GP_ESP] = STACK_TOP;
        exec->ctx.eflags = 0x2;
        exec->ctx.eip = ORG;
        hw->cmos.set_boot_time(boot_time);
        id.program = sha1_of(prog);
        id.kernel = "none (a flat test program)";
        if (mark) xb::save_state_mark_boot(*exec, *hw);
    }
    ~Machine() {
        hw->stop_device_threads();
        exec->destroy();
    }
    uint64_t pos() const { return hw->device_time * exec->tick_period + exec->tick_counter; }
    // Run to the first trace boundary at or after guest time `target` (or
    // until the guest halts).  run()'s step limit is not in guest time
    // under cycle time (it counts the CPU's cycles; a device tick is
    // tick_period guest steps), so the runs shrink as the target nears and
    // end one trace at a time: where a run stops does not depend on the
    // runs before it.
    void run_to(uint64_t target) {
        while (!exec->ctx.halted && pos() < target) {
            const uint64_t chunk = std::max<uint64_t>(1, (target - pos()) / 64);
            if (exec->run(exec->ctx.eip, chunk) == RunExit::halted) break;
        }
    }
    void run_to_end() { run_to(~0ull >> 1); }
    void queue_marks(uint64_t due1, uint64_t due2) {
        hw->events.post(due1, mark_commit, hw.get(), 7);
        hw->events.post(due2, mark_commit, hw.get(), 11);
    }
    bool save(std::vector<uint8_t>& out, std::string& err, std::vector<xb::SaveDrainHook> drain = {}) {
        xb::SaveStateOptions so;
        so.timestamp = 0;   // fixed: the files are compared byte for byte
        so.version = "test";
        so.drain = std::move(drain);
        return xb::save_state_save(*exec, *hw, opts, id, so, out, err);
    }
    bool load(const std::vector<uint8_t>& s, std::string& err) {
        return xb::save_state_load(*exec, *hw, opts, id, s.data(), s.size(), err);
    }
    struct Results { bool passed; uint32_t r[4]; uint32_t mark; uint64_t device_time; uint32_t tick; };
    Results results() const {
        Results x{};
        x.passed = exec->ctx.halted && exec->ctx.gp[GP_EAX] == 0;
        std::memcpy(x.r, hw->ram + RESULTS, sizeof x.r);
        std::memcpy(&x.mark, hw->ram + MARK, 4);
        x.device_time = hw->device_time;
        x.tick = exec->tick_counter;
        return x;
    }
    // What a refused load must leave alone.
    std::string fingerprint() const {
        std::vector<uint8_t> v(hw->ram, hw->ram + exec->ram_size);
        const GuestContext& c = exec->ctx;
        const uint8_t* p = reinterpret_cast<const uint8_t*>(c.gp);
        v.insert(v.end(), p, p + sizeof c.gp);
        for (uint64_t x : {uint64_t(c.eip), uint64_t(c.cr3), hw->device_time, uint64_t(exec->tick_counter),
                           uint64_t(hw->pit.counted), uint64_t(hw->pic.master.imr), uint64_t(hw->events.size())})
            for (int i = 0; i < 8; ++i) v.push_back(uint8_t(x >> (8 * i)));
        return sha1_of(v);
    }
};

bool same(const Machine::Results& a, const Machine::Results& b) {
    return a.passed && b.passed && std::memcmp(a.r, b.r, sizeof a.r) == 0 && a.mark == b.mark &&
           a.device_time == b.device_time && a.tick == b.tick;
}

std::string describe(const Machine::Results& x) {
    char s[200];
    std::snprintf(s, sizeof s, "checksum %08X, irq hash %08X, %u irqs, mark %08X, device time %llu + %u", x.r[0], x.r[1],
                  x.r[2], x.mark, (unsigned long long)x.device_time, x.tick);
    return s;
}

// ---------------------------------------------------------------------------
// The byte-identical test, in one memory mode.  Returns S_M for the tests
// that follow.
std::vector<uint8_t> resume_test(MemoryMode mode, const std::vector<uint8_t>& prog, const xb::XboxOptions& opts) {
    const char* mname = mode == MemoryMode::fastmem ? "fastmem" : "handlers";
    std::printf("%s: save at M, resume, save at N\n", mname);
    // A run that never stops, for the end results and the guest's length.
    uint64_t end_pos = 0, end_dt = 0;
    Machine::Results ref;
    {
        Machine r(mode, prog, opts);
        r.run_to_end();
        end_pos = r.pos();
        end_dt = r.hw->device_time;
        ref = r.results();
    }
    const uint64_t M = end_pos / 3, N = end_pos * 2 / 3;
    const uint64_t due1 = end_dt / 2, due2 = end_dt * 5 / 6;   // between M and N, after N
    check(ref.passed && ref.r[2] > 100, std::string("the guest runs to its end: ") + describe(ref));
    Machine::Results with_marks;
    {
        Machine r(mode, prog, opts);
        r.queue_marks(due1, due2);
        r.run_to_end();
        with_marks = r.results();
    }

    std::vector<uint8_t> s_m, s_a, s_b, s_c;
    std::string err;
    Machine::Results ra, rb;
    uint64_t pos_m = 0, pos_a = 0, pos_b = 0, pos_c = 0;
    {
        Machine a(mode, prog, opts);
        a.queue_marks(due1, due2);
        a.run_to(M);
        pos_m = a.pos();
        CHECK(a.save(s_m, err), "A: saves at M " + err);
        a.run_to(N);
        pos_a = a.pos();
        CHECK(a.save(s_a, err), "A: saves at N " + err);
        a.run_to_end();
        ra = a.results();
    }
    {
        Machine b(mode, prog, opts);
        CHECK(b.load(s_m, err), "B: loads the state saved at M " + err);
        check(b.pos() == pos_m, "B: resumes at M's guest time");
        b.run_to(N);
        pos_b = b.pos();
        CHECK(b.save(s_b, err), "B: saves at N " + err);
        b.run_to_end();
        rb = b.results();
    }
    {
        Machine c(mode, prog, opts);
        c.queue_marks(due1, due2);
        c.run_to(N);
        pos_c = c.pos();
        CHECK(c.save(s_c, err), "C: saves at N, straight from boot " + err);
    }
    char what[200];
    std::snprintf(what, sizeof what, "saved at M = %llu steps (asked %llu), N = %llu / %llu / %llu (asked %llu), %zu / %zu bytes",
                  (unsigned long long)pos_m, (unsigned long long)M, (unsigned long long)pos_a, (unsigned long long)pos_b,
                  (unsigned long long)pos_c, (unsigned long long)N, s_m.size(), s_a.size());
    check(pos_a == pos_b && pos_b == pos_c, what);
    check(!s_a.empty() && s_a == s_b, "the state saved at N after a load (B) is byte-identical to the original run's (A)");
    check(!s_a.empty() && s_a == s_c, "the state saved at N straight from boot (C) is byte-identical to A");
    check(s_m != s_a, "the states at M and N differ");
    check(same(ra, with_marks), "A ends as a run never stopped: " + describe(ra));
    check(same(rb, with_marks), "B ends as a run never stopped: " + describe(rb));
    check(with_marks.mark != 0 && with_marks.mark != ref.mark, "the queued events' commits reached guest RAM");
    return s_m;
}

// ---------------------------------------------------------------------------
// The drain: hooks and due events repeat until a pass does no work (a hook
// that works for three passes settles; one that never stops refuses the
// save), and a hook still busy after it refuses the save.
struct DrainProbe { int work_left = 0, calls = 0; const char* busy = nullptr; };
bool probe_fn(void* u) {
    auto* p = static_cast<DrainProbe*>(u);
    ++p->calls;
    if (p->work_left < 0) return true;
    return p->work_left > 0 && p->work_left-- > 0;
}
const char* probe_busy(void* u) { return static_cast<DrainProbe*>(u)->busy; }

void drain_tests(const std::vector<uint8_t>& prog, const xb::XboxOptions& opts) {
    std::printf("drain\n");
    std::string err;
    std::vector<uint8_t> out;
    {
        Machine m(MemoryMode::fastmem, prog, opts);
        m.run_to(1000);
        DrainProbe p{3};
        const bool ok = m.save(out, err, {{probe_fn, probe_busy, &p}}) && p.calls == 4;
        CHECK(ok, "a hook with work for three passes settles on the fourth: " + std::to_string(p.calls) + " calls " + err);
    }
    {
        Machine m(MemoryMode::fastmem, prog, opts);
        m.run_to(1000);
        DrainProbe p{-1};
        const bool ok = !m.save(out, err, {{probe_fn, probe_busy, &p}}) && p.calls == 8 &&
                        err.find("did not settle") != std::string::npos;
        check(ok, "a hook that never settles refuses the save after 8 passes (" + err + ")");
    }
#ifdef NDEBUG   // (debug builds assert there)
    {
        Machine m(MemoryMode::fastmem, prog, opts);
        m.run_to(1000);
        DrainProbe p{0, 0, "a render is in flight"};
        const bool ok = !m.save(out, err, {{probe_fn, probe_busy, &p}}) && err.find("a render is in flight") != std::string::npos;
        check(ok, "a hook still busy after the drain refuses the save (" + err + ")");
    }
#endif
}

// ---------------------------------------------------------------------------
// The APU section: the sample counter on and the GP DSP running a loop
// (four NOPs and JMP $0, bootstrapped from a scratch page near the top of
// RAM) that takes its whole budget every frame, so frames start at device
// ticks and one is in flight at almost any time (its commit, APUF, queued a
// frame later).  A saves at M with a
// frame in flight and at N; B loads M and saves at N; C runs to N from
// boot.  The three states at N are byte-identical and A and B end alike.
void apu_setup(Machine& m) {
    const uint32_t table = m.exec->ram_size - 0x10000, code = table + 0x1000;
    const uint32_t sge[4] = {code, 0, code + 0x1000, 0};   // (entries of 8 bytes: page, control)
    const uint32_t prog[5] = {0, 0, 0, 0, 0x0C0000};   // NOP x4, JMP $0
    std::memcpy(m.hw->ram + table, sge, sizeof sge);
    std::memcpy(m.hw->ram + code, prog, sizeof prog);
    chip::apu_write(chip::papu::GPSADDR, table, 4, &m.hw->apu);
    chip::apu_write(chip::papu::GPSMAXSGE, 1, 4, &m.hw->apu);
    chip::apu_write(chip::papu::SECTL, chip::papu::SECTL_XCNTMODE, 4, &m.hw->apu);
    chip::apu_write(chip::papu::GP_BASE + chip::papu::GPRST, chip::papu::GPRST_GPRST | chip::papu::GPRST_GPDSPRST, 4,
                    &m.hw->apu);
}

void apu_test(const std::vector<uint8_t>& prog, const xb::XboxOptions& opts) {
    std::printf("APU: a frame in flight at the save, resume, save again\n");
    uint64_t end_pos = 0;
    {
        Machine r(MemoryMode::fastmem, prog, opts);
        apu_setup(r);
        r.run_to_end();
        end_pos = r.pos();
    }
    const uint64_t M = end_pos / 3, N = end_pos * 2 / 3;
    struct Apu { uint64_t frames, gp_cycles, gp_pc; Machine::Results r; };
    auto apu_of = [](const Machine& m) {
        return Apu{m.hw->apu.frame_seq, m.hw->apu.gp.core.cycles, m.hw->apu.gp.core.pc, m.results()};
    };
    std::vector<uint8_t> s_m, s_a, s_b, s_c;
    std::string err;
    Apu a_end{}, b_end{};
    {
        Machine a(MemoryMode::fastmem, prog, opts);
        apu_setup(a);
        a.run_to(M);
        check(a.hw->apu.frame_in_flight && a.hw->apu.frame_seq > 1 && a.hw->apu.gp.core.cycles > 0,
              "A: at M the GP ran " + std::to_string(a.hw->apu.frame_seq) + " frames and one is in flight");
        CHECK(a.save(s_m, err), "A: saves at M " + err);
        a.run_to(N);
        CHECK(a.save(s_a, err), "A: saves at N " + err);
        a.run_to_end();
        a_end = apu_of(a);
    }
    {
        Machine b(MemoryMode::fastmem, prog, opts);
        CHECK(b.load(s_m, err), "B: loads the state saved at M " + err);
        check(b.hw->apu.frame_in_flight, "B: the frame in flight at M is in flight after the load");
        b.run_to(N);
        CHECK(b.save(s_b, err), "B: saves at N " + err);
        b.run_to_end();
        b_end = apu_of(b);
    }
    {
        Machine c(MemoryMode::fastmem, prog, opts);
        apu_setup(c);
        c.run_to(N);
        CHECK(c.save(s_c, err), "C: saves at N straight from boot " + err);
    }
    check(!s_a.empty() && s_a == s_b, "B's state at N is byte-identical to A's (" + std::to_string(s_a.size()) + " bytes)");
    check(!s_a.empty() && s_a == s_c, "C's state at N is byte-identical to A's");
    check(a_end.frames == b_end.frames && a_end.gp_cycles == b_end.gp_cycles && a_end.gp_pc == b_end.gp_pc &&
              same(a_end.r, b_end.r),
          "B ends as A: " + std::to_string(a_end.frames) + " frames, GP at " + std::to_string(a_end.gp_cycles) +
              " cycles, " + describe(a_end.r));
}

// ---------------------------------------------------------------------------
// The file's parts, for building corrupt files with a valid checksum.
void rehash(std::vector<uint8_t>& f, size_t hashed_len) {
    sha1_detail::SHA1_CTX c;
    sha1_detail::sha1_init(&c);
    sha1_detail::sha1_update(&c, f.data(), hashed_len);
    sha1_detail::sha1_final(&c, f.data() + hashed_len);
}
uint32_t get32(const std::vector<uint8_t>& f, size_t at) { uint32_t v; std::memcpy(&v, f.data() + at, 4); return v; }
uint64_t get64(const std::vector<uint8_t>& f, size_t at) { uint64_t v; std::memcpy(&v, f.data() + at, 8); return v; }

// A copy of `s` whose body is `body` (compressed anew, the checksum valid).
std::vector<uint8_t> with_body(const std::vector<uint8_t>& s, const std::vector<uint8_t>& body) {
    const size_t body_at = 16 + get32(s, 12);   // magic, version, header length, header
    std::vector<uint8_t> f(s.begin(), s.begin() + long(body_at));
    std::vector<uint8_t> z(ZSTD_compressBound(body.size()));
    z.resize(ZSTD_compress(z.data(), z.size(), body.data(), body.size(), 1));
    for (uint64_t v : {uint64_t(body.size()), uint64_t(z.size())})
        for (int i = 0; i < 8; ++i) f.push_back(uint8_t(v >> (8 * i)));
    f.insert(f.end(), z.begin(), z.end());
    const size_t hashed = f.size();
    f.resize(hashed + 20 + 4, 0);   // checksum, no thumbnail
    rehash(f, hashed);
    return f;
}
std::vector<uint8_t> body_of(const std::vector<uint8_t>& s) {
    const size_t body_at = 16 + get32(s, 12);
    std::vector<uint8_t> body(size_t(get64(s, body_at)));
    const size_t zlen = size_t(get64(s, body_at + 8));
    ZSTD_decompress(body.data(), body.size(), s.data() + body_at + 16, zlen);
    return body;
}

// The sections two states differ in ("" if none), for a failure's message.
std::string differing_sections(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.empty() || b.empty()) return "a state is missing";
    const std::vector<uint8_t> x = body_of(a), y = body_of(b);
    std::string out;
    for (size_t i = 0, j = 0; i + 16 <= x.size() && j + 16 <= y.size();) {
        const uint64_t lx = get64(x, i + 8), ly = get64(y, j + 8);
        if (get32(x, i) != get32(y, j) || lx != ly ||
            std::memcmp(x.data() + i + 16, y.data() + j + 16, size_t(std::min(lx, ly))) != 0) {
            size_t at = 0;
            while (at < std::min(lx, ly) && x[i + 16 + at] == y[j + 16 + at]) ++at;
            out += save_state::fourcc_name(get32(x, i)) + " (at " + std::to_string(at) + " of " + std::to_string(lx) + ") ";
        }
        i += 16 + size_t(lx);
        j += 16 + size_t(ly);
    }
    return out;
}

void refusal_tests(const std::vector<uint8_t>& prog, const xb::XboxOptions& opts, const std::vector<uint8_t>& s_m) {
    std::printf("refusals\n");
    std::string err;
    auto refused = [&](const char* what, const std::vector<uint8_t>& file, const char* expect, Machine* on = nullptr) {
        std::unique_ptr<Machine> own;
        if (!on) { own = std::make_unique<Machine>(MemoryMode::fastmem, prog, opts); on = own.get(); }
        const std::string before = on->fingerprint();
        const bool loaded = on->load(file, err);
        const bool named = err.find(expect) != std::string::npos;
        check(!loaded && named && on->fingerprint() == before,
              std::string(what) + ": refused, machine unchanged (" + err + ")");
    };
    {
        Machine m(MemoryMode::fastmem, prog, opts);
        CHECK(m.load(s_m, err), "the intact state loads " + err);
    }
    {
        // A state from a host with another granule says why, from the values.
        const xb::SaveStateKey win = {{"hle_host_granule", "65536"}}, lin = {{"hle_host_granule", "4096"}};
        const std::string d = xb::save_state_key_difference(win, lin);
        check(d.find("a 64 KB memory allocation granule, this host uses 4 KB") != std::string::npos,
              "another host granule is refused, explained (" + d + ")");
    }
    std::vector<uint8_t> f = s_m;
    f[f.size() / 2] ^= 0x40;
    refused("a flipped byte in the body", f, "checksum");
    f = s_m;
    f[20] ^= 0x01;   // in the header (the version string's bytes)
    refused("a flipped byte in the header", f, "checksum");
    f.assign(s_m.begin(), s_m.begin() + long(s_m.size() * 2 / 3));
    refused("a file cut in the body", f, "does not fit the file");
    f.assign(s_m.begin(), s_m.end() - 10);
    refused("a file cut in the checksum", f, "truncated");
    f = s_m;
    f[0] = 'Y';
    refused("a wrong magic", f, "magic");

    // Behind a valid checksum: a section whose length runs past the body,
    // a section cut short, an unknown section, sections twice.
    std::vector<uint8_t> body = body_of(s_m);
    check(body.size() > 16 && get32(body, 0) == xb::save_section::CPU, "the body starts with the CPU section");
    std::vector<uint8_t> b2 = body;
    const uint64_t huge = uint64_t(body.size()) * 2;
    std::memcpy(b2.data() + 8, &huge, 8);
    refused("a section longer than the body (valid checksum)", with_body(s_m, b2), "past the end of the body");
    b2 = body;
    const uint64_t cpu_len = get64(body, 8);
    const uint64_t shorter = cpu_len - 3;
    std::memcpy(b2.data() + 8, &shorter, 8);
    b2.erase(b2.begin() + long(16 + shorter), b2.begin() + long(16 + cpu_len));
    refused("a CPU section cut short (valid checksum)", with_body(s_m, b2), "truncated");
    b2 = body;
    b2[0] = 'Q';
    refused("an unknown section (valid checksum)", with_body(s_m, b2), "unknown section");
    b2 = body;
    b2.insert(b2.end(), body.begin(), body.end());
    refused("every section twice (valid checksum)", with_body(s_m, b2), "appears twice");
    b2 = body;
    b2[4] = 99;   // the CPU section's version
    refused("a section version this build does not read, with the writer named (valid checksum)", with_body(s_m, b2),
            "state written by test; section CPU  (CPU) v99, this build needs v");
    b2 = body;
    b2.resize(body.size() - 1);
    refused("a body one byte short (valid checksum)", with_body(s_m, b2), "past the end of the body");

    // Other machines: the key names the field.
    {
        Machine m(MemoryMode::fastmem, prog, opts, BOOT_TIME + 10'000'000ull);
        refused("another RTC boot time", s_m, "key field boot_time", &m);
    }
    {
        std::vector<uint8_t> other = prog;
        other.back() ^= 1;
        Machine m(MemoryMode::fastmem, other, opts);
        refused("another program", s_m, "key field program", &m);
    }
    {
        xb::XboxOptions o = opts;
        o.av_pack = chip::pic16lc_smc::AVPACK_SCART;
        Machine m(MemoryMode::fastmem, prog, o);
        refused("another AV pack", s_m, "key field av_pack", &m);
    }
    {
        xb::XboxOptions o = opts;
        o.ram_size = 64u << 20;   // (the test executor has 128 MB)
        Machine m(MemoryMode::fastmem, prog, o);
        refused("another RAM size", s_m, "key field ram_size", &m);
    }
    {
        Machine m(MemoryMode::fastmem, prog, opts, BOOT_TIME, /*mark=*/false);
        refused("a machine whose boot was not marked", s_m, "not marked", &m);
    }
}

// Saves refused on machines step 1 cannot save.
void blocker_tests(const std::vector<uint8_t>& prog, const xb::XboxOptions& opts, const std::vector<uint8_t>& s_any) {
    std::printf("devices not serialised yet\n");
    std::vector<uint8_t> out;
    std::string err;
    {
        // The NV2A has its section: a register the guest wrote is saved and loaded.
        std::vector<uint8_t> s;
        {
            Machine m(MemoryMode::fastmem, prog, opts);
            m.run_to(200'000);
            xb::nv2a_write(xb::NV2A_BASE + 0x600140, 1, 4, &m.hw->nv2a);   // PCRTC_INTR_EN
            CHECK(m.save(s, err), "a used NV2A saves " + err);
        }
        Machine b(MemoryMode::fastmem, prog, opts);
        CHECK(b.load(s, err) && b.hw->nv2a.pcrtc_regs[0x140 / 4] == 1, "its register is loaded " + err);
    }
    {
        // A refused save or load leaves the device threads as they were.  The
        // load is refused by the key (another RAM size), after the threads stop.
        xb::XboxOptions o = opts;
        o.ram_size = 64u << 20;   // (the test executor has 128 MB)
        Machine m(MemoryMode::fastmem, prog, o);
        chip::apu_start_thread(m.hw->apu, &m.hw->events, /*threaded=*/true);
        m.hw->device_threads = true;
        m.run_to(200'000);
        m.hw->events.post(1'000'000, [](void*, uint64_t) {}, nullptr, 0);   // no registered kind
        CHECK(!m.save(out, err) && m.hw->apu.worker.threaded() && m.hw->device_threads,
              "a refused save with device threads on leaves them on (" + err + ")");
        CHECK(!m.load(s_any, err) && m.hw->apu.worker.threaded() && m.hw->device_threads,
              "a refused load with device threads on leaves them on (" + err + ")");
        CHECK(err.find("ram_size") != std::string::npos, "the load was refused by the key (" + err + ")");
        m.run_to(400'000);
        check(m.hw->apu.worker.threaded() && !m.exec->ctx.halted, "the machine runs on with its threads");
    }
    {
        std::vector<uint8_t> s;
        {
            Machine m(MemoryMode::fastmem, prog, opts);
            m.run_to(200'000);
            m.exec->io_write(0x61, 0x01, 1);    // port 61: PIT gate 2
            CHECK(m.save(s, err), "a used port 61 saves " + err);
        }
        Machine b(MemoryMode::fastmem, prog, opts);
        CHECK(b.load(s, err) && (b.exec->io_read(0x61, 1) & 0x01), "its gate is loaded " + err);
    }
    {
        // A flash the guest wrote is saved whole; an unwritten one is not (the
        // key holds the boot image's sha1).
        std::vector<uint8_t> s, s0;
        {
            Machine m(MemoryMode::fastmem, prog, opts);
            m.run_to(200'000);
            CHECK(m.save(s0, err), "an unwritten flash saves " + err);
            m.hw->flash.data[0x1234] ^= 0x5A;
            CHECK(m.save(s, err), "a written flash saves " + err);
        }
        CHECK(s.size() > s0.size(), "the written flash's contents are in the state");
        Machine b(MemoryMode::fastmem, prog, opts);
        const uint8_t was = b.hw->flash.data[0x1234];
        CHECK(b.load(s, err) && b.hw->flash.data[0x1234] == uint8_t(was ^ 0x5A), "its contents are loaded " + err);
        CHECK(!b.load(s0, err) && err.find("flash was written") != std::string::npos &&
                  b.hw->flash.data[0x1234] == uint8_t(was ^ 0x5A),
              "an unwritten flash's state on a written flash is refused, nothing changed (" + err + ")");
    }
    {
        std::vector<uint8_t> s;
        {
            Machine m(MemoryMode::fastmem, prog, opts);
            m.run_to(200'000);
            m.exec->io_write(0x1F6, 0xB0, 1);   // IDE: select the slave (the DVD drive)
            CHECK(m.save(s, err), "a used IDE saves " + err);
        }
        Machine b(MemoryMode::fastmem, prog, opts);
        CHECK(b.load(s, err) && b.hw->ide.primary.bus.sel == 1, "its selection is loaded " + err);
    }
    {
        Machine m(MemoryMode::fastmem, prog, opts);
        m.hw->events.post(1'000'000, [](void*, uint64_t) {}, nullptr, 0);
        CHECK(!m.save(out, err) && err.find("no registered kind") != std::string::npos,
              "a queued event of no registered kind refuses the save (" + err + ")");
    }
    {
        xb::XboxOptions o = opts;
        o.cycle_time = false;
        Machine m(MemoryMode::fastmem, prog, o);
        CHECK(!m.save(out, err) && err.find("cycle time") != std::string::npos,
              "cycle time off refuses the save (" + err + ")");
    }
    {
        Machine m(MemoryMode::fastmem, prog, opts);
        m.run_to(200'000);
        const std::vector<std::string> why = xb::save_state_blockers(*m.exec, *m.hw);
        check(why.empty(), "the guest's own run leaves every unserialised device idle");
    }
}

// Every XboxOptions field is in the key or named as not guest-visible
// (save_state_key's structured binding makes that a compile error); here,
// the guest-visible ones change the key.
void key_tests(const std::vector<uint8_t>& prog, const xb::XboxOptions& opts) {
    std::printf("the reproducibility key\n");
    Machine base(MemoryMode::fastmem, prog, opts);
    const xb::SaveStateKey k0 = xb::save_state_key(*base.exec, *base.hw, base.opts, base.id);
    auto differs = [&](const char* field, const xb::SaveStateKey& k) {
        bool changed = false;
        for (size_t i = 0; i < k.size() && i < k0.size(); ++i)
            if (k[i].first == field && k[i].second != k0[i].second) changed = true;
        check(changed, std::string("key field ") + field + " follows its option");
    };
    {
        // The comparison the load and the frontend's check before a restart
        // use, and the boot time a host boots with for a load.
        xb::SaveStateKey k = k0;
        check(xb::save_state_key_difference(k, k0).empty(), "a key matches itself");
        for (auto& [name, value] : k)
            if (name == "boot_time") value = "133444736000000000";   // 2023-11-14 22:13:20 UTC
        const std::string d = xb::save_state_key_difference(k, k0);
        check(d.find("boot_time differs") != std::string::npos, "the boot time differs: " + d);
        check(xb::save_state_key_difference(k, k0, "boot_time").empty(), "and nothing else");
        xb::SaveStateHeader h;
        h.key = k;
        check(xb::save_state_boot_time_env(h) == "1700000000", "the state's boot time as XERMU_BOOT_TIME");
        k.emplace_back("future", "1");
        check(xb::save_state_key_difference(k, k0, "boot_time").find("future is unknown") != std::string::npos, "an unknown field");
    }
    auto with = [&](auto&& change, const char* field) {
        xb::XboxOptions o = opts;
        change(o);
        Machine m(MemoryMode::fastmem, prog, o);
        differs(field, xb::save_state_key(*m.exec, *m.hw, m.opts, m.id));
    };
    with([](xb::XboxOptions& o) { o.ram_size = 64u << 20; }, "ram_size");   // (the test executor has 128 MB)
    with([](xb::XboxOptions& o) { o.av_pack = chip::pic16lc_smc::AVPACK_SCART; }, "av_pack");
    with([](xb::XboxOptions& o) { o.ide_timing = xb::IdeTiming::Instant; }, "ide_timing");
    with([](xb::XboxOptions& o) { o.video_standard = xb::VideoStandard::PalI; }, "video_standard");
    with([](xb::XboxOptions& o) { o.video_standard = xb::VideoStandard::PalI; o.pal60 = true; }, "pal60");
    with([](xb::XboxOptions& o) { o.video_encoder_custom = true; o.video_encoder = chip::VideoEncoder::Focus; }, "video_encoder");
    with([](xb::XboxOptions& o) { o.cycle_time = false; }, "cycle_time");
    with([](xb::XboxOptions& o) { o.board.board = xb::Board::R1_0; }, "board");
    {
        xb::XboxOptions o = opts;
        o.network = xb::NetworkMode::Nat;   // (the key takes it from the options; no NIC started here)
        differs("network", xb::save_state_key(*base.exec, *base.hw, o, base.id));
        o = opts;
        o.port_devices = "2:sbc";
        differs("controller_ports", xb::save_state_key(*base.exec, *base.hw, o, base.id));
    }
    xb::SaveStateIdentity id = base.id;
    id.input_script = "abc";
    differs("input_script", xb::save_state_key(*base.exec, *base.hw, base.opts, id));
    id = base.id;
    id.gpu_model = "lag 2";
    differs("gpu_model", xb::save_state_key(*base.exec, *base.hw, base.opts, id));
    id = base.id;
    id.hle_call_time = "on";
    differs("hle_call_time", xb::save_state_key(*base.exec, *base.hw, base.opts, id));
}

// ---------------------------------------------------------------------------
// The HLE kernel (sections HLES, HLEK, HLEF, HDD): a generated XBE whose main
// thread creates a worker (PsCreateSystemThreadEx), allocates and frees pool
// (ExAllocatePool / ExFreePool), reads the performance counter, sets a
// synchronization event every fourth round and sleeps (KeDelayExecutionThread);
// the worker waits on the event with a timeout (KeWaitForSingleObject), hashes
// the counter and sleeps.  Both mix what they see into guest RAM.
namespace hle {

constexpr uint32_t BASE = 0x10000, ENTRY = 0x200, WORKER = 0x500, THUNKS = 0x900;
constexpr uint32_t EVENT = 0xC00, HANDLE = 0xC20, I_WORKER = 0xC28, I_MAIN = 0xC30, TIMEOUT = 0xC38, W_COUNT = 0xC40,
                   W_HASH = 0xC44, M_COUNT = 0xC48, M_HASH = 0xC4C, WAITS = 0xC50;
enum Thunk { PS_CREATE, DELAY, INIT_EVENT, SET_EVENT, WAIT, POOL_ALLOC, POOL_FREE, PERF, N_THUNKS };
constexpr uint32_t ORDINALS[N_THUNKS] = {255, 99, 108, 145, 159, 14, 17, 126};
constexpr int STEPS_M = 150, STEPS_K = 150;

std::vector<uint8_t> xbe() {
    std::vector<uint8_t> f(0x1000, 0);
    auto put = [&](uint32_t off, uint32_t v) { std::memcpy(&f[off], &v, 4); };
    auto put64 = [&](uint32_t off, int64_t v) { std::memcpy(&f[off], &v, 8); };
    std::memcpy(f.data(), "XBEH", 4);
    put(0x104, BASE);
    put(0x108, 0x1000);                          // size of headers
    put(0x10C, 0x10000);                         // size of image
    put(0x110, 0x178);
    put(0x120, BASE + 0x800);                    // section headers (none)
    put(0x128, (BASE + ENTRY) ^ 0xA8FC57ABu);    // entry point (retail key)
    put(0x130, 0x10000);                         // stack
    put(0x158, (BASE + THUNKS) ^ 0x5B6D40B6u);   // kernel thunk table
    for (int i = 0; i < N_THUNKS; ++i) put(THUNKS + 4 * i, 0x80000000u | ORDINALS[i]);
    put64(I_WORKER, -20000);                     // 2 ms
    put64(I_MAIN, -5000);                        // 0.5 ms
    put64(TIMEOUT, -30000);                      // 3 ms
    std::vector<uint8_t> c;
    auto imm = [&](uint32_t v) { for (int i = 0; i < 4; ++i) c.push_back(uint8_t(v >> (8 * i))); };
    auto push = [&](uint32_t v) { c.push_back(0x68); imm(v); };
    auto call = [&](Thunk t) { c.insert(c.end(), {0xFF, 0x15}); imm(BASE + THUNKS + 4 * t); };
    auto here = [&] { return uint32_t(c.size()); };
    auto jmp = [&](uint32_t to) { c.push_back(0xE9); imm(uint32_t(int32_t(to) - int32_t(here() + 4))); };
    // Main.
    push(0); push(1); push(BASE + EVENT); call(INIT_EVENT);                     // a synchronization event, clear
    for (uint32_t v : {0u, 0u, 0u, 0x1234u, BASE + WORKER, 0u, 0u, 0x4000u, 0u, BASE + HANDLE}) push(v);
    call(PS_CREATE);
    const uint32_t loop = here();
    push(64); call(POOL_ALLOC);
    c.insert(c.end(), {0x89, 0xC6});                                              // mov esi, eax
    c.push_back(0xA1); imm(BASE + M_HASH);                                        // mov eax, [M_HASH]
    c.insert(c.end(), {0x6B, 0xC0, 0x1F, 0x01, 0xF0});                            // imul eax, eax, 31; add eax, esi
    c.push_back(0xA3); imm(BASE + M_HASH);                                        // mov [M_HASH], eax
    c.push_back(0x56); call(POOL_FREE);                                           // push esi; ExFreePool
    call(PERF);
    c.insert(c.end(), {0x31, 0x05}); imm(BASE + M_HASH);                          // xor [M_HASH], eax
    c.insert(c.end(), {0xFF, 0x05}); imm(BASE + M_COUNT);                         // inc dword [M_COUNT]
    c.insert(c.end(), {0xF7, 0x05}); imm(BASE + M_COUNT); imm(3);                 // test dword [M_COUNT], 3
    c.insert(c.end(), {0x75, 0x00});                                              // jnz skip
    const uint32_t jnz = here();
    push(0); push(1); push(BASE + EVENT); call(SET_EVENT);
    c[jnz - 1] = uint8_t(here() - jnz);
    push(BASE + I_MAIN); push(0); push(0); call(DELAY);
    jmp(loop);
    std::memcpy(&f[ENTRY], c.data(), c.size());
    // The worker (stdcall, its context).
    c.clear();
    const uint32_t wloop = here();
    push(BASE + TIMEOUT); push(0); push(0); push(0); push(BASE + EVENT); call(WAIT);
    c.insert(c.end(), {0x85, 0xC0, 0x75, 0x06});                                  // test eax, eax; jnz +6
    c.insert(c.end(), {0xFF, 0x05}); imm(BASE + WAITS);                           // inc dword [WAITS]
    call(PERF);
    c.insert(c.end(), {0x8B, 0x0D}); imm(BASE + W_HASH);                          // mov ecx, [W_HASH]
    c.insert(c.end(), {0x6B, 0xC9, 0x1F, 0x31, 0xC1});                            // imul ecx, ecx, 31; xor ecx, eax
    c.insert(c.end(), {0x89, 0x0D}); imm(BASE + W_HASH);                          // mov [W_HASH], ecx
    c.insert(c.end(), {0xFF, 0x05}); imm(BASE + W_COUNT);                         // inc dword [W_COUNT]
    push(BASE + I_WORKER); push(0); push(0); call(DELAY);
    jmp(wloop);
    std::memcpy(&f[WORKER], c.data(), c.size());
    return f;
}

namespace fs = std::filesystem;

// A machine booted from `dir` (default.xbe, hdd/), marked at boot.
struct Hle {
    std::unique_ptr<xb::XboxSystem> sys = std::make_unique<xb::XboxSystem>();
    xb::BootConfig cfg;
    xb::SaveStateIdentity id;
    bool ok = false;
    explicit Hle(const fs::path& dir, const std::vector<uint8_t>& image) {
        cfg.xbe_path = (dir / "default.xbe").string();
        cfg.hdd_dir = (dir / "hdd").string();
        cfg.options.device_threads = false;
        cfg.options.cycle_time = true;
        ok = xb::boot_hle(*sys, cfg, [](const char*) {});
        if (!ok) return;
        id.program = sha1_of(image);
        id.kernel = "hle";
        id.hle_call_time = sys->hle_heap.call_time ? "on" : "off";
        xb::save_state_mark_boot(*sys->exec, *sys->hw);
        for (int i = 0; i < 100000 && sys->hw->device_time < sys->hle_heap.boot_ready_at; ++i) xb::run_step(*sys);
    }
    ~Hle() { sys->shutdown(); }
    void steps(int n) { for (int i = 0; i < n; ++i) xb::run_step(*sys); }
    bool save(std::vector<uint8_t>& out, std::string& err) {
        xb::SaveStateOptions so;
        so.timestamp = 0;
        so.version = "test";
        return xb::save_state_save(*sys->exec, *sys->hw, cfg.options, id, so, out, err);
    }
    bool load(const std::vector<uint8_t>& s, std::string& err) {
        return xb::save_state_load(*sys->exec, *sys->hw, cfg.options, id, s.data(), s.size(), err);
    }
    uint32_t word(uint32_t off) const {
        uint32_t v = 0;
        std::memcpy(&v, sys->exec->phys + xbe::hle_ram_pa(sys->exec->ctx, BASE + off), 4);
        return v;
    }
    std::string results() const {
        char s[200];
        std::snprintf(s, sizeof s, "main %u rounds (hash %08X), worker %u (hash %08X, %u waits), %zu threads, time %llu",
                      word(M_COUNT), word(M_HASH), word(W_COUNT), word(W_HASH), word(WAITS), sys->threads.size(),
                      (unsigned long long)sys->hw->device_time);
        return s;
    }
    // What a refused load must leave alone.
    std::string fingerprint() const {
        std::vector<uint8_t> v(sys->exec->phys, sys->exec->phys + sys->exec->ram_size);
        const xbe::XbeHeap& k = sys->hle_heap;
        for (uint64_t x : {uint64_t(sys->exec->ctx.eip), sys->hw->device_time, uint64_t(sys->threads.size()),
                           uint64_t(sys->current_thread), uint64_t(k.next_handle), uint64_t(k.objects.size()),
                           uint64_t(k.timers.size()), uint64_t(k.fs.handle_count()), uint64_t(k.pages.free_count)})
            for (int i = 0; i < 8; ++i) v.push_back(uint8_t(x >> (8 * i)));
        return sha1_of(v);
    }
};

fs::path temp_dir(const char* name) {
    const fs::path dir = fs::temp_directory_path() /
        (std::string("xermu_save_state_") + name + "_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir / "hdd");
    return dir;
}
void write_xbe(const fs::path& dir, const std::vector<uint8_t>& image) {
    std::ofstream(dir / "default.xbe", std::ios::binary)
        .write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
}

// Save at M, run K more, save; a machine that loads the first state and runs
// K gives the same state and the same guest results; so does one run to M + K
// straight from boot.
void round_trip(const std::vector<uint8_t>& image) {
    std::printf("HLE kernel: save at M, resume, save at M + K\n");
    const fs::path dir = temp_dir("hle");
    write_xbe(dir, image);
    std::vector<uint8_t> s_m, s_a, s_b, s_c;
    std::string err, ra, rb;
    {
        Hle a(dir, image);
        check(a.ok, "the generated XBE boots (HLE)");
        if (!a.ok) return;
        a.steps(STEPS_M);
        // The data next to the code made its page a self-check page (the
        // CPU section carries that: guest time depends on it).
        check(a.sys->exec->self_check_pages_ > 0, "A: the XBE's page checks itself by M");
        CHECK(a.save(s_m, err), "A: saves at M " + err);
        a.steps(STEPS_K);
        CHECK(a.save(s_a, err), "A: saves at M + K " + err);
        ra = a.results();
        check(a.sys->threads.size() == 2 && a.word(W_COUNT) > 10 && a.word(M_COUNT) > 10 && a.word(WAITS) > 0,
              "both threads ran, waited and slept: " + ra);
        // A refused load leaves the machine as it was.
        std::vector<uint8_t> bad = s_m;
        if (!bad.empty()) bad[bad.size() / 2] ^= 1;
        const std::string before = a.fingerprint();
        CHECK(!a.load(bad, err) && a.fingerprint() == before, "a corrupt state is refused, machine unchanged (" + err + ")");
        a.sys->hle_heap.relaunch.pending = true;
        std::vector<uint8_t> out;
        CHECK(!a.save(out, err) && err.find("relaunch") != std::string::npos, "a pending relaunch refuses the save (" + err + ")");
        a.sys->hle_heap.relaunch.pending = false;
        err.clear();
    }
    {
        Hle b(dir, image);
        CHECK(b.ok && b.load(s_m, err), "B: loads the state saved at M " + err);
        b.steps(STEPS_K);
        CHECK(b.save(s_b, err), "B: saves at M + K " + err);
        rb = b.results();
    }
    {
        Hle c(dir, image);
        c.steps(STEPS_M + STEPS_K);
        CHECK(c.save(s_c, err), "C: saves at M + K straight from boot " + err);
    }
    check(!s_a.empty() && s_a == s_b, "B's state at M + K is byte-identical to A's (" + std::to_string(s_a.size()) +
                                          " bytes) " + differing_sections(s_a, s_b));
    check(!s_a.empty() && s_a == s_c, "C's state at M + K is byte-identical to A's " + differing_sections(s_a, s_c));
    check(ra == rb, "B ends as A: " + rb);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// A chain: save, load in a new machine, run on, save, load, ... three times,
// then the end state equals an unbroken run's; and a load into a machine
// that ran on past the save (the frontend's case) goes on as the first.
void chain(const std::vector<uint8_t>& image) {
    std::printf("HLE kernel: a chain of three save/load round trips\n");
    const fs::path dir = temp_dir("chain");
    write_xbe(dir, image);
    constexpr int LEG = STEPS_M / 2;
    std::string err;
    std::vector<uint8_t> ref, s;
    {
        Hle c(dir, image);
        if (!c.ok) { check(false, "the generated XBE boots (HLE)"); return; }
        c.steps(4 * LEG);
        CHECK(c.save(ref, err), "an unbroken run saves after four legs " + err);
    }
    {
        Hle a(dir, image);
        a.steps(LEG);
        CHECK(a.save(s, err), "leg 1 saves " + err);
    }
    for (int leg = 2; leg <= 4; ++leg) {
        Hle n(dir, image);
        CHECK(n.ok && n.load(s, err), "leg " + std::to_string(leg) + " loads the last state " + err);
        n.steps(LEG);
        CHECK(n.save(s, err), "leg " + std::to_string(leg) + " saves " + err);
    }
    check(!ref.empty() && s == ref, "after three loads the state equals the unbroken run's " + differing_sections(ref, s));
    {
        // In one machine: save, run on, load the state back, run the rest.
        Hle m(dir, image);
        std::vector<uint8_t> at;
        m.steps(LEG);
        CHECK(m.save(at, err), "saves after one leg " + err);
        m.steps(2 * LEG);
        CHECK(m.load(at, err), "loads it back after two more legs " + err);
        m.steps(3 * LEG);
        std::vector<uint8_t> end;
        CHECK(m.save(end, err), "saves after the rest " + err);
        check(!ref.empty() && end == ref, "a load into a machine that ran on goes on as the unbroken run " +
                                              differing_sections(ref, end));
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// The hard disk: sectors written to a raw volume (kept in memory) and an
// open file round-trip; a state does not load onto changed folders.
void hdd(const std::vector<uint8_t>& image) {
    std::printf("HLE hard disk: written sectors and open files\n");
    const fs::path dir = temp_dir("hdd");
    write_xbe(dir, image);
    std::vector<uint8_t> s;
    std::string err;
    uint32_t vol = 0, file = 0;
    uint8_t sector[512];
    for (int i = 0; i < 512; ++i) sector[i] = uint8_t(i * 7 + 1);
    {
        Hle a(dir, image);
        if (!a.ok) { check(false, "the generated XBE boots (HLE)"); return; }
        a.steps(20);
        xbe::HleFs& f = a.sys->hle_heap.fs;
        uint32_t done = 0;
        const auto v = f.create("\\Device\\Harddisk0\\Partition3", 0, 0xC0000000u, 1, 0, vol);
        const auto w = f.create("\\Device\\Harddisk0\\Partition1\\UDATA\\save.bin", 0, 0xC0000000u, 5, 0x40, file);
        const uint8_t text[] = "a saved game";
        check(v.status == 0 && w.status == 0 && f.write(vol, sector, 512, 0x2000, done) == 0 &&
                  f.write(file, text, sizeof text, -1, done) == 0,
              "a raw sector and a file written (host side)");
        a.steps(20);
        CHECK(a.save(s, err), "saves with a written sector and two open files " + err);
        // The digest's hashes are kept beside the folder, never in what the guest sees.
        bool inside = false;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(dir / "hdd", ec); !ec && it != fs::recursive_directory_iterator();
             it.increment(ec))
            inside |= it->path().filename().string().find("content-hashes") != std::string::npos;
        check(!inside && fs::is_regular_file(xbe::HddContentHashes::file_path((dir / "hdd").string())),
              "the contents hashes are kept beside the hard disk folder, not in it");
        uint32_t root = 0;
        int names = 0;
        bool listed = false;
        xbe::HleFs::Handle* h = f.create("\\Device\\Harddisk0\\Partition1\\", 0, 0x80000000u, 1, 0x1, root).status == 0
                                    ? f.get(root) : nullptr;
        xbe::HleFs::Stat st;
        for (std::string name; h && h->dir && f.next_dir_entry(*h, "*", names == 0, name, st); ++names)
            listed |= name.find("content-hashes") != std::string::npos;
        check(names > 0 && !listed,
              "a listing of the partition root (" + std::to_string(names) + " names) does not show them");
    }
    {
        // A backup, copy or sync touches the files' host times only: the
        // digest holds none, so the state still loads.
        std::error_code ec;
        const auto past = fs::file_time_type::clock::now() - std::chrono::hours(24 * 400);
        int touched = 0;
        for (auto it = fs::recursive_directory_iterator(dir / "hdd", ec); !ec && it != fs::recursive_directory_iterator();
             it.increment(ec)) {
            fs::last_write_time(it->path(), past, ec);
            touched += !ec;
        }
        check(touched > 0, "the hard disk's files get other host times (" + std::to_string(touched) + ")");
    }
    {
        Hle b(dir, image);
        CHECK(b.ok && b.load(s, err), "loads it " + err);
        xbe::HleFs& f = b.sys->hle_heap.fs;
        uint8_t got[512] = {};
        uint32_t done = 0;
        const bool raw = f.read(vol, got, 512, 0x2000, done) == 0 && !std::memcmp(got, sector, 512);
        const xbe::HleFs::Handle* h = f.get(file);
        uint8_t more[4] = {};
        const bool open = h && h->pos == 13 && f.write(file, more, 4, -1, done) == 0 && f.get(file)->pos == 17;
        check(raw, "the written sector reads back after the load");
        check(open, "the open file is open again at its position, and writable");
        b.steps(20);
    }
    {
        // The folder changed since the save (B wrote the file): refused.
        Hle c(dir, image);
        const std::string before = c.fingerprint();
        CHECK(!c.load(s, err) && err.find("predates the disk's current contents") != std::string::npos &&
                  c.fingerprint() == before,
              "a state does not load onto changed hard disk folders, machine unchanged (" + err + ")");
    }
    {
        // The listed size and time may lag behind a file a handle writes
        // (Windows, until the handle closes): the digest counts the bytes
        // hashed, so the listing catching up at the process's exit changes
        // nothing.
        const fs::path d = dir / "lag", p = d / "file.bin";
        std::error_code ec;
        fs::create_directories(d, ec);
        { std::ofstream(p, std::ios::binary) << "0123456789"; }
        uint8_t h1[20], h2[20];
        uint64_t l1, l2;
        {
            xbe::HddContentHashes c;
            c.open(d.string(), false);
            l1 = c.get(p, 3, 1, h1);   // a listing that lags: 3 bytes, an old time
        }
        {
            xbe::HddContentHashes c;
            c.open(d.string(), false);
            l2 = c.get(p, 10, 2, h2);  // caught up, in a new session
        }
        check(l1 == 10 && l2 == 10 && !std::memcmp(h1, h2, 20),
              "a file's contents length and hash do not follow a lagging listing");
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}


// The scratch partitions (3-5) and the boot sectors are state content: a
// title that formats its utility drive at each boot (a new FATX boot sector
// with a clock-derived volume ID) and writes scratch files does not block a
// load of a state from an earlier session; the load puts them back.
void scratch(const std::vector<uint8_t>& image) {
    std::printf("HLE hard disk: scratch partitions and boot sectors\n");
    const fs::path dir = temp_dir("scratch");
    write_xbe(dir, image);
    const fs::path kept = dir / "hdd" / "Partition5" / "kept.bin";   // there before the session: by hash only
    fs::create_directories(kept.parent_path());
    { std::ofstream(kept, std::ios::binary) << "from an earlier session"; }
    auto format = [](xbe::HleFs& f, uint8_t volume_id) {
        uint32_t vol = 0, done = 0;
        uint8_t boot[512] = {'F', 'A', 'T', 'X', volume_id, 2, 3, 4, 32};   // 32 sectors a cluster
        return f.create("\\Device\\Harddisk0\\Partition4", 0, 0xC0000000u, 1, 0, vol).status == 0 &&
               f.write(vol, boot, 512, 0, done) == 0;
    };
    auto put = [](xbe::HleFs& f, const char* path, const std::string& text) {
        uint32_t h = 0, done = 0;
        return f.create(path, 0, 0xC0000000u, 5, 0x40, h).status == 0 &&
               f.write(h, reinterpret_cast<const uint8_t*>(text.data()), uint32_t(text.size()), -1, done) == 0;
    };
    auto slurp = [](const fs::path& p) {
        std::ifstream f(p, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    };
    std::vector<uint8_t> s;
    std::string err, boot_a;
    {
        Hle a(dir, image);
        if (!a.ok) { check(false, "the generated XBE boots (HLE)"); return; }
        xbe::HleFs& f = a.sys->hle_heap.fs;
        check(format(f, 0x11) && put(f, "\\Device\\Harddisk0\\Partition4\\scratch.bin", "session A"),
              "session A formats its utility drive and writes a scratch file");
        a.steps(20);
        CHECK(a.save(s, err), "saves " + err);
        boot_a = slurp(dir / "hdd" / "Partition4.fatx");
    }
    {
        Hle b(dir, image);
        xbe::HleFs& f = b.sys->hle_heap.fs;
        check(b.ok && format(f, 0x22) && put(f, "\\Device\\Harddisk0\\Partition4\\other.bin", "session B"),
              "session B formats it again (another volume ID) and writes another file");
        b.steps(20);
    }
    {
        Hle c(dir, image);
        CHECK(c.ok && c.load(s, err), "a new session loads the state of session A " + err);
        const fs::path z = dir / "hdd" / "Partition4";
        check(slurp(dir / "hdd" / "Partition4.fatx") == boot_a, "the utility drive's boot sector is session A's again");
        check(slurp(z / "scratch.bin") == "session A" && !fs::exists(z / "other.bin"),
              "its files are session A's again (" + slurp(z / "scratch.bin") + ")");
        check(slurp(kept) == "from an earlier session", "the earlier session's file is kept");
        c.steps(20);
    }
    {
        { std::ofstream(kept, std::ios::binary) << "changed by another program"; }
        Hle d(dir, image);
        CHECK(d.ok && !d.load(s, err) && err.find("scratch file Partition5/kept.bin") != std::string::npos,
              "a scratch file the state has by hash only, changed, is refused (" + err + ")");
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}
}  // namespace hle

// ---------------------------------------------------------------------------
// A guest kernel's hard disk (tracked_disk.hpp, the HDDB section).  The
// disk is bytes in memory; an "image written in place" is the same bytes
// with a session file in a temporary folder, and a new process is a new
// TrackedDisk over the bytes as the last one left them.
namespace disk {

namespace fs = std::filesystem;
using xb::TrackedDisk;
constexpr uint32_t C = TrackedDisk::CHUNK;

struct Image {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(16 * C + 512);   // (a short last chunk)
    std::string sidecar;
    std::unique_ptr<TrackedDisk> attach(bool in_place = true) {
        return std::make_unique<TrackedDisk>(std::make_shared<vfs::MemDisk>(bytes.data(), bytes.size()),
                                             in_place ? sidecar : std::string(), "test disk");
    }
};

void fill(TrackedDisk& d, uint64_t off, uint8_t v, size_t n = 512) {
    const std::vector<uint8_t> b(n, v);
    d.write(off, b.data(), b.size());
}
std::vector<uint8_t> save(TrackedDisk& d) {
    std::string err;
    if (!d.prepare_save(err)) std::printf("  (prepare_save: %s)\n", err.c_str());
    std::vector<uint8_t> out;
    save_state::Writer w(out);
    state(w, d);
    return out;
}
// A dry pass, then the load; "" or the refusal.
std::string load(TrackedDisk& d, const std::vector<uint8_t>& s) {
    save_state::Reader dry(s.data(), s.size(), "HDDB", true);
    state(dry, d);
    if (!dry.ok()) return dry.error();
    save_state::Reader r(s.data(), s.size(), "HDDB");
    state(r, d);
    return r.ok() ? std::string() : "(apply) " + r.error();
}

void tests() {
    std::printf("guest kernel hard disk\n");
    const fs::path dir = hle::temp_dir("tracked_disk");
    {   // In RAM: in process, and onto a new disk generated the same.
        Image img;
        const std::vector<uint8_t> fresh = img.bytes;
        auto d = img.attach(false);
        fill(*d, 5, 1);
        fill(*d, C - 100, 2, 300);   // two chunks
        const std::vector<uint8_t> s = save(*d), at_save = img.bytes;
        fill(*d, 3 * C, 3);
        fill(*d, 5, 4);
        CHECK(load(*d, s).empty() && img.bytes == at_save, "a disk in RAM loads back to the save, in process");
        CHECK(d->changed_chunks() == 2, "the chunks written after the save have their undo copies back");
        Image other;
        other.bytes = fresh;
        auto d2 = other.attach(false);
        CHECK(load(*d2, s).empty() && other.bytes == at_save, "and onto a new disk in RAM");
        img.sidecar = (dir / "ram.img.xermu-gen").string();
        auto d3 = img.attach(true);
        CHECK(!load(*d3, s).empty(), "a state of a disk in RAM is refused on an image file");
    }
    {   // In place: a session file beside the image.
        Image img;
        img.sidecar = (dir / "disk.img.xermu-gen").string();
        std::vector<uint8_t> s1, at_s1;
        {
            auto d = img.attach();
            fill(*d, 0, 1);
            CHECK(fs::exists(img.sidecar) && d->session(), "the first write starts a session, in the file before the image changes");
            fill(*d, 2 * C, 2);
            s1 = save(*d);
            at_s1 = img.bytes;
            fill(*d, 2 * C, 3);   // a chunk the state holds
        }
        uint64_t session;
        TrackedDisk::Hashes h;
        CHECK(TrackedDisk::read_sidecar(img.sidecar, session, h) && h.size() == 2 && !(h.begin()->second == TrackedDisk::Hash{}),
              "the file lists the session's chunks with their hashes at the end");
        {
            auto d = img.attach();
            CHECK(load(*d, s1).empty() && img.bytes == at_s1,
                  "a new process loads a state whose later writes are all in chunks it holds");
            fill(*d, 5 * C, 4);   // a chunk the state does not hold, in the same session
        }
        {
            auto d = img.attach();
            const std::string why = load(*d, s1);
            CHECK(why.find("written after this state was saved") != std::string::npos, "and refuses it once another chunk was written: " + why);
            const std::vector<uint8_t> s2 = save(*d), at_s2 = img.bytes;
            fill(*d, 7 * C, 5);
            CHECK(load(*d, s2).empty() && img.bytes == at_s2, "a state made without writing loads in process");
        }
        {
            auto d = img.attach();
            fill(*d, 9 * C, 6);   // a new session
            const std::vector<uint8_t> s3 = save(*d), at_s3 = img.bytes;
            fill(*d, 11 * C, 7);
            CHECK(!load(*d, s1).empty(), "a state of an earlier session is refused");
            CHECK(load(*d, s3).empty() && img.bytes == at_s3, "a state of this process's session loads, writes after it undone");
        }
        {
            Image copy = img;   // the image copied without its file
            copy.sidecar = (dir / "copy.img.xermu-gen").string();
            auto d = copy.attach();
            std::vector<uint8_t> s;
            {
                auto d0 = img.attach();
                s = save(*d0);
            }
            CHECK(load(*d, s).find("no record") != std::string::npos, "an image without its session file refuses states of the original");
        }
        {
            std::vector<uint8_t> s;
            {
                auto d = img.attach();
                s = save(*d);
            }
            img.bytes[9 * C + 7] ^= 0x55;   // another program changes a chunk the file lists
            auto d = img.attach();
            CHECK(!load(*d, s).empty(), "a listed chunk another program changed is refused");
            img.bytes[9 * C + 7] ^= 0x55;
        }
        {   // A write whose hash was never taken (a process that stopped): the file says not known.
            std::vector<uint8_t> s;
            {
                auto d = img.attach();
                s = save(*d);
            }
            {
                uint64_t ses;
                TrackedDisk::Hashes hs;
                TrackedDisk::read_sidecar(img.sidecar, ses, hs);
                hs[9] = TrackedDisk::Hash{};
                std::vector<uint8_t> b = {'X', 'G', 'E', 'N', 1, 0, 0, 0};
                for (int i = 0; i < 8; ++i) b.push_back(uint8_t(ses >> (8 * i)));
                for (int i = 0; i < 4; ++i) b.push_back(uint8_t(hs.size() >> (8 * i)));
                for (const auto& [c, hh] : hs) {
                    for (int i = 0; i < 4; ++i) b.push_back(uint8_t(c >> (8 * i)));
                    b.insert(b.end(), hh.begin(), hh.end());
                }
                std::ofstream(img.sidecar, std::ios::binary).write(reinterpret_cast<const char*>(b.data()), std::streamsize(b.size()));
            }
            auto d = img.attach();
            CHECK(!load(*d, s).empty(), "a chunk written in the session with no hash taken is refused");
        }
        {
            Image big = img;
            big.bytes.resize(img.bytes.size() + C);
            auto d = big.attach();
            CHECK(load(*d, save(*img.attach())).find("bytes") != std::string::npos, "another disk size is refused");
        }
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace disk

}  // namespace

int main(int argc, char** argv) {
    // --write-xbe PATH: the HLE part's generated XBE, for the capture and
    // frontend test (tools/save_state_test.py), and nothing else.
    if (argc == 3 && std::string(argv[1]) == "--write-xbe") {
        const std::vector<uint8_t> image = hle::xbe();
        std::ofstream f(argv[2], std::ios::binary);
        f.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
        return f.good() ? 0 : 1;
    }
    // --events FILE...: each state's queued device events' kinds, one line
    // a file ("FILE: APUF NVLG ...").
    if (argc >= 3 && std::string(argv[1]) == "--events") {
        for (int i = 2; i < argc; ++i) {
            std::ifstream f(argv[i], std::ios::binary);
            const std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            std::vector<std::pair<uint32_t, std::vector<uint8_t>>> secs;
            std::string err, line;
            if (!xb::save_state_read_sections(d.data(), d.size(), secs, err)) line = " " + err;
            for (const auto& [id, b] : secs) {
                if (id != xb::save_section::EVNT) continue;
                // seq (8), now (8), the count (4), then {kind (4), due, seq, arg (8 each)}
                constexpr size_t HEAD = 20, EVENT = 28;
                for (size_t at = HEAD; at + EVENT <= b.size(); at += EVENT)
                    line += " " + save_state::fourcc_name(uint32_t(b[at]) | uint32_t(b[at + 1]) << 8 |
                                                          uint32_t(b[at + 2]) << 16 | uint32_t(b[at + 3]) << 24);
            }
            std::printf("%s:%s\n", argv[i], line.c_str());
        }
        return 0;
    }
    // --hdd-digest DIR: the hard disk digest's cost on the folder DIR: a first
    // digest (no hashes kept: every file read, the warm-up thread alongside),
    // again (kept hashes), in a new session (the persisted hashes), and in a
    // new session after every file got another host time (a copy: all read);
    // and a first digest 3 s after the session starts (the warm-up's work).
    if (argc == 3 && std::string(argv[1]) == "--hdd-digest") {
        const std::string dir = argv[2];
        std::error_code ec;
        std::filesystem::remove(xbe::HddContentHashes::file_path(dir), ec);
        auto timed = [](xbe::HleFs& f, const char* what) {
            const auto t0 = std::chrono::steady_clock::now();
            const std::string d = f.hdd_digest();
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            std::printf("%-28s %9.2f ms  %s\n", what, ms, d.c_str());
        };
        {
            xbe::HleFs f;
            f.configure("", dir);
            timed(f, "first (nothing kept)");
            timed(f, "again");
        }
        {
            xbe::HleFs f;
            f.configure("", dir);
            timed(f, "new session (persisted)");
        }
        {
            std::filesystem::remove(xbe::HddContentHashes::file_path(dir), ec);
            xbe::HleFs f;
            f.configure("", dir);
            std::this_thread::sleep_for(std::chrono::seconds(3));
            timed(f, "nothing kept, warm-up 3 s");
        }
        const auto past = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * 400);
        for (auto it = std::filesystem::recursive_directory_iterator(dir, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
            std::filesystem::last_write_time(it->path(), past, ec);
        {
            xbe::HleFs f;
            f.configure("", dir);
            timed(f, "new session, new host times");
            timed(f, "again");
        }
        return 0;
    }
    // --same-state A B: whether two states hold the same machine, section by
    // section; the sections that differ are named.
    if (argc == 4 && std::string(argv[1]) == "--same-state") {
        std::vector<std::pair<uint32_t, std::vector<uint8_t>>> s[2];
        for (int i = 0; i < 2; ++i) {
            std::ifstream f(argv[2 + i], std::ios::binary);
            const std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            std::string err;
            if (!xb::save_state_read_sections(d.data(), d.size(), s[i], err)) {
                std::printf("%s: %s\n", argv[2 + i], err.c_str());
                return 1;
            }
        }
        bool same = s[0].size() == s[1].size();
        for (size_t i = 0; i < std::min(s[0].size(), s[1].size()); ++i) {
            if (s[0][i] != s[1][i]) {
                std::printf("section %s differs\n", save_state::fourcc_name(s[0][i].first).c_str());
                same = false;
            }
        }
        return same ? 0 : 1;
    }
    xlog::set_level(xlog::Level::warning);
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // (every line before a crash)
    const std::vector<uint8_t> prog = guest_program();
    xb::XboxOptions opts;
    opts.device_threads = false;
    opts.cycle_time = true;
    check(xb::save_state_register_event_kind({xb::save_section::id('T', 'E', 'S', 'T'), "test mark", mark_commit,
                                              [](xb::XboxHardware& hw) -> void* { return &hw; }, nullptr, nullptr}),
          "the test's event kind registers");
    const std::vector<uint8_t> s_m = resume_test(MemoryMode::fastmem, prog, opts);
    resume_test(MemoryMode::handlers, prog, opts);
    refusal_tests(prog, opts, s_m);
    blocker_tests(prog, opts, s_m);
    key_tests(prog, opts);
    apu_test(prog, opts);
    drain_tests(prog, opts);
    // The HLE kernel's clock starts at the host's time unless told (the key's boot_time).
#ifdef _WIN32
    _putenv_s("XERMU_BOOT_TIME", "1700000000");
#else
    setenv("XERMU_BOOT_TIME", "1700000000", 1);
#endif
    const std::vector<uint8_t> image = hle::xbe();
    hle::round_trip(image);
    hle::chain(image);
    hle::hdd(image);
    hle::scratch(image);
    disk::tests();
    std::printf("%s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
