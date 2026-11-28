// A minimal machine built on the public xermu::Cpu interface:
//
//   * a debug console on port 0xE9 (each byte written is printed),
//   * a timer at MMIO 0xFED00000 that counts ticks and raises interrupt
//     vector 0x20; the guest acknowledges it by writing register +4,
//   * a guest program that prints a greeting, waits in HLT for three timer
//     interrupts and reads the timer's counter.
//
// Build: part of the Xermu build (XERMU_BUILD_EXAMPLES).  In your own
// project: add_subdirectory(Xermu) and target_link_libraries(app xermu_cpu).

#include "xermu/cpu.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

// ---- devices ---------------------------------------------------------------

void console_write(uint16_t /*port*/, uint32_t value, unsigned /*size*/, void* /*opaque*/) {
    std::putchar(int(value & 0xFF));
}

struct Timer {
    uint32_t ticks      = 0;      // register +0
    bool     pending    = false;  // interrupt requested, not yet accepted
    bool     in_service = false;  // accepted, not yet acknowledged by the guest
};

// Called by the core every `period` traces and while the guest is in HLT.
void timer_tick(void* opaque) {
    auto* t = static_cast<Timer*>(opaque);
    ++t->ticks;
    if (!t->in_service) t->pending = true;
}

uint32_t timer_read(uint32_t addr, unsigned /*size*/, void* opaque) {
    auto* t = static_cast<Timer*>(opaque);
    return (addr & 0xFFF) == 0 ? t->ticks : 0;
}

void timer_write(uint32_t addr, uint32_t /*value*/, unsigned /*size*/, void* opaque) {
    auto* t = static_cast<Timer*>(opaque);
    if ((addr & 0xFFF) == 4) t->in_service = false;   // end of interrupt
}

// The interrupt controller hooks: polled while the guest has IF set.
bool irq_pending(void* opaque) { return static_cast<Timer*>(opaque)->pending; }

uint8_t irq_acknowledge(void* opaque) {
    auto* t = static_cast<Timer*>(opaque);
    t->pending = false;
    t->in_service = true;
    return 0x20;                                       // IDT vector
}

// ---- guest -----------------------------------------------------------------

constexpr uint32_t CODE  = 0x1000;
constexpr uint32_t COUNT = 0x2000;   // interrupts taken (dword)
constexpr uint32_t IDTR  = 0x2010;   // LIDT operand
constexpr uint32_t IDT   = 0x3000;
constexpr uint32_t STACK = 0x8000;

// 32-bit flat code, loaded at CODE:
const uint8_t guest_code[] = {
    0x0F, 0x01, 0x1D, 0x10, 0x20, 0x00, 0x00,        // 1000  lidt [0x2010]
    0xBE, 0x38, 0x10, 0x00, 0x00,                    // 1007  mov esi, msg
    0xAC,                                            // 100C  print: lodsb
    0x84, 0xC0,                                      // 100D  test al, al
    0x74, 0x04,                                      // 100F  jz wait
    0xE6, 0xE9,                                      // 1011  out 0xE9, al
    0xEB, 0xF7,                                      // 1013  jmp print
    0xFB,                                            // 1015  wait: sti
    0xF4,                                            // 1016  hlt (until an interrupt)
    0x83, 0x3D, 0x00, 0x20, 0x00, 0x00, 0x03,        // 1017  cmp dword [0x2000], 3
    0x72, 0xF5,                                      // 101E  jb wait
    0xFA,                                            // 1020  cli
    0xA1, 0x00, 0x00, 0xD0, 0xFE,                    // 1021  mov eax, [0xFED00000]
    0xF4,                                            // 1026  hlt (IF clear: run() returns)
    0xFF, 0x05, 0x00, 0x20, 0x00, 0x00,              // 1027  isr: inc dword [0x2000]
    0xC7, 0x05, 0x04, 0x00, 0xD0, 0xFE,              // 102D  mov dword [0xFED00004], 1
          0x01, 0x00, 0x00, 0x00,
    0xCF,                                            // 1037  iretd
    'H', 'e', 'l', 'l', 'o', ' ', 'f', 'r', 'o', 'm', // 1038  msg
    ' ', 't', 'h', 'e', ' ', 'g', 'u', 'e', 's', 't', '\n', 0,
};
constexpr uint32_t ISR = 0x1027;

} // namespace

int main() {
    // 16 MB of RAM; MemoryMode::fastmem (the default) is the fast choice,
    // MemoryMode::handlers needs no host address-space tricks.
    xermu::Cpu cpu({xermu::MemoryMode::fastmem, 16u << 20});

    Timer timer;
    cpu.add_io(0xE9, 1, nullptr, console_write);
    cpu.add_mmio(0xFED00000u, 0x1000, timer_read, timer_write, &timer);
    cpu.set_interrupt_controller(irq_pending, irq_acknowledge, &timer);
    cpu.set_tick(timer_tick, 10000, &timer);

    // The program, its IDT (one interrupt gate) and the LIDT operand.
    cpu.load(CODE, guest_code, sizeof guest_code);
    const uint8_t gate[8] = { uint8_t(ISR), uint8_t(ISR >> 8), 0x08, 0x00,   // offset 15:0, CS
                              0x00, 0x8E, uint8_t(ISR >> 16), uint8_t(ISR >> 24) };
    cpu.load(IDT + 0x20 * 8, gate, sizeof gate);
    const uint8_t idtr[6] = { 0xFF, 0x07, uint8_t(IDT), uint8_t(IDT >> 8), 0x00, 0x00 };
    cpu.load(IDTR, idtr, sizeof idtr);

    xermu::Registers r = cpu.registers();
    r.eip = CODE;
    r.esp = STACK;
    r.eflags = 0x2;                                    // IF clear until the guest's STI
    cpu.set_registers(r);

    const xermu::StopReason why = cpu.run();

    r = cpu.registers();
    uint32_t taken = 0;
    std::memcpy(&taken, cpu.ram() + COUNT, 4);
    std::printf("stopped: %s, interrupts taken: %u, timer counter read by the guest: %u\n",
                why == xermu::StopReason::halted ? "halted" : "other", taken, r.eax);
    const bool ok = why == xermu::StopReason::halted && taken == 3 && r.eax >= 3;
    std::printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
