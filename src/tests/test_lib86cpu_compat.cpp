// Tests for the lib86cpu-compatible interface, following the way nxbx
// drives lib86cpu: cpu_new, RAM/alias/I/O regions, regs_t + cpu_sync_state,
// cpu_run_until with timeouts, and the interrupt line + vector callback.

#include "lib86cpu.hpp"

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("  %-56s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

std::atomic<int> g_log_lines{0};
void logger(log_level, const unsigned, const char*, ...) { ++g_log_lines; }

constexpr uint32_t RAM  = 64u << 20;
constexpr uint32_t CODE = 0x1000;
constexpr uint32_t IDT  = 0x3000;

struct Board {
    cpu_t*  cpu = nullptr;
    uint8_t port40[4] = { 0x11, 0x22, 0x33, 0x44 };
    uint32_t mmio_last_write = 0;
    uint32_t exit_port_value = 0;
};

uint8_t port40_read8(addr_t addr, void* opaque) {
    return static_cast<Board*>(opaque)->port40[addr - 0x40];
}
uint8_t port40_read8_v2(addr_t, void*) { return 0x5A; }
void port40_write8(addr_t addr, const uint8_t v, void* opaque) {
    static_cast<Board*>(opaque)->port40[addr - 0x40] = v;
}
uint32_t mmio_read32(addr_t addr, void*) { return 0xC0DE0000u | (addr & 0xFFFF); }
void mmio_write32(addr_t, const uint32_t v, void* opaque) {
    static_cast<Board*>(opaque)->mmio_last_write = v;
}
// Port 0x99: the ISR reports its interrupt count here; the board lowers the
// line and ends the run.
void exit_port_write8(addr_t, const uint8_t v, void* opaque) {
    auto* b = static_cast<Board*>(opaque);
    b->exit_port_value = v;
    cpu_lower_hw_int_line(b->cpu);
    cpu_exit(b->cpu);
}
uint16_t int_vector(void*) { return 0x40; }

void load(cpu_t* cpu, uint32_t pa, const std::vector<uint8_t>& bytes) {
    mem_write_block_phys(cpu, pa, bytes.size(), bytes.data());
}

void start_at(cpu_t* cpu, uint32_t eip) {
    regs_t* r = get_regs_ptr(cpu);
    r->eip = eip;
    r->esp = 0x8000;
    r->eflags = 0x2;
    cpu_sync_state(cpu);
}

// Hooks take no arguments (as in lib86cpu): they reach the cpu through a global.
cpu_t* g_cpu = nullptr;
uint32_t read32(uint32_t va) {
    uint32_t v = 0;
    mem_read_block_virt(g_cpu, va, 4, reinterpret_cast<uint8_t*>(&v));
    return v;
}
// Replaces "int fn(int x)" (stdcall, RET 4) with x * 2.
void hook_double() {
    regs_t* r = get_regs_ptr(g_cpu);
    const uint32_t ret = read32(r->esp), arg = read32(r->esp + 4);
    r->eax = arg * 2;
    r->eip = ret;
    r->esp += 8;
}
// Runs the original function, then adds 1000 to its result.
void hook_wrap() {
    regs_t* r = get_regs_ptr(g_cpu);
    trampoline_call(g_cpu, read32(r->esp));
    r->eax += 1000;
}

uint64_t ms_since(std::chrono::steady_clock::time_point t) {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t).count());
}

} // namespace

int main() {
    register_log_func(logger);

    std::printf("setup\n");
    cpu_t* bad = nullptr;
    check(cpu_new(1000, bad) == lc86_status::invalid_parameter && !bad,
          "cpu_new rejects a RAM size that is not a 64 KB multiple");

    Board board;
    check(LC86_SUCCESS(cpu_new(RAM, board.cpu, { int_vector, nullptr }, 64 * 1024)), "cpu_new");
    cpu_t* cpu = board.cpu;
    check(LC86_SUCCESS(cpu_set_flags(cpu, CPU_INTEL_SYNTAX)), "cpu_set_flags");
    check(LC86_SUCCESS(mem_init_region_ram(cpu, 0, RAM)), "mem_init_region_ram");
    check(LC86_SUCCESS(mem_init_region_alias(cpu, 0x80000000, 0, RAM)), "Xbox contiguous-memory alias");
    check(mem_init_region_alias(cpu, 0x1000, 0, 0x1000) == lc86_status::not_supported &&
          !get_last_error().empty(), "alias inside RAM: not_supported + last error");
    check(LC86_SUCCESS(mem_init_region_alias(cpu, 0x12340000, 0x5000, 0x1000)),
          "general alias (0x12340000 -> RAM 0x5000)");
    uint8_t rom_image[0x1000];
    std::memset(rom_image, 0x90, sizeof rom_image);          // NOPs
    const uint8_t rom_code[] = { 0xB8, 0x0D, 0xF0, 0xAD, 0x0B,   // mov eax, 0x0BADF00D
                                 0xA3, 0x00, 0xF0, 0xFF, 0xFF,   // mov [0xFFFFF000], eax (ignored)
                                 0xFA, 0xF4 };                   // cli ; hlt
    std::memcpy(rom_image, rom_code, sizeof rom_code);
    check(LC86_SUCCESS(mem_init_region_rom(cpu, 0xFFFFF000, sizeof rom_image, rom_image)), "ROM region");

    io_handlers_t port_h{};
    port_h.fnr8 = port40_read8;
    port_h.fnw8 = port40_write8;
    check(LC86_SUCCESS(mem_init_region_io(cpu, 0x40, 4, true, port_h, &board)), "port region (8-bit handlers only)");
    io_handlers_t mmio_h{};
    mmio_h.fnr32 = mmio_read32;
    mmio_h.fnw32 = mmio_write32;
    check(LC86_SUCCESS(mem_init_region_io(cpu, 0xFE000000, 0x1000, false, mmio_h, &board)), "MMIO region");
    io_handlers_t exit_h{};
    exit_h.fnw8 = exit_port_write8;
    check(LC86_SUCCESS(mem_init_region_io(cpu, 0x99, 1, true, exit_h, &board)), "exit port");
    // 256 ports in one region (more than the old per-port table held)
    check(LC86_SUCCESS(mem_init_region_io(cpu, 0x8000, 0x100, true, port_h, &board)), "256-port region");

    std::printf("registers, memory and I/O\n");
    load(cpu, CODE, {
        0x66, 0xE5, 0x40,                    // in ax, 0x40        (16-bit from 8-bit handlers)
        0x89, 0xC3,                          // mov ebx, eax
        0xA1, 0x34, 0x02, 0x00, 0xFE,        // mov eax, [0xFE000234]
        0x89, 0xC1,                          // mov ecx, eax
        0xC7, 0x05, 0x00, 0x00, 0x00, 0xFE,  // mov dword [0xFE000000], 0x600DF00D
              0x0D, 0xF0, 0x0D, 0x60,
        0xFA, 0xF4,                          // cli ; hlt
    });
    start_at(cpu, CODE);
    auto t0 = std::chrono::steady_clock::now();
    lc86_status st = cpu_run_until(cpu, 30'000);  // 30 ms
    regs_t* r = get_regs_ptr(cpu);
    check(st == lc86_status::timeout, "halted with IF clear: cpu_run_until times out");
    check(ms_since(t0) >= 25 && ms_since(t0) < 1000, "...after about the requested time");
    check((r->ebx & 0xFFFF) == 0x2211, "IN AX composed from 8-bit handlers");
    check(r->ecx == 0xC0DE0234u, "MMIO read through fnr32");
    check(board.mmio_last_write == 0x600DF00Du, "MMIO write through fnw32");
    check(r->eip == CODE + 0x18, "regs_t updated when cpu_run_until returns");

    io_handlers_t port_v2{};
    port_v2.fnr8 = port40_read8_v2;
    check(LC86_SUCCESS(mem_init_region_io(cpu, 0x41, 0, true, port_v2, &board, true, 1)) &&
          LC86_SUCCESS(mem_init_region_io(cpu, 0, 0, true, {}, cpu, true, 3)), "update a region's handlers");
    uint8_t v = 0;
    io_read_8(cpu, 0x40, v);
    check(v == 0x5A, "updated handler is used");

    uint32_t word = 0x89ABCDEF, back = 0;
    check(LC86_SUCCESS(mem_write_block_virt(cpu, 0x5000, 4, &word)) &&
          LC86_SUCCESS(mem_read_block_virt(cpu, 0x5000, 4, reinterpret_cast<uint8_t*>(&back))) &&
          back == word, "mem_write/read_block_virt");
    check(LC86_SUCCESS(mem_fill_block_phys(cpu, 0x6000, 16, 0x77)) && get_ram_ptr(cpu)[0x600F] == 0x77,
          "mem_fill_block_phys");

    std::printf("timeouts\n");
    load(cpu, CODE, { 0x40, 0xEB, 0xFD });  // l: inc eax ; jmp l
    start_at(cpu, CODE);
    get_regs_ptr(cpu)->eax = 0;
    cpu_sync_state(cpu);
    t0 = std::chrono::steady_clock::now();
    st = cpu_run_until(cpu, 20'000);
    check(st == lc86_status::timeout && ms_since(t0) < 1000, "endless loop: timeout after ~20 ms");
    check(get_regs_ptr(cpu)->eax > 1000, "...and the loop really ran");

    std::printf("interrupts\n");
    // IDT entry 0x40 -> ISR at CODE + 0x40 (32-bit interrupt gate)
    const uint32_t isr = CODE + 0x40;
    std::vector<uint8_t> gate = { uint8_t(isr), uint8_t(isr >> 8), 0x08, 0x00, 0x00, 0x8E,
                                  uint8_t(isr >> 16), uint8_t(isr >> 24) };
    load(cpu, IDT + 0x40 * 8, gate);
    std::vector<uint8_t> main_code = {
        0xFB,              // sti
        0xF4,              // l: hlt
        0xEB, 0xFD,        // jmp l
    };
    main_code.resize(0x40, 0x90);
    std::vector<uint8_t> isr_code = {
        0xFF, 0x05, 0x00, 0x70, 0x00, 0x00,  // inc dword [0x7000]
        0xA0, 0x00, 0x70, 0x00, 0x00,        // mov al, [0x7000]
        0xE6, 0x99,                          // out 0x99, al   (lowers the line, cpu_exit)
        0xCF,                                // iretd
    };
    main_code.insert(main_code.end(), isr_code.begin(), isr_code.end());
    load(cpu, CODE, main_code);
    r = get_regs_ptr(cpu);
    r->idtr_hidden.base  = IDT;
    r->idtr_hidden.limit = 256 * 8 - 1;
    start_at(cpu, CODE);
    std::thread timer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        cpu_raise_hw_int_line(cpu);
    });
    t0 = std::chrono::steady_clock::now();
    st = cpu_run_until(cpu, 2'000'000);  // 2 s; the ISR's cpu_exit ends it early
    timer.join();
    check(st == lc86_status::success, "cpu_exit from an I/O handler: success");
    check(board.exit_port_value == 1, "HLT woken by the raised line; ISR ran once");
    check(ms_since(t0) < 1000, "...without waiting for the timeout");

    st = cpu_run_until(cpu, 20'000);
    check(st == lc86_status::timeout, "next run is not ended by the old cpu_exit");

    std::printf("aliases, ROM, regions and snapshots\n");
    // Alias: guest writes through 0x12340010 land in RAM 0x5010 and back.
    load(cpu, CODE, {
        0xC7, 0x05, 0x10, 0x00, 0x34, 0x12, 0x44, 0x33, 0x22, 0x11,  // mov dword [0x12340010], 0x11223344
        0xA1, 0x10, 0x50, 0x00, 0x00,                                // mov eax, [0x5010]
        0xFA, 0xF4,                                                  // cli ; hlt
    });
    start_at(cpu, CODE);
    cpu_run_until(cpu, 20'000);
    check(get_regs_ptr(cpu)->eax == 0x11223344u, "write through an alias reaches RAM");

    // ROM: execute from it; the write to it is ignored.
    start_at(cpu, 0xFFFFF000);
    cpu_run_until(cpu, 20'000);
    uint32_t rom_word = 0;
    mem_read_block_phys(cpu, 0xFFFFF000, 4, reinterpret_cast<uint8_t*>(&rom_word));
    check(get_regs_ptr(cpu)->eax == 0x0BADF00Du, "code runs from ROM");
    check(rom_word == 0xADF00DB8u, "guest writes to ROM are ignored");

    // Destroy: the port region at 0x40 goes away (reads float the bus).
    check(LC86_SUCCESS(mem_destroy_region(cpu, 0x40, 4, true)), "mem_destroy_region");
    io_read_8(cpu, 0x40, v);
    check(v == 0xFF, "destroyed port region no longer answers");

    // Snapshot: run, take a snapshot, change things, restore, compare.
    load(cpu, CODE, { 0x40, 0xFA, 0xF4 });  // inc eax ; cli ; hlt
    start_at(cpu, CODE);
    get_regs_ptr(cpu)->eax = 41;
    cpu_sync_state(cpu);
    cpu_run_until(cpu, 20'000);             // eax = 42, halted
    cpu_save_state_t snap_cpu{};
    ram_save_state_t snap_ram{};
    check(LC86_SUCCESS(cpu_take_snapshot(cpu, &snap_cpu, &snap_ram)) &&
          snap_cpu.regs.eax == 42 && snap_ram.ram.size() == RAM, "cpu_take_snapshot");
    get_ram_ptr(cpu)[0x6000] = 0x12;
    load(cpu, CODE, { 0xEB, 0xFE });        // overwrite the code: jmp $
    start_at(cpu, CODE);
    get_regs_ptr(cpu)->eax = 7;
    cpu_sync_state(cpu);
    cpu_run_until(cpu, 5'000);
    check(LC86_SUCCESS(cpu_restore_snapshot(cpu, &snap_cpu, &snap_ram, { int_vector, nullptr })),
          "cpu_restore_snapshot");
    check(get_regs_ptr(cpu)->eax == 42 && get_ram_ptr(cpu)[0x6000] == 0x77,
          "registers and RAM restored");
    std::vector<uint8_t> restored_code(3);
    mem_read_block_phys(cpu, CODE, 3, restored_code.data());
    check(restored_code[0] == 0x40, "restored code replaces the newer code");
    start_at(cpu, CODE);                     // re-run the restored code
    get_regs_ptr(cpu)->eax = 1;
    cpu_sync_state(cpu);
    cpu_run_until(cpu, 20'000);
    check(get_regs_ptr(cpu)->eax == 2, "restored code is retranslated, not the stale jmp $");

    std::printf("FPU/SSE registers\n");
    const uint32_t f25 = 0x40200000;  // 2.5f
    const uint32_t xmm_in[4] = { 0x11111111, 0x22222222, 0x33333333, 0x44444444 };
    mem_write_block_phys(cpu, 0x7100, 4, &f25);
    mem_write_block_phys(cpu, 0x7200, 16, xmm_in);
    load(cpu, CODE, {
        0xDB, 0xE3,                          // fninit
        0xD9, 0x05, 0x00, 0x71, 0x00, 0x00,  // fld dword [0x7100]
        0x0F, 0x10, 0x0D, 0x00, 0x72, 0x00, 0x00,  // movups xmm1, [0x7200]
        0xFA, 0xF4,                          // cli ; hlt
    });
    start_at(cpu, CODE);
    cpu_run_until(cpu, 20'000);
    r = get_regs_ptr(cpu);
    check(((r->fstatus >> 11) & 7) == 7 && r->fr[7].high == 0x4000 &&
          r->fr[7].low == 0xA000000000000000ull, "regs_t: ST0 = R7 = 2.5 after FLD");
    check(r->ftags[7] == 0 && r->ftags[0] == 3 && r->ftags[6] == 3, "regs_t: tags (R7 valid, others empty)");
    check(r->fctrl == 0x037F && r->mxcsr == 0x1F80, "regs_t: control words");
    check(r->xmm[1].low == 0x2222222211111111ull && r->xmm[1].high == 0x4444444433333333ull,
          "regs_t: XMM1");
    r->fr[7].high = 0x4001; r->fr[7].low = 0x8000000000000000ull;   // 4.0
    r->xmm[2].low = 0x0123456789ABCDEFull; r->xmm[2].high = 0xFEDCBA9876543210ull;
    load(cpu, CODE, {
        0xD9, 0x1D, 0x04, 0x71, 0x00, 0x00,  // fstp dword [0x7104]
        0x0F, 0x11, 0x15, 0x10, 0x72, 0x00, 0x00,  // movups [0x7210], xmm2
        0xFA, 0xF4,
    });
    r->eip = CODE; r->eflags = 0x2;
    cpu_sync_state(cpu);
    cpu_run_until(cpu, 20'000);
    uint32_t f_out = 0; uint64_t x_out[2] = {};
    mem_read_block_phys(cpu, 0x7104, 4, reinterpret_cast<uint8_t*>(&f_out));
    mem_read_block_phys(cpu, 0x7210, 16, reinterpret_cast<uint8_t*>(x_out));
    check(f_out == 0x40800000u, "regs_t -> CPU: ST0 written back (4.0)");
    check(x_out[0] == 0x0123456789ABCDEFull && x_out[1] == 0xFEDCBA9876543210ull,
          "regs_t -> CPU: XMM2 written back");

    std::printf("hooks\n");
    g_cpu = cpu;
    std::vector<uint8_t> hook_main = {
        0x6A, 0x05,                          // push 5
        0xE8, 0x39, 0x00, 0x00, 0x00,        // call CODE + 0x40
        0x89, 0xC3,                          // mov ebx, eax
        0xFA, 0xF4,                          // cli ; hlt
    };
    hook_main.resize(0x40, 0x90);
    const std::vector<uint8_t> fn = {
        0x8B, 0x44, 0x24, 0x04,              // mov eax, [esp + 4]
        0x83, 0xC0, 0x64,                    // add eax, 100
        0xC2, 0x04, 0x00,                    // ret 4
    };
    hook_main.insert(hook_main.end(), fn.begin(), fn.end());
    load(cpu, CODE, hook_main);
    auto run_main = [&] {
        start_at(cpu, CODE);
        cpu_run_until(cpu, 20'000);
        return get_regs_ptr(cpu)->ebx;
    };
    check(run_main() == 105, "unhooked: the guest function runs");
    check(LC86_SUCCESS(hook_add(cpu, CODE + 0x40, hook_double)), "hook_add");
    uint32_t got = run_main();
    check(got == 10 && get_regs_ptr(cpu)->esp == 0x8000, "the hook replaces the function");
    check(LC86_SUCCESS(hook_add(cpu, CODE + 0x40, hook_wrap)), "hook_add replaces a hook");
    got = run_main();
    check(got == 1105 && get_regs_ptr(cpu)->esp == 0x8000, "trampoline_call runs the original");
    check(LC86_SUCCESS(hook_remove(cpu, CODE + 0x40)) &&
          hook_remove(cpu, CODE + 0x40) == lc86_status::not_found, "hook_remove");
    check(run_main() == 105, "removed: the guest function runs again");

    std::printf("cross-thread code writes\n");
    // The guest spins until the immediate changes; a host thread patches it
    // through the memory API while the CPU runs the translated loop.  The
    // write lands at different points (before the loop is translated,
    // while it runs); HLT then ends the run, and the generous timeout only
    // bounds a failure, so a slow or loaded host does not fail the test.
    check(LC86_SUCCESS(cpu_set_flags(cpu, CPU_ABORT_ON_HLT)), "cpu_set_flags(CPU_ABORT_ON_HLT)");
    bool all_ok = true;
    for (int delay_ms : { 0, 1, 5, 20 }) {
        load(cpu, CODE, {
            0xB8, 0x34, 0x12, 0x00, 0x00,        // l: mov eax, 0x1234
            0x3D, 0x78, 0x56, 0x00, 0x00,        //    cmp eax, 0x5678
            0x75, 0xF4,                          //    jne l
            0xFA, 0xF4,                          //    cli ; hlt
        });
        start_at(cpu, CODE);
        std::thread patcher([cpu, delay_ms] {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            const uint32_t imm = 0x5678;
            mem_write_block_phys(cpu, CODE + 1, 4, &imm);
        });
        const auto t0 = std::chrono::steady_clock::now();
        const lc86_status st = cpu_run_until(cpu, 10'000'000);
        patcher.join();
        const regs_t* r = get_regs_ptr(cpu);
        if (st != lc86_status::success || r->eax != 0x5678 || r->eip != CODE + 14) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0).count();
            std::printf("    patch after %d ms: eax=0x%X eip=0x%X status=%d after %lld ms\n", delay_ms,
                        r->eax, r->eip, int(st), (long long)ms);
            all_ok = false;
        }
    }
    check(all_ok, "a write from another thread retranslates the running loop");
    cpu_set_flags(cpu, 0);

    check(g_log_lines > 0, "register_log_func receives the core's messages");
    cpu_free(cpu);

    std::printf("%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
