#pragma once
// ---------------------------------------------------------------------------
// xermu::Cpu — public interface of the Xermu x86-32 CPU core.
//
// Guest code runs almost natively on the x86-64 host: instructions are
// copied into JIT traces and only memory accesses, privileged instructions
// and control flow are rewritten.  Guest RAM is a single host allocation;
// physical addresses outside RAM go to the MMIO callbacks, and IN/OUT to the
// port I/O callbacks.
//
// Callbacks are plain function pointers with an opaque user pointer, so they
// can be bound to C code or to C++ objects alike.  Access sizes are 1, 2 or
// 4 bytes.
//
// A Cpu is not thread-safe, except for request_exit() and load(), which may
// be called from any thread while run() executes (a load over translated
// code takes effect at the CPU's next trace boundary): run() and every other
// member must be called from one thread at a time.  Several Cpu objects can
// exist in one process.
// ---------------------------------------------------------------------------

#include <cstddef>
#include <cstdint>
#include <memory>

namespace xermu {

using MmioRead  = uint32_t (*)(uint32_t addr, unsigned size, void* opaque);
using MmioWrite = void     (*)(uint32_t addr, uint32_t value, unsigned size, void* opaque);
using IoRead    = uint32_t (*)(uint16_t port, unsigned size, void* opaque);
using IoWrite   = void     (*)(uint16_t port, uint32_t value, unsigned size, void* opaque);

// Interrupt controller hooks, polled at trace boundaries while the guest has
// interrupts enabled: `pending` reports whether an interrupt is waiting,
// `acknowledge` accepts it and returns its IDT vector.
using IrqPending     = bool    (*)(void* opaque);
using IrqAcknowledge = uint8_t (*)(void* opaque);

// Called every `period` dispatched traces (and while the guest waits in HLT)
// so that devices can advance time and raise interrupts.
using Tick = void (*)(void* opaque);

// Log output of the core, process-wide.  The handler receives complete lines
// (without the trailing newline); the default handler writes to stderr.
// trace lines are diagnostic traces switched on by their own environment
// variable; the level threshold does not filter them.
enum class LogLevel { error, warning, info, debug, trace };
using LogHandler = void (*)(LogLevel level, const char* line, void* opaque);

// nullptr restores the default handler.
void set_log_handler(LogHandler handler, void* opaque = nullptr);
// Lines above `max_level` are dropped.  Default: LogLevel::warning.
void set_log_level(LogLevel max_level);

struct Registers {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t eip, eflags;
    uint32_t cr0, cr2, cr3, cr4;
    uint32_t fs_base, gs_base;
};

enum class MemoryMode {
    // Guest RAM, its aliases and MMIO share one host address window: RAM
    // accesses are single host instructions, MMIO accesses fault once and are
    // patched into callback calls.  Needs a free 4 GB (or 320 MB) range of
    // host address space; falls back to `handlers` if there is none.
    fastmem,
    // Every guest memory access calls into the core, which serves RAM
    // directly and everything else through the MMIO callbacks.  No host
    // address-space tricks; slower.
    handlers,
};

struct Config {
    MemoryMode memory = MemoryMode::fastmem;
    // Guest RAM at physical address 0: a multiple of 64 KB, at most 256 MB
    // (e.g. 64 or 128 MB for an Xbox).  Everything above it is MMIO.
    uint32_t   ram_size = 128u * 1024u * 1024u;
    // Machine properties and emulator options; leave them off for a
    // generic CPU.
    // The memory controller's RAM aliases (the MCPX's): RAM also at physical
    // 0x80000000 and 0xF0000000 in page walks, and the 64 MB RAM mirror at
    // 0x0C000000.
    bool ram_aliases = false;
    // Spin-loop heuristics that fast-forward delay and polling loops (speed).
    bool spin_fast_forward = false;
    // Halt on a return to 0xFFFFFFFF (and, under an HLE handler, on a jump
    // outside RAM below 0xF0000000).
    bool halt_sentinels = false;
    // Deprecated: true turns on all three above (the original Xbox's
    // settings).  Kept for source compatibility.
    bool xbox = false;
};

enum class StopReason {
    halted,          // the guest cannot continue (HLT with nothing to wake
                     // it, #UD, untranslatable code)
    step_limit,      // run()'s trace budget is used up
    exit_requested,  // request_exit() was called
};

class Cpu {
public:
    // Sets up guest RAM, the code cache and the host fault handler.
    // Throws std::runtime_error if the host cannot provide them.
    explicit Cpu(const Config& config = {});
    ~Cpu();
    Cpu(const Cpu&) = delete;
    Cpu& operator=(const Cpu&) = delete;

    // The memory mode in effect (fastmem may have fallen back to handlers).
    MemoryMode memory_mode() const;

    // Guest physical RAM, starting at physical address 0.
    uint8_t* ram();
    size_t   ram_size() const;

    // Copy into guest RAM, invalidating any translated code it overwrites.
    // May be called from another thread while run() executes (e.g. DMA).
    void load(uint32_t phys_addr, const void* src, size_t size);

    // Route physical accesses in [base, base + size) to the callbacks.
    void add_mmio(uint32_t base, uint32_t size, MmioRead read, MmioWrite write,
                  void* opaque = nullptr);

    // Route IN/OUT on ports [first, first + count) to the callbacks.
    void add_io(uint16_t first, uint16_t count, IoRead read, IoWrite write,
                void* opaque = nullptr);

    void set_interrupt_controller(IrqPending pending, IrqAcknowledge acknowledge,
                                  void* opaque = nullptr);
    void set_tick(Tick tick, uint32_t period, void* opaque = nullptr);

    Registers registers() const;
    void      set_registers(const Registers& regs);

    // Copy between a host buffer and guest *virtual* memory, using the
    // guest's page tables when paging is enabled.  Return false if a page is
    // not mapped (nothing is delivered to the guest).
    bool read_virtual(uint32_t addr, void* dst, uint32_t size);
    bool write_virtual(uint32_t addr, const void* src, uint32_t size);

    // Execute from the current EIP until the guest halts, `max_traces`
    // traces have run (0 = no limit), or request_exit() is called.
    StopReason run(uint64_t max_traces = 0);

    // Instruction trace, logged at LogLevel::info (raise the level with
    // set_log_level):  "8001CE37  F3A5  rep movsd".  Operands are formatted
    // when Xermu is built with XERMU_DISASM=ON, otherwise only the mnemonic.
    //   translate  each instruction once, when it is translated
    //   execute    every executed instruction, with the registers before it;
    //              runs one instruction per trace without linking (slow)
    // The XERMU_INSN_TRACE environment variable ("translate"/"execute") sets
    // it when the CPU is created.  Call only while run() is not executing.
    enum class InsnTrace { off, translate, execute };
    void set_insn_trace(InsnTrace mode);

    // Make run() return at the next trace boundary.  May be called from any
    // thread, e.g. a device or UI thread.  A request made while run() is not
    // executing makes the next run() return immediately.
    void request_exit();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace xermu
