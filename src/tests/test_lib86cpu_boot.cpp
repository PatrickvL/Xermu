// Boots a mock nboxkrnl through the lib86cpu-compatible interface, set up
// the way nxbx sets up an Xbox: RAM plus the 0x80000000 contiguous-memory
// alias, the nboxkrnl host I/O ports as io_handlers_t, the kernel at
// VA 0x80400000 (PA 0x00400000), nboxkrnl's page tables (4 MB pages, the
// alias mirror and the self-map), and CR0/CR3/CR4 and the segments through
// regs_t.  The mock kernel checks the machine type, fetches the XBE path
// into its own memory, sends a debug string and uses its stack.

#include "lib86cpu.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  %-56s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

constexpr uint32_t RAM         = 64u << 20;
constexpr uint32_t KERNEL_TEXT = 0x80401000;   // VA; PA = VA - 0x80000000
constexpr uint32_t PAGE_DIR_PA = 0x0000F000;
constexpr uint32_t STACK_VA    = 0x80430000;

// Host side of nboxkrnl's port protocol (src/systems/microsoft/xbox/nboxkrnl_host.hpp has the
// full version for Xermu's own machine).
struct Host {
    cpu_t*      cpu = nullptr;
    std::string xbe_path = "\\Device\\CdRom0\\default.xbe";
    std::string debug_output;
    bool        aborted = false;
};

uint32_t host_read32(addr_t port, void* opaque) {
    auto* h = static_cast<Host*>(opaque);
    switch (port) {
    case 0x201: return 0;                                   // machine type: Xbox
    case 0x20D: return uint32_t(h->xbe_path.size());        // XBE path length
    default:    return 0;
    }
}

void host_write32(addr_t port, const uint32_t value, void* opaque) {
    auto* h = static_cast<Host*>(opaque);
    switch (port) {
    case 0x200: {                                           // debug string at VA `value`
        char buf[256] = {};
        mem_read_block_virt(h->cpu, value, sizeof buf - 1, reinterpret_cast<uint8_t*>(buf));
        h->debug_output += buf;
        break;
    }
    case 0x202:                                             // abort
        h->aborted = true;
        cpu_exit(h->cpu);
        break;
    case 0x20E:                                             // write the XBE path to VA `value`
        mem_write_block_virt(h->cpu, value, h->xbe_path.size(), h->xbe_path.data());
        break;
    default:
        break;
    }
}

// The mock kernel (NASM, ORG 0x80401000):
//     mov dx, 0x201 / in eax, dx / test eax, eax / jnz fail
//     mov dx, 0x20D / in eax, dx / cmp eax, 26 / jne fail
//     mov dx, 0x20E / mov eax, 0x80402000 / out dx, eax
//     cmp dword [0x80402000], '\Dev' / jne fail
//     cmp byte [0x80402000 + 25], 'e' / jne fail
//     mov dx, 0x200 / mov eax, msg / out dx, eax
//     mov esp, 0x80430000 / push 0x12345678 / pop ebx
//     cmp ebx, 0x12345678 / jne fail
//     xor eax, eax / hlt
//   fail: mov eax, 0xDEAD / hlt
//   msg: db "mock kernel up", 10, 0
const uint8_t mock_kernel[] = {
    0x66, 0xBA, 0x01, 0x02, 0xED, 0x85, 0xC0, 0x75, 0x49, 0x66, 0xBA, 0x0D,
    0x02, 0xED, 0x83, 0xF8, 0x1A, 0x75, 0x3F, 0x66, 0xBA, 0x0E, 0x02, 0xB8,
    0x00, 0x20, 0x40, 0x80, 0xEF, 0x81, 0x3D, 0x00, 0x20, 0x40, 0x80, 0x5C,
    0x44, 0x65, 0x76, 0x75, 0x29, 0x80, 0x3D, 0x19, 0x20, 0x40, 0x80, 0x65,
    0x75, 0x20, 0x66, 0xBA, 0x00, 0x02, 0xB8, 0x58, 0x10, 0x40, 0x80, 0xEF,
    0xBC, 0x00, 0x00, 0x43, 0x80, 0x68, 0x78, 0x56, 0x34, 0x12, 0x5B, 0x81,
    0xFB, 0x78, 0x56, 0x34, 0x12, 0x75, 0x03, 0x31, 0xC0, 0xF4, 0xB8, 0xAD,
    0xDE, 0x00, 0x00, 0xF4, 0x6D, 0x6F, 0x63, 0x6B, 0x20, 0x6B, 0x65, 0x72,
    0x6E, 0x65, 0x6C, 0x20, 0x75, 0x70, 0x0A, 0x00,
};

// nboxkrnl's page directory: identity 0-128 MB and the 0x80000000 mirror as
// 4 MB pages, and the self-map at 0xC0000000.
std::vector<uint32_t> page_directory() {
    std::vector<uint32_t> pd(1024, 0);
    for (uint32_t i = 0; i < 32; ++i) {
        pd[i]         = (i << 22) | 0xE3;
        pd[0x200 + i] = (0x80000000u + (i << 22)) | 0xE3;
    }
    pd[0x300] = PAGE_DIR_PA | 0x63;
    return pd;
}

} // namespace

int main() {
    std::printf("nboxkrnl boot through the lib86cpu interface\n");
    Host host;
    check(LC86_SUCCESS(cpu_new(RAM, host.cpu)), "cpu_new (64 MB)");
    cpu_t* cpu = host.cpu;
    check(LC86_SUCCESS(cpu_set_flags(cpu, CPU_ABORT_ON_HLT)), "cpu_set_flags(CPU_ABORT_ON_HLT)");
    check(LC86_SUCCESS(mem_init_region_ram(cpu, 0, RAM)), "mem_init_region_ram");
    check(LC86_SUCCESS(mem_init_region_alias(cpu, 0x80000000, 0, RAM)), "contiguous-memory alias");
    io_handlers_t ports{};
    ports.fnr32 = host_read32;
    ports.fnw32 = host_write32;
    check(LC86_SUCCESS(mem_init_region_io(cpu, 0x200, 0x11, true, ports, &host)), "host ports 0x200-0x210");

    const std::vector<uint32_t> pd = page_directory();
    check(LC86_SUCCESS(mem_write_block_phys(cpu, PAGE_DIR_PA, 4096, pd.data())), "page directory");
    check(LC86_SUCCESS(mem_write_block_phys(cpu, KERNEL_TEXT - 0x80000000u, sizeof mock_kernel, mock_kernel)),
          "kernel image");

    regs_t* r = get_regs_ptr(cpu);
    r->cr0 = 0x80000021;          // PE NE PG
    r->cr3 = PAGE_DIR_PA;
    r->cr4 = 0x00000610;          // PSE OSFXSR OSXMMEXCPT
    r->cs = 0x08; r->ds = r->es = r->ss = r->gs = 0x10; r->fs = 0x18;
    r->esp = r->ebp = STACK_VA;
    r->eflags = 0x2;              // IF clear: the kernel enables interrupts itself
    r->eip = KERNEL_TEXT;
    cpu_sync_state(cpu);

    const lc86_status st = cpu_run_until(cpu, 2'000'000);
    r = get_regs_ptr(cpu);
    check(st == lc86_status::success && !host.aborted, "kernel runs to its HLT");
    check(r->eax == 0, "mock kernel reports success (EAX = 0)");
    check(host.debug_output == "mock kernel up\n", "debug string through port 0x200");
    uint8_t path[32] = {};
    check(LC86_SUCCESS(mem_read_block_virt(cpu, 0x80402000, 26, path)) &&
          std::memcmp(path, host.xbe_path.data(), 26) == 0, "XBE path written into kernel memory");
    check(r->esp == STACK_VA && r->ebx == 0x12345678, "kernel stack at 0x80430000");
    cpu_free(cpu);

    std::printf("%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
