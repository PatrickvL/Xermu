// The Xbox spin heuristics (Executor::xbox with an HLE handler) must tell
// waiting from working: a polling loop yields, a delay loop is fast-
// forwarded, and a loop that computes in registers runs to completion
// untouched (it used to be yielded after 16 iterations, or have its counter
// fast-forwarded past the work).

#include "executor.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace {

bool hle_noop(Executor&, uint32_t, void*) { return true; }

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  %-60s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

std::unique_ptr<Executor> make() {
    auto e = std::make_unique<Executor>();
    e->xbox = true;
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
        // mov ecx, 0x7FFFFFFF ; l: dec ecx ; jnz l ; hlt
        const uint8_t code[] = { 0xB9, 0xFF, 0xFF, 0xFF, 0x7F, 0x49, 0x75, 0xFD, 0xF4 };
        auto e = make();
        e->load_guest(0x1000, code, sizeof code);
        e->run(0x1000, 100'000);
        check(e->ctx.gp[GP_ECX] == 0 && e->ctx.eip >= 0x1008, "delay loop: fast-forwarded");
        e->destroy();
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
        e->run(0x1000, 2'000'000);
        uint32_t slot = ~0u;
        std::memcpy(&slot, e->ram + esp0 - 4, 4);
        check(e->ctx.halted && e->ctx.gp[GP_EAX] == 0 && slot == 0,
              "countdown loop: ends with the counter at zero");
        check(e->countdown_skipped > 900'000, "countdown loop: iterations skipped");
        check(ticks >= 1'000'000 / 1024 - 2, "countdown loop: skipped iterations tick the devices");
        e->destroy();
    }
    std::printf("%s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
