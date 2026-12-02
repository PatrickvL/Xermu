// Xbox HLE runs with paging off but uses the contiguous (0x80000000) and
// write-combined (0xF0000000) views of RAM directly: with
// Executor::unpaged_aliases they reach RAM, in both memory modes.  With
// 256 MB of RAM the contiguous view covers all of it, the write-combined
// one only its first 128 MB (it ends at 0xF7FFFFFF, below the device
// registers).  The system region (0xD0000000-0xEFFFFFFF) reaches the RAM
// pages mapped there (Executor::map_system_page).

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
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        auto exec = std::make_unique<Executor>();
        exec->xbox = true;
        exec->unpaged_aliases = true;
        exec->memory_mode = mode;
        exec->ram_size = 256u << 20;
        if (!exec->init()) { std::printf("init (256 MB) failed\n"); return 1; }
        const uint8_t code[] = {
            0xC7, 0x05, 0x00, 0x00, 0x00, 0x8F, 0x78, 0x56, 0x34, 0x12,  // mov dword [0x8F000000], 0x12345678
            0xA1, 0x00, 0x00, 0x00, 0x0F,                                // mov eax, [0x0F000000]
            0xC7, 0x05, 0x00, 0x00, 0xFF, 0xF7, 0xEF, 0xBE, 0xAD, 0xDE,  // mov dword [0xF7FF0000], 0xDEADBEEF
            0x8B, 0x1D, 0x00, 0x00, 0xFF, 0x07,                          // mov ebx, [0x07FF0000]
            0xF4,                                                        // hlt
        };
        exec->load_guest(0x1000, code, sizeof code);
        exec->ctx.gp[GP_ESP] = 0x80000;
        exec->run(0x1000, 1000);
        const bool ok = exec->ctx.gp[GP_EAX] == 0x12345678u && exec->ctx.gp[GP_EBX] == 0xDEADBEEFu &&
                        unpaged_alias(exec->ctx, 0xF8000000u) == 0xF8000000u &&
                        unpaged_alias(exec->ctx, 0xFD000000u) == 0xFD000000u &&
                        unpaged_alias(exec->ctx, 0x8FFFF000u) == 0x0FFFF000u;
        std::printf("  %-9s 256 MB %s\n", mode == MemoryMode::fastmem ? "fastmem" : "handlers", ok ? "ok" : "FAIL");
        if (!ok) ++failures;
        exec->destroy();
    }
    // The system region (Executor::map_system_page): mapped pages reach
    // their RAM, through the JIT in both modes (with the MMIO callbacks for
    // the region, as the HLE registers them), across a page boundary of a
    // contiguous mapping too; an unmapped page floats; unmapping takes
    // effect.  Code without system pages has no table at all.
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        auto exec = std::make_unique<Executor>();
        MmioMap mmio;
        exec->xbox = true;
        exec->unpaged_aliases = true;
        exec->memory_mode = mode;
        if (!exec->init(&mmio)) { std::printf("init (system region) failed\n"); return 1; }
        mmio.add(SYSTEM_VA_BASE, SYSTEM_VA_SIZE, Executor::system_region_read, Executor::system_region_write, exec.get());
        bool ok = exec->ctx.sysmap == nullptr && unpaged_alias(exec->ctx, 0xD0001000u) == 0xD0001000u;
        ok = ok && exec->map_system_page(0xD0001000u, 0x5000) && exec->map_system_page(0xD0002000u, 0x6000);
        ok = ok && !exec->map_system_page(0xC0000000u, 0x5000) && !exec->map_system_page(0xD0003000u, exec->ram_size);
        const uint8_t code[] = {
            0xC7, 0x05, 0x10, 0x10, 0x00, 0xD0, 0x78, 0x56, 0x34, 0x12,  // mov dword [0xD0001010], 0x12345678
            0xA1, 0x10, 0x50, 0x00, 0x00,                                // mov eax, [0x5010]
            0x8B, 0x1D, 0x10, 0x10, 0x00, 0xD0,                          // mov ebx, [0xD0001010]
            0xC7, 0x05, 0xFE, 0x1F, 0x00, 0xD0, 0xEF, 0xBE, 0xAD, 0xDE,  // mov dword [0xD0001FFE], 0xDEADBEEF (straddles)
            0x8B, 0x0D, 0x00, 0x30, 0x00, 0xD0,                          // mov ecx, [0xD0003000] (unmapped)
            0xF4,                                                        // hlt
        };
        exec->load_guest(0x1000, code, sizeof code);
        exec->ctx.gp[GP_ESP] = 0x80000;
        exec->run(0x1000, 1000);
        ok = ok && exec->ctx.gp[GP_EAX] == 0x12345678u && exec->ctx.gp[GP_EBX] == 0x12345678u &&
             exec->ctx.gp[GP_ECX] == 0xFFFFFFFFu;
        uint16_t lo = 0, hi = 0;
        memcpy(&lo, exec->phys + 0x5FFE, 2);
        memcpy(&hi, exec->phys + 0x6000, 2);
        ok = ok && lo == 0xBEEF && hi == 0xDEAD;
        exec->unmap_system_page(0xD0001000u);
        ok = ok && !exec->system_page_mapped(0xD0001000u) && exec->system_page_mapped(0xD0002000u) &&
             unpaged_alias(exec->ctx, 0xD0001010u) == 0xD0001010u && unpaged_alias(exec->ctx, 0xD0002004u) == 0x6004u;
        std::printf("  %-9s system region %s\n", mode == MemoryMode::fastmem ? "fastmem" : "handlers", ok ? "ok" : "FAIL");
        if (!ok) ++failures;
        exec->destroy();
    }
    return failures ? 1 : 0;
}
