// The Xbox spin heuristics (Executor::xbox with an HLE handler) must tell
// waiting from working: a polling loop yields, a delay loop is fast-
// forwarded, and a loop that computes in registers runs to completion
// untouched (it used to be yielded after 16 iterations, or have its counter
// fast-forwarded past the work).

#include "executor.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace {

bool hle_noop(Executor&, uint32_t, void*) { return true; }

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  %-60s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

std::unique_ptr<Executor> make(bool cycle_time = false) {
    auto e = make_test_executor();
    e->set_machine_options(true);
    e->cycle_time_default = cycle_time;
    e->hle_handler = hle_noop;
    if (!e->init()) { std::printf("init failed\n"); std::exit(1); }
    e->ctx.gp[GP_ESP] = 0x8000;
    return e;
}

} // namespace

int main() {
    {
        // mov eax, 1 ; xor edx, edx
        // l: imul eax, eax, 0x41C64E6D ; add eax, 12345 ; inc edx ; cmp edx, 100000 ; jne l ; hlt
        const uint8_t code[] = {
            0xB8, 0x01, 0x00, 0x00, 0x00, 0x31, 0xD2,
            0x69, 0xC0, 0x6D, 0x4E, 0xC6, 0x41,
            0x05, 0x39, 0x30, 0x00, 0x00,
            0x42,
            0x81, 0xFA, 0xA0, 0x86, 0x01, 0x00,
            0x75, 0xEC,
            0xF4,
        };
        uint32_t want = 1;
        for (int i = 0; i < 100000; ++i) want = want * 0x41C64E6Du + 12345u;
        auto e = make();
        e->load_guest(0x1000, code, sizeof code);
        uint32_t eip = 0x1000;
        RunExit why = RunExit::yielded;
        int yields = 0;
        while (why == RunExit::yielded && yields < 1000) {
            why = e->run(eip, 10'000'000);
            eip = e->ctx.eip;
            if (why == RunExit::yielded) ++yields;
        }
        check(e->ctx.gp[GP_EAX] == want && e->ctx.gp[GP_EDX] == 100000,
              "compute loop: result as computed natively");
        check(yields == 0, "compute loop: never yielded");
        e->destroy();
    }
    {
        // l: mov eax, [0x3000] ; test eax, eax ; jz l ; hlt     ([0x3000] = 0)
        const uint8_t code[] = { 0xA1, 0x00, 0x30, 0x00, 0x00, 0x85, 0xC0, 0x74, 0xF7, 0xF4 };
        auto e = make();
        e->load_guest(0x1000, code, sizeof code);
        const RunExit why = e->run(0x1000, 1'000'000);
        check(why == RunExit::yielded, "polling loop: yields to the scheduler");
        e->destroy();
    }
    {
        // The same polling loop must yield after a few thousand iterations,
        // not run on until the step limit: loops are linked in Xbox mode,
        // and a wait loop must still be recognised after a few iterations.
        const uint8_t code[] = { 0xA1, 0x00, 0x30, 0x00, 0x00, 0x85, 0xC0, 0x74, 0xF7, 0xF4 };
        auto e = make();
        e->load_guest(0x1000, code, sizeof code);
        const RunExit why = e->run(0x1000, 4096);
        check(why == RunExit::yielded, "polling loop: yields within 4096 steps");
        e->destroy();
    }
    {
        // The polling loop entered from another trace, twice:
        //     cmp esp, 0 ; jne l ; hlt ; (nops) ; l: (the polling loop)
        // At the second entry the first trace's exit is linked to the loop,
        // or not without trace linking: the guest yields at the same point
        // of its time (device ticks and the cycles since) either way.  (Under
        // the step model a linked exit counts no step: no such guest time.)
        const uint8_t code[] = { 0x83, 0xFC, 0x00, 0x75, 0x0B, 0xF4, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
                                 0x90, 0x90, 0x90, 0xA1, 0x00, 0x30, 0x00, 0x00, 0x85, 0xC0, 0x74, 0xF7, 0xF4 };
        uint64_t at[2][2] = {};
        bool yielded = true, cycle_time = true;
        for (int linked = 0; linked < 2; ++linked) {
            auto e = make(true);
            e->link_traces = linked != 0;
            static uint64_t ticks;
            ticks = 0;
            e->tick_fn = [](void*) { ++ticks; };
            e->tick_period = 1024;
            e->load_guest(0x1000, code, sizeof code);
            cycle_time = e->ctx.cycle_time;
            for (int entry = 0; entry < 2; ++entry) {
                yielded &= e->run(0x1000, 1'000'000) == RunExit::yielded;
                at[linked][entry] = ticks * 1024 + e->tick_counter;
            }
            e->destroy();
        }
        check(yielded, "polling loop entered twice: yields each time");
        check(!cycle_time || (at[0][0] == at[1][0] && at[0][1] == at[1][1]),
              "polling loop entered twice: yields at the same guest time, linked or not");
    }
    {
        // mov ecx, N ; l: dec ecx ; jnz l ; hlt
        // The skipped iterations count as run, under HLE too: a loop longer
        // than the step limit stops there.
        for (const uint32_t n : { 50'000u, 0x7FFFFFFFu }) {
            const uint8_t code[] = { 0xB9, uint8_t(n), uint8_t(n >> 8), uint8_t(n >> 16), uint8_t(n >> 24),
                                     0x49, 0x75, 0xFD, 0xF4 };
            auto e = make();
            e->load_guest(0x1000, code, sizeof code);
            e->run(0x1000, 100'000);
            if (n < 100'000)
                check(e->ctx.gp[GP_ECX] == 0 && e->ctx.eip >= 0x1008 && e->counter_loop_skipped > 0,
                      "delay loop: fast-forwarded");
            else
                check(e->ctx.gp[GP_ECX] >= n - 100'000 && e->counter_loop_skipped > 0,
                      "delay loop: skipped iterations take steps");
            e->destroy();
        }
    }
    {
        // push 0 ; mov dword [esp], 1000000
        // l: mov eax, [esp] ; dec eax ; mov [esp], eax ; jnz l ; hlt
        // A stack countdown delay loop: all but its last iteration are
        // skipped, and counted as run (steps, device ticks).
        const uint8_t code[] = { 0x6A, 0x00, 0xC7, 0x04, 0x24, 0x40, 0x42, 0x0F, 0x00,
                                 0x8B, 0x04, 0x24, 0x48, 0x89, 0x04, 0x24, 0x75, 0xF7, 0xF4 };
        auto e = make();
        static uint32_t ticks;
        ticks = 0;
        e->tick_fn = [](void*) { ++ticks; };
        e->tick_period = 1024;
        e->load_guest(0x1000, code, sizeof code);
        const uint32_t esp0 = e->ctx.gp[GP_ESP];
        // The budget counts cycles under cycle time (XERMU_CYCLE_TIME=1), at
        // the loop's cycles per iteration: room for the million iterations.
        e->run(0x1000, e->ctx.cycle_time ? 64'000'000 : 2'000'000);
        uint32_t slot = ~0u;
        std::memcpy(&slot, e->ram + esp0 - 4, 4);
        check(e->ctx.halted && e->ctx.gp[GP_EAX] == 0 && slot == 0,
              "countdown loop: ends with the counter at zero");
        check(e->countdown_skipped > 900'000, "countdown loop: iterations skipped");
        check(ticks >= 1'000'000 / 1024 - 2, "countdown loop: skipped iterations tick the devices");
        e->destroy();
    }
    {
        // mov eax, 3000000 ; push 0
        // l: add dword [esp], 1 ; cmp [esp], eax ; jl l ; hlt
        // A delay loop counting up in memory (Rockstar's GTA III and Vice
        // City time 0x0FFFFFFF such iterations at boot) works, like a loop
        // that computes in registers: it runs, not one yield to the
        // scheduler (a millisecond of device time each under HLE) per 1024
        // iterations.
        const uint8_t code[] = { 0xB8, 0xC0, 0xC6, 0x2D, 0x00, 0x6A, 0x00,
                                 0x83, 0x04, 0x24, 0x01, 0x39, 0x04, 0x24, 0x7C, 0xF7, 0xF4 };
        auto e = make();
        e->load_guest(0x1000, code, sizeof code);
        const uint32_t esp0 = e->ctx.gp[GP_ESP];
        uint32_t eip = 0x1000;
        RunExit why = RunExit::yielded;
        int yields = 0;
        while (why == RunExit::yielded && yields < 1000) {
            why = e->run(eip, 100'000'000);
            eip = e->ctx.eip;
            if (why == RunExit::yielded) ++yields;
        }
        uint32_t slot = 0;
        std::memcpy(&slot, e->ram + esp0 - 4, 4);
        check(e->ctx.halted && slot == 3000000, "memory counter loop: counts to its end");
        check(yields < 10, "memory counter loop: few yields");
        e->destroy();
    }
    // Counting loops: fast-forwarded exactly (counter_loop.hpp), so the
    // counter and the flags end as if every iteration had run.
    // run_to_halt: resume after yields; returns EFLAGS at the HLT.
    auto run_to_halt = [](Executor& e, uint64_t steps) {
        uint32_t eip = 0x1000;
        for (int i = 0; i < 10000; ++i) {
            const RunExit why = e.run(eip, steps);
            eip = e.ctx.eip;
            if (why != RunExit::yielded) break;
        }
    };
    struct Case { const char* what; std::vector<uint8_t> code; unsigned reg; uint32_t want; uint32_t flags_mask, flags_want; bool ff; };
    const Case cases[] = {
        // xor eax,eax ; l: inc eax ; cmp eax, 100000 ; jne l ; pushfd... hlt
        { "inc; cmp; jne: counter exact, ZF", { 0x31, 0xC0, 0x40, 0x3D, 0xA0, 0x86, 0x01, 0x00, 0x75, 0xF8, 0xF4 },
          GP_EAX, 100000, 0x40, 0x40, true },
        // xor eax,eax ; l: inc eax ; cmp eax, 50000 ; jb l ; hlt
        { "inc; cmp; jb: no overshoot", { 0x31, 0xC0, 0x40, 0x3D, 0x50, 0xC3, 0x00, 0x00, 0x72, 0xF8, 0xF4 },
          GP_EAX, 50000, 0x41, 0x40, true },
        // xor ebx,ebx ; l: add ebx, 3 ; cmp ebx, 100000 ; jb l ; hlt
        { "add 3; cmp; jb: first value past the limit", { 0x31, 0xDB, 0x83, 0xC3, 0x03, 0x81, 0xFB, 0xA0, 0x86, 0x01, 0x00, 0x72, 0xF5, 0xF4 },
          GP_EBX, 100002, 0x41, 0x00, true },
        // mov eax, -100000 ; l: inc eax ; cmp eax, 10 ; jl l ; hlt
        { "inc; cmp; jl: signed", { 0xB8, 0x60, 0x79, 0xFE, 0xFF, 0x40, 0x83, 0xF8, 0x0A, 0x7C, 0xFA, 0xF4 },
          GP_EAX, 10, 0x40, 0x40, true },
        // mov ecx, 100000 ; l: dec ecx ; cmp ecx, 5 ; jne l ; hlt
        { "dec; cmp; jne: stops at the compare value", { 0xB9, 0xA0, 0x86, 0x01, 0x00, 0x49, 0x83, 0xF9, 0x05, 0x75, 0xFA, 0xF4 },
          GP_ECX, 5, 0x40, 0x40, true },
        // The mod_exp shape: the loop top `inc eax; cmp eax, 32; je out` is
        // one trace, its body another (reached through jmp ebx) that stores.
        // mov ebx, body ; xor eax,eax
        // top: inc eax ; cmp eax, 32 ; je out ; jmp ebx
        // body: mov [0x3000], eax ; jmp top
        // out: hlt
        { "loop top in its own trace: runs as written",
          { 0xBB, 0x11, 0x10, 0x00, 0x00, 0x31, 0xC0,       // 1000: mov ebx, 0x1011 ; xor eax, eax
            0x40, 0x83, 0xF8, 0x20, 0x74, 0x0B, 0xFF, 0xE3, // 1007: inc ; cmp eax, 32 ; je 1018 ; jmp ebx
            0x00, 0x00,                                     // 100F: (not run)
            0xA3, 0x00, 0x30, 0x00, 0x00, 0xEB, 0xEF,       // 1011: mov [0x3000], eax ; jmp 1007
            0xF4 },                                         // 1018: hlt
          GP_EAX, 32, 0x40, 0x40, false },
    };
    for (const Case& c : cases) {
        auto e = make();
        e->load_guest(0x1000, c.code.data(), c.code.size());
        run_to_halt(*e, 50'000'000);
        const bool ok = e->ctx.halted && e->ctx.gp[c.reg] == c.want && (e->ctx.eflags & c.flags_mask) == c.flags_want;
        if (!ok) std::printf("    reg %08X eflags %08X halted %d eip %08X\n", e->ctx.gp[c.reg], e->ctx.eflags,
                             e->ctx.halted, e->ctx.eip);
        check(ok, c.what);
        if (c.ff) check(e->counter_loop_skipped > 0, "  ... fast-forwarded");
        e->destroy();
    }

    std::printf("%s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
