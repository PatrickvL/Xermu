// HLE page tables a title keeps itself (xbox/hle/hle_paging.hpp): with
// paging off, the guest reads CR3, edits its page directory and tables
// through the 0xF0000000 view of RAM and flushes; the paged user range
// follows, in both memory modes.  And a reservation the HLE cannot place at
// its requested address keeps that address's offset in its 4 MiB span.

#include "xbox/xbox.hpp"
#include "xbox/hle/hle_kernel.hpp"
#include "xbox/hle/hle_paging.hpp"

#include <cstdio>
#include <cstring>
#include <memory>

namespace {

constexpr uint32_t PD = 0x30000;   // the page directory's page

// mov eax, cr3; mov esi, eax; or eax, 0xF0000000
// mov dword [eax+0x404], 0x31003         PDE 0x101 (0x40400000): table at 0x31000
// mov ebx, cr3; mov cr3, ebx
// mov dword [0xF0031014], 0x50003        PTE 5: 0x40405000 -> RAM 0x50000
// invlpg [0x40405000]
// mov dword [0x40405010], 0x12345678; mov ecx, [0x50010]; hlt
const uint8_t map_page[] = {
    0x0F, 0x20, 0xD8, 0x89, 0xC6, 0x0D, 0x00, 0x00, 0x00, 0xF0, 0xC7, 0x80, 0x04, 0x04, 0x00, 0x00,
    0x03, 0x10, 0x03, 0x00, 0x0F, 0x20, 0xDB, 0x0F, 0x22, 0xDB, 0xC7, 0x05, 0x14, 0x10, 0x03, 0xF0,
    0x03, 0x00, 0x05, 0x00, 0x0F, 0x01, 0x3D, 0x00, 0x50, 0x40, 0x40, 0xC7, 0x05, 0x10, 0x50, 0x40,
    0x40, 0x78, 0x56, 0x34, 0x12, 0x8B, 0x0D, 0x10, 0x00, 0x05, 0x00, 0xF4,
};
// mov eax, cr3; or eax, 0xF0000000
// mov dword [eax+0x408], 0x32003         PDE 0x102 (0x40800000): table at 0x32000
// mov ebx, cr3; mov cr3, ebx
// mov ebx, cr3; or ebx, 3
// mov dword [0xF0032000], ebx            PTE 0: 0x40800000 -> the directory (no flush)
// mov ecx, [0x40800408]                  PDE 0x102 through it
// mov dword [0xF0032000], 0; invlpg [0x40800000]
// mov edx, [0x40800408]; hlt             unmapped: floats
const uint8_t self_map[] = {
    0x0F, 0x20, 0xD8, 0x0D, 0x00, 0x00, 0x00, 0xF0, 0xC7, 0x80, 0x08, 0x04, 0x00, 0x00, 0x03, 0x20,
    0x03, 0x00, 0x0F, 0x20, 0xDB, 0x0F, 0x22, 0xDB, 0x0F, 0x20, 0xDB, 0x83, 0xCB, 0x03, 0x89, 0x1D,
    0x00, 0x20, 0x03, 0xF0, 0x8B, 0x0D, 0x08, 0x04, 0x80, 0x40, 0xC7, 0x05, 0x00, 0x20, 0x03, 0xF0,
    0x00, 0x00, 0x00, 0x00, 0x0F, 0x01, 0x3D, 0x00, 0x00, 0x80, 0x40, 0x8B, 0x15, 0x08, 0x04, 0x80,
    0x40, 0xF4,
};
// mov eax, cr3; or eax, 0xF0000000
// mov dword [eax+0x40C], 0x400083        PDE 0x103 (0x40C00000): 4 MiB at RAM 0x400000
// mov ebx, cr3; mov cr3, ebx
// mov ecx, [0x40C00010]
// mov dword [eax+0x40C], 0; mov cr3, ebx
// mov edx, [0x40C00010]; hlt             unmapped: floats
const uint8_t large_page[] = {
    0x0F, 0x20, 0xD8, 0x0D, 0x00, 0x00, 0x00, 0xF0, 0xC7, 0x80, 0x0C, 0x04, 0x00, 0x00, 0x83, 0x00,
    0x40, 0x00, 0x0F, 0x20, 0xDB, 0x0F, 0x22, 0xDB, 0x8B, 0x0D, 0x10, 0x00, 0xC0, 0x40, 0xC7, 0x80,
    0x0C, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x22, 0xDB, 0x8B, 0x15, 0x10, 0x00, 0xC0,
    0x40, 0xF4,
};

uint32_t rd32(const Executor& e, uint32_t pa) { uint32_t v; memcpy(&v, e.phys + pa, 4); return v; }

}  // namespace

int main() {
    int failures = 0;
    auto check = [&](bool ok, const char* what, MemoryMode mode) {
        std::printf("  %-9s %-28s %s\n", mode == MemoryMode::fastmem ? "fastmem" : "handlers", what, ok ? "ok" : "FAIL");
        if (!ok) ++failures;
    };
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        auto exec = std::make_unique<Executor>();
        MmioMap mmio;
        exec->xbox = true;
        exec->unpaged_aliases = true;
        exec->memory_mode = mode;
        if (!exec->init(&mmio)) { std::printf("init failed\n"); return 1; }
        mmio.add(USER_PAGED_BASE, USER_PAGED_SIZE, Executor::user_region_read, Executor::user_region_write, exec.get());
        xbe::HlePaging paging;
        paging.alloc_page = [](void*) { return PD; };
        paging.attach(*exec);
        memset(exec->phys + PD, 0xCC, 0x1000);   // made zeroed
        exec->ctx.gp[GP_ESP] = 0x80000;

        // CR3 names a directory with the RAM view; a PTE written and
        // flushed with INVLPG maps its page.
        exec->load_guest(0x1000, map_page, sizeof map_page);
        exec->run(0x1000, 1000);
        check(exec->ctx.gp[GP_ESI] == PD && exec->ctx.cr3 == PD && rd32(*exec, PD + 0x800) == 0x1E3u &&
              rd32(*exec, PD) == 0 && exec->ctx.gp[GP_ECX] == 0x12345678u, "PTE + INVLPG maps", mode);

        // A page table mapped through itself is read before any flush (the
        // access looks at the tables); a cleared PTE unmaps.
        exec->load_guest(0x2000, self_map, sizeof self_map);
        exec->run(0x2000, 1000);
        check(exec->ctx.gp[GP_ECX] == 0x32003u && exec->ctx.gp[GP_EDX] == 0xFFFFFFFFu &&
              !exec->user_page_mapped(0x40800000u), "self-map before flush", mode);

        // A 4 MiB PDE maps its 1024 pages; cleared, they go.
        const uint32_t marker = 0xA5A55A5Au;
        memcpy(exec->phys + 0x400010, &marker, 4);
        exec->load_guest(0x3000, large_page, sizeof large_page);
        exec->run(0x3000, 1000);
        check(exec->ctx.gp[GP_ECX] == marker && exec->ctx.gp[GP_EDX] == 0xFFFFFFFFu &&
              !exec->user_page_mapped(0x40FFF000u), "4 MiB PDE", mode);
        exec->destroy();
    }

    // Fable reserves at 0x800000; the HLE puts it in the paged user range,
    // on a 4 MiB boundary like the address asked for.
    xbe::XbeHeap heap;
    const uint32_t first = heap.vm_va_alloc(0x10000, 0, false);
    const uint32_t fable = heap.vm_va_alloc(0x1400000, 0x800000, false);
    const uint32_t odd = heap.vm_va_alloc(0x10000, 0xC10000, false);
    const uint32_t top = heap.vm_va_alloc(0x10000, 0x00230000, true);
    const bool va_ok = first == USER_PAGED_BASE && fable == USER_PAGED_BASE + 0x400000 &&
                       (odd & 0x3FFFFF) == 0x10000 && odd > USER_PAGED_BASE && (top & 0x3FFFFF) == 0x230000;
    std::printf("  reservation 4 MiB offset   %s\n", va_ok ? "ok" : "FAIL");
    if (!va_ok) ++failures;
    return failures ? 1 : 0;
}
