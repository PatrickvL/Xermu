// Xbox runs with device threads off must be deterministic: every clock the
// guest can read (TSC, PTIMER, KeQueryPerformanceCounter, KeQuerySystemTime)
// follows the device clock, not the host's.  Runs determinism.bin (see
// determinism.asm) twice per memory mode on fresh machines and requires the
// same hash of everything it read, and that each clock moved.
//
//   test_determinism <determinism.bin>

#include "xbox/hle/bootstrap.hpp"
#include "log.hpp"

#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace {

constexpr uint32_t LOAD_PA = 0x1000, RESULTS = 0x3000, STACK_TOP = 0x000A'0000u;

struct Result {
    bool     ok = false;   // ran to its PASS
    uint32_t hash = 0, tsc0 = 0, tsc1 = 0, pt0 = 0, pt1 = 0, qpc0 = 0, qpc1 = 0;
};

Result run_once(const std::vector<uint8_t>& bin, MemoryMode mode) {
    Result r;
    auto exec = std::make_unique<Executor>();
    exec->memory_mode = mode;
    xbox::XboxOptions opts;
    opts.device_threads = false;
    std::unique_ptr<xbox::XboxHardware> hw(xbox::xbox_setup(*exec, opts));
    exec->load_guest(LOAD_PA, bin.data(), bin.size());

    static constexpr uint32_t SENTINEL_EIP = 0xFFFF'FFFFu;
    exec->ctx.gp[GP_ESP] = STACK_TOP;
    std::memcpy(exec->ram + STACK_TOP, &SENTINEL_EIP, 4);
    exec->ctx.eflags  = 0x0000'0202;
    exec->ctx.fs_base = 0x0007'0000u;

    // The HLE kernel stubs, with kernel time on the device clock (as the
    // XBE boot path sets it up).
    auto heap = std::make_unique<xbe::XbeHeap>();
    xbe::write_hle_stubs(exec->ram);
    heap->reset();
    heap->device_clock = &hw->device_time;
    exec->hle_handler = xbe::default_hle_handler;
    exec->hle_user    = heap.get();

    RunExit why = exec->run(LOAD_PA, 50'000'000);
    for (int resumes = 0; why == RunExit::yielded && resumes < 1'000'000; ++resumes)
        why = exec->run(exec->ctx.eip, 50'000'000);
    r.ok = exec->ctx.halted && exec->ctx.gp[GP_EAX] == 0;
    uint32_t v[7];
    std::memcpy(v, exec->ram + RESULTS, sizeof v);
    r.hash = v[0]; r.tsc0 = v[1]; r.tsc1 = v[2]; r.pt0 = v[3]; r.pt1 = v[4]; r.qpc0 = v[5]; r.qpc1 = v[6];
    if (!r.ok)
        std::printf("  run stopped with EAX=%u at EIP=%08X\n", exec->ctx.gp[GP_EAX], exec->ctx.eip);
    hw->stop_device_threads();
    return r;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: test_determinism <determinism.bin>\n");
        return 2;
    }
    xlog::set_level(xlog::Level::warning);
    const std::vector<uint8_t> bin = xbox::read_file_to_vec(argv[1]);
    if (bin.empty()) {
        std::fprintf(stderr, "cannot read %s\n", argv[1]);
        return 2;
    }
    int failures = 0;
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        const char* name = mode == MemoryMode::fastmem ? "fastmem" : "handlers";
        const Result a = run_once(bin, mode), b = run_once(bin, mode);
        const bool same = a.ok && b.ok && a.hash == b.hash && a.tsc1 == b.tsc1 &&
                          a.pt1 == b.pt1 && a.qpc1 == b.qpc1;
        std::printf("  %-8s hash %08X / %08X  TSC %u..%u  PTIMER %u..%u  KeQPC %u..%u  %s\n",
                    name, a.hash, b.hash, a.tsc0, a.tsc1, a.pt0, a.pt1, a.qpc0, a.qpc1,
                    same ? "ok" : "FAIL");
        if (!same) ++failures;
    }
    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
