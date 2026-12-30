// Xbox HLE runs with paging off but uses the contiguous (0x80000000) and
// write-combined (0xF0000000) views of RAM directly: with
// Executor::unpaged_aliases they reach RAM, in both memory modes.  With
// 256 MB of RAM the contiguous view covers all of it, the write-combined
// one only its first 128 MB (it ends at 0xF7FFFFFF, below the device
// registers).  The system region (0xD0000000-0xEFFFFFFF) reaches the RAM
// pages mapped there (Executor::map_system_page).

#include "executor.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstring>
#include <memory>

int main() {
    int failures = 0;
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        auto exec = make_test_executor();
        exec->set_machine_options(true);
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
        auto exec = make_test_executor();
        exec->set_machine_options(true);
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
        auto exec = make_test_executor();
        MmioMap mmio;
        exec->set_machine_options(true);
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
    // A RET whose stack is in the system region (a fiber's stack from
    // MmCreateKernelStack: Dead or Alive 3) takes the return address from
    // there and leaves EAX alone.
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        auto exec = make_test_executor();
        MmioMap mmio;
        exec->set_machine_options(true);
        exec->unpaged_aliases = true;
        exec->memory_mode = mode;
        if (!exec->init(&mmio)) { std::printf("init (system stack) failed\n"); return 1; }
        mmio.add(SYSTEM_VA_BASE, SYSTEM_VA_SIZE, Executor::system_region_read, Executor::system_region_write, exec.get());
        bool ok = exec->map_system_page(0xD0002000u, 0x6000);
        const uint8_t code[] = {
            0xBC, 0x00, 0x28, 0x00, 0xD0,   // mov esp, 0xD0002800
            0x68, 0x10, 0x10, 0x00, 0x00,   // push 0x1010
            0xB8, 0x11, 0x11, 0x11, 0x11,   // mov eax, 0x11111111
            0xC3,                           // ret (to 0x1010)
            0xF4,                           // hlt
        };
        exec->load_guest(0x1000, code, sizeof code);
        exec->ctx.gp[GP_ESP] = 0x80000;
        exec->run(0x1000, 1000);
        ok = ok && exec->ctx.gp[GP_EAX] == 0x11111111u && exec->ctx.gp[GP_ESP] == 0xD0002800u;
        std::printf("  %-9s RET on a system-region stack %s (EAX %08X)\n", mode == MemoryMode::fastmem ? "fastmem" : "handlers",
                    ok ? "ok" : "FAIL", exec->ctx.gp[GP_EAX]);
        if (!ok) ++failures;
        exec->destroy();
    }
    // The page-mapped user range (Executor::map_user_page): pages scattered
    // in RAM, reached through the JIT in both modes; an access straddling
    // two pages that are not adjacent in RAM takes each part from its own
    // page; an unmapped page floats.  In fastmem, a range mapped into the
    // window (host_map_user) is reached directly, and a page that code runs
    // from is taken off the window again (unhost_code_page), the rest of its
    // mapping kept.
    for (int variant = 0; variant < 3; ++variant) {
        const MemoryMode mode = variant == 1 ? MemoryMode::handlers : MemoryMode::fastmem;
        auto exec = make_test_executor();
        MmioMap mmio;
        exec->set_machine_options(true);
        exec->unpaged_aliases = true;
        exec->memory_mode = mode;
        if (!exec->init(&mmio)) { std::printf("init (user range) failed\n"); return 1; }
        mmio.add(USER_PAGED_BASE, USER_PAGED_SIZE, Executor::user_region_read, Executor::user_region_write, exec.get());
        bool ok = exec->ctx.usermap == nullptr && unpaged_alias(exec->ctx, 0x40001000u) == 0x40001000u;
        ok = ok && exec->map_user_page(0x40001000u, 0x5000) && exec->map_user_page(0x40002000u, 0x9000);
        ok = ok && !exec->map_user_page(0x3FFFF000u, 0x5000) && !exec->map_user_page(0x40003000u, exec->ram_size);
        const uint8_t code[] = {
            0xC7, 0x05, 0x10, 0x10, 0x00, 0x40, 0x78, 0x56, 0x34, 0x12,  // mov dword [0x40001010], 0x12345678
            0xA1, 0x10, 0x50, 0x00, 0x00,                                // mov eax, [0x5010]
            0x8B, 0x1D, 0x10, 0x10, 0x00, 0x40,                          // mov ebx, [0x40001010]
            0xC7, 0x05, 0xFE, 0x1F, 0x00, 0x40, 0xEF, 0xBE, 0xAD, 0xDE,  // mov dword [0x40001FFE], 0xDEADBEEF (straddles)
            0x8B, 0x15, 0xFE, 0x1F, 0x00, 0x40,                          // mov edx, [0x40001FFE]
            0x8B, 0x0D, 0x00, 0x30, 0x00, 0x40,                          // mov ecx, [0x40003000] (unmapped)
            0xF4,                                                        // hlt
        };
        exec->load_guest(0x1000, code, sizeof code);
        exec->ctx.gp[GP_ESP] = 0x80000;
        exec->run(0x1000, 1000);
        ok = ok && exec->ctx.gp[GP_EAX] == 0x12345678u && exec->ctx.gp[GP_EBX] == 0x12345678u &&
             exec->ctx.gp[GP_EDX] == 0xDEADBEEFu && exec->ctx.gp[GP_ECX] == 0xFFFFFFFFu;
        uint16_t lo = 0, hi = 0;
        memcpy(&lo, exec->phys + 0x5FFE, 2);
        memcpy(&hi, exec->phys + 0x9000, 2);
        ok = ok && lo == 0xBEEF && hi == 0xDEAD;
        // One load site, first on a mapped user page the window does not
        // map (patched to the MMIO path), then on the contiguous view: RAM.
        {
            const uint8_t f[] = { 0x8B, 0x06, 0xF4 };   // mov eax, [esi]; hlt
            const uint32_t at_6010 = 0x33334444u;
            memcpy(exec->phys + 0x6010, &at_6010, 4);
            exec->load_guest(0x3480, f, sizeof f);
            uint32_t got[2];
            for (int k = 0; k < 2; ++k) {
                exec->ctx.gp[GP_ESI] = k ? 0x80006010u : 0x40001010u;
                exec->ctx.halted = false;
                exec->run(0x3480, 1000);
                got[k] = exec->ctx.gp[GP_EAX];
            }
            ok = ok && got[0] == 0x12345678u && got[1] == at_6010;
        }
        if (variant == 2 && exec->user_host_granule() && exec->user_host_granule() <= 0x10000) {
            // A 64 KB cluster at RAM 0x20000 mapped at 0x40020000, on the
            // window; code there (a copy at its RAM) runs and loses the mapping.
            for (uint32_t k = 0; k < 0x10000; k += 0x1000) exec->map_user_page(0x40020000u + k, 0x20000 + k);
            ok = ok && exec->host_map_user(0x40020000u, 0x20000, 0x10000) && exec->user_host_maps_.size() == 1;
            ok = ok && !exec->host_map_user(0x40031800u, 0x31800, 0x10000);   // not aligned
            const uint8_t c2[] = {
                0xC7, 0x05, 0x10, 0x40, 0x02, 0x40, 0x44, 0x33, 0x22, 0x11,  // mov dword [0x40024010], 0x11223344
                0xA1, 0x10, 0x40, 0x02, 0x00,                                // mov eax, [0x24010]
                0xF4,
            };
            exec->load_guest(0x3000, c2, sizeof c2);
            exec->run(0x3000, 1000);
            ok = ok && exec->ctx.gp[GP_EAX] == 0x11223344u && exec->user_host_maps_.size() == 1;
            // A RAM watch (a host cache's) sees stores through the mapping:
            // one set after the mapping, and one set before a mapping.
            exec->watch_ram_writes(0x24000, 0x1000);
            exec->watch_ram_writes(0x41000, 0x1000);
            for (uint32_t k = 0; k < 0x10000; k += 0x1000) exec->map_user_page(0x40040000u + k, 0x40000 + k);
            ok = ok && exec->host_map_user(0x40040000u, 0x40000, 0x10000);
            const uint32_t g24 = exec->ram_write_gen(0x24000), g41 = exec->ram_write_gen(0x41000);
            const uint8_t c4[] = {
                0xC7, 0x05, 0x20, 0x40, 0x02, 0x40, 0x88, 0x77, 0x66, 0x55,  // mov dword [0x40024020], 0x55667788
                0xC7, 0x05, 0x10, 0x10, 0x04, 0x40, 0x0D, 0xF0, 0xAD, 0x0B,  // mov dword [0x40041010], 0x0BADF00D
                0xF4,
            };
            exec->load_guest(0x3100, c4, sizeof c4);
            exec->run(0x3100, 1000);
            uint32_t w24 = 0, w41 = 0;
            memcpy(&w24, exec->phys + 0x24020, 4);
            memcpy(&w41, exec->phys + 0x41010, 4);
            ok = ok && w24 == 0x55667788u && w41 == 0x0BADF00Du &&
                 exec->ram_write_gen(0x24000) != g24 && exec->ram_write_gen(0x41000) != g41;
            exec->host_unmap_user(0x40040000u, 0x10000);
            const uint8_t c3[] = { 0xB8, 0x99, 0x00, 0x00, 0x00, 0xF4 };   // mov eax, 0x99 / hlt
            memcpy(exec->phys + 0x28000, c3, sizeof c3);
            exec->run(0x40028000u, 1000);
            // Only the code page leaves the window; the rest of its mapping
            // stays where the window maps 4 KB pages.
            const bool small_g = exec->user_host_granule() == 0x1000;
            ok = ok && exec->ctx.gp[GP_EAX] == 0x99u && exec->user_host_view(0x28000) == 0 &&
                 exec->user_host_view(0x29000) == (small_g ? 0x40029000u : 0) &&
                 exec->user_host_maps_.size() == (small_g ? 2u : 0u);
        }
        std::printf("  %-9s user range%s %s\n", mode == MemoryMode::fastmem ? "fastmem" : "handlers",
                    variant == 2 ? " (window)" : "", ok ? "ok" : "FAIL");
        if (!ok) ++failures;
        exec->destroy();
    }
    // A watched page (watch_ram_writes) that a store lifts: only the view
    // the store went through (one protection call); a store through another
    // view lifts that one, the page counted written once; watched again,
    // the next store through any view is seen.
    {
        auto exec = make_test_executor();
        exec->set_machine_options(true);
        exec->unpaged_aliases = true;
        exec->memory_mode = MemoryMode::fastmem;
        if (!exec->init()) { std::printf("init (view lift) failed\n"); return 1; }
        exec->ctx.gp[GP_ESP] = 0x80000;
        const uint8_t c1[] = { 0xC7, 0x05, 0x10, 0x40, 0x02, 0x80, 0x11, 0x11, 0x11, 0x11, 0xF4 };   // mov dword [0x80024010], 0x11111111
        const uint8_t c2[] = {
            0xC7, 0x05, 0x20, 0x40, 0x02, 0x00, 0x22, 0x22, 0x22, 0x22,   // mov dword [0x00024020], 0x22222222
            0xC7, 0x05, 0x30, 0x40, 0x02, 0xF0, 0x33, 0x33, 0x33, 0x33,   // mov dword [0xF0024030], 0x33333333
            0xF4,
        };
        exec->load_guest(0x1000, c1, sizeof c1);
        exec->load_guest(0x2000, c2, sizeof c2);
        exec->run(0x1000, 1000);   // (translated and its code protected first)
        exec->run(0x2000, 1000);
        exec->watch_ram_writes(0x24000, 0x1000);
        const uint32_t g0 = exec->ram_write_gen(0x24000);
        const uint64_t m0 = exec->mprotect_calls.load();
        exec->run(0x1000, 1000);
        bool ok = exec->mprotect_calls.load() - m0 == 1 && exec->ram_write_gen(0x24000) == g0 + 1 &&
                  !exec->ram_write_watched(0x24000);
        exec->run(0x2000, 1000);
        uint32_t v[3] = {};
        memcpy(&v[0], exec->ram + 0x24010, 4);
        memcpy(&v[1], exec->ram + 0x24020, 4);
        memcpy(&v[2], exec->ram + 0x24030, 4);
        ok = ok && exec->ram_write_gen(0x24000) == g0 + 1 && v[0] == 0x11111111u && v[1] == 0x22222222u && v[2] == 0x33333333u;
        exec->watch_ram_writes(0x24000, 0x1000);
        ok = ok && exec->ram_write_watched(0x24000);
        exec->run(0x2000, 1000);
        ok = ok && exec->ram_write_gen(0x24000) == g0 + 2;
        std::printf("  fastmem   view lift %s\n", ok ? "ok" : "FAIL");
        if (!ok) ++failures;
        exec->destroy();
    }
    return failures ? 1 : 0;
}
