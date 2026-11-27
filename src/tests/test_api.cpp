// Tests for the public xermu::Cpu interface.

#include "xermu/cpu.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("  %-52s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

constexpr uint32_t CODE = 0x1000;
constexpr uint32_t STACK = 0x8000;

void start(xermu::Cpu& cpu, const std::vector<uint8_t>& code) {
    cpu.load(CODE, code.data(), code.size());
    xermu::Registers r = cpu.registers();
    r.eip = CODE;
    r.esp = STACK;
    cpu.set_registers(r);
}

struct Device {
    uint32_t last_addr = 0, last_value = 0;  // last MMIO access
    unsigned last_size = 0;
    uint16_t last_port = 0;                  // last port access
    uint32_t last_port_value = 0;
};

uint32_t dev_read(uint32_t addr, unsigned size, void* opaque) {
    auto* d = static_cast<Device*>(opaque);
    d->last_addr = addr;
    d->last_size = size;
    return 0xCAFEF00Du;
}
void dev_write(uint32_t addr, uint32_t value, unsigned size, void* opaque) {
    auto* d = static_cast<Device*>(opaque);
    d->last_addr = addr; d->last_value = value; d->last_size = size;
}
uint32_t port_read(uint16_t port, unsigned, void* opaque) {
    static_cast<Device*>(opaque)->last_port = port;
    return 0x5Au;
}
void port_write(uint16_t port, uint32_t value, unsigned, void* opaque) {
    auto* d = static_cast<Device*>(opaque);
    d->last_port = port; d->last_port_value = value;
}

void test_basic_run() {
    std::printf("basic run\n");
    xermu::Cpu cpu;
    // mov eax, 42 ; mov ebx, eax ; add ebx, 8 ; hlt
    start(cpu, { 0xB8, 0x2A, 0, 0, 0, 0x89, 0xC3, 0x83, 0xC3, 0x08, 0xF4 });
    xermu::StopReason why = cpu.run(1000);
    xermu::Registers r = cpu.registers();
    check(why == xermu::StopReason::halted, "stops at HLT");
    check(r.eax == 42 && r.ebx == 50, "register results");
}

const char* name(xermu::MemoryMode mode) {
    return mode == xermu::MemoryMode::handlers ? "handlers" : "fastmem";
}

void test_mmio_and_io(xermu::MemoryMode mode) {
    std::printf("MMIO and port I/O (%s)\n", name(mode));
    xermu::Cpu cpu({mode});
    check(cpu.memory_mode() == mode, "requested memory mode is in effect");
    Device dev;
    cpu.add_mmio(0xFE000000u, 0x1000, dev_read, dev_write, &dev);
    cpu.add_io(0x80, 4, port_read, port_write, &dev);
    start(cpu, {
        0xA1, 0x10, 0x00, 0x00, 0xFE,              // mov eax, [0xFE000010]
        0x89, 0xC1,                                // mov ecx, eax
        0xC7, 0x05, 0x20, 0x00, 0x00, 0xFE,        // mov dword [0xFE000020], 0x12345678
              0x78, 0x56, 0x34, 0x12,
        0xE4, 0x82,                                // in al, 0x82
        0x88, 0xC2,                                // mov dl, al
        0xB0, 0x77,                                // mov al, 0x77
        0xE6, 0x83,                                // out 0x83, al
        0xF4,                                      // hlt
    });
    cpu.run(1000);
    xermu::Registers r = cpu.registers();
    check(r.ecx == 0xCAFEF00Du, "MMIO read reaches the callback");
    check(dev.last_addr == 0xFE000020u && dev.last_value == 0x12345678u &&
          dev.last_size == 4, "MMIO write reaches the callback");
    check((r.edx & 0xFF) == 0x5A, "IN reaches the port callback");
    check(dev.last_port == 0x83 && dev.last_port_value == 0x77, "OUT reaches the port callback");
}

void test_virtual_access() {
    std::printf("guest memory access\n");
    xermu::Cpu cpu;
    const char msg[] = "hello";
    check(cpu.write_virtual(0x2000, msg, sizeof msg), "write_virtual without paging");
    char back[sizeof msg] = {};
    check(cpu.read_virtual(0x2000, back, sizeof back) &&
          std::memcmp(back, msg, sizeof msg) == 0, "read_virtual round-trips");
    check(std::memcmp(cpu.ram() + 0x2000, msg, sizeof msg) == 0, "ram() is guest physical 0");
}

void test_request_exit(xermu::MemoryMode mode) {
    std::printf("request_exit from another thread (%s)\n", name(mode));
    xermu::Cpu cpu({mode});
    start(cpu, { 0x40, 0xEB, 0xFD });  // l: inc eax ; jmp l
    std::thread stopper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        cpu.request_exit();
    });
    xermu::StopReason why = cpu.run();  // no trace limit
    stopper.join();
    check(why == xermu::StopReason::exit_requested, "run() returns exit_requested");
    check(cpu.registers().eax > 0, "the loop ran");
}

void test_two_cpus(xermu::MemoryMode mode) {
    std::printf("two CPUs side by side (%s)\n", name(mode));
    xermu::Cpu a({mode}), b({mode});
    Device da, db;
    a.add_mmio(0xFE000000u, 0x1000, dev_read, dev_write, &da);
    b.add_mmio(0xFE000000u, 0x1000, dev_read, dev_write, &db);
    // mov dword [0xFE000004], ebx ; hlt   (ebx differs per CPU)
    const std::vector<uint8_t> code = { 0x89, 0x1D, 0x04, 0x00, 0x00, 0xFE, 0xF4 };
    start(a, code);
    start(b, code);
    xermu::Registers r = a.registers(); r.ebx = 111; a.set_registers(r);
    r = b.registers();                  r.ebx = 222; b.set_registers(r);
    std::thread tb([&] { b.run(1000); });
    a.run(1000);
    tb.join();
    check(da.last_value == 111 && db.last_value == 222,
          "each CPU's MMIO faults reach its own devices");
}

void test_ram_sizes(xermu::MemoryMode mode) {
    std::printf("RAM sizes (%s)\n", name(mode));
    for (uint32_t mb : {64u, 256u}) {
        const uint32_t size = mb << 20;
        xermu::Cpu cpu({mode, size});
        Device dev;
        cpu.add_mmio(size, 0x1000, dev_read, dev_write, &dev);  // right after RAM
        // mov dword [size-4], 0x12345678 ; mov eax, [size] ; hlt
        std::vector<uint8_t> code = { 0xC7, 0x05, 0, 0, 0, 0, 0x78, 0x56, 0x34, 0x12,
                                      0xA1, 0, 0, 0, 0, 0xF4 };
        uint32_t last = size - 4;
        std::memcpy(&code[2], &last, 4);
        std::memcpy(&code[11], &size, 4);
        start(cpu, code);
        cpu.run(1000);
        uint32_t ram_last;
        std::memcpy(&ram_last, cpu.ram() + last, 4);
        char what[64];
        std::snprintf(what, sizeof what, "%u MB: last RAM dword, then MMIO", mb);
        check(cpu.ram_size() == size && ram_last == 0x12345678u &&
              cpu.registers().eax == 0xCAFEF00Du && dev.last_addr == size, what);
    }
    if (mode == xermu::MemoryMode::fastmem) {
        // Xbox layout with 64 MB: the mirror at 0x0C000000 aliases RAM.
        xermu::Cpu cpu({mode, 64u << 20, /*xbox=*/true});
        std::memcpy(cpu.ram() + 0x100, "\x44\x33\x22\x11", 4);
        start(cpu, { 0xA1, 0x00, 0x01, 0x00, 0x0C, 0xF4 });  // mov eax, [0x0C000100]
        cpu.run(1000);
        check(cpu.registers().eax == 0x11223344u, "64 MB Xbox: RAM mirror at 0x0C000000");
    }
    bool threw = false;
    try { xermu::Cpu bad({mode, 1000}); } catch (const std::invalid_argument&) { threw = true; }
    check(threw, "invalid RAM size is rejected");
}

struct LogCapture {
    std::vector<std::string> lines;
    bool newline_inside = false;
    bool above_max      = false;
    xermu::LogLevel max = xermu::LogLevel::debug;
};

void capture_log(xermu::LogLevel level, const char* line, void* opaque) {
    auto* c = static_cast<LogCapture*>(opaque);
    c->lines.emplace_back(line);
    if (std::strchr(line, '\n')) c->newline_inside = true;
    if (int(level) > int(c->max)) c->above_max = true;
}

void test_log_handler() {
    std::printf("log handler\n");
    LogCapture cap;
    xermu::set_log_handler(capture_log, &cap);
    xermu::set_log_level(xermu::LogLevel::debug);
    { xermu::Cpu cpu; }  // logs its memory setup at info/debug level
    check(!cap.lines.empty(), "handler receives the core's messages");
    check(!cap.newline_inside, "lines arrive without newlines");

    cap.lines.clear();
    cap.max = xermu::LogLevel::warning;
    xermu::set_log_level(xermu::LogLevel::warning);
    { xermu::Cpu cpu; }
    check(!cap.above_max, "nothing above the maximum level is delivered");

    xermu::set_log_handler(nullptr);
}

} // namespace

int main() {
    test_log_handler();
    test_basic_run();
    test_virtual_access();
    for (auto mode : {xermu::MemoryMode::fastmem, xermu::MemoryMode::handlers}) {
        test_mmio_and_io(mode);
        test_request_exit(mode);
        test_two_cpus(mode);
        test_ram_sizes(mode);
    }
    std::printf("%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
