// Executor::set_identity_remap remaps part of the unpaged identity range
// onto other RAM, as the Xbox kernel's page tables do for the XBE image: the
// image's virtual addresses reach the remapped RAM, while the physical RAM
// at those addresses stays reachable through the contiguous (0x80000000)
// view and, for devices, through Executor::phys.  One content per physical
// address, in both memory modes, also for accesses resolved through the JIT
// helpers (fault thunks), which address [fastmem_base + result]: the HLE
// commits paged user memory and contiguous memory on the image's RAM.

#include "executor.hpp"
#include "jit_helpers.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstring>
#include <memory>

static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

int main() {
    constexpr uint32_t REMAP_VA = 0x00010000u, REMAP_SIZE = 0x00020000u, REMAP_RAM = 0x01000000u;
    int failures = 0;
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        const char* name = mode == MemoryMode::fastmem ? "fastmem" : "handlers";
        auto exec = make_test_executor();
        exec->set_machine_options(true);
        exec->unpaged_aliases = true;
        exec->memory_mode = mode;
        bool ok = !exec->set_identity_remap(REMAP_VA + 0x1000, REMAP_SIZE, REMAP_RAM) &&      // unaligned
                  !exec->set_identity_remap(REMAP_VA, REMAP_SIZE, REMAP_VA + 0x10000) &&      // overlapping
                  exec->set_identity_remap(REMAP_VA, REMAP_SIZE, REMAP_RAM);
        if (!exec->init()) { std::printf("init failed\n"); return 1; }
        const uint8_t code[] = {
            0xC7, 0x05, 0x00, 0x00, 0x01, 0x00, 0x11, 0x11, 0x11, 0x11,  // mov dword [0x00010000], 0x11111111 (image VA)
            0xC7, 0x05, 0x04, 0x00, 0x01, 0x80, 0x22, 0x22, 0x22, 0x22,  // mov dword [0x80010004], 0x22222222 (PA view)
            0xA1, 0x00, 0x00, 0x01, 0x00,                                // mov eax, [0x00010000]
            0x8B, 0x1D, 0x04, 0x00, 0x01, 0x80,                          // mov ebx, [0x80010004]
            0x8B, 0x0D, 0x00, 0x00, 0x00, 0x81,                          // mov ecx, [0x81000000] (the remapped RAM's own PA)
            0x8B, 0x15, 0x04, 0x00, 0x01, 0x00,                          // mov edx, [0x00010004] (image VA: not the PA write)
            0xF4,                                                        // hlt
        };
        exec->load_guest(0x1000, code, sizeof code);
        exec->ctx.gp[GP_ESP] = 0x80000;
        exec->run(0x1000, 1000);
        ok &= exec->ctx.gp[GP_EAX] == 0x11111111u && exec->ctx.gp[GP_EBX] == 0x22222222u &&
              exec->ctx.gp[GP_ECX] == 0x11111111u && exec->ctx.gp[GP_EDX] == 0;
        // Devices (physical view): the PA write at 0x10004, the image's at the remapped RAM.
        ok &= rd32(exec->phys + REMAP_VA + 4) == 0x22222222u && rd32(exec->phys + REMAP_VA) == 0 &&
              rd32(exec->phys + REMAP_RAM) == 0x11111111u && rd32(exec->phys + REMAP_RAM + 4) == 0;
        // The translation the HLE and the JIT helpers use.
        ok &= unpaged_alias(exec->ctx, REMAP_VA + 8) == REMAP_RAM + 8 &&
              unpaged_alias(exec->ctx, 0x80000000u + REMAP_VA + 8) == REMAP_VA + 8 &&
              unpaged_alias(exec->ctx, REMAP_VA + REMAP_SIZE) == REMAP_VA + REMAP_SIZE;
        // Resolved accesses to the RAM under the image: its contiguous view
        // and a paged user page on it read the PA write, not the image.
        exec->map_user_page(USER_PAGED_BASE, REMAP_VA);
        auto resolved = [&](uint32_t a) {
            const uint64_t off = mem_resolve(&exec->ctx, a, 4 | MEM_ACCESS_READ);
            return rd32(reinterpret_cast<const uint8_t*>(uintptr_t(exec->ctx.fastmem_base + off)));
        };
        ok &= resolved(0x80000000u + REMAP_VA + 4) == 0x22222222u && resolved(USER_PAGED_BASE + 4) == 0x22222222u &&
              resolved(REMAP_VA) == 0x11111111u;
        std::printf("  %-9s %s eax=%08X ebx=%08X ecx=%08X edx=%08X phys[va]=%08X phys[va+4]=%08X phys[X]=%08X\n", name, ok ? "ok" : "FAIL", exec->ctx.gp[GP_EAX], exec->ctx.gp[GP_EBX], exec->ctx.gp[GP_ECX], exec->ctx.gp[GP_EDX], rd32(exec->phys + REMAP_VA), rd32(exec->phys + REMAP_VA + 4), rd32(exec->phys + REMAP_RAM));
        if (!ok) ++failures;
        exec->destroy();
    }
    // A paged remap (the HLE's XBE image with sections loaded on demand): no
    // RAM at first, then a granule at a time (map_image_pages); a page
    // without RAM floats, and its RAM goes with unmap_image_pages.  In
    // fastmem, pages the window does not map (variant 2: taken off it, as
    // where the host cannot map them) go through image_region_read/write.
    for (int variant = 0; variant < 3; ++variant) {
        const MemoryMode mode = variant == 1 ? MemoryMode::handlers : MemoryMode::fastmem;
        const char* name = variant == 0 ? "paged fm" : variant == 1 ? "paged hd" : "paged slow";
        auto exec = make_test_executor();
        MmioMap mmio;
        exec->set_machine_options(true);
        exec->unpaged_aliases = true;
        exec->memory_mode = mode;
        bool ok = exec->set_identity_remap(REMAP_VA, REMAP_SIZE, Executor::NO_LINEAR_REMAP, true);
        if (!exec->init(&mmio)) { std::printf("init failed\n"); return 1; }
        mmio.add(REMAP_VA, REMAP_SIZE, Executor::image_region_read, Executor::image_region_write, exec.get());
        const uint32_t g = exec->map_granule();
        ok &= exec->image_paged() && unpaged_alias(exec->ctx, REMAP_VA) == UNBACKED_ALIAS_BASE &&
              exec->map_image_pages(REMAP_VA, REMAP_RAM, g) && !exec->map_image_pages(REMAP_VA + REMAP_SIZE, REMAP_RAM, g);
        if (variant == 2) exec->host_unmap_user(REMAP_VA, g);
        const uint8_t code[] = {
            0xC7, 0x05, 0x00, 0x00, 0x01, 0x00, 0x33, 0x33, 0x33, 0x33,  // mov dword [0x00010000], 0x33333333 (mapped)
            0xA1, 0x00, 0x00, 0x01, 0x00,                                // mov eax, [0x00010000]
            0x8B, 0x1D, 0x00, 0x00, 0x02, 0x00,                          // mov ebx, [0x00020000] (no RAM: floats)
            0xF4,                                                        // hlt
        };
        exec->load_guest(0x1000, code, sizeof code);
        exec->ctx.gp[GP_ESP] = 0x80000;
        exec->run(0x1000, 1000);
        ok &= exec->ctx.gp[GP_EAX] == 0x33333333u && exec->ctx.gp[GP_EBX] != 0x33333333u &&
              rd32(exec->phys + REMAP_RAM) == 0x33333333u && rd32(exec->phys + REMAP_VA) == 0 &&
              unpaged_alias(exec->ctx, REMAP_VA + 4) == REMAP_RAM + 4;
        // An instruction across two granules whose RAM is not adjacent: its
        // bytes come from each granule's RAM, not from the RAM after the first.
        {
            const uint32_t ram2 = REMAP_RAM + 2 * g;
            ok &= exec->map_image_pages(REMAP_VA + g, ram2, g);
            const uint8_t insn[] = { 0xB8, 0x44, 0x33, 0x22, 0x11, 0xF4 };   // mov eax, 0x11223344; hlt
            memcpy(exec->phys + REMAP_RAM + g - 3, insn, 3);
            memcpy(exec->phys + ram2, insn + 3, 3);
            memset(exec->phys + REMAP_RAM + g, 0xEE, 3);                     // what a linear read would see
            exec->ctx.halted = false;
            exec->run(REMAP_VA + g - 3, 1000);
            ok &= exec->ctx.gp[GP_EAX] == 0x11223344u;
            exec->unmap_image_pages(REMAP_VA + g, g);
        }
        exec->unmap_image_pages(REMAP_VA, g);
        ok &= unpaged_alias(exec->ctx, REMAP_VA + 4) == UNBACKED_ALIAS_BASE + 4;
        std::printf("  %-10s %s eax=%08X ebx=%08X\n", name, ok ? "ok" : "FAIL", exec->ctx.gp[GP_EAX], exec->ctx.gp[GP_EBX]);
        if (!ok) ++failures;
        exec->destroy();
    }
    return failures ? 1 : 0;
}
