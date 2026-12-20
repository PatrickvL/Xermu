// ---------------------------------------------------------------------------
// test_runner — loads flat 32-bit binaries and executes them through the JIT.
//
// Usage:  test_runner [--xbox] <test.bin> [load_pa_hex]
//         test_runner --bios <bios.bin> [--mcpx <mcpx.bin>]
//
// Convention:
//   Code is loaded at the specified PA (default 0x1000).
//   Stack is set up at 0x80000 with a sentinel return address.
//   I/O port 0xE9: debug console output  (OUT DX, AL  where DX=0xE9)
//   HLT stops execution.  EAX = 0 means PASS, non-zero = fail code.
//
//   --xbox: Use the Xbox physical address map with real device stubs
//           instead of the default catch-all stub MMIO.
//   --bios: LLE boot mode — load a BIOS image into flash, initialise Xbox
//           hardware, and start execution at the x86 reset vector (0xFFFFFFF0).
//   --mcpx: (optional with --bios) Load a 512-byte MCPX ROM dump.
// ---------------------------------------------------------------------------

#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/xkernel_boot.hpp"
#include "log.hpp"
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <algorithm>
#include <iterator>
#include "tools/temp_hdd.hpp"
#include "test_executor.hpp"

// ---------------------------------------------------------------------------
// Stub MMIO
// ---------------------------------------------------------------------------

// --press S:B[:N] (as xermu_capture's): button B of controller 1 held from
// scheduler step S for N steps (default 10), XBE mode, for headless triage
// of titles that wait for input.  Buttons: a b x y black white lt rt (the
// analog ones), up down left right start back.
struct ScriptedPress { int step, len, analog; uint16_t buttons; };
static std::vector<ScriptedPress> g_presses;
static bool parse_scripted_press(const char* v) {
    static const struct { const char* name; int analog; uint16_t buttons; } kButtons[] = {
        {"a", 0, 0}, {"b", 1, 0}, {"x", 2, 0}, {"y", 3, 0}, {"black", 4, 0}, {"white", 5, 0},
        {"lt", 6, 0}, {"rt", 7, 0},
        {"up", -1, device::usb::XPAD_DPAD_UP}, {"down", -1, device::usb::XPAD_DPAD_DOWN},
        {"left", -1, device::usb::XPAD_DPAD_LEFT}, {"right", -1, device::usb::XPAD_DPAD_RIGHT},
        {"start", -1, device::usb::XPAD_START}, {"back", -1, device::usb::XPAD_BACK},
    };
    const std::string s = v;
    const size_t c1 = s.find(':');
    if (c1 == std::string::npos) return false;
    const size_t c2 = s.find(':', c1 + 1);
    const std::string name = s.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1);
    ScriptedPress p{atoi(s.substr(0, c1).c_str()), c2 == std::string::npos ? 10 : atoi(s.substr(c2 + 1).c_str()), 0, 0};
    for (const auto& b : kButtons)
        if (name == b.name) { p.analog = b.analog; p.buttons = b.buttons; g_presses.push_back(p); return true; }
    return false;
}
static void apply_scripted_presses(device::usb::XboxPadInput& pad, int step) {
    if (g_presses.empty()) return;
    pad.buttons = 0;
    std::fill(std::begin(pad.analog), std::end(pad.analog), uint8_t(0));
    for (const auto& p : g_presses) {
        if (step < p.step || step >= p.step + p.len) continue;
        if (p.analog >= 0) pad.analog[p.analog] = 0xFF;
        else pad.buttons |= p.buttons;
    }
}

static uint32_t stub_mmio_read(uint32_t pa, unsigned, void*) {
    fprintf(stderr, "[mmio] unexpected read  PA=%08X\n", pa);
    return 0xDEAD'BEEFu;
}
static void stub_mmio_write(uint32_t pa, uint32_t v, unsigned, void*) {
    fprintf(stderr, "[mmio] unexpected write PA=%08X val=%08X\n", pa, v);
}

// ---------------------------------------------------------------------------
// Test MMIO device: 4 KB register file at GUEST_RAM_SIZE (0x08000000).
// Simple read/write backing store for non-patchable MMIO tests.
// ---------------------------------------------------------------------------
static constexpr uint32_t TEST_MMIO_BASE = GUEST_RAM_SIZE;
static constexpr uint32_t TEST_MMIO_SIZE = 4096;
static uint8_t test_mmio_regs[TEST_MMIO_SIZE];

static uint32_t test_mmio_read(uint32_t pa, unsigned sz, void*) {
    uint32_t off = pa - TEST_MMIO_BASE;
    if (off + sz > TEST_MMIO_SIZE) return 0xFFFFFFFFu;
    uint32_t v = 0;
    memcpy(&v, &test_mmio_regs[off], sz);
    return v;
}
static void test_mmio_write(uint32_t pa, uint32_t v, unsigned sz, void*) {
    uint32_t off = pa - TEST_MMIO_BASE;
    if (off + sz > TEST_MMIO_SIZE) return;
    memcpy(&test_mmio_regs[off], &v, sz);
}

// ---------------------------------------------------------------------------
// I/O port handlers
// ---------------------------------------------------------------------------

static void io_debug_write(uint16_t, uint32_t val, unsigned, void*) {
    putchar(val & 0xFF);
    fflush(stdout);
}

static void io_irq_trigger_write(uint16_t, uint32_t val, unsigned, void* user) {
    auto* pic = static_cast<systems::xbox::PicPair*>(user);
    if (val < 16) pic->raise_irq((int)val);
}

// --time in the XBE modes: run time, translations, and stores by host code
// (HLE, devices) into write-protected code pages.
// The guest time is the device time the run reached, and its ratio to the
// host time the emulated speed (1 = real time).
static void print_hle_stats(const Executor& exec, std::chrono::steady_clock::time_point t0,
                            uint64_t device_time, int steps) {
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    const double guest = double(device_time) / systems::xbox::DEVICE_TICKS_PER_SECOND;
    printf("[test_runner] time %.3f ms, guest %.3f s (%.3f guest s per host s), %d scheduler steps, "
           "traces built %llu, phys write faults %llu, counting-loop iterations fast-forwarded %llu, polling-loop iterations skipped %llu\n", ms, guest,
           ms > 0 ? guest * 1000.0 / ms : 0.0, steps,
           (unsigned long long)exec.traces_built, (unsigned long long)exec.phys_write_faults.load(),
           (unsigned long long)exec.counter_loop_skipped, (unsigned long long)exec.poll_skipped);
}

// --state-hash N: every N scheduler steps, the device time, the CPU's
// registers and a hash of guest RAM (determinism: two runs must print the
// same lines; the first differing one brackets where they part).
static int state_hash_every = 0;
static void print_state_hash(const systems::xbox::XboxSystem& sys, int step) {
    if (state_hash_every <= 0 || step % state_hash_every) return;
    const Executor& e = *sys.exec;
    uint64_t h = 1469598103934665603ull;
    const uint8_t* p = e.phys;
    for (uint32_t i = 0; i + 8 <= e.ram_size; i += 8) {
        uint64_t w; memcpy(&w, p + i, 8);
        h = (h ^ w) * 1099511628211ull;
    }
    uint64_t r = 1469598103934665603ull;
    for (uint32_t g : e.ctx.gp) r = (r ^ g) * 1099511628211ull;
    printf("[state] step %d device_time %llu eip %08X regs %016llx ram %016llx\n", step,
           (unsigned long long)sys.hw->device_time, e.ctx.eip, (unsigned long long)r, (unsigned long long)h);
}

// --guest-seconds: stop once the device time reaches the budget.
static double guest_seconds = 0;
// --tlb-entries: use only that many soft TLB entries (A/B timing of the TLB
// size from one binary; guest time does not depend on it).
static uint32_t tlb_entries = 0;
static void apply_tlb_entries(systems::xbox::XboxSystem& sys) {
    if (tlb_entries && sys.exec) sys.exec->set_tlb_entries(tlb_entries);
}
static bool guest_time_up(const systems::xbox::XboxSystem& sys) {
    return guest_seconds > 0 && sys.hw &&
           double(sys.hw->device_time) >= guest_seconds * systems::xbox::DEVICE_TICKS_PER_SECOND;
}

// ---------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    // A fresh hard disk for this run unless XERMU_HDD_DIR is set (runs are
    // reproducible; tools/temp_hdd.hpp).  Static: removed at exit() too.
    static xermu_tools::TempHddDir temp_hdd;
    xlog::set_level(xlog::Level::debug);  // keep the core's diagnostics
    if (argc < 2) {
        fprintf(stderr, "Usage: test_runner [--mem-handlers] [--generic] [--steps N] [--run-steps N] [--guest-seconds S] [--state-hash N] [--press S:B[:N]] [--ram MB] [--ide-timing accurate|instant] [--video-standard auto|ntsc-m|ntsc-j|pal-i|pal-m] [--pal60] [--time] [--tlb-entries N] [--xbox] [--no-hle] <test.bin> [load_pa_hex]\n"
                        "       test_runner --bios <bios.bin> [--mcpx <mcpx.bin>] [--rc4-key <key.bin>]\n"
                        "                   [--inner-key <key.bin>] [--dump-kernel <out.exe>]\n"
                        "       test_runner --xbox --kernel <xboxkrnl.exe> <game.xbe>\n"
                        "       test_runner --nboxkrnl <nboxkrnl.exe> <game.xbe>\n"
                        "  Each run gets a fresh, temporary emulated hard disk (removed at exit),\n"
                        "  so runs are reproducible; set XERMU_HDD_DIR to use a persistent one.\n");
        return 2;
    }

    // Parse flags.
    bool xbox_mode = false;
    bool bios_mode = false;
    bool nboxkrnl_mode = false;
    const char* bios_path = nullptr;
    const char* mcpx_path = nullptr;
    const char* kernel_path = nullptr;
    const char* nboxkrnl_path = nullptr;
    const char* rc4_key_path = nullptr;
    const char* inner_key_path = nullptr;
    const char* dump_kernel_path = nullptr;
    bool mem_handlers = false;
    bool generic = false;
    bool no_hle = false;
    bool report_time = false;
    uint64_t max_steps = 10'000'000;
    int max_run_iters = 2000;  // XBE mode: scheduler steps (run_step calls)
    uint32_t ram_mb = 0;       // Xbox modes: guest RAM (64/128/256 MB; 0 = default)
    systems::xbox::Board board = systems::xbox::Board::Auto;   // Xbox modes: --board
    systems::xbox::IdeTiming ide_timing = systems::xbox::ide_timing_from_env();   // --ide-timing / XERMU_IDE_TIMING
    systems::xbox::VideoStandard video_standard = systems::xbox::video_standard_from_env();   // --video-standard / XERMU_VIDEO_STANDARD
    bool pal60 = systems::xbox::pal60_from_env();                                    // --pal60 / XERMU_PAL60
    int argi = 1;

    while (argi < argc && argv[argi][0] == '-') {
        if (strcmp(argv[argi], "--mem-handlers") == 0) {
            mem_handlers = true;  // MemoryMode::handlers instead of fastmem
            argi++;
        } else if (strcmp(argv[argi], "--no-hle") == 0) {
            no_hle = true;        // --xbox flat binaries: no HLE handler (as under a guest kernel)
            argi++;
        } else if (strcmp(argv[argi], "--generic") == 0) {
            generic = true;       // Executor::xbox = false (no Xbox heuristics)
            argi++;
        } else if (strcmp(argv[argi], "--steps") == 0 && argi + 1 < argc) {
            max_steps = strtoull(argv[argi + 1], nullptr, 0);  // step limit per run
            argi += 2;
        } else if (strcmp(argv[argi], "--run-steps") == 0 && argi + 1 < argc) {
            max_run_iters = atoi(argv[argi + 1]);  // XBE mode: run_step calls
            argi += 2;
        } else if (strcmp(argv[argi], "--ram") == 0 && argi + 1 < argc) {
            ram_mb = (uint32_t)atoi(argv[argi + 1]);
            argi += 2;
        } else if (strcmp(argv[argi], "--board") == 0 && argi + 1 < argc) {
            if (!systems::xbox::parse_board(argv[argi + 1], board)) {
                fprintf(stderr, "bad --board %s (auto, 1.0 ... 1.6b)\n", argv[argi + 1]);
                return 2;
            }
            argi += 2;
        } else if (strcmp(argv[argi], "--video-standard") == 0 && argi + 1 < argc) {
            if (!systems::xbox::video_standard_from_name(argv[argi + 1], video_standard)) {
                fprintf(stderr, "bad --video-standard %s (auto, ntsc-m, ntsc-j, pal-i or pal-m)\n", argv[argi + 1]);
                return 1;
            }
            argi += 2;
        } else if (strcmp(argv[argi], "--pal60") == 0) {
            pal60 = true;
            argi += 1;
        } else if (strcmp(argv[argi], "--ide-timing") == 0 && argi + 1 < argc) {
            if (!systems::xbox::ide_timing_from_name(argv[argi + 1], ide_timing)) {
                fprintf(stderr, "bad --ide-timing %s (accurate or instant)\n", argv[argi + 1]);
                return 1;
            }
            argi += 2;
        } else if (strcmp(argv[argi], "--state-hash") == 0 && argi + 1 < argc) {
            state_hash_every = atoi(argv[argi + 1]);  // print a state hash every N steps (slices in --bios/--kernel)
            argi += 2;
        } else if (strcmp(argv[argi], "--guest-seconds") == 0 && argi + 1 < argc) {
            guest_seconds = strtod(argv[argi + 1], nullptr);  // XBE mode: device-time budget
            argi += 2;
        } else if (strcmp(argv[argi], "--press") == 0 && argi + 1 < argc) {
            if (!parse_scripted_press(argv[argi + 1])) { fprintf(stderr, "bad --press %s\n", argv[argi + 1]); return 2; }
            argi += 2;
        } else if (strcmp(argv[argi], "--tlb-entries") == 0 && argi + 1 < argc) {
            tlb_entries = (uint32_t)strtoul(argv[argi + 1], nullptr, 0);
            argi += 2;
        } else if (strcmp(argv[argi], "--time") == 0) {
            report_time = true;   // print the run time (benchmarks)
            argi++;
        } else if (strcmp(argv[argi], "--xbox") == 0) {
            xbox_mode = true;
            argi++;
        } else if (strcmp(argv[argi], "--bios") == 0) {
            bios_mode = true;
            argi++;
            if (argi >= argc) {
                fprintf(stderr, "--bios requires a BIOS image path\n");
                return 2;
            }
            bios_path = argv[argi++];
        } else if (strcmp(argv[argi], "--mcpx") == 0) {
            argi++;
            if (argi >= argc) {
                fprintf(stderr, "--mcpx requires an MCPX ROM path\n");
                return 2;
            }
            mcpx_path = argv[argi++];
        } else if (strcmp(argv[argi], "--rc4-key") == 0) {
            argi++;
            if (argi >= argc) {
                fprintf(stderr, "--rc4-key requires a 16-byte key file path\n");
                return 2;
            }
            rc4_key_path = argv[argi++];
        } else if (strcmp(argv[argi], "--inner-key") == 0) {
            argi++;
            if (argi >= argc) {
                fprintf(stderr, "--inner-key requires a 16-byte key file path\n");
                return 2;
            }
            inner_key_path = argv[argi++];
        } else if (strcmp(argv[argi], "--dump-kernel") == 0) {
            argi++;
            if (argi >= argc) {
                fprintf(stderr, "--dump-kernel requires an output file path\n");
                return 2;
            }
            dump_kernel_path = argv[argi++];
        } else if (strcmp(argv[argi], "--kernel") == 0) {
            argi++;
            if (argi >= argc) {
                fprintf(stderr, "--kernel requires an xboxkrnl.exe path\n");
                return 2;
            }
            kernel_path = argv[argi++];
        } else if (strcmp(argv[argi], "--nboxkrnl") == 0) {
            nboxkrnl_mode = true;
            argi++;
            if (argi >= argc) {
                fprintf(stderr, "--nboxkrnl requires a nboxkrnl.exe path\n");
                return 2;
            }
            nboxkrnl_path = argv[argi++];
        } else {
            break;
        }
    }

    // ---- LLE boot mode (uses shared bootstrap) ----
    if (bios_mode) {
        systems::xbox::BootConfig cfg;
        cfg.board = board;
        cfg.options.ram_size = ram_mb << 20;
        cfg.options.ide_timing = ide_timing;
        cfg.options.video_standard = video_standard;
        cfg.options.pal60 = pal60;
        cfg.bios_path = bios_path;
        if (mcpx_path) cfg.mcpx_path = mcpx_path;
        if (rc4_key_path) cfg.rc4_key_path = rc4_key_path;
        if (inner_key_path) cfg.inner_key_path = inner_key_path;
        if (dump_kernel_path) cfg.dump_kernel_path = dump_kernel_path;

        systems::xbox::XboxSystem sys;
        if (!systems::xbox::boot_lle(sys, cfg)) return 2;
        apply_tlb_entries(sys);

        // Run 2BL to completion — it processes the init table, sets up
        // the memory controller, decrypts/decompresses the kernel into RAM,
        // then jumps to KiSystemStartup.
        // Single large run: the spin detector no longer halts legitimate
        // loops (RC4, decompress) in LLE mode.  The execution stops on
        // HLT (2BL error path: CLI;HLT) or max steps.
        {
            fprintf(stderr, "[bios] CPU state: CR0=0x%08X EIP=0x%08X ESP=0x%08X\n",
                    sys.exec->ctx.cr0, sys.entry_eip, sys.exec->ctx.gp[GP_ESP]);
            fprintf(stderr, "[bios] GDT: base=0x%08X limit=0x%04X  IDT: base=0x%08X limit=0x%04X\n",
                    sys.exec->ctx.gdtr_base, sys.exec->ctx.gdtr_limit,
                    sys.exec->ctx.idtr_base, sys.exec->ctx.idtr_limit);

            if (state_hash_every > 0) {
                // In 1M-step slices with a state hash after each (and an
                // optional --guest-seconds budget): reproducibility checks.
                uint32_t eip = sys.entry_eip;
                for (int slice = 1; slice <= 2000 && !guest_time_up(sys); ++slice) {
                    sys.exec->run(eip, 1'000'000);
                    eip = sys.exec->ctx.eip;
                    print_state_hash(sys, slice);
                    if (sys.exec->ctx.halted) break;
                }
            } else {
                sys.exec->run(sys.entry_eip, 2'000'000'000ULL);
            }

            uint32_t sr = static_cast<uint32_t>(sys.exec->ctx.stop_reason);
            uint32_t eip = sys.exec->ctx.eip;
            fprintf(stderr, "[bios] Final: EIP=0x%08X stop=%u halted=%d EAX=0x%08X\n",
                    eip, sr, sys.exec->ctx.halted, sys.exec->ctx.gp[GP_EAX]);
            fprintf(stderr, "[bios] polling-loop iterations skipped %llu\n",
                    (unsigned long long)sys.exec->poll_skipped);
            fprintf(stderr, "[bios] CR0=0x%08X CR3=0x%08X ESP=0x%08X\n",
                    sys.exec->ctx.cr0, sys.exec->ctx.cr3, sys.exec->ctx.gp[GP_ESP]);
            fprintf(stderr, "[bios] GDT: base=0x%08X limit=0x%04X  IDT: base=0x%08X limit=0x%04X\n",
                    sys.exec->ctx.gdtr_base, sys.exec->ctx.gdtr_limit,
                    sys.exec->ctx.idtr_base, sys.exec->ctx.idtr_limit);

            // Dump bytes at current EIP for diagnostics
            if (eip < GUEST_RAM_SIZE - 16) {
                fprintf(stderr, "  bytes @%08X:", eip);
                for (int i = 0; i < 16; ++i)
                    fprintf(stderr, " %02X", sys.exec->ram[eip + i]);
                fprintf(stderr, "\n");
            }
            // Dump the kernel load region at 0x80400000 (physical 0x400000)
            uint32_t kbase = 0x400000;
            if (kbase + 64 < GUEST_RAM_SIZE) {
                fprintf(stderr, "  kernel @%08X:", kbase);
                for (int i = 0; i < 64; ++i) {
                    if (i % 16 == 0 && i > 0) fprintf(stderr, "\n                  ");
                    fprintf(stderr, " %02X", sys.exec->ram[kbase + i]);
                }
                fprintf(stderr, "\n");
            }
            // Dump the 2BL kernel decryption buffer at 0x3FA000
            uint32_t krnl_buf = 0x003FA000;
            if (krnl_buf + 64 < GUEST_RAM_SIZE) {
                fprintf(stderr, "  krnl_buf @%08X:", krnl_buf);
                for (int i = 0; i < 64; ++i) {
                    if (i % 16 == 0 && i > 0) fprintf(stderr, "\n                  ");
                    fprintf(stderr, " %02X", sys.exec->ram[krnl_buf + i]);
                }
                fprintf(stderr, "\n");
                // Also show entry offset location
                uint32_t ep_off = 0x35F8;
                if (krnl_buf + ep_off + 4 < GUEST_RAM_SIZE) {
                    uint32_t ep_val = *(uint32_t*)(sys.exec->ram + krnl_buf + ep_off);
                    fprintf(stderr, "  entry offset @%08X: 0x%08X -> entry=0x%08X\n",
                            krnl_buf + ep_off, ep_val, ep_val + krnl_buf);
                }
            }
        }

        printf("[test_runner] Final: EIP=0x%08X EAX=0x%08X\n",
               sys.exec->ctx.eip, sys.exec->ctx.gp[GP_EAX]);

        // Scan RAM for a valid PE image (the decrypted/decompressed kernel).
        printf("[test_runner] Scanning RAM for PE images...\n");
        std::string dump_path = cfg.dump_kernel_path;
        if (dump_path.empty()) dump_path = "data/xboxkrnl_dumped.exe";
        const uint32_t kernel_pa = systems::xbox::scan_and_dump_kernel(
            sys.exec->ram, GUEST_RAM_SIZE, dump_path);
        return kernel_pa ? 0 : 1;  // no kernel image found: failure
    }

    // ---- nboxkrnl boot mode ----
    if (nboxkrnl_mode && argi < argc) {
        systems::xbox::BootConfig cfg;
        cfg.board = board;
        cfg.options.ram_size = ram_mb << 20;
        cfg.options.ide_timing = ide_timing;
        cfg.options.video_standard = video_standard;
        cfg.options.pal60 = pal60;
        cfg.kernel_path = nboxkrnl_path;
        cfg.xbe_path = argv[argi];

        systems::xbox::XboxSystem sys;
        systems::xbox::NboxkrnlState nbox;
        if (!systems::xbox::boot_nboxkrnl_system(sys, cfg, nbox)) return 2;
        apply_tlb_entries(sys);

        // Run — nboxkrnl manages its own threads and scheduling.
        // We use a single large run since the kernel handles everything.
        fprintf(stderr, "[nboxkrnl] starting execution at EIP=0x%08X\n", sys.entry_eip);
        {
            auto* ram_base = reinterpret_cast<uint8_t*>(sys.exec->ctx.fastmem_base);
            uint32_t cr3 = sys.exec->ctx.cr3;
            fprintf(stderr, "[nboxkrnl] PDE dump (CR3=0x%08X):", cr3);
            for (int i = 0; i < 16; ++i) {
                uint32_t pde;
                memcpy(&pde, ram_base + cr3 + i * 4, 4);
                fprintf(stderr, " [%d]=%08X", i, pde);
            }
            // Also dump PDE[0x200]-PDE[0x203]
            fprintf(stderr, "\n[nboxkrnl] PDE[200-203]:");
            for (int i = 0x200; i <= 0x203; ++i) {
                uint32_t pde;
                memcpy(&pde, ram_base + cr3 + i * 4, 4);
                fprintf(stderr, " [%X]=%08X", i, pde);
            }
            fprintf(stderr, "\n");
            // Check PA 0x2E278 before execution
            uint32_t ct_before = 0;
            memcpy(&ct_before, ram_base + 0x2E278, 4);
            fprintf(stderr, "[nboxkrnl] PA[0x2E278] before exec = %08X\n", ct_before);
        }
        sys.exec->run(sys.entry_eip, 2'000'000'000ULL);

        uint32_t eip = sys.exec->ctx.eip;
        uint32_t sr  = static_cast<uint32_t>(sys.exec->ctx.stop_reason);
        fprintf(stderr, "[nboxkrnl] Final: EIP=0x%08X stop=%u halted=%d EAX=0x%08X\n",
                eip, sr, sys.exec->ctx.halted, sys.exec->ctx.gp[GP_EAX]);
        fprintf(stderr, "[nboxkrnl] CR0=0x%08X CR3=0x%08X ESP=0x%08X\n",
                sys.exec->ctx.cr0, sys.exec->ctx.cr3, sys.exec->ctx.gp[GP_ESP]);

        printf("[test_runner] nboxkrnl finished: EIP=0x%08X EAX=0x%08X\n",
               eip, sys.exec->ctx.gp[GP_EAX]);
        return 0;
    }

    // ---- LLE-kernel mode (xboxkrnl.exe + XBE) ----
    if (kernel_path && argi < argc) {
        systems::xbox::BootConfig cfg;
        cfg.board = board;
        cfg.options.ram_size = ram_mb << 20;
        cfg.options.ide_timing = ide_timing;
        cfg.options.video_standard = video_standard;
        cfg.options.pal60 = pal60;
        cfg.kernel_path = kernel_path;
        cfg.xbe_path = argv[argi];

        systems::xbox::XboxSystem sys;
        if (!systems::xbox::boot_xkernel(sys, cfg)) return 2;
        apply_tlb_entries(sys);

        // The kernel runs from its entry point until it halts with
        // interrupts off (HalReturnToFirmware, a bug check) or the budget
        // ends; its debug output goes to stdout (COM1).
        for (int slice = 0; slice < 500; ++slice) {
            sys.exec->ctx.halted = false;
            RunExit why = sys.exec->run(sys.exec->ctx.eip, 2'000'000);
            print_state_hash(sys, slice + 1);
            if (why == RunExit::halted && !sys.exec->ctx.virtual_if) break;
            if (guest_time_up(sys)) break;
        }
        const bool stopped = sys.exec->ctx.halted && !sys.exec->ctx.virtual_if;
        printf("\n[test_runner] kernel %s at EIP=0x%08X\n", stopped ? "stopped" : "still running", sys.exec->ctx.eip);
        printf("[test_runner] guest %.3f s, polling-loop iterations skipped %llu\n",
               double(sys.hw->device_time) / systems::xbox::DEVICE_TICKS_PER_SECOND, (unsigned long long)sys.exec->poll_skipped);
        return stopped ? 0 : 1;
    }

    // ---- Auto-detect mode: no explicit mode flag + XBE argument ----
    // Try: nboxkrnl → BIOS → HLE (same cascade as xermu.exe)
    if (!bios_mode && !nboxkrnl_mode && !kernel_path && argi < argc) {
        const char* arg = argv[argi];
        size_t len = strlen(arg);
        // (A path inside an archive is a disc, also one naming an XBE there.)
        const bool in_archive = vfs::is_archive_path(arg);
        bool looks_xbe = !in_archive && (len > 4 &&
            (strcmp(arg + len - 4, ".xbe") == 0 || strcmp(arg + len - 4, ".XBE") == 0));
        const bool looks_xiso = !looks_xbe && (in_archive || xbe::XisoImage::is_xiso(arg));   // booted directly
        if (looks_xbe || looks_xiso) {
            systems::xbox::BootConfig cfg;
            cfg.board = board;
            cfg.options.ram_size = ram_mb << 20;
            cfg.options.ide_timing = ide_timing;
            cfg.options.video_standard = video_standard;
            cfg.options.pal60 = pal60;
            // Scan data/ for nboxkrnl, BIOS, keys, etc.
            systems::xbox::scan_boot_files(cfg, "data");
            // Keep the explicit XBE (or XISO) from command line
            cfg.xbe_path = looks_xbe ? arg : "";
            if (looks_xiso) cfg.xiso_path = arg;

            systems::xbox::XboxSystem sys;
            systems::xbox::NboxkrnlState nbox;
            systems::xbox::BootMode mode = systems::xbox::auto_boot(sys, cfg, nbox);
            apply_tlb_entries(sys);

            if (mode == systems::xbox::BootMode::Nboxkrnl) {
                fprintf(stderr, "[test_runner] auto-detected nboxkrnl boot\n");
                sys.exec->run(sys.entry_eip, 2'000'000'000ULL);

                uint32_t eip = sys.exec->ctx.eip;
                fprintf(stderr, "[nboxkrnl] Final: EIP=0x%08X stop=%u halted=%d EAX=0x%08X\n",
                        eip, static_cast<uint32_t>(sys.exec->ctx.stop_reason), sys.exec->ctx.halted,
                        sys.exec->ctx.gp[GP_EAX]);
                printf("[test_runner] nboxkrnl finished: EIP=0x%08X EAX=0x%08X\n",
                       eip, sys.exec->ctx.gp[GP_EAX]);
                return 0;
            } else if (mode == systems::xbox::BootMode::Lle) {
                fprintf(stderr, "[test_runner] auto-detected BIOS LLE boot\n");
                sys.exec->run(sys.entry_eip, 2'000'000'000ULL);
                printf("[test_runner] LLE finished: EIP=0x%08X EAX=0x%08X\n",
                       sys.exec->ctx.eip, sys.exec->ctx.gp[GP_EAX]);
                return 0;
            } else if (mode == systems::xbox::BootMode::Hle) {
                fprintf(stderr, "[test_runner] auto-detected HLE boot\n");
                sys.exec->register_io(0xEB, nullptr, io_irq_trigger_write, &sys.hw->pic);
                const auto t0 = std::chrono::steady_clock::now();
                int run_iters = 0;
                while (run_iters < max_run_iters && !guest_time_up(sys)) {
                    apply_scripted_presses(sys.hw->pads[0], run_iters);
                    if (!systems::xbox::run_step(sys, 1'000'000)) break;
                    ++run_iters;
                    print_state_hash(sys, run_iters);
                }
                if (report_time) print_hle_stats(*sys.exec, t0, sys.hw->device_time, run_iters);
                if (run_iters >= max_run_iters)
                    fprintf(stderr, "[test_runner] max run iterations (%d) reached at EIP=%08X\n",
                            run_iters, sys.exec->ctx.eip);
                printf("[test_runner] summary: guest %.3f s, %d steps, %u frames, %u overlay frames, %u methods, ide timing %s\n",
                       double(sys.hw->device_time) / systems::xbox::DEVICE_TICKS_PER_SECOND, run_iters,
                       sys.hw->nv2a.diag_scanouts, sys.hw->nv2a.diag_overlay_frames, sys.hw->nv2a.diag_methods,
                       systems::xbox::ide_timing_name(sys.hw->ide_timing));
                uint32_t result = sys.exec->ctx.gp[GP_EAX];
                printf("[test_runner] %s (EAX=%u, EIP=0x%08X)\n",
                       result == 0 ? "PASS" : "FAIL", result, sys.exec->ctx.eip);
                return result == 0 ? 0 : 1;
            }
            // mode == None: fall through to existing XBE / binary handling
        }
    }

    // ---- Test binary / XBE mode ----
    if (argi >= argc) {
        fprintf(stderr, "Usage: test_runner [--mem-handlers] [--xbox] <test.bin> [load_pa_hex]\n");
        return 2;
    }

    const char* bin_path = argv[argi];
    uint32_t load_pa = 0x1000;
    if (argi + 1 < argc) load_pa = (uint32_t)strtoul(argv[argi + 1], nullptr, 16);

    // Read binary file (not a disc image: its XBE is read from it).
    const bool is_xiso = vfs::is_archive_path(bin_path) || xbe::XisoImage::is_xiso(bin_path);
    auto buf = is_xiso ? std::vector<uint8_t>(4, 0) : systems::xbox::read_file_to_vec(bin_path);
    if (buf.empty()) {
        fprintf(stderr, "Cannot open '%s'\n", bin_path);
        return 2;
    }
    long file_size = (long)buf.size();

    printf("[test_runner] Loading '%s' (%ld bytes) at PA 0x%08X\n",
           bin_path, file_size, load_pa);

    // XBE (or an XISO, booted directly) in xbox mode → use shared bootstrap
    bool is_xbe = (file_size >= 4 && memcmp(buf.data(), "XBEH", 4) == 0) || is_xiso;
    if (is_xbe && xbox_mode) {
        systems::xbox::BootConfig cfg;
        cfg.board = board;
        cfg.options.ram_size = ram_mb << 20;
        cfg.options.ide_timing = ide_timing;
        cfg.options.video_standard = video_standard;
        cfg.options.pal60 = pal60;
        (is_xiso ? cfg.xiso_path : cfg.xbe_path) = bin_path;

        systems::xbox::XboxSystem sys;
        if (!systems::xbox::boot_hle(sys, cfg)) return 2;
        apply_tlb_entries(sys);

        // Test-only IRQ trigger port
        sys.exec->register_io(0xEB, nullptr, io_irq_trigger_write, &sys.hw->pic);

        // Run to completion (handles threads + DPCs via run_step)
        const auto t0 = std::chrono::steady_clock::now();
        int run_iters = 0;
        while (run_iters < max_run_iters && !guest_time_up(sys)) {
            apply_scripted_presses(sys.hw->pads[0], run_iters);
            if (!systems::xbox::run_step(sys, 1'000'000)) break;
            ++run_iters;
            print_state_hash(sys, run_iters);
        }
        if (report_time) print_hle_stats(*sys.exec, t0, sys.hw->device_time, run_iters);
        if (run_iters >= max_run_iters)
            fprintf(stderr, "[test_runner] max run iterations (%d) reached at EIP=%08X\n",
                    run_iters, sys.exec->ctx.eip);
        // Progress of an XBE run, for comparing builds headless: guest time,
        // scheduler steps, frames presented (PCRTC start writes), overlay
        // frames and push-buffer methods the pusher took.
        printf("[test_runner] summary: guest %.3f s, %d steps, %u frames, %u overlay frames, %u methods, ide timing %s\n",
               double(sys.hw->device_time) / systems::xbox::DEVICE_TICKS_PER_SECOND, run_iters,
               sys.hw->nv2a.diag_scanouts, sys.hw->nv2a.diag_overlay_frames, sys.hw->nv2a.diag_methods,
                       systems::xbox::ide_timing_name(sys.hw->ide_timing));

        uint32_t result = sys.exec->ctx.gp[GP_EAX];
        printf("[test_runner] %s (EAX=%u, EIP=0x%08X)\n",
               result == 0 ? "PASS" : "FAIL", result, sys.exec->ctx.eip);
        return result == 0 ? 0 : 1;
    }

    // ---- Flat binary test mode (non-XBE) ----
    auto exec = make_test_executor();
    if (mem_handlers) exec->memory_mode = MemoryMode::handlers;
    if (generic) exec->set_machine_options(false);
    systems::xbox::XboxHardware* hw = nullptr;
    MmioMap stub_mmio;

    if (xbox_mode) {
        systems::xbox::XboxOptions xopts;
        xopts.ide_timing = ide_timing;
        xopts.video_standard = video_standard;
        xopts.pal60 = pal60;
        hw = systems::xbox::xbox_setup(*exec, xopts);
    } else {
        memset(test_mmio_regs, 0, sizeof(test_mmio_regs));
        stub_mmio.add(TEST_MMIO_BASE, TEST_MMIO_SIZE,
                      test_mmio_read, test_mmio_write);
        stub_mmio.add(TEST_MMIO_BASE + TEST_MMIO_SIZE,
                      ~0u - (TEST_MMIO_BASE + TEST_MMIO_SIZE),
                      stub_mmio_read, stub_mmio_write);
        if (!exec->init(&stub_mmio)) {
            fprintf(stderr, "Executor init failed\n");
            return 2;
        }
    }

    exec->load_guest(load_pa, buf.data(), file_size);

    // Stack with sentinel return address.
    uint32_t stack_top = xbox_mode ? 0x000A'0000u : 0x0008'0000u;
    static constexpr uint32_t SENTINEL_EIP = 0xFFFF'FFFFu;
    exec->ctx.gp[GP_ESP] = stack_top;
    memcpy(exec->ram + stack_top, &SENTINEL_EIP, 4);
    exec->ctx.eflags = 0x0000'0202;

    // FS base for tests (non-XBE)
    exec->ctx.fs_base = 0x0007'0000u;
    exec->ctx.gs_base = 0;

    if (!xbox_mode)
        exec->register_io(0xE9, nullptr, io_debug_write);

    // In xbox mode (non-XBE), install HLE stubs for asm tests that need them.
    static xbe::XbeHeap hle_heap;
    if (xbox_mode && !no_hle) {
        xbe::write_hle_stubs(exec->ram);
        hle_heap.reset();
        hle_heap.device_clock = &hw->device_time;   // kernel time (KeQuery*), as at boot
        systems::xbox::hle_kernel_time_setup(hw, hle_heap.boot_system_time);
        exec->hle_handler = xbe::default_hle_handler;
        exec->hle_exception = xbe::hle_exception_handler;
        exec->hle_user    = &hle_heap;
        exec->register_io(0xEB, nullptr, io_irq_trigger_write, &hw->pic);
    }

    // Spin heuristics may yield (HLE stubs are installed in --xbox mode);
    // there is no scheduler here, so simply resume.
    const auto t0 = std::chrono::steady_clock::now();
    RunExit why = exec->run(load_pa, max_steps);
    // (A polling loop yields every few iterations; resume until it ends.)
    for (int resumes = 0; why == RunExit::yielded && resumes < 1'000'000; ++resumes)
        why = exec->run(exec->ctx.eip, max_steps);
    if (report_time)
        printf("[test_runner] time %.3f ms\n",
               std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());

    uint32_t result = exec->ctx.gp[GP_EAX];
    printf("[test_runner] %s (EAX=%u, EIP=0x%08X)\n",
           result == 0 ? "PASS" : "FAIL", result, exec->ctx.eip);

    if (hw) hw->stop_device_threads();   // they use guest RAM
    exec->destroy();
    delete hw;
    return result == 0 ? 0 : 1;
}
