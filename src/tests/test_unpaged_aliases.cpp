// Xbox HLE runs with paging off but uses the contiguous (0x80000000) and
// write-combined (0xF0000000) views of RAM directly: with
// Executor::unpaged_aliases they reach RAM, in both memory modes.

#include "executor.hpp"

#include <cstdio>
#include <cstring>
#include <memory>

int main() {
    int failures = 0;
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        auto exec = std::make_unique<Executor>();
        exec->xbox = true;
        exec->unpaged_aliases = true;
        exec->memory_mode = mode;
        if (!exec->init()) { std::printf("init failed\n"); return 1; }
        const uint8_t code[] = {
            0xC7, 0x05, 0x00, 0x20, 0x00, 0x80, 0x78, 0x56, 0x34, 0x12,  // mov dword [0x80002000], 0x12345678
            0xA1, 0x00, 0x20, 0x00, 0x00,                                // mov eax, [0x2000]
            0x8B, 0x1D, 0x00, 0x20, 0x00, 0xF0,                          // mov ebx, [0xF0002000]
            0xC6, 0x05, 0x04, 0x20, 0x00, 0xF0, 0x9A,                    // mov byte [0xF0002004], 0x9A
            0xF4,                                                        // hlt
        };
        exec->load_guest(0x1000, code, sizeof code);
        exec->ctx.gp[GP_ESP] = 0x80000;
        exec->run(0x1000, 1000);
        const bool ok = exec->ctx.gp[GP_EAX] == 0x12345678u && exec->ctx.gp[GP_EBX] == 0x12345678u &&
                        exec->ram[0x2004] == 0x9A;
        std::printf("  %-9s %s\n", mode == MemoryMode::fastmem ? "fastmem" : "handlers", ok ? "ok" : "FAIL");
        if (!ok) ++failures;
        exec->destroy();
    }
    return failures ? 1 : 0;
}
