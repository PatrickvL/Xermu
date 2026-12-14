// test_hle_kernel_image.cpp — the HLE kernel image (src/systems/microsoft/xbox/hle/
// kernel_image.hpp): guest code finds a PE image at 0x80010000 whose export
// directory leads to the kernel data, kernel patches are reported once per
// function and take effect, stores to the data exports stay silent, and the
// HLE heap never hands out the image's RAM or the frames under its
// contiguous view.  Both memory modes.
#include "systems/microsoft/xbox/xbox.hpp"
#include "systems/microsoft/xbox/hle/kernel_image.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace xbe;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static std::vector<std::string> g_warnings;
static void on_log(xlog::Level level, const char* line, void*) {
    if (level <= xlog::Level::warning) g_warnings.emplace_back(line);
}

static void emit32(std::vector<uint8_t>& c, uint32_t v) {
    for (int i = 0; i < 4; ++i) c.push_back(uint8_t(v >> (8 * i)));
}

static void test_image(MemoryMode mode) {
    auto exec = make_test_executor();
    exec->set_machine_options(true);
    exec->unpaged_aliases = true;
    exec->memory_mode = mode;
    const uint32_t pa = kernel_image_pa(exec->ram_size);
    CHECK(exec->set_unpaged_overlay(KIMAGE_VA, KIMAGE_SIZE, pa));
    if (!exec->init()) { CHECK(!"init"); return; }
    install_hle_kernel(exec->ram, exec->ram_size, pa, 0x20000);
    write_kernel_image(exec->ram);
    watch_kernel_image(*exec);

    // The host's PE parser finds the exports.
    for (uint32_t ord : { 1u, 156u, 324u, 378u })
        CHECK(pe::resolve_export_by_ordinal(exec->ram + pa, 0, ord) + KIMAGE_VA == kernel_export_addr(ord));
    CHECK(hle_stub_addr(1) == KIMAGE_VA + KIMAGE_OFF_TEXT + HLE_STUB_SIZE);
    CHECK(kernel_export_addr(ORD_XboxKrnlVersion) - KIMAGE_VA - KIMAGE_OFF_DATA < KDATA_SIZE);

    const uint32_t patch_va = hle_stub_addr(5) + 1;  // MOV EAX's immediate
    const uint32_t tick_va  = kernel_export_addr(ORD_KeTickCount);
    std::vector<uint8_t> c;
    c.insert(c.end(), { 0xA1 });             emit32(c, KIMAGE_VA);           // mov eax, [0x80010000]
    c.insert(c.end(), { 0x8B, 0x35 });       emit32(c, KIMAGE_VA + 0xF8);    // mov esi, [export dir RVA]
    c.insert(c.end(), { 0x81, 0xC6 });       emit32(c, KIMAGE_VA);           // add esi, image base
    c.insert(c.end(), { 0x8B, 0x7E, 0x1C });                                 // mov edi, [esi+AddressOfFunctions]
    c.insert(c.end(), { 0x81, 0xC7 });       emit32(c, KIMAGE_VA);           // add edi, image base
    c.insert(c.end(), { 0x8B, 0x97 });       emit32(c, (ORD_XboxKrnlVersion - 1) * 4);  // mov edx, [edi+...]
    c.insert(c.end(), { 0x81, 0xC2 });       emit32(c, KIMAGE_VA);           // add edx, image base
    c.insert(c.end(), { 0x0F, 0xB7, 0x4A, 0x04 });                           // movzx ecx, word [edx+4]
    c.insert(c.end(), { 0xC6, 0x05 });       emit32(c, patch_va); c.push_back(0x99);   // mov byte [stub 5], 0x99
    c.insert(c.end(), { 0xC6, 0x05 });       emit32(c, patch_va + 1); c.push_back(0x77); // same function again
    c.insert(c.end(), { 0xC7, 0x05 });       emit32(c, tick_va); emit32(c, 7);          // mov dword [KeTickCount], 7
    c.push_back(0xF4);                                                       // hlt
    exec->load_guest(0x1000, c.data(), c.size());
    exec->ctx.gp[GP_ESP] = 0x80000;

    g_warnings.clear();
    xlog::set_handler(on_log);
    exec->run(0x1000, 1000);
    xlog::set_handler(nullptr);

    CHECK((exec->ctx.gp[GP_EAX] & 0xFFFF) == pe::DOS_MAGIC);
    CHECK(exec->ctx.gp[GP_EDX] == kernel_export_addr(ORD_XboxKrnlVersion));
    CHECK(exec->ctx.gp[GP_ECX] == HLE_KERNEL_VERSION.build);
    CHECK(exec->ram[HLE_STUB_BASE + 5 * HLE_STUB_SIZE + 1] == 0x99);
    CHECK(exec->ram[HLE_STUB_BASE + 5 * HLE_STUB_SIZE + 2] == 0x77);
    uint32_t tick = 0;
    memcpy(&tick, exec->ram + KDATA_KeTickCount(), 4);
    CHECK(tick == 7);
    char want[96];
    snprintf(want, sizeof want, "[hle] kernel patch at 0x%08X (ordinal 5)", patch_va);
    CHECK(g_warnings.size() == 1 && g_warnings[0] == want);
    for (const std::string& w : g_warnings) printf("    %s\n", w.c_str());
    exec->destroy();
}

static void test_heap() {
    for (uint32_t ram : { 0x04000000u, 0x08000000u, 0x10000000u }) {
        for (uint32_t flags : { 0u, XbeHeap::XBE_INIT_LIMIT_64MB }) {
            XbeHeap heap;
            heap.reset(0x01000000u);
            heap.set_ram(ram, flags);
            const uint32_t pa = kernel_image_pa(ram);
            heap.reserve_top(pa);
            bool ok = true;
            for (bool contiguous : { true, false })
                for (uint32_t a; (a = heap.alloc(0x100000, 0x1000, contiguous)) != 0;)
                    if (a + 0x100000 > pa) ok = false;
            CHECK(ok);
        }
    }
    // The XBE image's physical pages are free memory for contiguous
    // allocations (returned as 0x80000000 + PA), but the contiguous view
    // shows the kernel image over KIMAGE_VA's frames: boot_hle keeps those
    // out (reserve_range), so no allocation is returned inside the image.
    XbeHeap heap;
    heap.reset(0x10000u);
    heap.set_ram(0x04000000u, 0);
    heap.image_pa_lo = 0x10000u;
    heap.image_pa_hi = 0x400000u;
    heap.reserve_top(kernel_image_pa(0x04000000u));
    heap.reserve_range(KIMAGE_VA - CONTIGUOUS_MEMORY_BASE, KIMAGE_SIZE);
    bool clear = true, low = false;
    for (uint32_t a; (a = heap.alloc(0xAAA8, 0x1000, true, 0xFFFFFFFFu, 0, true)) != 0;) {
        const uint32_t va = heap.contiguous_va(a, 0xAAA8);
        if (va < KIMAGE_VA + KIMAGE_SIZE && va + 0xAAA8 > KIMAGE_VA) clear = false;
        if (a < 0x30000u) low = true;   // the image's other pages are still used
    }
    CHECK(clear);
    CHECK(low);
}

int main() {
    test_image(MemoryMode::fastmem);
    test_image(MemoryMode::handlers);
    test_heap();
    printf("%s\n", g_failures ? "FAILED" : "ok");
    return g_failures ? 1 : 0;
}
