// Polling loops on a timer port (Executor::poll_fast_forward, poll_loop.cpp):
// iterations that repeat unchanged until the next device tick are skipped
// and counted as run.  The state after any number of steps must be exactly
// the state without the skip: registers, flags, IF, EIP, memory, device
// ticks.  Loop shapes: Cromwell's PM-timer wait (call / in / ret), oxkrnl's
// KeStallExecutionProcessor (pushfd / cli / in, the last value and a wrap
// count stored in memory, popfd), and a loop that counts its iterations in
// memory (never the same state twice: runs as written), and a wait on a RAM
// word the device tick writes (no port: the at_head proof), and one on a word
// that changes every eighth tick only (skipped again right after each tick), and
// that wait through a call with pushes and shifts, several traces, under cycle
// time (the loop skip, measured and then skipped after each tick).  Each with free
// port reads and with reads that take device time (Executor::io_cost): the
// skip counts their time too.  And a wait through an HLE time query
// (Executor::hle_pure_call), the call free or taking device time as HLE
// kernel call time charges it, and one through a query that stores its
// result through its argument and pops it (KeQuerySystemTime: the stack slot
// it overwrites is rewritten by the next iteration's push), and that wait
// with a store the iteration leaves changed (runs as written).
//
// usage: test_poll_loop [case]  (case 0-9: that loop shape only; none: all).
// CI runs one test per case: under Rosetta 2 all of them together take
// about 90 s, near its 120 s per test.

#include "executor.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

// The skip is only built where poll_loop.cpp can interpret an iteration
// (x86-64 with GCC/Clang); elsewhere it never skips, which is also correct.
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_MSC_VER)
static constexpr bool kPollSkipBuilt = true;
#else
static constexpr bool kPollSkipBuilt = false;
#endif

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  %-64s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

uint64_t g_ticks;   // the device clock
uint8_t* g_ram;     // the tick also counts in RAM at 0x3010 (a pointer the guest waits on), in eighths at 0x3014
uint32_t timer_read(uint16_t port, unsigned size, void*) {
    const uint32_t v = uint32_t(g_ticks * 5) >> ((port & 3) * 8);
    return size >= 4 ? v : size == 2 ? (v & 0xFFFF) : (v & 0xFF);
}

struct Result {
    uint32_t gp[8], eflags, eip;
    bool vif;
    uint64_t ticks, skipped;
    std::vector<uint8_t> mem;
};

uint32_t g_call_cost;   // the HLE time query's device time (kernel call time)
constexpr uint32_t ORD_TIME = 125;       // result in EDX:EAX
constexpr uint32_t ORD_TIME_ARG = 128;   // stdcall, result through its pointer argument
bool hle_call(Executor& e, uint32_t ordinal, void*) {
    if (ordinal == ORD_TIME) {
        e.ctx.gp[GP_EAX] = uint32_t(g_ticks);
        e.ctx.gp[GP_EDX] = 0;
    } else if (ordinal == ORD_TIME_ARG) {
        uint32_t& esp = e.ctx.gp[GP_ESP];
        uint32_t ptr, ret;
        std::memcpy(&ptr, e.ram + esp + 4, 4);
        std::memcpy(e.ram + ptr, &g_ticks, 8);
        std::memcpy(&ret, e.ram + esp, 4);
        esp += 4;
        std::memcpy(e.ram + esp, &ret, 4);
    } else {
        return false;
    }
    e.io_steps_ += g_call_cost;
    return true;
}
bool hle_pure(void*, uint32_t ordinal, Executor::HlePureResult& out) {
    if (ordinal == ORD_TIME) out = { g_ticks, false, 0 };
    else if (ordinal == ORD_TIME_ARG) out = { g_ticks, true, 1 };
    else return false;
    return true;
}

Result run(const std::vector<uint8_t>& code, uint64_t steps, bool ff, uint32_t io_cost, bool cycle, bool hle) {
    auto e = make_test_executor();
    e->set_machine_options(true);
    e->cycle_time_default = cycle;
    if (!e->init()) { std::printf("init failed\n"); std::exit(1); }
    g_ticks = 0;
    g_ram = e->ram;
    e->tick_fn = [](void*) {
        ++g_ticks;
        const uint64_t eighths = g_ticks / 8;
        std::memcpy(g_ram + 0x3010, &g_ticks, 4);
        std::memcpy(g_ram + 0x3014, &eighths, 4);
    };
    e->tick_period = 1024;
    e->register_io_range(0x8008, 4, timer_read, nullptr, nullptr, io_cost);
    e->add_pure_io_read(0x8008, 4);
    e->poll_fast_forward = ff;
    if (hle) {
        g_call_cost = io_cost;
        e->hle_handler = hle_call;
        e->hle_pure_call = hle_pure;
    }
    e->ctx.gp[GP_ESP] = 0x8000;
    e->ctx.virtual_if = true;
    e->load_guest(0x1000, code.data(), code.size());
    e->run(0x1000, steps);
    Result r;
    std::memcpy(r.gp, e->ctx.gp, sizeof r.gp);
    r.eflags = e->ctx.eflags;
    r.eip = e->ctx.eip;
    r.vif = e->ctx.virtual_if;
    r.ticks = g_ticks;
    r.skipped = e->poll_skipped;
    r.mem.assign(e->ram, e->ram + 0x9000);
    e->destroy();
    return r;
}

bool same(const Result& a, const Result& b) {
    return std::memcmp(a.gp, b.gp, sizeof a.gp) == 0 && a.eflags == b.eflags && a.eip == b.eip &&
           a.vif == b.vif && a.ticks == b.ticks && a.mem == b.mem;
}

} // namespace

int main(int argc, char** argv) {
    struct Case { const char* what; std::vector<uint8_t> code; bool skips; bool cycle = false; bool hle = false; };
    const Case cases[] = {
        // top: call rd ; mov esi, eax
        // l:   call rd ; sub eax, esi ; cmp eax, 20000 ; jb l ; inc ebx ; jmp top
        // rd:  mov edx, 0x8008 ; in eax, dx ; ret
        { "call / in / ret wait (Cromwell)",
          { 0xE8, 0x13, 0x00, 0x00, 0x00, 0x89, 0xC6, 0xE8, 0x0C, 0x00, 0x00, 0x00, 0x29, 0xF0, 0x3D, 0x20,
            0x4E, 0x00, 0x00, 0x72, 0xF2, 0x43, 0xEB, 0xE8, 0xBA, 0x08, 0x80, 0x00, 0x00, 0xED, 0xC3 },
          true },
        // top: call pm ; mov ecx, eax ; add ecx, 5000 ; mov edi, edx ; adc edi, 0
        // l:   call pm ; cmp eax, ecx ; mov ebp, edx ; sbb ebp, edi ; jb l ; inc ebx ; jmp top
        // pm:  pushfd ; pop esi ; cli ; mov dx, 0x8008 ; in eax, dx ; cmp [0x3000], eax
        //      mov edx, [0x3004] ; jbe n ; inc edx ; mov [0x3004], edx
        // n:   mov [0x3000], eax ; push esi ; popfd ; ret
        { "pushfd / cli / in / stores / popfd (KeStallExecutionProcessor)",
          { 0xE8, 0x1D, 0x00, 0x00, 0x00, 0x89, 0xC1, 0x81, 0xC1, 0x88, 0x13, 0x00, 0x00, 0x89, 0xD7, 0x83,
            0xD7, 0x00, 0xE8, 0x0B, 0x00, 0x00, 0x00, 0x39, 0xC8, 0x89, 0xD5, 0x19, 0xFD, 0x72, 0xF3, 0x43,
            0xEB, 0xDE, 0x9C, 0x5E, 0xFA, 0x66, 0xBA, 0x08, 0x80, 0xED, 0x39, 0x05, 0x00, 0x30, 0x00, 0x00,
            0x8B, 0x15, 0x04, 0x30, 0x00, 0x00, 0x76, 0x07, 0x42, 0x89, 0x15, 0x04, 0x30, 0x00, 0x00, 0xA3,
            0x00, 0x30, 0x00, 0x00, 0x56, 0x9D, 0xC3 },
          true },
        // The Cromwell wait with POPCNT ecx, ecx in rd (#UD on a Pentium III):
        // the poll matcher must refuse it (decode_guest: not_p3).
        { "a poll loop with POPCNT (not on a Pentium III): not skipped",
          { 0xE8, 0x13, 0x00, 0x00, 0x00, 0x89, 0xC6, 0xE8, 0x0C, 0x00, 0x00, 0x00, 0x29, 0xF0, 0x3D, 0x20,
            0x4E, 0x00, 0x00, 0x72, 0xF2, 0x43, 0xEB, 0xE8, 0xBA, 0x08, 0x80, 0x00, 0x00, 0xED,
            0xF3, 0x0F, 0xB8, 0xC9, 0xC3 },
          false },
        // top: mov edx, 0x8008 ; in eax, dx ; mov esi, eax
        // l:   inc dword [0x3008] ; in eax, dx ; sub eax, esi ; cmp eax, 3000 ; jb l ; inc ebx ; jmp top
        { "a loop that counts in memory: runs as written",
          { 0xBA, 0x08, 0x80, 0x00, 0x00, 0xED, 0x89, 0xC6, 0xFF, 0x05, 0x08, 0x30, 0x00, 0x00, 0xED, 0x29,
            0xF0, 0x3D, 0xB8, 0x0B, 0x00, 0x00, 0x72, 0xF0, 0x43, 0xEB, 0xE5 },
          false },
        // A wait on RAM, no port (a guest kernel only):
        // top: mov eax, [0x3010] ; add eax, 3
        // l:   mov ecx, [0x3010] ; cmp ecx, eax ; jb l ; inc ebx ; jmp top
        { "a wait loop on RAM the device tick writes",
          { 0xA1, 0x10, 0x30, 0x00, 0x00, 0x83, 0xC0, 0x03, 0x8B, 0x0D, 0x10, 0x30, 0x00, 0x00, 0x39, 0xC1,
            0x72, 0xF6, 0x43, 0xEB, 0xEB },
          true },
        // A wait on RAM that most ticks leave as it was:
        // top: mov eax, [0x3014]
        // l:   cmp [0x3014], eax ; je l ; inc ebx ; jmp top
        { "a wait loop on RAM that changes every eighth tick",
          { 0xA1, 0x14, 0x30, 0x00, 0x00, 0x39, 0x05, 0x14, 0x30, 0x00, 0x00, 0x74, 0xF8, 0x43, 0xEB, 0xF0 },
          true },
        // The same wait through a status function, under cycle time:
        // top: mov esi, [0x3014]
        // l:   push 0 ; push esi ; call f ; test eax, eax ; je l ; inc ebx ; jmp top
        // f:   mov ecx, [esp+4] ; mov edx, [0x3014] ; shl edx, 4 ; shr edx, 4
        //      xor eax, eax ; cmp edx, ecx ; setne al ; ret 8
        { "a wait of several traces (call, pushes, shifts) on RAM, cycle time",
          { 0x8B, 0x35, 0x14, 0x30, 0x00, 0x00, 0x6A, 0x00, 0x56, 0xE8, 0x07, 0x00, 0x00, 0x00, 0x85, 0xC0,
            0x74, 0xF4, 0x43, 0xEB, 0xEB, 0x8B, 0x4C, 0x24, 0x04, 0x8B, 0x15, 0x14, 0x30, 0x00, 0x00, 0xC1,
            0xE2, 0x04, 0xC1, 0xEA, 0x04, 0x31, 0xC0, 0x39, 0xCA, 0x0F, 0x95, 0xC0, 0xC2, 0x08, 0x00 },
          true, true },
        // A wait through an HLE time query (a kernel call, INT 20h), cycle time:
        // top: call q ; mov esi, eax ; add esi, 3
        // l:   call q ; cmp eax, esi ; jb l ; inc ebx ; jmp top
        // q:   mov eax, 125 ; int 0x20 ; ret
        { "a wait through an HLE time query, cycle time",
          { 0xE8, 0x11, 0x00, 0x00, 0x00, 0x89, 0xC6, 0x83, 0xC6, 0x03, 0xE8, 0x07, 0x00, 0x00, 0x00, 0x39,
            0xF0, 0x72, 0xF7, 0x43, 0xEB, 0xEA, 0xB8, 0x7D, 0x00, 0x00, 0x00, 0xCD, 0x20, 0xC3 },
          true, true, true },
        // A wait through a query that stores through its argument, cycle time:
        // top: call t ; mov esi, [0x3020] ; add esi, 3
        // l:   call t ; mov eax, [0x3020] ; cmp eax, esi ; jb l ; inc ebx ; jmp top
        // t:   push 0x3020 ; call q ; ret
        // q:   mov eax, 128 ; int 0x20 ; ret
        { "a wait through an HLE query that stores through its argument",
          { 0xE8, 0x1A, 0x00, 0x00, 0x00, 0x8B, 0x35, 0x20, 0x30, 0x00, 0x00, 0x83, 0xC6, 0x03, 0xE8, 0x0C,
            0x00, 0x00, 0x00, 0xA1, 0x20, 0x30, 0x00, 0x00, 0x39, 0xF0, 0x72, 0xF2, 0x43, 0xEB, 0xE1, 0x68,
            0x20, 0x30, 0x00, 0x00, 0xE8, 0x01, 0x00, 0x00, 0x00, 0xC3, 0xB8, 0x80, 0x00, 0x00, 0x00, 0xCD,
            0x20, 0xC3 },
          true, true, true },
        // That wait with xor dword [0x3028], 1 after the call (a store the
        // iteration leaves changed): runs as written.
        { "that wait with a store the iteration leaves changed: runs as written",
          { 0xE8, 0x21, 0x00, 0x00, 0x00, 0x8B, 0x35, 0x20, 0x30, 0x00, 0x00, 0x83, 0xC6, 0x03, 0xE8, 0x13,
            0x00, 0x00, 0x00, 0x83, 0x35, 0x28, 0x30, 0x00, 0x00, 0x01, 0xA1, 0x20, 0x30, 0x00, 0x00, 0x39,
            0xF0, 0x72, 0xEB, 0x43, 0xEB, 0xDA, 0x68, 0x20, 0x30, 0x00, 0x00, 0xE8, 0x01, 0x00, 0x00, 0x00,
            0xC3, 0xB8, 0x80, 0x00, 0x00, 0x00, 0xCD, 0x20, 0xC3 },
          false, true, true },
    };
    const int n_cases = int(sizeof cases / sizeof cases[0]);
    const int only = argc > 1 ? std::atoi(argv[1]) : -1;
    if (argc > 1 && (only < 0 || only >= n_cases)) {
        std::printf("usage: %s [case 0-%d]\n", argv[0], n_cases - 1);
        return 2;
    }
    const uint64_t budgets[] = { 5'000, 77'777, 1'000'003, 4'000'000 };
    for (const uint32_t io_cost : { 0u, 90u })
    for (int ci = 0; ci < n_cases; ++ci) {
        if (only >= 0 && ci != only) continue;
        const Case& c = cases[ci];
        std::printf("%s (port reads: %u steps)\n", c.what, io_cost);
        bool all_same = true;
        uint64_t skipped = 0;
        for (uint64_t steps : budgets) {
            const Result off = run(c.code, steps, false, io_cost, c.cycle, c.hle);
            const Result on = run(c.code, steps, true, io_cost, c.cycle, c.hle);
            if (off.skipped) all_same = false;
            if (!same(on, off)) {
                all_same = false;
                std::printf("    after %llu steps: eip %08X/%08X ebx %u/%u ticks %llu/%llu eflags %08X/%08X\n",
                            (unsigned long long)steps, on.eip, off.eip, on.gp[GP_EBX], off.gp[GP_EBX],
                            (unsigned long long)on.ticks, (unsigned long long)off.ticks, on.eflags, off.eflags);
            }
            skipped = on.skipped;
        }
        check(all_same, "  same state after every step count as without the skip");
        if (c.skips && kPollSkipBuilt) {
            check(skipped > 0, "  iterations skipped");
            std::printf("    (%llu iterations skipped in the longest run)\n", (unsigned long long)skipped);
        } else if (c.skips) {
            std::printf("    (the skip is not built on this host)\n");
            check(skipped == 0, "  nothing skipped");
        } else {
            check(skipped == 0, "  nothing skipped");
        }
    }
    std::printf("%s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
