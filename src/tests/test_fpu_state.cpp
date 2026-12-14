// Executor::save_fpu_state / load_fpu_state: the guest x87 state can be
// switched outside run() and from a callback inside it (as the HLE thread
// scheduler does), without disturbing the host's floating-point state.

#include "executor.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstring>
#include <memory>

namespace {

struct Switch {
    Executor* exec;
    alignas(16) uint8_t other[512];   // state to switch to
    alignas(16) uint8_t seen[512];    // state found at the switch
};

void port_write(uint16_t, uint32_t, unsigned, void* user) {
    auto* s = static_cast<Switch*>(user);
    s->exec->save_fpu_state(s->seen);
    s->exec->load_fpu_state(s->other);
}

float f32_at(const uint8_t* ram, uint32_t pa) {
    float f;
    std::memcpy(&f, ram + pa, 4);
    return f;
}

} // namespace

int main() {
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("  %-56s %s\n", what, ok ? "ok" : "FAIL");
        if (!ok) ++failures;
    };
    auto exec = make_test_executor();
    if (!exec->init()) { std::printf("init failed\n"); return 1; }
    Switch sw{exec.get(), {}, {}};
    exec->register_io(0x80, nullptr, port_write, &sw);

    const float two = 2.0f;
    exec->load_guest(0x3000, &two, 4);
    const uint8_t a[] = { 0xD9, 0x05, 0x00, 0x30, 0x00, 0x00,   // fld dword [0x3000]
                          0xF4 };                               // hlt
    const uint8_t b[] = { 0xDB, 0xE3,                           // fninit
                          0xD9, 0xE8,                           // fld1
                          0xE6, 0x80,                           // out 0x80, al  (switch)
                          0xD9, 0x1D, 0x04, 0x30, 0x00, 0x00,   // fstp dword [0x3004]
                          0xF4 };
    const uint8_t c[] = { 0xD9, 0x1D, 0x08, 0x30, 0x00, 0x00,   // fstp dword [0x3008]
                          0xF4 };
    exec->load_guest(0x1000, a, sizeof a);
    exec->load_guest(0x1100, b, sizeof b);
    exec->load_guest(0x1200, c, sizeof c);
    exec->ctx.gp[GP_ESP] = 0x8000;

    volatile double host = 1.5;                 // host x87/SSE use across the runs
    exec->run(0x1000, 100);                     // ST0 = 2.0
    exec->save_fpu_state(sw.other);
    exec->run(0x1100, 100);                     // ST0 = 1.0, switched to `other`
    check(f32_at(exec->ram, 0x3004) == 2.0f, "state loaded inside run() is the one the guest sees");
    alignas(16) uint8_t one[10] = { 0, 0, 0, 0, 0, 0, 0, 0x80, 0xFF, 0x3F };  // 1.0 (80-bit)
    check(std::memcmp(sw.seen + 32, one, 10) == 0, "state saved inside run() has the live ST0");

    exec->load_fpu_state(sw.seen);              // outside run(): back to ST0 = 1.0
    exec->run(0x1200, 100);
    check(f32_at(exec->ram, 0x3008) == 1.0f, "state loaded outside run() is the one the guest sees");
    check(host * 2 == 3.0, "host floating point unaffected");
    exec->destroy();
    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
