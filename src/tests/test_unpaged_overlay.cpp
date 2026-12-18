// Executor::set_unpaged_overlay maps part of an unpaged alias view (here
// 0x80010000-0x8001FFFF of the contiguous view) onto other RAM, in both
// memory modes: loads, stores and code fetch go there, the rest of the view
// still aliases RAM, stores into code there are detected (SMC), and write
// watches (Executor::watch_page) see stores through it.

#include "executor.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace {

constexpr uint32_t OVERLAY_VA  = 0x80010000u;
constexpr uint32_t OVERLAY_RAM = 0x00200000u;

std::vector<uint32_t> g_watched;  // physical addresses of the stores reported

void on_watch(Executor&, uint32_t pa, const Executor::WatchSite&, void*) { g_watched.push_back(pa); }

bool check(bool ok, const char* what) {
    if (!ok) std::printf("    FAIL: %s\n", what);
    return ok;
}

}  // namespace

int main() {
    int failures = 0;
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        auto exec = make_test_executor();
        exec->set_machine_options(true);
        exec->unpaged_aliases = true;
        exec->memory_mode = mode;
        bool ok = true;
        ok &= check(!exec->set_unpaged_overlay(OVERLAY_VA + 0x1000, 0x10000, OVERLAY_RAM), "unaligned overlay refused");
        ok &= check(!exec->set_unpaged_overlay(0x40000000u, 0x10000, OVERLAY_RAM), "overlay outside a view refused");
        ok &= check(exec->set_unpaged_overlay(OVERLAY_VA, 0x10000, OVERLAY_RAM), "overlay accepted");
        if (!exec->init()) { std::printf("init failed\n"); return 1; }

        // Code in the overlay: mov edx, 0x44444444; ret
        const uint8_t callee[] = { 0xBA, 0x44, 0x44, 0x44, 0x44, 0xC3 };
        std::memcpy(exec->ram + OVERLAY_RAM + 0x1100, callee, sizeof callee);
        const uint32_t below = 0x33333333u;
        std::memcpy(exec->ram + 0xF000, &below, 4);

        const uint8_t code[] = {
            0xC7, 0x05, 0x00, 0x00, 0x01, 0x80, 0x11, 0x11, 0x11, 0x11,  // mov dword [0x80010000], 0x11111111
            0xA1, 0x00, 0x00, 0x20, 0x00,                                // mov eax, [0x00200000]
            0xC7, 0x05, 0x00, 0x00, 0x02, 0x80, 0x22, 0x22, 0x22, 0x22,  // mov dword [0x80020000], 0x22222222
            0x8B, 0x0D, 0x00, 0xF0, 0x00, 0x80,                          // mov ecx, [0x8000F000]
            0xBE, 0x00, 0x11, 0x01, 0x80,                                // mov esi, 0x80011100
            0xFF, 0xD6,                                                  // call esi
            0x89, 0xD7,                                                  // mov edi, edx
            0xC6, 0x05, 0x01, 0x11, 0x01, 0x80, 0x55,                    // mov byte [0x80011101], 0x55
            0xFF, 0xD6,                                                  // call esi
            0xC7, 0x05, 0x00, 0x20, 0x01, 0x80, 0x01, 0x00, 0x00, 0x00,  // mov dword [0x80012000], 1
            0xF4,                                                        // hlt
        };
        const uint8_t code2[] = {
            0xC7, 0x05, 0x04, 0x20, 0x01, 0x80, 0x02, 0x00, 0x00, 0x00,  // mov dword [0x80012004], 2
            0xF4,                                                        // hlt
        };
        exec->load_guest(0x1000, code, sizeof code);
        exec->load_guest(0x1100, code2, sizeof code2);
        g_watched.clear();
        exec->on_watched_write = on_watch;
        ok &= check(exec->watch_page(OVERLAY_RAM + 0x1000), "watch the code page");
        ok &= check(exec->watch_page(OVERLAY_RAM + 0x2000), "watch a data page");
        exec->ctx.gp[GP_ESP] = 0x80000;
        exec->run(0x1000, 1000);
        exec->ctx.halted = false;
        exec->run(0x1100, 1000);

        uint32_t v = 0;
        std::memcpy(&v, exec->ram + OVERLAY_RAM, 4);
        ok &= check(v == 0x11111111u && exec->ctx.gp[GP_EAX] == 0x11111111u, "overlay store and load");
        std::memcpy(&v, exec->ram + 0x20000, 4);
        ok &= check(v == 0x22222222u, "view after the overlay");
        std::memcpy(&v, exec->ram + 0x10000, 4);
        ok &= check(v == 0, "title RAM under the overlay untouched");
        ok &= check(exec->ctx.gp[GP_ECX] == below, "view before the overlay");
        ok &= check(exec->ctx.gp[GP_EDI] == 0x44444444u, "code in the overlay");
        ok &= check(exec->ctx.gp[GP_EDX] == 0x44444455u, "patched code in the overlay runs");
        std::memcpy(&v, exec->ram + OVERLAY_RAM + 0x2000, 4);
        uint32_t v2 = 0;
        std::memcpy(&v2, exec->ram + OVERLAY_RAM + 0x2004, 4);
        ok &= check(v == 1 && v2 == 2, "watched stores complete");
        const std::vector<uint32_t> want = { OVERLAY_RAM + 0x1101, OVERLAY_RAM + 0x2000, OVERLAY_RAM + 0x2004 };
        ok &= check(g_watched == want, "watched stores reported");

        std::printf("  %-9s %s\n", mode == MemoryMode::fastmem ? "fastmem" : "handlers", ok ? "ok" : "FAIL");
        if (!ok) ++failures;
        exec->destroy();
    }
    return failures ? 1 : 0;
}
