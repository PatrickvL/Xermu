// lib86cpu-compatible interface on top of Executor (see
// include/lib86cpu-compat/lib86cpu.hpp for the contract).

#include "lib86cpu.hpp"
#include "executor.hpp"
#include "mmio.hpp"
#include "log.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstring>
#include <memory>
#include <new>

namespace {

std::string g_last_error;  // as in lib86cpu: process-wide

lc86_status fail(lc86_status status, const char* message) {
    g_last_error = message;
    return status;
}

// One region; the Executor's callbacks get a pointer to it, so replacing
// handlers (update 1/2) is just an assignment.
struct Region {
    enum class Kind { io, rom, alias };
    Region(uint32_t start_, uint64_t size_, bool io_space_, io_handlers_t h_, void* opaque_)
        : start(start_), size(size_), io_space(io_space_), h(h_), opaque(opaque_) {}

    uint32_t      start;
    uint64_t      size;
    bool          io_space;
    io_handlers_t h;
    void*         opaque;
    Kind          kind = Kind::io;
    std::vector<uint8_t> rom;     // Kind::rom: the contents
    uint32_t      ori = 0;        // Kind::alias: start of the original range
    cpu_t*        cpu = nullptr;  // Kind::alias: owner
};

} // namespace

struct cpu_t {
    MmioMap  mmio;
    Executor exec;
    regs_t   regs{};
    std::vector<std::unique_ptr<Region>> regions;

    std::pair<fp_int, void*> int_data{nullptr, nullptr};
    std::atomic<bool>     int_line{false};
    std::atomic<uint64_t> timeout_us{0};
    std::atomic<bool>     exit_requested{false};
    bool                  halted = false;   // waiting in HLT for an interrupt
    bool                  abort_on_hlt = false;
    bool                  warned_segments = false;

    std::mutex              wait_mutex;     // wakes a halted cpu_run_until
    std::condition_variable wait_cv;
};

namespace {

// ---- access width emulation ---------------------------------------------
// A region may provide handlers for some widths only; build the others from
// narrower ones (little endian), or float the bus if there are none.

uint32_t region_read(const Region& r, uint32_t addr, unsigned size) {
    switch (size) {
    case 1:
        return r.h.fnr8 ? r.h.fnr8(addr, r.opaque) : 0xFFu;
    case 2:
        if (r.h.fnr16) return r.h.fnr16(addr, r.opaque);
        return region_read(r, addr, 1) | (region_read(r, addr + 1, 1) << 8);
    default:
        if (r.h.fnr32) return r.h.fnr32(addr, r.opaque);
        return region_read(r, addr, 2) | (region_read(r, addr + 2, 2) << 16);
    }
}

void region_write(const Region& r, uint32_t addr, uint32_t value, unsigned size) {
    switch (size) {
    case 1:
        if (r.h.fnw8) r.h.fnw8(addr, uint8_t(value), r.opaque);
        return;
    case 2:
        if (r.h.fnw16) { r.h.fnw16(addr, uint16_t(value), r.opaque); return; }
        region_write(r, addr, value & 0xFFu, 1);
        region_write(r, addr + 1, (value >> 8) & 0xFFu, 1);
        return;
    default:
        if (r.h.fnw32) { r.h.fnw32(addr, value, r.opaque); return; }
        region_write(r, addr, value & 0xFFFFu, 2);
        region_write(r, addr + 2, value >> 16, 2);
        return;
    }
}

uint32_t mmio_read(uint32_t pa, unsigned size, void* user) {
    return region_read(*static_cast<Region*>(user), pa, size);
}
void mmio_write(uint32_t pa, uint32_t value, unsigned size, void* user) {
    region_write(*static_cast<Region*>(user), pa, value, size);
}
uint32_t port_read(uint16_t port, unsigned size, void* user) {
    return region_read(*static_cast<Region*>(user), port, size);
}
void port_write(uint16_t port, uint32_t value, unsigned size, void* user) {
    region_write(*static_cast<Region*>(user), port, value, size);
}

// ---- ROM and alias regions --------------------------------------------------

uint32_t rom_read(uint32_t pa, unsigned size, void* user) {
    const Region& r = *static_cast<Region*>(user);
    uint32_t v = 0;
    for (unsigned i = 0; i < size; ++i) {
        uint64_t off = uint64_t(pa - r.start) + i;
        uint32_t byte = off < r.rom.size() ? r.rom[off] : 0xFFu;
        v |= byte << (8 * i);
    }
    return v;
}
void rom_write(uint32_t, uint32_t, unsigned, void*) {}  // ROM: writes ignored

uint32_t alias_read(uint32_t pa, unsigned size, void* user);
void     alias_write(uint32_t pa, uint32_t value, unsigned size, void* user);

// ---- interrupts -----------------------------------------------------------

bool irq_pending(void* user) {
    auto* cpu = static_cast<cpu_t*>(user);
    return cpu->int_data.first && cpu->int_line.load(std::memory_order_acquire);
}
uint8_t irq_acknowledge(void* user) {
    auto* cpu = static_cast<cpu_t*>(user);
    return uint8_t(cpu->int_data.first(cpu->int_data.second));
}

// ---- register file --------------------------------------------------------

void regs_to_cpu(cpu_t* cpu) {
    const regs_t& r = cpu->regs;
    Executor& exec  = cpu->exec;
    GuestContext& c = exec.ctx;
    const bool cr0_changed = c.cr0 != r.cr0;
    const bool cr3_changed = c.cr3 != r.cr3;

    c.gp[GP_EAX] = r.eax; c.gp[GP_ECX] = r.ecx; c.gp[GP_EDX] = r.edx; c.gp[GP_EBX] = r.ebx;
    c.gp[GP_ESP] = r.esp; c.gp[GP_EBP] = r.ebp; c.gp[GP_ESI] = r.esi; c.gp[GP_EDI] = r.edi;
    c.eip        = r.eip;
    c.eflags     = r.eflags | 0x2u;
    c.virtual_if = (r.eflags & 0x200u) != 0;
    c.cr0 = r.cr0; c.cr2 = r.cr2; c.cr3 = r.cr3; c.cr4 = r.cr4;
    for (int i = 0; i < 8; ++i) c.dr[i] = r.dr[i];
    c.es_sel = r.es; c.cs_sel = r.cs; c.ss_sel = r.ss;
    c.ds_sel = r.ds; c.fs_sel = r.fs; c.gs_sel = r.gs;
    c.fs_base = r.fs_hidden.base;
    c.gs_base = r.gs_hidden.base;
    c.idtr_base = r.idtr_hidden.base; c.idtr_limit = uint16_t(r.idtr_hidden.limit);
    c.gdtr_base = r.gdtr_hidden.base; c.gdtr_limit = uint16_t(r.gdtr_hidden.limit);
    c.ldtr_sel = r.ldtr; c.tr_sel = r.tr;

    if ((r.cs_hidden.base | r.ds_hidden.base | r.es_hidden.base | r.ss_hidden.base) &&
        !cpu->warned_segments) {
        cpu->warned_segments = true;
        xlog::print(xlog::Level::warning,
                    "[lib86cpu] non-zero CS/DS/ES/SS base ignored: Xermu emulates a flat model\n");
    }

    // Same invalidation as a guest MOV to CR0/CR3.
    if (cr0_changed) {
        exec.tlb.flush();
        exec.reset_translations();
    } else if (cr3_changed) {
        exec.tlb.flush();
        exec.unlink_all();
    }
}

void cpu_to_regs(cpu_t* cpu) {
    regs_t& r = cpu->regs;
    const GuestContext& c = cpu->exec.ctx;
    r.eax = c.gp[GP_EAX]; r.ecx = c.gp[GP_ECX]; r.edx = c.gp[GP_EDX]; r.ebx = c.gp[GP_EBX];
    r.esp = c.gp[GP_ESP]; r.ebp = c.gp[GP_EBP]; r.esi = c.gp[GP_ESI]; r.edi = c.gp[GP_EDI];
    r.eip = c.eip;
    r.eflags = (c.eflags & ~0x200u) | (c.virtual_if ? 0x200u : 0u) | 0x2u;
    r.cr0 = c.cr0; r.cr2 = c.cr2; r.cr3 = c.cr3; r.cr4 = c.cr4;
    for (int i = 0; i < 8; ++i) r.dr[i] = c.dr[i];
    r.es = c.es_sel; r.cs = c.cs_sel; r.ss = c.ss_sel;
    r.ds = c.ds_sel; r.fs = c.fs_sel; r.gs = c.gs_sel;
    r.fs_hidden.base = c.fs_base;
    r.gs_hidden.base = c.gs_base;
    r.idtr_hidden.base = c.idtr_base; r.idtr_hidden.limit = c.idtr_limit;
    r.gdtr_hidden.base = c.gdtr_base; r.gdtr_hidden.limit = c.gdtr_limit;
    r.ldtr = c.ldtr_sel; r.tr = c.tr_sel;
}

// ---- logging --------------------------------------------------------------

std::atomic<logfn_t> g_logger{nullptr};

void forward_log(xlog::Level level, const char* line, void*) {
    logfn_t logger = g_logger.load(std::memory_order_acquire);
    if (!logger) return;
    log_level lv = level == xlog::Level::error   ? log_level::error
                 : level == xlog::Level::warning ? log_level::warn
                 : level == xlog::Level::info    ? log_level::info
                                                 : log_level::debug;
    logger(lv, 1, "%s", line);
}

// ---- physical memory ------------------------------------------------------

uint8_t phys_read8(cpu_t* cpu, uint32_t pa) {
    if (cpu->exec.in_ram(pa, 1)) return cpu->exec.ram[pa];
    return uint8_t(cpu->mmio.read(pa, 1));
}
void phys_write8(cpu_t* cpu, uint32_t pa, uint8_t v) {
    if (cpu->exec.in_ram(pa, 1)) cpu->exec.load_guest(pa, &v, 1);
    else cpu->mmio.write(pa, v, 1);
}

} // namespace

namespace {

uint32_t alias_read(uint32_t pa, unsigned size, void* user) {
    const Region& r = *static_cast<Region*>(user);
    const uint32_t target = r.ori + (pa - r.start);
    Executor& exec = r.cpu->exec;
    if (exec.in_ram(target, size)) {
        uint32_t v = 0;
        std::memcpy(&v, exec.ram + target, size);
        return v;
    }
    return r.cpu->mmio.read(target, size);
}

void alias_write(uint32_t pa, uint32_t value, unsigned size, void* user) {
    const Region& r = *static_cast<Region*>(user);
    const uint32_t target = r.ori + (pa - r.start);
    Executor& exec = r.cpu->exec;
    if (exec.in_ram(target, size)) exec.load_guest(target, &value, size);  // SMC-aware
    else r.cpu->mmio.write(target, value, size);
}

constexpr uint32_t SNAPSHOT_ID = 0x5845524Du;  // 'XERM'

} // namespace

// ===========================================================================
// cpu api
// ===========================================================================

lc86_status cpu_new(uint64_t ramsize, cpu_t *&out, std::pair<fp_int, void *> int_data, uint64_t) {
    out = nullptr;
    if (ramsize == 0 || ramsize > MAX_GUEST_RAM_SIZE || ramsize % RAM_SIZE_GRANULE)
        return fail(lc86_status::invalid_parameter, "RAM size must be a multiple of 64 KB, at most 256 MB");
    auto* cpu = new (std::nothrow) cpu_t;
    if (!cpu) return fail(lc86_status::no_memory, "Failed to allocate the cpu instance");
    cpu->exec.ram_size = uint32_t(ramsize);
    cpu->exec.xbox     = false;  // no spin heuristics; aliases via mem_init_region_alias
    if (!cpu->exec.init(&cpu->mmio)) {
        delete cpu;
        return fail(lc86_status::no_memory, "Failed to set up guest memory or the code cache");
    }
    cpu->exec.irq_check = irq_pending;
    cpu->exec.irq_ack   = irq_acknowledge;
    cpu->exec.irq_user  = cpu;
    cpu->int_data       = int_data;
    cpu_to_regs(cpu);
    out = cpu;
    return lc86_status::success;
}

void cpu_free(cpu_t *cpu) {
    if (!cpu) return;
    cpu->exec.destroy();
    delete cpu;
}

lc86_status cpu_run_until(cpu_t *cpu, uint64_t timeout_time) {
    using clock = std::chrono::steady_clock;
    constexpr uint64_t SLICE_TRACES = 4096;  // host time is checked between slices

    cpu->timeout_us.store(timeout_time, std::memory_order_relaxed);
    const auto start = clock::now();
    auto elapsed_us = [&] {
        return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                            clock::now() - start).count());
    };
    regs_to_cpu(cpu);

    // A cpu_exit() request ends the run with success; consume it in both
    // places it is recorded so that it does not also end the next run.
    auto take_exit = [&] {
        cpu->exit_requested.store(false);
        cpu->exec.exit_requested_.store(false);
        return lc86_status::success;
    };

    lc86_status status = lc86_status::timeout;
    for (;;) {
        if (cpu->exit_requested.load()) { status = take_exit(); break; }
        const uint64_t timeout = cpu->timeout_us.load(std::memory_order_relaxed);

        if (cpu->halted) {
            // HLT: resume once an interrupt can be delivered, else sleep
            // until the line is raised, cpu_exit() is called, or time is up.
            if (cpu->exec.ctx.virtual_if && irq_pending(cpu)) {
                cpu->halted = false;
            } else {
                uint64_t now = elapsed_us();
                if (now >= timeout) break;
                std::unique_lock<std::mutex> lock(cpu->wait_mutex);
                cpu->wait_cv.wait_for(lock, std::chrono::microseconds(timeout - now), [&] {
                    return cpu->exit_requested.load() ||
                           (cpu->exec.ctx.virtual_if && irq_pending(cpu));
                });
                continue;
            }
        }

        RunExit why = cpu->exec.run(cpu->exec.ctx.eip, SLICE_TRACES);
        if (why == RunExit::exit_requested) { status = take_exit(); break; }
        if (why == RunExit::halted) {
            if (cpu->exec.ctx.stop_reason == STOP_INVALID_OPCODE) {
                status = fail(lc86_status::internal_error, "Guest executed an instruction that could not be translated");
                break;
            }
            if (cpu->abort_on_hlt) { status = lc86_status::success; break; }
            cpu->halted = true;
        }
        if (elapsed_us() >= cpu->timeout_us.load(std::memory_order_relaxed)) break;
    }
    cpu_to_regs(cpu);
    return status;
}

void cpu_set_timeout(cpu_t *cpu, uint64_t timeout_time) {
    cpu->timeout_us.store(timeout_time, std::memory_order_relaxed);
    cpu->wait_cv.notify_all();
}

void cpu_exit(cpu_t *cpu) {
    cpu->exit_requested.store(true);
    cpu->exec.request_exit();
    std::lock_guard<std::mutex> lock(cpu->wait_mutex);
    cpu->wait_cv.notify_all();
}

void cpu_sync_state(cpu_t *cpu) {
    // The embedder rewrote the CPU state: a pending HLT no longer applies.
    cpu->halted = false;
    regs_to_cpu(cpu);
}

lc86_status cpu_set_flags(cpu_t *cpu, uint32_t flags) {
    if (flags & CPU_DBG_PRESENT)
        xlog::print(xlog::Level::warning, "[lib86cpu] the debugger is not available in Xermu\n");
    cpu->abort_on_hlt = (flags & CPU_ABORT_ON_HLT) != 0;
    return lc86_status::success;
}

void cpu_raise_hw_int_line(cpu_t *cpu) {
    cpu->int_line.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(cpu->wait_mutex);
    cpu->wait_cv.notify_all();
}

void cpu_lower_hw_int_line(cpu_t *cpu) {
    cpu->int_line.store(false, std::memory_order_release);
}

void cpu_set_int_func(cpu_t *cpu, std::pair<fp_int, void *> int_data) {
    cpu->int_data = int_data;
}

lc86_status cpu_take_snapshot(cpu_t *cpu, cpu_save_state_t *cpu_state, ram_save_state_t *ram_state) {
    if (!cpu_state || !ram_state)
        return fail(lc86_status::invalid_parameter, "Snapshot buffers must not be null");
    cpu_to_regs(cpu);
    const auto* ctx = reinterpret_cast<const uint8_t*>(&cpu->exec.ctx);
    cpu_state->id        = SNAPSHOT_ID;
    cpu_state->size      = uint32_t(sizeof(GuestContext));
    cpu_state->regs      = cpu->regs;
    cpu_state->is_halted = cpu->halted;
    cpu_state->state.assign(ctx, ctx + sizeof(GuestContext));
    ram_state->id = SNAPSHOT_ID;
    ram_state->ram.assign(cpu->exec.ram, cpu->exec.ram + cpu->exec.ram_size);
    return lc86_status::success;
}

lc86_status cpu_restore_snapshot(cpu_t *cpu, cpu_save_state_t *cpu_state, ram_save_state_t *ram_state,
                                 std::pair<fp_int, void *> int_data) {
    if (!cpu_state || !ram_state || cpu_state->id != SNAPSHOT_ID || ram_state->id != SNAPSHOT_ID ||
        cpu_state->state.size() != sizeof(GuestContext) ||
        ram_state->ram.size() != cpu->exec.ram_size)
        return fail(lc86_status::invalid_parameter, "Snapshot does not match this cpu instance");

    Executor& exec = cpu->exec;
    GuestContext& c = exec.ctx;
    // Host-side fields belong to this instance, not to the snapshot.
    const uint64_t fastmem_base = c.fastmem_base;
    MmioMap* const mmio         = c.mmio;
    SoftTlb* const soft_tlb     = c.soft_tlb;
    const uint32_t ram_size     = c.ram_size;
    const bool mem_handlers     = c.mem_handlers;
    const bool link_back_edges  = c.link_back_edges;
    const bool xbox_aliases     = c.xbox_aliases;
    GuestContext::IbtcEntry* const ibtc = c.ibtc;
    uint8_t* const indirect_exit = c.indirect_exit;

    exec.flush_translations();  // also lifts the code-page protection
    std::memcpy(&c, cpu_state->state.data(), sizeof(GuestContext));
    c.fastmem_base    = fastmem_base;
    c.mmio            = mmio;
    c.soft_tlb        = soft_tlb;
    c.ram_size        = ram_size;
    c.mem_handlers    = mem_handlers;
    c.link_back_edges = link_back_edges;
    c.xbox_aliases    = xbox_aliases;
    c.ibtc            = ibtc;
    c.indirect_exit   = indirect_exit;
    c.bounce_pending  = false;
    c.stop_reason     = STOP_NONE;
    std::memcpy(exec.ram, ram_state->ram.data(), ram_size);

    cpu->halted   = cpu_state->is_halted != 0;
    cpu->int_data = int_data;
    cpu_to_regs(cpu);
    return lc86_status::success;
}

// ===========================================================================
// register api
// ===========================================================================

regs_t *get_regs_ptr(cpu_t *cpu) { return &cpu->regs; }

uint32_t read_eflags(cpu_t *cpu) { return cpu->regs.eflags; }

void write_eflags(cpu_t *cpu, uint32_t value, bool reg32) {
    cpu->regs.eflags = reg32 ? value : (cpu->regs.eflags & 0xFFFF0000u) | (value & 0xFFFFu);
}

// ===========================================================================
// memory api
// ===========================================================================

uint8_t *get_ram_ptr(cpu_t *cpu) { return cpu->exec.ram; }

uint8_t *get_host_ptr(cpu_t *cpu, addr_t addr) {
    return cpu->exec.in_ram(addr, 1) ? cpu->exec.ram + addr : nullptr;
}

lc86_status mem_init_region_ram(cpu_t *cpu, addr_t start, uint64_t size, bool) {
    if (start != 0 || size == 0 || size > cpu->exec.ram_size)
        return fail(lc86_status::not_supported, "Only the RAM created by cpu_new is supported (start 0)");
    return lc86_status::success;
}

lc86_status mem_init_region_io(cpu_t *cpu, addr_t start, uint64_t size, bool io_space,
                               io_handlers_t handlers, void *opaque, bool, int update) {
    if (update == 3) return lc86_status::success;  // updates apply immediately
    if (update == 1 || update == 2) {
        for (auto& r : cpu->regions) {
            if (r->io_space == io_space && start >= r->start && start - r->start < r->size) {
                r->h = handlers;
                r->opaque = opaque;
                return lc86_status::success;
            }
        }
        return fail(lc86_status::not_found, "No region owns the address to update");
    }
    if (size == 0) return lc86_status::success;
    if (io_space ? (start > 0xFFFF || size > 0x10000 - start)
                 : (size > 0x100000000ULL - start))
        return fail(lc86_status::invalid_parameter, "Region exceeds the address space");

    auto region = std::make_unique<Region>(Region{start, size, io_space, handlers, opaque});
    if (io_space) {
        cpu->exec.register_io_range(uint16_t(start), uint32_t(size),
                                    port_read, port_write, region.get());
    } else {
        cpu->mmio.add(start, uint32_t(size), mmio_read, mmio_write, region.get());
    }
    cpu->regions.push_back(std::move(region));
    return lc86_status::success;
}

lc86_status mem_init_region_alias(cpu_t *cpu, addr_t alias_start, addr_t ori_start,
                                  uint64_t ori_size, bool) {
    if (ori_size == 0 || ori_size > 0x100000000ULL - alias_start)
        return fail(lc86_status::invalid_parameter, "Alias exceeds the address space");
    // The Xbox RAM aliases also apply to page-walk results (RAM speed).
    if ((alias_start == CONTIGUOUS_MEMORY_BASE || alias_start == WRITE_COMBINED_BASE) &&
        ori_start == 0 && ori_size <= cpu->exec.ram_size)
        cpu->exec.ctx.xbox_aliases = true;
    if (cpu->exec.in_ram(alias_start, 1))
        return fail(lc86_status::not_supported, "Aliases cannot be placed inside RAM");
    auto region = std::make_unique<Region>(Region{alias_start, ori_size, false, {}, nullptr});
    region->kind = Region::Kind::alias;
    region->ori  = ori_start;
    region->cpu  = cpu;
    cpu->mmio.add(alias_start, uint32_t(ori_size), alias_read, alias_write, region.get());
    cpu->regions.push_back(std::move(region));
    return lc86_status::success;
}

lc86_status mem_init_region_rom(cpu_t *cpu, addr_t start, uint64_t size, uint8_t *buffer, bool) {
    if (size == 0 || !buffer || size > 0x100000000ULL - start)
        return fail(lc86_status::invalid_parameter, "Invalid ROM region");
    if (cpu->exec.in_ram(start, 1))
        return fail(lc86_status::not_supported, "ROM cannot be placed inside RAM");
    auto region = std::make_unique<Region>(Region{start, size, false, {}, nullptr});
    region->kind = Region::Kind::rom;
    region->rom.assign(buffer, buffer + size);
    cpu->mmio.add(start, uint32_t(size), rom_read, rom_write, region.get());
    cpu->regions.push_back(std::move(region));
    return lc86_status::success;
}

lc86_status mem_destroy_region(cpu_t *cpu, addr_t start, uint64_t, bool io_space, bool) {
    for (size_t i = 0; i < cpu->regions.size(); ++i) {
        Region& r = *cpu->regions[i];
        if (r.start != start || r.io_space != io_space) continue;
        if (io_space) cpu->exec.unregister_io(uint16_t(start));
        else          cpu->mmio.remove(start);
        cpu->regions.erase(cpu->regions.begin() + i);
        return lc86_status::success;
    }
    return fail(lc86_status::not_found, "No region starts at that address");
}

lc86_status mem_read_block_virt(cpu_t *cpu, addr_t addr, uint64_t size, uint8_t *out, uint64_t *actual_size) {
    bool ok = cpu->exec.read_guest_block(addr, uint32_t(size), out);
    if (actual_size) *actual_size = ok ? size : 0;
    return ok ? lc86_status::success : fail(lc86_status::guest_exp, "Page fault while reading guest memory");
}

lc86_status mem_write_block_virt(cpu_t *cpu, addr_t addr, uint64_t size, const void *buffer, uint64_t *actual_size) {
    bool ok = cpu->exec.write_guest_block(addr, uint32_t(size), buffer);
    if (actual_size) *actual_size = ok ? size : 0;
    return ok ? lc86_status::success : fail(lc86_status::guest_exp, "Page fault while writing guest memory");
}

lc86_status mem_fill_block_virt(cpu_t *cpu, addr_t addr, uint64_t size, int val, uint64_t *actual_size) {
    uint8_t chunk[4096];
    std::memset(chunk, val, sizeof chunk);
    uint64_t done = 0;
    while (done < size) {
        uint32_t n = uint32_t(size - done < sizeof chunk ? size - done : sizeof chunk);
        if (!cpu->exec.write_guest_block(uint32_t(addr + done), n, chunk)) {
            if (actual_size) *actual_size = done;
            return fail(lc86_status::guest_exp, "Page fault while filling guest memory");
        }
        done += n;
    }
    if (actual_size) *actual_size = size;
    return lc86_status::success;
}

lc86_status mem_read_block_phys(cpu_t *cpu, addr_t addr, uint64_t size, uint8_t *out, uint64_t *actual_size) {
    if (cpu->exec.in_ram(addr, uint32_t(size)) && size <= 0xFFFFFFFFu)
        std::memcpy(out, cpu->exec.ram + addr, size);
    else
        for (uint64_t i = 0; i < size; ++i) out[i] = phys_read8(cpu, uint32_t(addr + i));
    if (actual_size) *actual_size = size;
    return lc86_status::success;
}

lc86_status mem_write_block_phys(cpu_t *cpu, addr_t addr, uint64_t size, const void *buffer, uint64_t *actual_size) {
    auto* src = static_cast<const uint8_t*>(buffer);
    if (cpu->exec.in_ram(addr, uint32_t(size)) && size <= 0xFFFFFFFFu)
        cpu->exec.load_guest(addr, src, size);
    else
        for (uint64_t i = 0; i < size; ++i) phys_write8(cpu, uint32_t(addr + i), src[i]);
    if (actual_size) *actual_size = size;
    return lc86_status::success;
}

lc86_status mem_fill_block_phys(cpu_t *cpu, addr_t addr, uint64_t size, int val, uint64_t *actual_size) {
    for (uint64_t i = 0; i < size; ++i) phys_write8(cpu, uint32_t(addr + i), uint8_t(val));
    if (actual_size) *actual_size = size;
    return lc86_status::success;
}

lc86_status io_read_8(cpu_t *cpu, port_t port, uint8_t &out)   { out = uint8_t(cpu->exec.io_read(port, 1));  return lc86_status::success; }
lc86_status io_read_16(cpu_t *cpu, port_t port, uint16_t &out) { out = uint16_t(cpu->exec.io_read(port, 2)); return lc86_status::success; }
lc86_status io_read_32(cpu_t *cpu, port_t port, uint32_t &out) { out = cpu->exec.io_read(port, 4);           return lc86_status::success; }
lc86_status io_write_8(cpu_t *cpu, port_t port, uint8_t value)   { cpu->exec.io_write(port, value, 1); return lc86_status::success; }
lc86_status io_write_16(cpu_t *cpu, port_t port, uint16_t value) { cpu->exec.io_write(port, value, 2); return lc86_status::success; }
lc86_status io_write_32(cpu_t *cpu, port_t port, uint32_t value) { cpu->exec.io_write(port, value, 4); return lc86_status::success; }

void tlb_invalidate(cpu_t *cpu, addr_t addr) { cpu->exec.tlb.flush_va(addr); }

// ===========================================================================
// logging api
// ===========================================================================

void register_log_func(logfn_t logger) {
    g_logger.store(logger, std::memory_order_release);
    if (logger) {
        xlog::set_handler(forward_log);
        xlog::set_level(xlog::Level::debug);  // the logger filters, as with lib86cpu
    } else {
        xlog::set_handler(nullptr);
    }
}

std::string get_last_error() { return g_last_error; }
