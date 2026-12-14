// xermu::Cpu — thin public wrapper around Executor.

#include "xermu/cpu.hpp"
#include "executor.hpp"
#include "mmio.hpp"
#include "log.hpp"

#include <stdexcept>

namespace xermu {

static_assert(int(LogLevel::error)   == int(xlog::Level::error) &&
              int(LogLevel::warning) == int(xlog::Level::warning) &&
              int(LogLevel::info)    == int(xlog::Level::info) &&
              int(LogLevel::debug)   == int(xlog::Level::debug) &&
              int(LogLevel::trace)   == int(xlog::Level::trace));

namespace {
struct ApiLogHandler {
    LogHandler handler;
    void*      opaque;
};
void forward_log(xlog::Level level, const char* line, void* opaque) {
    auto* h = static_cast<ApiLogHandler*>(opaque);
    h->handler(static_cast<LogLevel>(level), line, h->opaque);
}
} // namespace

void set_log_handler(LogHandler handler, void* opaque) {
    if (!handler) {
        xlog::set_handler(nullptr);
        return;
    }
    // Leaked on replacement, like xlog's own slots: a line may be in flight
    // on another thread.
    xlog::set_handler(forward_log, new ApiLogHandler{handler, opaque});
}

void set_log_level(LogLevel max_level) {
    xlog::set_level(static_cast<xlog::Level>(max_level));
}

struct Cpu::Impl {
    MmioMap  mmio;
    Executor exec;

    explicit Impl(const Config& config) {
        if (config.ram_size == 0 || config.ram_size > MAX_GUEST_RAM_SIZE ||
            config.ram_size % RAM_SIZE_GRANULE)
            throw std::invalid_argument("xermu: RAM size must be a multiple of 64 KB, at most 256 MB");
        exec.memory_mode = config.memory == xermu::MemoryMode::handlers
                         ? ::MemoryMode::handlers : ::MemoryMode::fastmem;
        exec.ram_aliases       = config.ram_aliases || config.xbox;
        exec.spin_fast_forward = config.spin_fast_forward || config.xbox;
        exec.halt_sentinels    = config.halt_sentinels || config.xbox;
        exec.ram_size = config.ram_size;
        if (!exec.init(&mmio))
            throw std::runtime_error("xermu: could not set up guest memory or the code cache");
    }
    ~Impl() { exec.destroy(); }
};

Cpu::Cpu(const Config& config) : impl_(std::make_unique<Impl>(config)) {}
Cpu::~Cpu() = default;

MemoryMode Cpu::memory_mode() const {
    return impl_->exec.memory_mode == ::MemoryMode::handlers
         ? MemoryMode::handlers : MemoryMode::fastmem;
}

uint8_t* Cpu::ram()            { return impl_->exec.ram; }
size_t   Cpu::ram_size() const { return impl_->exec.ram_size; }

void Cpu::load(uint32_t phys_addr, const void* src, size_t size) {
    const uint32_t ram = impl_->exec.ram_size;
    if (phys_addr > ram || size > ram - phys_addr)
        throw std::out_of_range("xermu: load outside guest RAM");
    impl_->exec.load_guest(phys_addr, src, size);
}

void Cpu::add_mmio(uint32_t base, uint32_t size, MmioRead read, MmioWrite write,
                   void* opaque) {
    impl_->mmio.add(base, size, read, write, opaque);
}

void Cpu::add_io(uint16_t first, uint16_t count, IoRead read, IoWrite write,
                 void* opaque) {
    impl_->exec.register_io_range(first, count, read, write, opaque);
}

void Cpu::set_interrupt_controller(IrqPending pending, IrqAcknowledge acknowledge,
                                   void* opaque) {
    Executor& exec = impl_->exec;
    exec.irq_check = pending;
    exec.irq_ack   = acknowledge;
    exec.irq_user  = opaque;
}

void Cpu::set_tick(Tick tick, uint32_t period, void* opaque) {
    Executor& exec = impl_->exec;
    exec.tick_fn      = tick;
    exec.tick_user    = opaque;
    exec.tick_period  = tick ? period : 0;
    exec.tick_counter = 0;
}

Registers Cpu::registers() const {
    const GuestContext& c = impl_->exec.ctx;
    Registers r;
    r.eax = c.gp[GP_EAX]; r.ecx = c.gp[GP_ECX]; r.edx = c.gp[GP_EDX]; r.ebx = c.gp[GP_EBX];
    r.esp = c.gp[GP_ESP]; r.ebp = c.gp[GP_EBP]; r.esi = c.gp[GP_ESI]; r.edi = c.gp[GP_EDI];
    r.eip = c.eip;  r.eflags = c.eflags;
    r.cr0 = c.cr0;  r.cr2 = c.cr2;  r.cr3 = c.cr3;  r.cr4 = c.cr4;
    r.fs_base = c.fs_base;  r.gs_base = c.gs_base;
    return r;
}

void Cpu::set_registers(const Registers& r) {
    Executor& exec = impl_->exec;
    GuestContext& c = exec.ctx;
    const bool cr0_changed = c.cr0 != r.cr0;
    const bool cr3_changed = c.cr3 != r.cr3;

    c.gp[GP_EAX] = r.eax; c.gp[GP_ECX] = r.ecx; c.gp[GP_EDX] = r.edx; c.gp[GP_EBX] = r.ebx;
    c.gp[GP_ESP] = r.esp; c.gp[GP_EBP] = r.ebp; c.gp[GP_ESI] = r.esi; c.gp[GP_EDI] = r.edi;
    c.eip = r.eip;  c.eflags = r.eflags | 0x2u;  // bit 1 always reads as 1
    c.virtual_if = (r.eflags & 0x200u) != 0;
    c.cr0 = r.cr0;  c.cr2 = r.cr2;  c.cr3 = r.cr3;  c.cr4 = r.cr4;
    c.fs_base = r.fs_base;  c.gs_base = r.gs_base;

    // Same invalidation as a guest MOV to CR0/CR3: translated code depends
    // on the paging mode, the soft TLB on the page tables.
    if (cr0_changed) {
        exec.tlb_flush_all();
        exec.reset_translations();
    } else if (cr3_changed) {
        exec.tlb_flush_all();
        exec.unlink_all();
    }
}

bool Cpu::read_virtual(uint32_t addr, void* dst, uint32_t size) {
    return impl_->exec.read_guest_block(addr, size, dst);
}

bool Cpu::write_virtual(uint32_t addr, const void* src, uint32_t size) {
    return impl_->exec.write_guest_block(addr, size, src);
}

StopReason Cpu::run(uint64_t max_traces) {
    Executor& exec = impl_->exec;
    switch (exec.run(exec.ctx.eip, max_traces)) {
    case RunExit::step_limit:     return StopReason::step_limit;
    case RunExit::yielded:        return StopReason::step_limit;  // HLE only; not reachable here
    case RunExit::exit_requested: return StopReason::exit_requested;
    case RunExit::halted:         break;
    }
    return StopReason::halted;
}

void Cpu::request_exit() { impl_->exec.request_exit(); }

void Cpu::set_insn_trace(InsnTrace mode) {
    switch (mode) {
    case InsnTrace::off:       impl_->exec.set_insn_trace(::InsnTrace::off); break;
    case InsnTrace::translate: impl_->exec.set_insn_trace(::InsnTrace::translate); break;
    case InsnTrace::execute:   impl_->exec.set_insn_trace(::InsnTrace::execute); break;
    }
}

} // namespace xermu
