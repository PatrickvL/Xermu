// HLE page tables a title keeps itself (xbox/hle/hle_paging.hpp): with
// paging off, the guest reads CR3, edits its page directory and tables
// through the 0xF0000000 view of RAM and flushes; the paged user range
// follows, in both memory modes; a missing page goes to the page-fault
// handler the title put in the IDT it sees, and the access runs again; a
// store to a mapped code page is not a page fault; a string instruction's
// accesses take the #PF too.  And a reservation at an address that is not
// free fails instead of landing elsewhere.

#include "systems/microsoft/xbox/xbox.hpp"
#include "systems/microsoft/xbox/hle/hle_kernel.hpp"
#include "systems/microsoft/xbox/hle/hle_paging.hpp"
#include "test_executor.hpp"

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

// sub esp, 8; sidt [esp]; mov ebx, [esp+2]; add esp, 8
// gate 14 -> 0x4100 (the offset words only, as Fable does)
// mov eax, cr3; or eax, 0xF0000000
// mov dword [eax+0x410], 0x33003         PDE 0x104 (0x41000000): table at 0x33000, empty
// mov ebx, cr3; mov cr3, ebx
// mov ecx, [0x41000010]                  #PF: the handler maps it, the load runs again
// mov dword [0x41001010], 0x13572468     #PF: the store runs again
// mov edx, [0x61010]; hlt
const uint8_t fault_in[] = {
    0x83, 0xEC, 0x08, 0x0F, 0x01, 0x0C, 0x24, 0x8B, 0x5C, 0x24, 0x02, 0x83, 0xC4, 0x08, 0xB8, 0x00,
    0x41, 0x00, 0x00, 0x66, 0x89, 0x43, 0x70, 0xC1, 0xE8, 0x10, 0x66, 0x89, 0x43, 0x76, 0x0F, 0x20,
    0xD8, 0x0D, 0x00, 0x00, 0x00, 0xF0, 0xC7, 0x80, 0x10, 0x04, 0x00, 0x00, 0x03, 0x30, 0x03, 0x00,
    0x0F, 0x20, 0xDB, 0x0F, 0x22, 0xDB, 0x8B, 0x0D, 0x10, 0x00, 0x00, 0x41, 0xC7, 0x05, 0x10, 0x10,
    0x00, 0x41, 0x68, 0x24, 0x57, 0x13, 0x8B, 0x15, 0x10, 0x10, 0x06, 0x00, 0xF4,
};
// The handler at 0x4100: PTE for CR2 (0x41000000 + n pages -> RAM 0x60000
// + n pages) through 0xF0033000, INVLPG, count in [0x5000], drop the error
// code, IRETD.
const uint8_t fault_handler[] = {
    0x50, 0x0F, 0x20, 0xD0, 0xC1, 0xE8, 0x0C, 0x25, 0xFF, 0x03, 0x00, 0x00, 0x8D, 0x04, 0x85, 0x00,
    0x30, 0x03, 0xF0, 0x53, 0x0F, 0x20, 0xD3, 0x81, 0xE3, 0x00, 0xF0, 0xFF, 0xFF, 0x81, 0xEB, 0x00,
    0x00, 0x00, 0x41, 0x81, 0xC3, 0x03, 0x00, 0x06, 0x00, 0x89, 0x18, 0x5B, 0x0F, 0x20, 0xD0, 0x0F,
    0x01, 0x38, 0xFF, 0x05, 0x00, 0x50, 0x00, 0x00, 0x58, 0x83, 0xC4, 0x04, 0xCF,
};

// mov dword [0x41001014], 0x11; mov edx, [0x61014]; hlt
const uint8_t smc_store[] = {
    0xC7, 0x05, 0x14, 0x10, 0x00, 0x41, 0x11, 0x00, 0x00, 0x00, 0x8B, 0x15, 0x14, 0x10, 0x06, 0x00, 0xF4,
};

// mov esi, 0x5100; mov edi, 0x41002010; mov ecx, 2; rep movsd
// mov edx, [0x62014]; hlt                 #PF from the string helper: the copy runs on
const uint8_t rep_copy[] = {
    0xBE, 0x00, 0x51, 0x00, 0x00, 0xBF, 0x10, 0x20, 0x00, 0x41, 0xB9, 0x02, 0x00, 0x00, 0x00, 0xF3,
    0xA5, 0x8B, 0x15, 0x14, 0x20, 0x06, 0x00, 0xF4,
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
        auto exec = make_test_executor();
        MmioMap mmio;
        exec->set_machine_options(true);
        exec->unpaged_aliases = true;
        exec->memory_mode = mode;
        if (!exec->init(&mmio)) { std::printf("init failed\n"); return 1; }
        mmio.add(USER_PAGED_BASE, USER_PAGED_SIZE, Executor::user_region_read, Executor::user_region_write, exec.get());
        xbe::HlePaging paging;
        uint32_t next_page = PD;   // the directory, then the IDT
        paging.alloc_page = [](void* u) { uint32_t& n = *static_cast<uint32_t*>(u); n += 0x4000; return n - 0x4000; };
        paging.alloc_user = &next_page;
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

        // A title's own page-fault handler in gate 14 of the IDT SIDT shows:
        // a missing page's load and store fault there and run again.
        const uint32_t marker2 = 0x2468ACE0u;
        memcpy(exec->phys + 0x60010, &marker2, 4);
        exec->load_guest(0x4000, fault_in, sizeof fault_in);
        exec->load_guest(0x4100, fault_handler, sizeof fault_handler);
        exec->run(0x4000, 1000);
        check(exec->hle_idt_base == CONTIGUOUS_MEMORY_BASE + PD + 0x4000 && exec->ctx.idtr_base == exec->hle_idt_base && exec->ctx.gp[GP_ECX] == marker2 &&
              exec->ctx.gp[GP_EDX] == 0x13572468u && rd32(*exec, 0x5000) == 2 && exec->ctx.cr2 == 0x41001010u,
              "title #PF handler", mode);

        // A store to a mapped page whose RAM holds code (write-protected for
        // self-modifying code) goes to the code-page path, not to the title.
        exec->protect_code_page(0x61000);
        exec->load_guest(0x6000, smc_store, sizeof smc_store);
        exec->run(0x6000, 1000);
        check(exec->ctx.gp[GP_EDX] == 0x11u && rd32(*exec, 0x5000) == 2,
              "store to a code page", mode);

        // REP MOVS (a C helper's accesses) into a missing page takes the
        // title's #PF too, and the copy goes on after it.
        const uint32_t src[2] = { 0x11111111u, 0x22222222u };
        memcpy(exec->phys + 0x5100, src, sizeof src);
        exec->load_guest(0x7000, rep_copy, sizeof rep_copy);
        exec->run(0x7000, 1000);
        check(exec->ctx.gp[GP_EDX] == 0x22222222u && rd32(*exec, 0x5000) == 3 && exec->ctx.cr2 == 0x41002010u,
              "REP MOVS #PF", mode);

        // A kernel call's buffer on a missing page: the #PF is raised at the
        // call's stub (EIP - 7, as after its INT 20h), and the call runs
        // again after the handler (a HLT here) with the page mapped.
        const uint8_t hlt = 0xF4;
        exec->load_guest(0x8000, &hlt, 1);
        exec->ctx.eip = 0x8007;
        const bool raised = xbe::hle_fault_in(*exec, 0x41003010, 0x20, true);
        exec->run(exec->ctx.eip, 1000);
        check(raised && exec->ctx.cr2 == 0x41003010u && exec->user_page_mapped(0x41003000u) &&
              exec->ctx.eip == 0x8001 && !xbe::hle_fault_in(*exec, 0x41003010, 0x20, true), "kernel call fault-in", mode);
        exec->destroy();
    }

    // A contiguous claim whose topmost window holds a paged run that cannot
    // move (a page of it locked) is found below the run, as the kernel
    // searches on below a locked page.
    {
        auto heap = std::make_unique<xbe::XbeHeap>();
        heap->reset(0x00100000u);
        heap->set_ram(0x04000000u, 0);
        xbe::PhysPages& pg = heap->pages;
        const uint32_t a = pg.take_run(16, 1, xbe::PhysPages::SYS, xbe::PhysPages::SYSTEM, 0);
        const uint32_t b = pg.take_run(32, 1, xbe::PhysPages::SYS, xbe::PhysPages::SYSTEM, 0);
        for (uint32_t p = a; p < a + 16; ++p) pg.make_free(p, true, false);
        heap->lock_page((b + 5) << 12, false);
        const uint32_t got = heap->alloc(0x2000, 0x1000, false, (b + 32) << 12);
        const bool below = got >= (a << 12) && got + 0x2000 <= (b << 12);
        std::printf("  contiguous claim below a locked run %s\n", below ? "ok" : "FAIL");
        if (!below) ++failures;
    }

    // A reservation goes where it is asked for when that is free (rounded
    // down to 64 KB), nowhere otherwise; without an address, bottom-up or
    // top-down at 64 KB.
    xbe::XbeHeap heap;
    const uint32_t first = heap.vm_va_alloc(0x10000, 0, false);
    const uint32_t at = heap.vm_va_alloc(0x20000, USER_PAGED_BASE + 0x412345, false);
    const uint32_t taken = heap.vm_va_alloc(0x10000, USER_PAGED_BASE + 0x420000, false);
    const uint32_t low = heap.vm_va_alloc(0x10000, 0x800000, false);
    const uint32_t top = heap.vm_va_alloc(0x18000, 0, true);
    const bool va_ok = first == USER_PAGED_BASE && at == USER_PAGED_BASE + 0x410000 && !taken && !low &&
                       top == ((USER_PAGED_BASE + USER_PAGED_SIZE - 0x18000) & ~0xFFFFu);
    std::printf("  reservation at an address %s\n", va_ok ? "ok" : "FAIL");
    if (!va_ok) ++failures;
    return failures ? 1 : 0;
}
