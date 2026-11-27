#pragma once
// ---------------------------------------------------------------------------
// lib86cpu-compatible interface on top of the Xermu CPU core.
//
// A drop-in for the parts of lib86cpu's API that nxbx uses: put this
// directory on the include path instead of lib86cpu's include/ and link
// xermu_lib86cpu.  Names, signatures and status codes follow lib86cpu; the
// differences are listed per function.  Not provided: the debugger, A20
// gating and suspend/resume.
// ---------------------------------------------------------------------------

// Same standard headers as lib86cpu.hpp, which users may rely on.
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

typedef uint32_t addr_t;
typedef uint16_t port_t;

enum class lc86_status : int32_t {
    not_supported = -8,
    timeout,
    paused,
    internal_error,
    no_memory,
    invalid_parameter,
    not_found,
    guest_exp,
    success,
};

enum class log_level {
    debug,
    info,
    warn,
    error,
};

using logfn_t = void(*)(log_level, const unsigned, const char *, ...);
using hook_t = void(*)();

#define LC86_SUCCESS(status) (static_cast<lc86_status>(status) == lc86_status::success)
#define DEBUGGER_OPTIONS_ID 5

#define CPU_ATT_SYNTAX          0
#define CPU_MASM_SYNTAX         1
#define CPU_INTEL_SYNTAX        2
#define CPU_SYNTAX_MASK         7
#define CPU_DBG_PRESENT         (1 << 11)  // not supported: ignored with a warning
#define CPU_ABORT_ON_HLT        (1 << 12)  // HLT ends cpu_run_until with success

using fp_read8   = uint8_t (*)(addr_t addr, void *opaque);
using fp_read16  = uint16_t(*)(addr_t addr, void *opaque);
using fp_read32  = uint32_t(*)(addr_t addr, void *opaque);
using fp_read64  = uint64_t(*)(addr_t addr, void *opaque);
using fp_write8  = void(*)(addr_t addr, const uint8_t value, void *opaque);
using fp_write16 = void(*)(addr_t addr, const uint16_t value, void *opaque);
using fp_write32 = void(*)(addr_t addr, const uint32_t value, void *opaque);
using fp_write64 = void(*)(addr_t addr, const uint64_t value, void *opaque);

// Returns the vector of the hardware interrupt being serviced.
using fp_int = uint16_t(*)(void *);

struct io_handlers_t {
    fp_read8   fnr8;
    fp_read16  fnr16;
    fp_read32  fnr32;
    fp_read64  fnr64;
    fp_write8  fnw8;
    fp_write16 fnw16;
    fp_write32 fnw32;
    fp_write64 fnw64;
};

struct seg_hidden_t {
    uint32_t base;
    uint32_t limit;
    uint32_t flags;
};

struct uint80_t {
    uint64_t low;
    uint16_t high;
};

struct alignas(16) uint128_t {
    uint64_t low;
    uint64_t high;
};

// lib86cpu's register file.  get_regs_ptr() returns this; cpu_sync_state()
// and cpu_run_until() apply it to the CPU, and cpu_run_until() writes the
// state back when it returns.  Xermu emulates a flat model: only the FS and
// GS hidden bases may be non-zero.  As in lib86cpu, fr[i] and ftags[i] are
// the physical x87 registers R0-R7 (ST(i) is R((TOP + i) & 7), TOP in
// fstatus bits 11-13); ftags holds the two-bit tags (0 valid, 1 zero,
// 2 special, 3 empty).
struct regs_t {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint16_t es; seg_hidden_t es_hidden;
    uint16_t cs; seg_hidden_t cs_hidden;
    uint16_t ss; seg_hidden_t ss_hidden;
    uint16_t ds; seg_hidden_t ds_hidden;
    uint16_t fs; seg_hidden_t fs_hidden;
    uint16_t gs; seg_hidden_t gs_hidden;
    uint32_t cr0, cr1, cr2, cr3, cr4;
    uint32_t dr[8];
    uint32_t eflags;
    uint32_t eip;
    uint16_t idtr; seg_hidden_t idtr_hidden;
    uint16_t gdtr; seg_hidden_t gdtr_hidden;
    uint16_t ldtr; seg_hidden_t ldtr_hidden;
    uint16_t tr;   seg_hidden_t tr_hidden;

    // x87
    uint80_t fr[8];
    uint16_t fctrl;
    uint16_t fstatus;
    uint8_t  ftags[8];
    uint16_t fcs;
    uint32_t fip;
    uint16_t fds;
    uint32_t fdp;
    uint16_t fop;

    // SSE
    uint128_t xmm[8];
    uint32_t  mxcsr;
};

// Snapshots (cpu_take_snapshot / cpu_restore_snapshot).  The fields differ
// from lib86cpu's: `regs` is the regs_t above, and the complete CPU state
// (FPU/SSE, MSRs, descriptor tables, ...) is kept in `state`, which is
// opaque and only valid for the same Xermu build.
struct cpu_save_state_t {
    uint32_t id;
    uint32_t size;
    regs_t   regs;
    uint8_t  is_halted;
    std::vector<uint8_t> state;
};

struct ram_save_state_t {
    uint32_t id;
    std::vector<uint8_t> ram;
};

struct wp_data {
    addr_t addr;
    uint32_t size;
    uint32_t type;
};

// Present for source compatibility only (the debugger is not available).
struct dbg_opt_t {
    std::mutex lock;
    const uint32_t id = DEBUGGER_OPTIONS_ID;
    int width = 1280;
    int height = 720;
    float txt_col[3] = { 1.0f, 1.0f, 1.0f };
    float brk_col[3] = { 1.0f, 0.0f, 0.0f };
    float bkg_col[3] = { 0.0f, 0.0f, 0.0f };
    float reg_col[3] = { 1.0f, 0.0f, 0.0f };
    std::vector<addr_t> brk_vec;
    std::array<wp_data, 4> wp_arr;
    addr_t mem_editor_addr[4] = { 0 };
    uint32_t mem_active = 0;
};
inline dbg_opt_t g_dbg_opt;

struct cpu_t;

// cpu api
// ramsize: a multiple of 64 KB up to 256 MB.  ram_alignment is accepted and
// ignored (guest RAM is always page aligned, and 64 KB aligned with fastmem).
lc86_status cpu_new(uint64_t ramsize, cpu_t *&out, std::pair<fp_int, void *> int_data = { nullptr, nullptr }, uint64_t ram_alignment = 1);
void cpu_free(cpu_t *cpu);
// Runs until cpu_exit() (returns success), an error, or `timeout_time`
// microseconds have passed since the call (returns timeout).  A halted CPU
// waits for the interrupt line, returning timeout when the time is up.
lc86_status cpu_run_until(cpu_t *cpu, uint64_t timeout_time);
// Changes the timeout of the running cpu_run_until (thread safe).
void cpu_set_timeout(cpu_t *cpu, uint64_t timeout_time);
// Makes cpu_run_until return success at the next trace boundary (thread safe).
void cpu_exit(cpu_t *cpu);
// Applies the regs_t returned by get_regs_ptr() to the CPU.
void cpu_sync_state(cpu_t *cpu);
lc86_status cpu_set_flags(cpu_t *cpu, uint32_t flags);
// Interrupt line, thread safe.  While raised and the guest has IF set, the
// int function passed to cpu_new/cpu_set_int_func supplies the vector.
void cpu_raise_hw_int_line(cpu_t *cpu);
void cpu_lower_hw_int_line(cpu_t *cpu);
void cpu_set_int_func(cpu_t *cpu, std::pair<fp_int, void *> int_data = { nullptr, nullptr });
// Save / restore the CPU state and guest RAM.  Restoring drops all
// translated code.  Not while cpu_run_until is executing.
lc86_status cpu_take_snapshot(cpu_t *cpu, cpu_save_state_t *cpu_state, ram_save_state_t *ram_state);
lc86_status cpu_restore_snapshot(cpu_t *cpu, cpu_save_state_t *cpu_state, ram_save_state_t *ram_state, std::pair<fp_int, void *> int_data = { nullptr, nullptr });

// register api
regs_t *get_regs_ptr(cpu_t *cpu);
uint32_t read_eflags(cpu_t *cpu);
void write_eflags(cpu_t *cpu, uint32_t value, bool reg32 = true);

// memory api
uint8_t *get_ram_ptr(cpu_t *cpu);
// Host pointer for a guest physical RAM address, or nullptr outside RAM.
uint8_t *get_host_ptr(cpu_t *cpu, addr_t addr);
// Only the RAM created by cpu_new is supported: start 0, size <= ramsize.
lc86_status mem_init_region_ram(cpu_t *cpu, addr_t start, uint64_t size, bool should_int = false);
// update: 0 creates a region; 1 and 2 replace the handlers and opaque of the
// region that owns `start`; 3 does nothing (updates take effect at once).
// Handlers for widths a region lacks are emulated with narrower ones.
lc86_status mem_init_region_io(cpu_t *cpu, addr_t start, uint64_t size, bool io_space, io_handlers_t handlers, void *opaque, bool should_int = false, int update = 0);
// Accesses to [alias_start, alias_start + ori_size) go to the same offset
// in [ori_start, ...), RAM or I/O.  The Xbox RAM aliases (alias_start
// 0x80000000 or 0xF0000000 over RAM from 0) are additionally applied to
// physical addresses produced by page-table walks, at RAM speed; other
// aliases go through a forwarding region (MMIO speed).
lc86_status mem_init_region_alias(cpu_t *cpu, addr_t alias_start, addr_t ori_start, uint64_t ori_size, bool should_int = false);
// Read-only memory at `start` (outside RAM) with a copy of `buffer`.
// Code can execute from it; guest writes are ignored.
lc86_status mem_init_region_rom(cpu_t *cpu, addr_t start, uint64_t size, uint8_t *buffer, bool should_int = false);
// Remove the I/O, ROM or alias region that starts at `start`.
lc86_status mem_destroy_region(cpu_t *cpu, addr_t start, uint64_t size, bool io_space, bool should_int = false);
lc86_status mem_read_block_virt(cpu_t *cpu, addr_t addr, uint64_t size, uint8_t *out, uint64_t *actual_size = nullptr);
lc86_status mem_read_block_phys(cpu_t *cpu, addr_t addr, uint64_t size, uint8_t *out, uint64_t *actual_size = nullptr);
lc86_status mem_write_block_virt(cpu_t *cpu, addr_t addr, uint64_t size, const void *buffer, uint64_t *actual_size = nullptr);
lc86_status mem_write_block_phys(cpu_t *cpu, addr_t addr, uint64_t size, const void *buffer, uint64_t *actual_size = nullptr);
lc86_status mem_fill_block_virt(cpu_t *cpu, addr_t addr, uint64_t size, int val, uint64_t *actual_size = nullptr);
lc86_status mem_fill_block_phys(cpu_t *cpu, addr_t addr, uint64_t size, int val, uint64_t *actual_size = nullptr);
lc86_status io_read_8(cpu_t *cpu, port_t port, uint8_t &out);
lc86_status io_read_16(cpu_t *cpu, port_t port, uint16_t &out);
lc86_status io_read_32(cpu_t *cpu, port_t port, uint32_t &out);
lc86_status io_write_8(cpu_t *cpu, port_t port, uint8_t value);
lc86_status io_write_16(cpu_t *cpu, port_t port, uint16_t value);
lc86_status io_write_32(cpu_t *cpu, port_t port, uint32_t value);
void tlb_invalidate(cpu_t *cpu, addr_t addr);

// hook api
// When execution reaches `addr` (the first instruction of a guest function,
// entered by a jump or call), `hook_addr` runs instead of the guest code.  It
// reads and updates the guest state with get_regs_ptr() and the memory api,
// including the return (EIP, ESP).  Adding or removing a hook drops all
// translated code.
lc86_status hook_add(cpu_t *cpu, addr_t addr, hook_t hook_addr);
lc86_status hook_remove(cpu_t *cpu, addr_t addr);
// From inside a hook: run the original guest function (EIP must still be
// the hooked address) until it returns to ret_eip, then return.
void trampoline_call(cpu_t *cpu, const uint32_t ret_eip);

// logging api
// The logger receives one complete line per call, as (level, 1, "%s", line).
void register_log_func(logfn_t logger);
std::string get_last_error();
