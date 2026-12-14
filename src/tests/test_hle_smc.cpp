// test_hle_smc.cpp — guest code rewritten by HLE kernel calls and devices,
// which write guest RAM through host pointers (Executor::phys) rather than
// guest stores: an overlay read over code that was translated must be
// translated again.
//
// The guest loops until its immediate reads 0x5678, calling out to a hooked
// address each round; the first time, the hook rewrites the loop:
//   - HLE NtReadFile of an 8 KB overlay (fread writes the buffer with
//     read(2), which gets EFAULT on a write-protected page instead of
//     faulting);
//   - a device thread storing through phys (DMA).
// In fastmem and handlers mode, and with an identity remap (Xbox HLE: the
// XBE image), where phys is a host mapping of its own.
#include "systems/microsoft/xbox/xbox.hpp"
#include "systems/microsoft/xbox/hle/hle_kernel.hpp"
#include "test_executor.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace fsys = std::filesystem;
using namespace xbe;

static int g_failures = 0;
static void check(bool ok, const char* what) {
    std::printf("  %-60s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

constexpr uint32_t CODE = 0x00010000u;     // the loop (inside the remapped image)
constexpr uint32_t HOOK = CODE + 0x3000;   // called each round
constexpr uint32_t STACK = 0x00080000u, SCRATCH = 0x00090000u, FS_BASE = 0x00070000u;
constexpr uint32_t REMAP_RAM = 0x01000000u;
constexpr uint32_t OVERLAY_SIZE = 0x2000;  // two pages, larger than stdio's buffer

// l: mov eax, imm ; cmp eax, 0x5678 ; je done ; jmp HOOK ; done: hlt
static std::vector<uint8_t> loop_code(uint32_t imm) {
    std::vector<uint8_t> c = { 0xB8, 0, 0, 0, 0, 0x3D, 0x78, 0x56, 0x00, 0x00, 0x74, 0x05, 0xE9, 0, 0, 0, 0, 0xF4 };
    memcpy(&c[1], &imm, 4);
    const int32_t rel = int32_t(HOOK - (CODE + 17));
    memcpy(&c[13], &rel, 4);
    return c;
}

enum class Writer { nt_read_file, device_thread };

struct Rig {
    std::unique_ptr<Executor> exec = make_test_executor();
    std::unique_ptr<XbeHeap> heap = std::make_unique<XbeHeap>();
    Writer writer = Writer::nt_read_file;
    uint32_t file = 0;    // NtCreateFile handle of the overlay
    int hooked = 0;
    uint32_t read_status = ~0u;

    uint32_t code_pa() const { return unpaged_alias(exec->ctx, CODE); }
    void wr32(uint32_t va, uint32_t v) { memcpy(gptr(*exec, va), &v, 4); }
    uint32_t rd32(uint32_t va) { uint32_t v; memcpy(&v, gptr(*exec, va), 4); return v; }

    // Kernel export `ordinal` with stdcall arguments; returns EAX.
    uint32_t call(uint32_t ordinal, std::initializer_list<uint32_t> args) {
        Executor& e = *exec;
        const uint32_t esp = e.ctx.gp[GP_ESP], eip = e.ctx.eip;
        wr32(STACK, 0x12345);
        uint32_t i = 0;
        for (uint32_t a : args) wr32(STACK + 4 + 4 * i++, a);
        e.ctx.gp[GP_ESP] = STACK;
        default_hle_handler(e, ordinal, heap.get());
        const uint32_t eax = e.ctx.gp[GP_EAX];
        e.ctx.gp[GP_ESP] = esp;
        e.ctx.eip = eip;
        return eax;
    }

    static void on_hook(Executor& e, uint32_t, void* user) {
        Rig& r = *static_cast<Rig*>(user);
        if (r.hooked++ == 0) {
            if (r.writer == Writer::nt_read_file) {
                const uint32_t iosb = SCRATCH + 0x10, off = SCRATCH + 0x20;
                r.wr32(off, 0); r.wr32(off + 4, 0);
                r.read_status = r.call(ORD_NtReadFile, { r.file, 0, 0, 0, iosb, CODE, OVERLAY_SIZE, off });
            } else {
                // A device model on its own thread, writing through phys.
                const uint32_t imm = 0x5678, pa = r.code_pa() + 1;
                std::thread dev([&] { memcpy(e.phys + pa, &imm, 4); });
                dev.join();
                r.read_status = 0;
            }
        }
        e.ctx.eip = CODE;
    }
};

static void run_case(MemoryMode mode, bool remap, Writer writer, const fsys::path& dvd) {
    Rig r;
    Executor& e = *r.exec;
    e.memory_mode = mode;
    e.set_machine_options(true);
    e.unpaged_aliases = true;
    if (remap && !e.set_identity_remap(CODE, 0x20000, REMAP_RAM)) { check(false, "set_identity_remap"); return; }
    if (!e.init()) { check(false, "init"); return; }
    e.ctx.fs_base = FS_BASE;
    e.ctx.gp[GP_ESP] = STACK - 0x100;
    r.heap->reset(0x00100000u);
    r.heap->set_ram(e.ram_size, 0);
    r.heap->fs.configure(dvd.string(), (dvd.parent_path() / "hdd").string());
    r.writer = writer;

    const std::vector<uint8_t> code = loop_code(0x1234);
    e.load_guest(r.code_pa(), code.data(), code.size());
    {   // the overlay: open it now (\Device\CdRom0\overlay.bin)
        const char* name = "\\Device\\CdRom0\\overlay.bin";
        const uint32_t len = uint32_t(strlen(name)), str = SCRATCH + 0x100, buf = SCRATCH + 0x120, oa = SCRATCH + 0x1A0;
        memcpy(gptr(e, buf), name, len);
        r.wr32(str, len | (len + 1) << 16); r.wr32(str + 4, buf);
        r.wr32(oa, 0); r.wr32(oa + 4, str); r.wr32(oa + 8, 0x40);
        const uint32_t st = r.call(ORD_NtCreateFile, { SCRATCH, 0x80000000u, oa, SCRATCH + 8, 0, 0, 1, 1, 0 });
        r.file = r.rd32(SCRATCH);
        if (st != 0) { check(false, "NtCreateFile"); return; }
    }
    e.add_hook(HOOK);
    e.on_hook = Rig::on_hook;
    e.hook_user = &r;
    const RunExit why = e.run(CODE, 1'000'000);

    char what[128];
    std::snprintf(what, sizeof what, "%s%s, %s: retranslated (status %08X, %d rounds)",
                  mode == MemoryMode::fastmem ? "fastmem" : "handlers", remap ? " + remap" : "",
                  writer == Writer::nt_read_file ? "NtReadFile overlay" : "device thread via phys",
                  r.read_status, r.hooked);
    check(why == RunExit::halted && r.read_status == 0 && r.hooked == 1 && e.ctx.gp[GP_EAX] == 0x5678, what);
    e.destroy();
}

int main() {
    const fsys::path root = fsys::temp_directory_path() /
        ("xermu_hle_smc_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fsys::create_directories(root / "dvd");
    {
        std::vector<uint8_t> overlay(OVERLAY_SIZE, 0x90);
        const std::vector<uint8_t> code = loop_code(0x5678);
        std::copy(code.begin(), code.end(), overlay.begin());
        std::ofstream(root / "dvd" / "overlay.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(overlay.data()), std::streamsize(overlay.size()));
    }
    for (Writer w : { Writer::nt_read_file, Writer::device_thread }) {
        run_case(MemoryMode::fastmem, false, w, root / "dvd");
        run_case(MemoryMode::handlers, false, w, root / "dvd");
        run_case(MemoryMode::fastmem, true, w, root / "dvd");
    }
    fsys::remove_all(root);
    std::printf("test_hle_smc: %s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
