// Xbox runs with device threads off must be deterministic: every clock the
// guest can read (TSC, PTIMER, KeQueryPerformanceCounter, KeQuerySystemTime)
// follows the device clock, not the host's.  Runs determinism.bin (see
// determinism.asm) twice per memory mode on fresh machines and requires the
// same hash of everything it read, and that each clock moved.
//
// With --tlb-sizes it runs tlb_time.bin (see tlb_time.asm, paging on) with
// the soft TLB cut down to 1, 16 and all its entries, and requires the same
// device time, to the step, and the same TSC: what the TLB holds is a host
// detail, and guest time must not follow it.
//
// With --host-variants it runs host_timing.bin (see host_timing.asm: cycle
// time, no HLE, paging, the PIT interrupting) as it is and with host-code
// variants: linking off, NOPs in front of every instruction's host code, a
// 2 MB code cache (frequent flushes).  Under cycle time guest timing is a
// function of the guest instructions alone, so every variant must give the
// same results, device time and steps.
//
//   test_determinism <determinism.bin>
//   test_determinism --tlb-sizes <tlb_time.bin>
//   test_determinism --host-variants [fastmem | handlers] <host_timing.bin>

#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "log.hpp"
#include "test_executor.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr uint32_t LOAD_PA = 0x1000, RESULTS = 0x3000, STACK_TOP = 0x000A'0000u;

struct Result {
    bool     ok = false;   // ran to its PASS
    uint32_t hash = 0, tsc0 = 0, tsc1 = 0, pt0 = 0, pt1 = 0, qpc0 = 0, qpc1 = 0;
    uint64_t device_time = 0;   // ticks
    uint32_t tick_steps = 0;    // steps into the next tick
};

// `tlb_entries`: soft TLB entries in use (0 = all).
Result run_once(const std::vector<uint8_t>& bin, MemoryMode mode, uint32_t tlb_entries = 0) {
    Result r;
    auto exec = make_test_executor();
    exec->memory_mode = mode;
    if (tlb_entries) exec->tlb.set_entries(tlb_entries);
    systems::xbox::XboxOptions opts;
    opts.device_threads = false;
    std::unique_ptr<systems::xbox::XboxHardware> hw(systems::xbox::xbox_setup(*exec, opts));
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
    systems::xbox::hle_kernel_time_setup(hw.get(), heap->boot_system_time);
    exec->hle_handler = xbe::default_hle_handler;
    exec->hle_user    = heap.get();

    RunExit why = exec->run(LOAD_PA, 50'000'000);
    for (int resumes = 0; why == RunExit::yielded && resumes < 1'000'000; ++resumes)
        why = exec->run(exec->ctx.eip, 50'000'000);
    r.ok = exec->ctx.halted && exec->ctx.gp[GP_EAX] == 0;
    uint32_t v[7];
    std::memcpy(v, exec->ram + RESULTS, sizeof v);
    r.hash = v[0]; r.tsc0 = v[1]; r.tsc1 = v[2]; r.pt0 = v[3]; r.pt1 = v[4]; r.qpc0 = v[5]; r.qpc1 = v[6];
    r.device_time = hw->device_time;
    r.tick_steps  = exec->tick_counter;
    if (!r.ok)
        std::printf("  run stopped with EAX=%u at EIP=%08X\n", exec->ctx.gp[GP_EAX], exec->ctx.eip);
    hw->stop_device_threads();
    return r;
}

// tlb_time.bin: results at RESULTS are TSC low, TSC high, checksum.
int tlb_sizes(const std::vector<uint8_t>& bin) {
    int failures = 0;
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        const char* name = mode == MemoryMode::fastmem ? "fastmem" : "handlers";
        const Result all = run_once(bin, mode);
        for (uint32_t n : { 1u, 16u, uint32_t(SoftTlb::SIZE) }) {
            const Result r = run_once(bin, mode, n);
            // (Result fields by offset: hash = TSC low, tsc0 = TSC high, tsc1 = checksum.)
            const bool same = all.ok && r.ok && r.hash == all.hash && r.tsc0 == all.tsc0 &&
                              r.tsc1 == all.tsc1 && r.device_time == all.device_time &&
                              r.tick_steps == all.tick_steps;
            std::printf("  %-8s %4u entries: device time %llu + %u steps, TSC %08X%08X, checksum %08X  %s\n",
                        name, n, (unsigned long long)r.device_time, r.tick_steps, r.tsc0, r.hash, r.tsc1,
                        same ? "ok" : "FAIL");
            if (!same) ++failures;
        }
        std::printf("  %-8s %4d entries: device time %llu + %u steps (the default)\n", name,
                    SoftTlb::SIZE, (unsigned long long)all.device_time, all.tick_steps);
    }
    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}

// host_timing.bin, as under a guest kernel: no HLE handler, cycle time.
// `flush_every`: a code-cache flush before every n-th trace build
// (Executor::flush_every_builds), whatever the host code's size.
struct Variant { const char* name; bool link; uint8_t pad; size_t cache; MemoryMode mode; bool paged = false;
                 uint32_t flush_every = 0; };

Result run_variant(const std::vector<uint8_t>& bin, const Variant& v) {
    Result r;
    auto exec = make_test_executor();
    exec->memory_mode = v.mode;
    exec->code_cache_bytes = v.cache;
    exec->flush_every_builds = v.flush_every;
    systems::xbox::XboxOptions opts;
    opts.device_threads = false;
    opts.cycle_time = true;
    std::unique_ptr<systems::xbox::XboxHardware> hw(systems::xbox::xbox_setup(*exec, opts));
    exec->link_traces  = v.link;
    exec->ctx.host_pad = v.pad;
    exec->load_guest(LOAD_PA, bin.data(), bin.size());
    exec->ctx.gp[GP_ESP] = STACK_TOP;
    exec->ctx.eflags = 0x0000'0002;
    // Paged fastmem (guest pages mapped at their VAs) reads the variable
    // at the first run().
#ifdef _WIN32
    _putenv_s("XERMU_PAGED_FASTMEM", v.paged ? "1" : "0");
#else
    setenv("XERMU_PAGED_FASTMEM", v.paged ? "1" : "0", 1);
#endif
    const RunExit why = exec->run(LOAD_PA, 2'000'000'000);
    if (v.paged && v.mode == MemoryMode::fastmem && !exec->vwin_on())
        std::printf("  %s: paged fastmem not available on this host (soft TLB)\n", v.name);
    r.ok = why != RunExit::step_limit && exec->ctx.halted && exec->ctx.gp[GP_EAX] == 0;
    uint32_t res[4];
    std::memcpy(res, exec->ram + RESULTS, sizeof res);
    r.hash = res[0]; r.tsc0 = res[1]; r.tsc1 = res[2]; r.pt0 = res[3];
    r.device_time = hw->device_time;
    r.tick_steps  = exec->tick_counter;
    if (!r.ok)
        std::printf("  %s: stopped with EAX=%u at EIP=%08X\n", v.name, exec->ctx.gp[GP_EAX], exec->ctx.eip);
    hw->stop_device_threads();
    return r;
}

// A deadline per variant (XERMU_VARIANT_DEADLINE seconds, default 45): a
// variant that hangs or crawls fails with its name, before ctest's timeout
// kills the whole test without one.
class VariantDeadline {
public:
    VariantDeadline(const char* mode, const char* name) : mode_(mode), name_(name) {
        const char* e = std::getenv("XERMU_VARIANT_DEADLINE");
        const int s = e ? std::atoi(e) : 0;
        const auto limit = std::chrono::seconds(s > 0 ? s : 45);
        watchdog_ = std::thread([this, limit] {
            std::unique_lock<std::mutex> lock(m_);
            if (!cv_.wait_for(lock, limit, [this] { return done_; })) {
                std::printf("  %s %s: no result after %lld s: FAIL (deadline)\n", mode_, name_,
                            (long long)limit.count());
                std::fflush(stdout);
                std::_Exit(1);
            }
        });
    }
    ~VariantDeadline() {
        { std::lock_guard<std::mutex> lock(m_); done_ = true; }
        cv_.notify_one();
        watchdog_.join();
    }
private:
    const char* mode_;
    const char* name_;
    std::mutex m_;
    std::condition_variable cv_;
    bool done_ = false;
    std::thread watchdog_;
};

// `only`: one memory mode by name, or nullptr for both.
int host_variants(const std::vector<uint8_t>& bin, const char* only) {
    int failures = 0;
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) {
        const char* mname = mode == MemoryMode::fastmem ? "fastmem" : "handlers";
        if (only && std::strcmp(only, mname) != 0) continue;
        const Variant vs[] = {
            { "default",  true,  0,  0,          mode },
            { "no links", false, 0,  0,          mode },
            { "pad 7",    true,  7,  0,          mode },
            { "pad 61",   true,  61, 0,          mode },
            { "2 MB cache", true, 0, size_t(2) << 20, mode },
            { "paged",    true,  0,  0,          mode, true },
            { "paged, no links", false, 13, 0,   mode, true },
            // Flushes every few rounds (the rewritten functions' traces are
            // built each round), also between a rewritten function's run
            // and its next rewrite.
            { "flushes",  true,  0,  0,          mode, false, 60 },
            { "paged, flushes", true, 0, 0,      mode, true,  60 },
        };
        Result base{};
        for (const Variant& v : vs) {
            std::printf("  %-8s %-10s: start\n", mname, v.name);
            std::fflush(stdout);
            const auto t0 = std::chrono::steady_clock::now();
            Result r;
            {
                const VariantDeadline deadline(mname, v.name);
                r = run_variant(bin, v);
            }
            const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (&v == vs) base = r;
            // (Result fields: hash = checksum, tsc0 = interrupt hash, tsc1 = interrupts, pt0 = TSC.)
            const bool same = base.ok && r.ok && r.hash == base.hash && r.tsc0 == base.tsc0 &&
                              r.tsc1 == base.tsc1 && r.pt0 == base.pt0 &&
                              r.device_time == base.device_time && r.tick_steps == base.tick_steps;
            std::printf("  %-8s %-10s: checksum %08X, irq hash %08X, %u irqs, TSC %08X, device time %llu + %u, "
                        "%.2f s  %s\n",
                        mname, v.name, r.hash, r.tsc0, r.tsc1, r.pt0, (unsigned long long)r.device_time,
                        r.tick_steps, secs, same ? "ok" : "FAIL");
            std::fflush(stdout);
            if (!same) ++failures;
        }
    }
    std::printf("%s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    const bool tlb = argc >= 3 && std::strcmp(argv[1], "--tlb-sizes") == 0;
    const bool host = argc >= 3 && std::strcmp(argv[1], "--host-variants") == 0;
    const char* only = host && argc >= 4 ? argv[2] : nullptr;
    if (argc < 2 || (argc >= 3 && !tlb && !host) || argc > (only ? 4 : 3) ||
        (only && std::strcmp(only, "fastmem") != 0 && std::strcmp(only, "handlers") != 0)) {
        std::fprintf(stderr, "usage: test_determinism [--tlb-sizes | --host-variants [fastmem | handlers]] <bin>\n");
        return 2;
    }
    xlog::set_level(xlog::Level::warning);
    const std::vector<uint8_t> bin = systems::xbox::read_file_to_vec(argv[argc - 1]);
    if (bin.empty()) {
        std::fprintf(stderr, "cannot read %s\n", argv[argc - 1]);
        return 2;
    }
    if (tlb) return tlb_sizes(bin);
    if (host) return host_variants(bin, only);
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
