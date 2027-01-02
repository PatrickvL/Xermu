// test_nv2a_render_thread — the NV2A render thread's handoff and sync points
// (XERMU_VK_RENDER_THREAD=1: Nv2aRenderWorker, nv2a_render_worker.hpp, and
// the lag model's thread mode, Nv2aLagModelT in nv2a_vk_frame.hpp).
//
// 1. The job queue: jobs run in the order posted, wait(seq) returns once
//    job seq and all before it are done, inline without a thread, stop()
//    finishes what is queued.
// 2. Thread on == thread off.  A guest is played from a seed against the lag
//    model over the CPU parser (no GPU: a renderer of the parser only):
//    generated push buffers (nv2a_pushbuf_gen.hpp), kicks, trap
//    acknowledgements, INCREMENT READ_3D, guest writes of the pusher's
//    registers (barriers) and RDI-style reads of the parser's state, with
//    device time advancing and the event queue committing.  The guest acts
//    on guest-visible state only.  After every step the guest-visible state
//    (GET, REF, SUBROUTINE, the flip counters, the trap registers, the idle
//    and busy bits, PGRAPH 0xB10, the method mirrors, the fence words in
//    RAM) is logged; the logs of the thread off, on, and on with a renderer
//    that takes a random time per run must be the same, dword for dword.
// 3. The sync points one by one: a commit that is due before its job is
//    done waits for it; a barrier waits for all jobs and commits; a sync
//    (the RDI access, a store into a watched page) waits for all jobs and
//    commits nothing; stop_thread() finishes the queued jobs.
// 4. A job that disagrees with the scanner: counted, and the next input
//    starts over from what the parser committed.
// 5. A flip stall: the registers as the console shows them.
// 6. The GPU time model (Nv2aLagModelT::resolve) over pixel records the
//    renderer prices late: the guest sees the same as with the counts back
//    at once, thread off or on; a commit reads them only once PTIMER has
//    reached its lower bound.
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>
#include "gpu/nv2a_cpu_pusher.hpp"
#include "gpu/nv2a_render_worker.hpp"
#include "gpu/nv2a_vk_frame.hpp"
#include "nv2a_pushbuf_gen.hpp"

using namespace systems::xbox;
using namespace nv2a_gen;

namespace {

int g_bad = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    if (g_bad < 30) std::printf("FAIL %s\n", what);
    ++g_bad;
}

// ---------------------------------------------------------------------------
// 1. The job queue.
struct WorkerLog {
    std::vector<int> order;
    int delay_us = 0;
};
void worker_job(void* user, void* job) {
    auto* log = static_cast<WorkerLog*>(user);
    if (log->delay_us) std::this_thread::sleep_for(std::chrono::microseconds(log->delay_us));
    log->order.push_back(*static_cast<int*>(job));
}

void test_worker() {
    int ids[64];
    for (int i = 0; i < 64; ++i) ids[i] = i;
    {   // inline: the job runs inside post()
        Nv2aRenderWorker w;
        WorkerLog log;
        w.set_inline(worker_job, &log);
        check(!w.threaded() && w.idle(), "worker: no thread, idle at the start");
        const uint64_t s1 = w.post(&ids[1]);
        check(s1 == 1 && log.order.size() == 1 && w.done(1) && w.idle(), "worker: an inline job is done when post returns");
        check(!w.wait(s1), "worker: nothing to wait for inline");
    }
    for (int64_t spin_ns : {int64_t(0), int64_t(200000)}) {
        Nv2aRenderWorker w;
        WorkerLog log;
        log.delay_us = 300;
        bool started = false;
        struct Ctx { WorkerLog* log; bool* started; } ctx{&log, &started};
        w.start([](void* u, void* job) { worker_job(static_cast<Ctx*>(u)->log, job); }, &ctx,
                [](void* u) { *static_cast<Ctx*>(u)->started = true; }, spin_ns);
        check(w.threaded() && !w.on_worker_thread(), "worker: threaded; the poster is not the worker");
        uint64_t last = 0;
        for (int i = 0; i < 20; ++i) last = w.post(&ids[i]);
        check(last == 20 && w.posted() == 20, "worker: sequence numbers count from 1");
        const bool waited = w.wait(5);
        check(w.done(5) && log.order.size() >= 5, "worker: wait(5) returns with jobs 1..5 done");
        check(waited, "worker: the wait for a slow job waited");
        w.wait_idle();
        check(w.idle() && log.order.size() == 20, "worker: wait_idle: all done");
        check(w.marked(20) && !w.wait_marked(20), "worker: done jobs count as marked");
        bool in_order = true;
        for (int i = 0; i < 20; ++i) in_order = in_order && log.order[size_t(i)] == i;
        check(in_order, "worker: jobs ran in the order posted");
        check(started, "worker: the start hook ran on the thread");
        // stop() finishes what is queued, and the worker is inline again.
        for (int i = 20; i < 30; ++i) w.post(&ids[i]);
        w.stop();
        check(log.order.size() == 30 && w.idle() && !w.threaded(), "worker: stop finishes the queued jobs");
        w.set_inline(worker_job, &log);
        log.delay_us = 0;
        check(w.post(&ids[30]) == 31 && log.order.back() == 30, "worker: inline after stop, the numbering goes on");
    }
    {   // wake_service: the service runs on the worker, idle or between jobs
        Nv2aRenderWorker w;
        WorkerLog log;
        static std::atomic<int> served{0};
        static std::atomic<size_t> jobs_at_service{0};
        static std::atomic<bool> gate{false};   // job 3 runs until the wake is posted
        static WorkerLog* lp = nullptr;
        lp = &log;
        w.set_service([](void*) { jobs_at_service = lp->order.size(); ++served; });
        w.start([](void* u, void* job) {
            if (*static_cast<int*>(job) == 2)
                while (!gate.load()) std::this_thread::yield();
            worker_job(u, job);
        }, &log);
        w.wake_service();
        // Bounded by condition, not by a time budget: 10 s only guards a hang.
        for (int i = 0; i < 10000 && served.load() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        check(served.load() == 1, "worker: an idle worker serves a wake at once");
        for (int i = 0; i < 10; ++i) w.post(&ids[i]);
        w.wait(2);
        w.wake_service();   // jobs 1-2 are done; job 3 cannot end before the gate opens
        gate = true;
        w.wait_idle();      // the service ran before job 4, so it is counted here
        check(served.load() == 2 && (jobs_at_service.load() == 2 || jobs_at_service.load() == 3),
              "worker: a wake is served between jobs, before the queue ends");
        w.stop();
    }
}

// ---------------------------------------------------------------------------
// The lag model over the CPU parser only.
struct ParserRenderer {
    using PusherRegs = Nv2aVkRenderer::PusherRegs;
    std::vector<uint32_t> state = std::vector<uint32_t>(GpuBufferLayout::TOTAL_SIZE / 4);
    uint8_t* guest_ram = nullptr;
    uint32_t ram_bytes = 0;
    void* state_ptr = nullptr;
    Nv2aCpuPusher cpu_parser;
    uint32_t frame = 0;
    // A run takes this long (its random part from a generator of its own:
    // host time only).
    int delay_us = 0;
    Rng delay_rng{12345};
    int after_parse_us = 0;   // (as the GPU's part of a run: after the parse hook)
    // The run that reaches this GET ends 8 bytes short of it instead (once):
    // the scanner then disagrees with the parser.
    uint32_t short_at = 0;
    // The run that reaches this GET leaves another REF than the methods set (once): the scanner's
    // effects then differ from the parser's, the stop agreeing.
    uint32_t ref_off_at = 0;
    // (While set: a run waits before it parses.)
    std::atomic<bool> hold{false};
    // (Nv2aVkRenderer's: the render thread marks a job's parse done.)
    void (*parsed_hook)(void* user, bool no_draw_open) = nullptr;
    void* parsed_user = nullptr;
    uint64_t parsed_calls = 0;
    // (And once its results are final, before its GPU part: after_parse_us.)
    void (*ready_hook)(void* user, const PusherRegs& regs) = nullptr;
    uint64_t ready_calls = 0;
    // (Nv2aVkRenderer's deferred render end: none here.)
    bool defer_drain = false;
    std::atomic<uint64_t> gpu_done_mt{0};
    bool gpu_pending_mt() { return false; }
    // (Nv2aTexCache's copied pages, Nv2aPageCopies: a texture's sizes, as a
    // swizzled 32-bit 2D texture's; the parse of a run with read_n set
    // reads RAM [read_at, + read_n) as a snapshot does, into `seen`.)
    struct TexCache {
        Nv2aPageCopies cow;
        static bool texture_source(uint32_t fmt, uint32_t off, uint32_t, uint32_t, uint32_t, uint32_t ram_bytes,
                                   uint32_t& lo, uint32_t& size, uint32_t& pal_lo) {
            lo = off & (ram_bytes - 1);
            size = 4u << (NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_U) + NV_GET(fmt, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_V));
            pal_lo = ~0u;
            return true;
        }
        bool cow_sizes(uint32_t fmt, uint32_t off, uint32_t c1, uint32_t pal, uint32_t rect, uint32_t ram_bytes,
                       uint32_t& src, uint32_t& dws) const {
            uint32_t lo, size, pal_lo;
            texture_source(fmt, off, c1, pal, rect, ram_bytes, lo, size, pal_lo);
            src = size + 8;
            dws = size / 4 + 16;
            return true;
        }
    } texcache;
    uint32_t read_at = 0, read_n = 0;
    std::vector<uint8_t> seen;
    // The GPU time model's pixel records (Nv2aVkRenderer::cost_batches),
    // faked: with cost_ns set a render adds vertex_ns to the clock before it
    // parses and, if it wrote a timestamp, leaves a record of its fence writes whose pixel time
    // follows from where it stopped (the same every play), priced a random
    // time up to cost_late_us later (host time: late counts).
    uint32_t cost_ns = 0, vertex_ns = 0;
    int cost_late_us = 0;
    Rng late_rng{777};
    std::mutex cost_m;
    std::deque<Nv2aCostBatch> costs;
    std::deque<std::chrono::steady_clock::time_point> cost_at;
    uint64_t cost_id0 = 0;
    const uint64_t* clock = nullptr;
    uint64_t first_apply_at = ~0ull;   // (the device time of the first cost_apply)
    uint64_t cost_end() { std::lock_guard<std::mutex> g(cost_m); return cost_id0 + costs.size(); }
    bool cost_done(uint64_t end) {
        std::lock_guard<std::mutex> g(cost_m);
        const auto now = std::chrono::steady_clock::now();
        for (uint64_t k = cost_id0; k < end && k - cost_id0 < costs.size(); ++k)
            if (cost_at[k - cost_id0] > now) return false;
        return true;
    }
    uint64_t cost_apply(uint64_t b0, uint64_t b1, std::vector<Nv2aFenceWrite>& log) {
        if (first_apply_at == ~0ull && clock) first_apply_at = *clock;
        std::unique_lock<std::mutex> g(cost_m);
        b1 = std::min<uint64_t>(b1, cost_id0 + costs.size());
        if (b1 <= cost_id0) return 0;
        b0 = std::max(b0, cost_id0);
        const auto at = cost_at[b1 - cost_id0 - 1];
        g.unlock();
        std::this_thread::sleep_until(at);
        g.lock();
        const auto first = costs.begin() + ptrdiff_t(b0 - cost_id0), last = costs.begin() + ptrdiff_t(b1 - cost_id0);
        const uint64_t sum = nv2a_cost_apply(first, last, log);
        cost_at.erase(cost_at.begin(), cost_at.begin() + ptrdiff_t(b1 - cost_id0));
        costs.erase(costs.begin(), last);
        cost_id0 = b1;
        return sum;
    }
    void wait_gpu_mt(uint64_t) {}
    void wait_gpu_idle_mt() {}

    PfifoControlBlock* ctl() {
        return reinterpret_cast<PfifoControlBlock*>(reinterpret_cast<uint8_t*>(state.data()) + GpuBufferLayout::CTL_OFFSET);
    }
    void init(uint8_t* ram, uint32_t bytes) {
        guest_ram = ram;
        ram_bytes = bytes;
        Nv2aVkRenderer::power_on_state(state.data());
        state_ptr = state.data();
        cpu_parser.state_dwords = GpuBufferLayout::TOTAL_SIZE / 4;
        cpu_parser.refresh[0] = {GpuBufferLayout::CTL_OFFSET / 4, GpuBufferLayout::CTL_SIZE / 4};
        cpu_parser.refresh_n = 1;
    }
    // As Nv2aVkRenderer::render sets a run up and takes its results (the
    // raster passes left out: the generated push buffers draw nothing).
    void render(PusherRegs& regs) {
        PfifoControlBlock* c = ctl();
        c->dma_put = regs.dma_put;
        c->dma_get = regs.dma_get;
        c->dma_base = regs.dma_base & (ram_bytes - 1);
        c->subroutine = regs.subroutine;
        c->ramht = regs.ramht;
        c->pramin_base = regs.pramin_base;
        c->ram_size = ram_bytes;
        c->dirty_count = 0;
        c->pgraph_surface = regs.pgraph_surface;
        c->pgraph_debug7 = regs.pgraph_debug7;
        for (int i = 0; i < 16; ++i) c->pfb_tiles[i] = regs.tiles[i];
        c->dma_limit = regs.dma_limit;
        const uint64_t input_ns = uint64_t(regs.ptimer_hi) << 32 | regs.ptimer_lo;
        uint64_t clock_ns = uint64_t(c->ptimer_hi) << 32 | c->ptimer_lo;
        if (!cost_ns || clock_ns < input_ns) clock_ns = input_ns;
        c->ptimer_lo = uint32_t(clock_ns);
        c->ptimer_hi = uint32_t(clock_ns >> 32);
        c->clear_slots = PfifoControlBlock::CLEAR_SLOTS;
        c->trap_pending = 0;
        c->status = c->dma_put != regs.dma_get || c->cache1_count != 0 ? 1 : 0;
        if (!c->status) return;
        if (delay_us) std::this_thread::sleep_for(std::chrono::microseconds(delay_rng.below(uint32_t(delay_us) + 1)));
        while (hold.load()) std::this_thread::sleep_for(std::chrono::microseconds(200));
        const size_t fence0 = cpu_parser.fence_log ? cpu_parser.fence_log->size() : 0;
        if (cost_ns && cpu_parser.fence_log) {
            clock_ns += vertex_ns;
            c->ptimer_lo = uint32_t(clock_ns);
            c->ptimer_hi = uint32_t(clock_ns >> 32);
        }
        for (int i = 0; c->status == 1 && i < 64; ++i) {
            c->loop_budget = 0;
            cpu_parser.dispatch(state.data(), guest_ram, ram_bytes, ++frame);
            c->dirty_count = 0;
        }
        // (A render that wrote a report's timestamp stands for one that drew: such a run is never the
        // scanner's, whose runs have no draws and take no time of their own.)
        auto timed = [&] {
            for (size_t i = fence0; i < cpu_parser.fence_log->size(); ++i)
                if ((*cpu_parser.fence_log)[i].kind == Nv2aFenceWrite::TIME_LO) return true;
            return false;
        };
        if (cost_ns && cpu_parser.fence_log && timed()) {
            Nv2aCostBatch b;
            b.draws = 1;
            b.fence0 = fence0;
            b.fence1 = cpu_parser.fence_log->size();
            b.prefix = {0, cost_ns + (c->dma_get * 2654435761u) % cost_ns};
            b.done = true;
            const auto at = std::chrono::steady_clock::now() +
                            std::chrono::microseconds(cost_late_us ? late_rng.below(uint32_t(cost_late_us) + 1) : 0);
            std::lock_guard<std::mutex> g(cost_m);
            costs.push_back(std::move(b));
            cost_at.push_back(at);
        }
        if (read_n && c->status == 0) {
            seen.assign(guest_ram + read_at, guest_ram + read_at + read_n);
            texcache.cow.patch(seen.data(), read_at, read_at + read_n);
        }
        if (parsed_hook && c->status != 1) { ++parsed_calls; parsed_hook(parsed_user, !Nv2aVkRenderer::draw_open(state.data())); }
        if (short_at && c->dma_get == short_at) {
            c->dma_get -= 8;
            short_at = 0;
        }
        if (ref_off_at && c->dma_get == ref_off_at) {
            c->ref = 0x5EED;
            c->ref_seen |= 1;
            ref_off_at = 0;
        }
        Nv2aVkRenderer::regs_from_ctl(regs, c);
        if (ready_hook && c->status != 1) { ++ready_calls; ready_hook(parsed_user, regs); }
        if (after_parse_us) std::this_thread::sleep_for(std::chrono::microseconds(after_parse_us));
    }
};

struct Machine {
    std::vector<uint8_t> ram = std::vector<uint8_t>(RAM);
    ParserRenderer r;
    std::unique_ptr<Nv2aState> nvp = std::make_unique<Nv2aState>();
    Nv2aState& nv = *nvp;
    DeviceEventQueue events;
    uint64_t time = 0;
    Nv2aLagModelT<ParserRenderer> lag;

    void w32(uint32_t a, uint32_t v) { memcpy(ram.data() + a, &v, 4); }
    uint32_t r32(uint32_t a) const { uint32_t v; memcpy(&v, ram.data() + a, 4); return v; }

    // `cost_ns`: the GPU time model, with ParserRenderer's faked pixel records.
    Machine(bool threaded, int delay_us, uint32_t cost_ns = 0, int late_us = 0) {
        r.init(ram.data(), RAM);
        r.delay_us = delay_us;
        r.cost_ns = cost_ns;
        r.cost_late_us = late_us;
        r.clock = &time;
        // RAMHT: handle → instance (class in its first dword), as test_nv2a_fetch.
        const struct { uint32_t handle, inst, cls; } objs[] = {
            {0x11, 0x2000, 0x97}, {0x22, 0x2010, 0x44}, {0x33, 0x2020, 0x62}, {0x44, 0x2030, 0x97}, {0x55, 0x2040, 0x02},
        };
        for (const auto& o : objs) {
            const uint32_t e = 0x1000 + o.handle * 8;   // its hashed entry (nv2a_ramht.glsl: a handle below 512 hashes to itself)
            w32(PRAMIN + e, o.handle);
            w32(PRAMIN + e + 4, 0x80000000u | (o.inst >> 4));
            w32(PRAMIN + o.inst, o.cls);
        }
        w32(PRAMIN + 0x2040 + 8, SEM);       // the DMA object 0x55: the semaphore / notifier target
        w32(PRAMIN + 0x2060, 0x02);          // the push buffer's DMA object: base PB_BASE, no limit
        w32(PRAMIN + 0x2060 + 8, PB_BASE);
        nv.pramin_ram = ram.data();
        nv.pramin_ram_base = PRAMIN;
        nv.pramin_ram_size = 0x100000;
        nv.ram_bytes = RAM;
        nv.device_clock = &time;
        nv.device_clock_hz = uint32_t(DEVICE_TICKS_PER_SECOND);
        nv.pfifo_regs[pfifo::RAMHT / 4] = RAMHT_REG;
        nv.pfifo_regs[pfifo::CACHE1_DMA_INSTANCE / 4] = 0x2060 >> 4;
        nv.pgraph_regs[pgraph_ctl::SURFACE / 4] = 0x30000000;   // modulo 3
        nv.pgraph_regs[pgraph_ctl::FIFO / 4] = 1;
        // PGRAPH holds channel 0 (else the first method raises CONTEXT_SWITCH).
        nv.pgraph_regs[pgraph_ctl::CTX_CONTROL / 4] = NV_PLACE(NV_PGRAPH_CTX_CONTROL_DEVICE_ENABLED) | NV_PLACE(NV_PGRAPH_CTX_CONTROL_CHID_VALID);
        lag.install(r, nv, events, &time, nullptr, threaded);
        lag.gpu_cost = cost_ns != 0;
        // (With the model: every GET_REPORT writes its report with its timestamp, into the logged words.)
        if (cost_ns) r.state[GpuBufferLayout::PGRAPH_STATE_OFFSET / 4 + NV097_SET_CONTEXT_DMA_REPORT_SLOT] = 0x55;
    }

    // The guest's MMIO writes, as nv2a_write makes them.
    void kick(uint32_t put) {
        nv.pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] = put;
        nv.pfifo_regs[pfifo::CACHE1_DMA_PUSH / 4] |= pfifo::DMA_PUSH_ENABLE;
        nv.pfifo_regs[pfifo::CACHE1_PUSH0 / 4] |= 1;
        nv.pusher_input(nv.lag_user, Nv2aState::INPUT_KICK);
    }
    void ack_trap() {
        nv.pgraph_regs[pgraph_ctl::INTR / 4] &= ~pgraph_ctl::INTR_ERROR;
        nv.pgraph_regs[pgraph_ctl::FIFO / 4] |= 1;   // (a method error took FIFO access away)
        if (nv.pgraph_trap_pending) nv.resume_fifo(Nv2aS0Stats::REL_INTR_ACK);
    }
    void increment() {
        uint32_t& s = nv.pgraph_regs[pgraph_ctl::SURFACE / 4];
        s = Nv2aStallScanner::increment_read(s);
        nv.resume_fifo(Nv2aS0Stats::REL_INCREMENT);
    }
    // The guest's handler of a pusher error (the generator's parse errors),
    // as pbkit's: DMA_STATE cleared, GET past the command, the interrupt
    // acknowledged.
    bool pusher_error_visible() const { return (nv.pfifo_regs[pfifo::INTR / 4] & pfifo::INTR_DMA_PUSHER) != 0; }
    void ack_pusher_error() {
        nv.pusher_barrier(nv.lag_user, true);
        nv.pfifo_regs[pfifo::CACHE1_DMA_STATE / 4] = 0;
        nv.dma_state_written = true;
        nv.set_dma_get(nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] + 4);
        nv.pfifo_regs[pfifo::INTR / 4] &= ~pfifo::INTR_DMA_PUSHER;
        nv.update_irq();
        nv.pusher_input(nv.lag_user, Nv2aState::INPUT_REG);
    }
    // A write of a pusher register (here: DMA_PUSH rewritten with its value).
    void write_pusher_reg() {
        nv.pusher_barrier(nv.lag_user, true);
        nv.pusher_input(nv.lag_user, Nv2aState::INPUT_REG);
    }
    void advance(uint64_t ticks) {
        // (Tick by tick, as the hardware's device tick commits.)
        for (uint64_t i = 0; i < ticks; ++i) {
            ++time;
            if (events.has_due(time)) events.commit(time);
        }
    }
    bool trap_visible() const { return (nv.pgraph_regs[pgraph_ctl::INTR / 4] & pgraph_ctl::INTR_ERROR) != 0; }

    void snapshot(std::vector<uint32_t>& log) const {
        log.push_back(uint32_t(time));
        log.push_back(nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4]);
        log.push_back(nv.pfifo_regs[pfifo::CACHE1_REF / 4]);
        log.push_back(nv.pfifo_regs[pfifo::CACHE1_DMA_SUBROUTINE / 4]);
        log.push_back(nv.pfifo_regs[pfifo::CACHE1_STATUS / 4]);
        log.push_back(nv.pfifo_regs[pfifo::CACHE1_DMA_STATE / 4]);
        log.push_back(nv.pfifo_regs[pfifo::CACHE1_DMA_DCOUNT / 4]);
        log.push_back(nv.pfifo_regs[pfifo::CACHE1_DMA_GET_JMP_SHADOW / 4]);
        log.push_back(nv.pfifo_regs[pfifo::CACHE1_DMA_DATA_SHADOW / 4]);
        log.push_back(nv.pfifo_regs[pfifo::CACHE1_GET / 4]);
        log.push_back(nv.pfifo_regs[pfifo::CACHE1_PUT / 4]);
        log.push_back(nv.pgraph_held);
        log.push_back(nv.pfifo_regs[pfifo::INTR / 4]);
        log.push_back(nv.pgraph_regs[pgraph_ctl::SURFACE / 4]);
        log.push_back(nv.pgraph_regs[pgraph_ctl::INTR / 4]);
        log.push_back(nv.pgraph_regs[pgraph_ctl::TRAPPED_ADDR / 4]);
        log.push_back(nv.pgraph_regs[pgraph_ctl::TRAPPED_DATA_LOW / 4]);
        log.push_back(nv.pgraph_regs[0xB10 / 4]);
        log.push_back((nv.lag_busy ? 1u : 0u) | (nv.pgraph_trap_pending ? 2u : 0u));
        log.push_back(uint32_t(nv.lag_next_due));
        uint32_t h = 2166136261u;
        for (size_t i = 0; i < std::size(pgraph_ctl::METHOD_MIRRORS); ++i)
            h = (h ^ nv.pgraph_regs[pgraph_ctl::METHOD_MIRRORS[i].reg / 4]) * 16777619u;
        log.push_back(h);
        for (uint32_t a = 0; a < 0x80; a += 4) log.push_back(r32(SEM + a));   // (the fence words)
    }
};

constexpr size_t SNAPSHOT_DWORDS = 21 + 0x80 / 4;   // Machine::snapshot

struct PlayStats {
    uint64_t commits = 0, mismatches = 0, traps = 0, flips = 0, barriers = 0, rt_waits = 0, jobs = 0, kicks = 0;
    uint64_t effect_mismatches = 0, scan_jobs = 0, cost_waits = 0;
};

// One guest, from `seed`; its log of guest-visible state.
std::vector<uint32_t> play(uint32_t seed, bool threaded, int delay_us, PlayStats& st, uint32_t steps = 500, bool calm = false,
                           uint32_t cost_ns = 0, int late_us = 0) {
    Machine m(threaded, delay_us, cost_ns, late_us);
    Rng rng{seed * 2654435761u + 1};
    Writer<Machine> w{m, rng, 0, 0, {}, calm};
    std::vector<uint32_t> log;
    uint32_t put = 0;
    for (uint32_t step = 0; step < steps; ++step) {
        // The guest acts on what it can see: the committed GET, the trap's
        // interrupt.  It does not see a flip stall: INCREMENT comes as its
        // vblank does.
        const uint32_t get = m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4];
        const uint32_t k = rng.below(100);
        if (m.trap_visible() && k < 60) {
            m.ack_trap();
        } else if (m.pusher_error_visible() && k < 60) {
            m.ack_pusher_error();
        } else if (k < 12) {
            m.increment();
        } else if (k < 15) {
            m.write_pusher_reg();
        } else if (k < 20) {
            // An RDI-style read of the parser's own state: every input so
            // far has run (nothing is committed by it).
            m.lag.sync(Nv2aS0Stats::RT_RDI);
            log.push_back(m.r.ctl()->stat_methods);
            log.push_back(m.r.ctl()->dma_get);
        } else if (w.room(get, put) && !m.trap_visible()) {
            const uint32_t n = 1 + rng.below(12);
            w.begin();
            for (uint32_t i = 0; i < n; ++i) w.gen(true);
            put = w.flush();
            m.kick(put);
            ++st.kicks;
        }
        m.advance(rng.below(4) == 0 ? rng.below(200) : rng.below(40));
        m.snapshot(log);
    }
    m.lag.barrier();
    m.snapshot(log);
    st.commits += m.nv.s0.lag_commits.get();
    st.mismatches += m.nv.s0.lag_mismatch.get();
    st.effect_mismatches += m.nv.s0.lag_effect_mismatch.get();
    st.scan_jobs += m.nv.s0.rt_scan_jobs.get();
    st.traps += m.nv.s0.stalls[Nv2aS0Stats::STALL_TRAP].get();
    st.flips += m.nv.s0.stalls[Nv2aS0Stats::STALL_FLIP].get();
    st.barriers += m.nv.s0.lag_barriers.get();
    st.jobs += m.nv.s0.rt_jobs.get();
    for (uint32_t c = 0; c < Nv2aS0Stats::RT_N; ++c) st.rt_waits += m.nv.s0.rt_waits[c].get();
    st.cost_waits += m.nv.s0.rt_waits[Nv2aS0Stats::RT_COST].get();
    return log;
}

void test_equivalence() {
    PlayStats off, on, slow;
    for (uint32_t seed = 1; seed <= 36; ++seed) {
        // (The last twelve: mostly Kelvin state, few traps: commits that take the scanner's effects.)
        const bool calm = seed > 24;
        const std::vector<uint32_t> a = play(seed, false, 0, off, 500, calm);
        const std::vector<uint32_t> a2 = play(seed, false, 0, off, 500, calm);
        const std::vector<uint32_t> b = play(seed, true, 0, on, 500, calm);
        const std::vector<uint32_t> c = play(seed, true, 400, slow, 250, calm);
        const std::vector<uint32_t> a_short(a.begin(), a.begin() + std::min(a.size(), c.size() > SNAPSHOT_DWORDS ? c.size() - SNAPSHOT_DWORDS : 0));
        char what[96];
        std::snprintf(what, sizeof what, "seed %u: the thread off twice gives one log (the play is deterministic)", seed);
        check(a == a2, what);
        std::snprintf(what, sizeof what, "seed %u: thread on == thread off (%zu dwords of guest-visible state)", seed, a.size());
        check(a == b, what);
        // (The slow renderer's play is shorter; all but its closing barrier's snapshot is a prefix.)
        std::snprintf(what, sizeof what, "seed %u: thread on with a slow renderer == thread off", seed);
        check(c.size() > SNAPSHOT_DWORDS - 2 && std::equal(a_short.begin(), a_short.end(), c.begin()), what);
    }
    check(off.mismatches == 0 && on.mismatches == 0 && slow.mismatches == 0, "no scanner / parser disagreement");
    check(off.effect_mismatches == 0 && on.effect_mismatches == 0 && slow.effect_mismatches == 0,
          "the scanner's effects are the parser's, every run");
    check(off.scan_jobs == 0 && on.scan_jobs > 100 && slow.scan_jobs > 30, "many commits took their effects from the scanner");
    check(off.commits == 2 * on.commits && on.commits > 1000, "the same commits, and many");
    check(on.traps > 20 && on.flips > 20 && on.barriers > 20, "the plays cover traps, flip stalls and barriers");
    check(off.jobs == 0 && on.jobs > 1000 && off.rt_waits == 0, "jobs only with the thread on");
    check(slow.rt_waits > 100, "the slow renderer made the CPU thread wait");
    std::printf("test_nv2a_render_thread: plays: commits %llu, traps %llu, flip stalls %llu, barriers %llu, kicks %llu; "
                "jobs %llu (effects from the scanner %llu); CPU waits %llu (fast renderer) %llu (slow)\n",
                (unsigned long long)on.commits, (unsigned long long)on.traps, (unsigned long long)on.flips,
                (unsigned long long)on.barriers, (unsigned long long)on.kicks, (unsigned long long)on.jobs,
                (unsigned long long)on.scan_jobs,
                (unsigned long long)on.rt_waits, (unsigned long long)slow.rt_waits);
}

// A push buffer of `n` Kelvin state methods written at offset `at`; returns
// its end.
uint32_t write_run(Machine& m, uint32_t at, uint32_t n) {
    m.w32(PB_BASE + at, (n << 18) | 0x40000000u | 0x1D90);
    for (uint32_t i = 0; i < n; ++i) m.w32(PB_BASE + at + 4 + 4 * i, i);
    return at + 4 + 4 * n;
}

// The same with a NOTIFY behind them: an effect only the parser produces
// (a semaphore release the scanner produces too).
uint32_t write_fence_run(Machine& m, uint32_t at, uint32_t n) {
    at = write_run(m, at, n);
    m.w32(PB_BASE + at, (1u << 18) | NV_NOTIFY);
    m.w32(PB_BASE + at + 4, 0);
    return at + 8;
}

void test_sync_points() {
    const uint64_t lag_ticks = render_lag_ticks();
    {   // A commit whose effects are all the scanner's does not wait for its job.
        Machine m(true, 0);
        m.r.hold = true;
        const uint32_t put = write_run(m, 0, 8);
        m.kick(put);
        m.advance(lag_ticks);
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == put && !m.nv.lag_busy, "scanned: GET committed at the due time");
        check(m.r.ready_calls == 0 && m.lag.jobs_pending(), "scanned: its job has not parsed");
        check(m.nv.s0.rt_scan_jobs.get() == 1 && m.nv.s0.rt_waits[Nv2aS0Stats::RT_COMMIT].get() == 0, "scanned: counted, no wait");
        check(m.nv.pgraph_regs[0x186C / 4] == 7, "scanned: the mirrored method's register holds the run's last value");
        check(m.nv.pfifo_regs[pfifo::CACHE1_GET / 4] == 8 * 4, "scanned: CACHE1's GET has taken the run's methods");
        m.r.hold = false;
        m.lag.barrier();
        check(m.r.ctl()->dma_get == put && m.nv.s0.lag_effect_mismatch.get() == 0 && m.nv.s0.lag_mismatch.get() == 0,
              "scanned: the job then agrees");
    }
    {   // The jobs outstanding are bounded: an input beyond that waits for the oldest.
        Machine m(true, 0);
        m.r.delay_us = 3000;
        uint32_t put = 0;
        uint64_t most = 0;
        for (int i = 0; i < 60; ++i) {
            put = write_run(m, put, 4);
            m.kick(put);
            most = std::max(most, m.lag.worker.posted() - m.lag.worker.done());
            m.advance(lag_ticks);
        }
        check(most <= m.lag.JOBS_MAX, "the jobs outstanding stay within the bound");
        check(m.nv.s0.rt_waits[Nv2aS0Stats::RT_QUEUE].get() > 0 && m.nv.s0.rt_waits[Nv2aS0Stats::RT_COMMIT].get() == 0,
              "inputs waited for the queue, no commit did");
        m.lag.barrier();
        check(m.r.ctl()->dma_get == put && m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == put, "and all of them ran");
    }
    {   // A commit that is due before its job is done waits for it (an effect only the parser produces).
        Machine m(true, 0);
        m.r.delay_us = 30000;
        m.r.delay_rng.s = 1;
        const uint32_t put = write_fence_run(m, 0, 8);
        const auto t0 = std::chrono::steady_clock::now();
        m.kick(put);
        const auto t_kick = std::chrono::steady_clock::now() - t0;
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == 0 && m.nv.lag_busy, "kick: nothing committed, busy");
        check(m.lag.jobs_pending() || m.lag.worker.idle(), "kick: the job is posted");
        m.advance(lag_ticks - 1);
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == 0, "before the due time: GET not committed");
        m.advance(1);
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == put && !m.nv.lag_busy, "at the due time: GET committed, idle");
        check(m.r.ready_calls == 1, "at the due time: the job's results are final");
        // (The renderer's delay is random in [0, 30 ms]: the kick itself must not have waited for it.)
        check(m.nv.s0.rt_jobs.get() == 1, "one job");
        check(std::chrono::duration<double>(t_kick).count() < 10.0, "the kick returned");
    }
    {   // A sync (an RDI access, a store into a watched page) waits for the jobs and commits nothing.
        Machine m(true, 0);
        m.r.delay_us = 2000;
        const uint32_t put = write_run(m, 0, 8);
        m.kick(put);
        m.lag.sync(Nv2aS0Stats::RT_RDI);
        check(m.r.ctl()->dma_get == put, "sync: the parser has run the input");
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == 0 && m.nv.lag_busy, "sync: nothing is committed by it");
        check(m.lag.pending.size() == 1, "sync: the effects stay pending");
        m.advance(lag_ticks);
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == put, "then committed at the due time");
    }
    {   // A store into a page only vertex fetches read (the vertex arena)
        // waits for the parses only, not for the rest of the jobs; with a
        // kick the walk did not note in full pending (walk_gap: no RAM
        // watch here), for the parses of every job posted.
        Machine m(true, 0);
        m.r.after_parse_us = 300000;
        const uint32_t put = write_run(m, 0, 8);
        m.kick(put);
        check(m.lag.walk_gap, "store_parse: the kick is not noted in full");
        m.lag.store_parse(0x30000, 4);
        check(m.r.ctl()->dma_get == put && m.r.parsed_calls == 1, "store_parse: the parser has run the input");
        // (The job sleeps 300 ms after its parse.)
        check(m.lag.jobs_pending(), "store_parse: the job's part after the parse is not waited for");
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == 0, "store_parse: nothing is committed by it");
        m.lag.store_parse(0x30000, 4);
        check(m.nv.s0.rt_waits[Nv2aS0Stats::RT_STORE_VTX].get() <= 1, "store_parse: a second one has nothing to wait for");
        m.lag.sync(Nv2aS0Stats::RT_STORE);
        check(!m.lag.jobs_pending(), "sync: then the whole job");
        m.advance(lag_ticks);
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == put, "then committed at the due time");
    }
    {   // With every kick noted, a store waits for the parse of the last job
        // whose kick read its page (note_parse_reader), and only for that.
        Machine m(true, 0);
        m.r.hold = true;
        uint32_t put = write_run(m, 0, 8);
        m.lag.note_parse_reader(0x30000, 0x1800, m.lag.worker.posted() + 1);   // (job 1 reads two pages)
        m.kick(put);
        m.lag.walk_gap = false;
        std::thread release([&] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); m.r.hold = false; });
        m.lag.store_parse(0x31FFC, 4);
        release.join();
        check(m.r.parsed_calls == 1 && m.nv.s0.rt_waits[Nv2aS0Stats::RT_STORE_VTX].get() == 1,
              "store_parse: a store into a page whose reader has not parsed waits for its parse");
        m.lag.sync(Nv2aS0Stats::RT_STORE);
        m.r.hold = true;
        put = write_run(m, put, 8);
        m.lag.note_parse_reader(0x50000, 64, m.lag.worker.posted() + 1);   // (job 2 reads another page)
        m.kick(put);
        m.lag.walk_gap = false;
        m.lag.store_parse(0x30010, 4);
        check(m.r.parsed_calls == 1 && m.nv.s0.rt_waits[Nv2aS0Stats::RT_STORE_VTX].get() == 1,
              "store_parse: a store into a page whose reader has parsed does not wait (a later job held)");
        m.lag.store_parse(0x70000, 4);
        check(m.r.parsed_calls == 1 && m.nv.s0.rt_waits[Nv2aS0Stats::RT_STORE_VTX].get() == 1,
              "store_parse: nor one into a page no job reads");
        m.r.hold = false;
        m.lag.barrier();
    }
    {   // A draw a kick starts and a later kick ends: its sources are read in
        // the later job, so a store into a page the first kick noted waits
        // until a job ends it (CONSUMED), not only for the first job's parse.
        Machine m(true, 0);
        auto begin_end = [&](uint32_t at, uint32_t op) {
            m.w32(PB_BASE + at, (1u << 18) | NV097_SET_BEGIN_END);
            m.w32(PB_BASE + at + 4, op);
            return at + 8;
        };
        uint32_t put = begin_end(0, NV097_SET_BEGIN_END_OP_TRIANGLES);
        m.lag.note_parse_reader(0x30000, 64, m.lag.worker.posted() + 1);   // (job 1 starts the draw)
        m.kick(put);
        m.lag.walk_gap = false;
        m.lag.worker.wait_marked(1);
        check(Nv2aVkRenderer::draw_open(m.r.state.data()) && !m.lag.worker.marked(1, Nv2aRenderWorker::CONSUMED),
              "consumed: job 1 parsed, its draw still open");
        m.r.hold = true;
        put = begin_end(put, NV097_SET_BEGIN_END_OP_END);
        m.kick(put);   // (job 2 ends it, held)
        m.lag.walk_gap = false;
        std::thread release([&] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); m.r.hold = false; });
        m.lag.store_parse(0x30010, 4);
        release.join();
        check(m.r.parsed_calls == 2 && m.nv.s0.rt_waits[Nv2aS0Stats::RT_STORE_VTX].get() == 1,
              "consumed: a store into the page waits for the job that ends the draw");
        check(m.lag.worker.marked(1, Nv2aRenderWorker::CONSUMED), "consumed: then jobs 1 and 2 are consumed");
        m.lag.store_parse(0x30010, 4);
        check(m.nv.s0.rt_waits[Nv2aS0Stats::RT_STORE_VTX].get() == 1, "consumed: a second store does not wait");
        // A draw left open past the last job: every job's parse bounds the wait.
        m.r.hold = true;
        put = begin_end(put, NV097_SET_BEGIN_END_OP_TRIANGLES);
        m.lag.note_parse_reader(0x40000, 64, m.lag.worker.posted() + 1);
        m.kick(put);
        m.lag.walk_gap = false;
        std::thread release2([&] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); m.r.hold = false; });
        m.lag.store_parse(0x40000, 4);
        release2.join();
        check(m.r.parsed_calls == 3 && m.nv.s0.rt_waits[Nv2aS0Stats::RT_STORE_VTX].get() == 2 &&
              !m.lag.worker.marked(3, Nv2aRenderWorker::CONSUMED),
              "consumed: a draw still open after every job: the store waits for their parses only");
        m.lag.barrier();
    }
    {   // A job a trap stops before its draw: not consumed, as the draw is
        // parsed by the job that runs once the trap is acknowledged; a store
        // into the page the first kick noted waits for that job.
        Machine m(true, 0);
        uint32_t put = 0;
        m.w32(PB_BASE + put, (1u << 18) | NV097_NO_OPERATION);   // (a trap: Kelvin's NO_OPERATION with a parameter)
        m.w32(PB_BASE + put + 4, 1);
        put += 8;
        for (const uint32_t op : {NV097_SET_BEGIN_END_OP_TRIANGLES, NV097_SET_BEGIN_END_OP_END}) {
            m.w32(PB_BASE + put, (1u << 18) | NV097_SET_BEGIN_END);
            m.w32(PB_BASE + put + 4, op);
            put += 8;
        }
        m.lag.note_parse_reader(0x30000, 64, m.lag.worker.posted() + 1);
        m.kick(put);
        m.lag.walk_gap = false;
        m.lag.worker.wait_marked(1);
        check(m.r.ctl()->status == 2 && !m.lag.worker.marked(1, Nv2aRenderWorker::CONSUMED),
              "trap: job 1 stopped at the trap, not consumed");
        for (int i = 0; i < 100 && !m.trap_visible(); ++i) m.advance(lag_ticks);
        m.r.hold = true;
        m.ack_trap();
        check(m.lag.worker.posted() == 2, "trap: the acknowledgement posts the job that parses the rest");
        m.lag.walk_gap = false;
        std::thread release([&] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); m.r.hold = false; });
        m.lag.store_parse(0x30010, 4);
        release.join();
        check(m.r.parsed_calls == 2 && m.nv.s0.rt_waits[Nv2aS0Stats::RT_STORE_VTX].get() == 1 &&
              m.lag.worker.marked(1, Nv2aRenderWorker::CONSUMED),
              "trap: a store into the page waits for the job that parses the draw");
        m.lag.barrier();
    }
    {   // A job a trap stops after its draw is consumed once a later run
        // has run its methods and none is left open, also when that run
        // stops at a trap too; not while a draw is open, nor while methods
        // it left queued behind its trap are still to run.
        Machine m(true, 0);
        uint32_t put = 0;
        auto m1 = [&](uint32_t method, uint32_t d) {
            m.w32(PB_BASE + put, (1u << 18) | method);
            m.w32(PB_BASE + put + 4, d);
            put += 8;
        };
        auto trap = [&] { m1(NV097_NO_OPERATION, 1); };   // (Kelvin's NO_OPERATION with a parameter)
        auto kick = [&] {
            m.kick(put);
            m.lag.worker.wait_idle();
            return m.lag.worker.posted();
        };
        auto ack = [&] {
            for (int i = 0; i < 100 && !m.trap_visible(); ++i) m.advance(lag_ticks);
            m.ack_trap();
            m.lag.worker.wait_idle();
        };
        auto consumed = [&](uint64_t job) { return m.lag.worker.marked(job, Nv2aRenderWorker::CONSUMED); };
        m1(NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_TRIANGLES);
        m1(NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_END);
        trap();
        const uint64_t j1 = kick();
        check(m.r.ctl()->status == 2 && !consumed(j1), "consumed: a job a trap stops is not consumed by its own parse");
        ack();
        m1(NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_TRIANGLES);
        trap();
        const uint64_t j2 = kick();
        check(Nv2aVkRenderer::draw_open(m.r.state.data()) && !consumed(j1), "consumed: not while a later run leaves a draw open");
        ack();
        m1(NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_END);
        trap();
        const uint64_t j3 = kick();
        check(m.r.ctl()->status == 2 && consumed(j2) && !consumed(j3),
              "consumed: a later run a trap stops with no draw open: the jobs before it");
        ack();
        trap();
        trap();
        m1(NV097_NO_OPERATION, 0);
        const uint64_t j4 = kick();
        check(m.r.ctl()->status == 2 && m.r.ctl()->cache1_count == 2 && consumed(j3) && !consumed(j4),
              "consumed: a job that left methods queued behind its trap is not");
        ack();
        check(m.r.ctl()->status == 2 && m.r.ctl()->cache1_count == 1 && !consumed(j4),
              "consumed: nor while the methods it left queued are still to run");
        ack();
        check(m.r.ctl()->status == 0 && consumed(m.lag.worker.posted()), "consumed: a run to PUT: every job");
        m.lag.barrier();
    }
    {   // A commit waits for the job's results, not for the job's GPU part
        // (after the ready hook); a barrier then waits for the job.
        Machine m(true, 0);
        m.r.after_parse_us = 300000;
        uint32_t put = write_run(m, 0, 8);
        m.kick(put);
        m.advance(lag_ticks);
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == put && !m.nv.lag_busy, "ready: GET committed at the due time");
        check(m.lag.jobs_pending(), "ready: the job's part after its results is not waited for");
        put = write_run(m, put, 8);
        m.kick(put);   // (a job behind the running one)
        m.advance(lag_ticks);
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == put, "ready: the next kick committed too");
        m.write_pusher_reg();
        check(!m.lag.jobs_pending() && m.lag.retired.empty(), "ready: a barrier waits for the running jobs");
    }
    {   // A barrier waits for all jobs and commits them, early.
        Machine m(true, 0);
        m.r.delay_us = 2000;
        uint32_t put = write_run(m, 0, 8);
        m.kick(put);
        put = write_run(m, put, 8);
        m.kick(put);
        put = write_run(m, put, 8);
        m.kick(put);
        check(m.lag.pending.size() == 3, "three kicks pending");
        m.write_pusher_reg();
        check(m.lag.pending.empty() && !m.lag.jobs_pending(), "barrier: nothing pending, no job left");
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == put, "barrier: GET of the last kick committed");
        check(m.nv.s0.lag_commits_early.get() == 3, "barrier: three early commits");
        m.advance(3 * lag_ticks);   // (their events find nothing left)
        check(m.nv.s0.lag_commits.get() == 3, "no commit twice");
    }
    {   // stop_thread() finishes the queued jobs; their effects still commit at the due time.
        Machine m(true, 0);
        m.r.delay_us = 2000;
        uint32_t put = write_run(m, 0, 8);
        m.kick(put);
        put = write_run(m, put, 8);
        m.kick(put);
        m.lag.stop_thread();
        check(!m.lag.jobs_pending() && m.r.ctl()->dma_get == put, "stop: the queued jobs ran");
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == 0, "stop: nothing committed by it");
        m.advance(2 * lag_ticks);
        check(m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == put, "stop: committed at the due time");
    }
    {   // A trap: the release is an input once the trap is committed; fence words appear at the commit only.
        Machine m(true, 0);
        uint32_t at = 0;
        auto m1 = [&](uint32_t method, uint32_t d) { m.w32(PB_BASE + at, (1u << 18) | method); m.w32(PB_BASE + at + 4, d); at += 8; };
        m1(0x0000, 0x11);      // Kelvin on subchannel 0
        m1(0x01A4, 0x55);      // SET_CONTEXT_DMA_SEMAPHORE
        m1(0x1D6C, 8);         // offset
        m1(0x1D70, 0xCAFE);    // release
        m1(0x0100, 5);         // a software method: trap
        m1(0x1D70, 0xBEEF);    // behind it
        m.kick(at);
        m.lag.sync(Nv2aS0Stats::RT_RDI);
        check(m.r32(SEM + 8) == 0, "the fence word is not written by the job");
        check(!m.trap_visible(), "the trap is not raised by the job");
        m.advance(lag_ticks);
        check(m.r32(SEM + 8) == 0xCAFE, "the fence word is written at the commit");
        check(m.trap_visible() && m.nv.pgraph_trap_pending, "the trap is raised at the commit");
        check(m.nv.pgraph_regs[pgraph_ctl::TRAPPED_DATA_LOW / 4] == 5, "its data");
        m.ack_trap();
        m.advance(lag_ticks);
        check(m.r32(SEM + 8) == 0xBEEF && m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == at,
              "after the release: the rest ran and committed");
    }
    {   // A draw that writes nothing (DEBUG_7 WRITE_CHECK): its trap is never released (hardware: PGRAPH stays busy).
        Machine m(true, 0);
        m.nv.pgraph_regs[pgraph_ctl::DEBUG_7 / 4] = NV_PLACE(NV_PGRAPH_DEBUG_7_WRITE_CHECK);
        uint32_t at = 0;
        auto m1 = [&](uint32_t method, uint32_t d) { m.w32(PB_BASE + at, (1u << 18) | method); m.w32(PB_BASE + at + 4, d); at += 8; };
        m1(0x0000, 0x11);
        m1(NV097_SET_COLOR_MASK, 0);
        m1(NV097_SET_DEPTH_TEST_ENABLE, 0);
        m1(NV097_SET_STENCIL_TEST_ENABLE, 0);
        m1(NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_TRIANGLES);
        m1(NV097_SET_VERTEX4F + 12, 0x3F800000u);   // a vertex's W: traps
        m1(NV097_SET_BEGIN_END, 0);
        m.kick(at);
        m.advance(lag_ticks);
        check(m.trap_visible() && m.nv.pgraph_regs[pgraph_ctl::NSOURCE / 4] == 0x30u, "write nothing: LIMIT_COLOR | LIMIT_ZETA");
        m.ack_trap();
        m.advance(2 * lag_ticks);
        check(!m.trap_visible() && m.nv.pgraph_trap_pending && m.nv.pgraph_hung &&
              m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == at, "write nothing: PFIFO drains, INTR clear, PGRAPH stays busy");
    }
}

// 5. A flip stall as the console shows it (nxdk_low_level_nv2a_tests, PGRAPH
// Flip Stall): the pusher fetches on to PUT; PGRAPH has FLIP_STALL and the
// method behind it, neither run, and is busy; CACHE1 holds what follows.
// Copy on write (Nv2aLagModelT::copy_on_write, Nv2aPageCopies): a store
// into a page a pending job's kick noted for a texture only copies the page
// for the parses of the jobs posted before it, which read the old bytes,
// instead of waiting; the old wait stays for a vertex array's page, a full
// pool, and a job a trap stops (11ca4582: not consumed, its draw parsed by
// the job after the acknowledgement).
void test_copy_on_write() {
    // A swizzled 32-bit 2D texture of 2^u x 2^v texels at `off` (the test renderer's sizes).
    auto tex = [](uint32_t off, uint32_t log_u, uint32_t log_v) {
        Nv2aKickReads::Tex t{};
        t.fmt = NV_FIELD(NV097_SET_TEXTURE_FORMAT_BASE_SIZE_U, log_u) | NV_FIELD(NV097_SET_TEXTURE_FORMAT_BASE_SIZE_V, log_v);
        t.off = off;
        return t;
    };
    auto setup = [](Machine& m) {
        m.lag.guarded = [](void*, uint32_t, uint32_t) { return false; };
        m.lag.vertex_only = [](void*, uint32_t) { return true; };
        m.r.texcache.cow.ok = true;
        m.lag.tex_since = 1;
    };
    auto note_tex = [&](Machine& m, uint32_t off, uint32_t log_u, uint32_t log_v) {
        const uint64_t job = m.lag.worker.posted() + 1;
        m.lag.note_parse_reader(off, 4u << (log_u + log_v), job, false);
        m.lag.tex_reads.push_back({job, tex(off, log_u, log_v)});
    };
    auto waits = [](Machine& m) { return m.nv.s0.rt_waits[Nv2aS0Stats::RT_STORE_VTX].get(); };
    const uint64_t lag_ticks = render_lag_ticks();
    {   // The store goes on at once; the pending parse reads the bytes from before it, a later job the new ones.
        Machine m(true, 0);
        setup(m);
        m.w32(0x30000, 0x11111111);
        m.r.read_at = 0x30000;
        m.r.read_n = 4;
        m.r.hold = true;
        uint32_t put = write_run(m, 0, 8);
        note_tex(m, 0x30000, 4, 4);   // (1 KB)
        m.kick(put);
        m.lag.walk_gap = false;
        m.lag.store_parse(0x30000, 4);
        check(waits(m) == 0 && m.nv.s0.rt_store_copies.get() == 1 && m.r.parsed_calls == 0,
              "copy: a store into a texture's page with its reader pending does not wait");
        m.w32(0x30000, 0x22222222);   // (the store)
        m.r.hold = false;
        m.lag.sync(Nv2aS0Stats::RT_STORE);
        uint32_t v;
        memcpy(&v, m.r.seen.data(), 4);
        check(v == 0x11111111, "copy: the parse reads the page as before the store");
        put = write_run(m, put, 8);
        m.kick(put);
        m.lag.sync(Nv2aS0Stats::RT_STORE);
        memcpy(&v, m.r.seen.data(), 4);
        check(v == 0x22222222, "copy: a job posted after the store reads the new bytes");
        m.lag.barrier();
    }
    {   // A vertex array on the same page: the old wait.
        Machine m(true, 0);
        setup(m);
        m.r.hold = true;
        const uint32_t put = write_run(m, 0, 8);
        note_tex(m, 0x30000, 4, 4);
        m.lag.note_parse_reader(0x30800, 64, m.lag.worker.posted() + 1, true);
        m.kick(put);
        m.lag.walk_gap = false;
        std::thread release([&] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); m.r.hold = false; });
        m.lag.store_parse(0x30000, 4);
        release.join();
        check(waits(m) == 1 && m.nv.s0.rt_store_copies.get() == 0 && m.r.parsed_calls == 1,
              "copy: a page a vertex array also reads waits for the parse");
        m.lag.barrier();
    }
    {   // The pool full: the old wait.
        Machine m(true, 0);
        setup(m);
        m.r.hold = true;
        const uint32_t put = write_run(m, 0, 8);
        for (uint32_t i = 0; i < 5; ++i) note_tex(m, 0x100000 + i * 0x10000, 7, 7);   // (5 x 16 pages)
        m.kick(put);
        m.lag.walk_gap = false;
        for (uint32_t p = 0; p < Nv2aPageCopies::SLOTS; ++p) m.lag.store_parse(0x100000 + p * 0x1000, 4);
        check(waits(m) == 0 && m.nv.s0.rt_store_copies.get() == Nv2aPageCopies::SLOTS, "copy: a page per slot");
        std::thread release([&] { std::this_thread::sleep_for(std::chrono::milliseconds(50)); m.r.hold = false; });
        m.lag.store_parse(0x100000 + Nv2aPageCopies::SLOTS * 0x1000, 4);
        release.join();
        check(waits(m) == 1 && m.r.parsed_calls == 1, "copy: with every slot taken, a store waits for the parse");
        m.lag.barrier();
    }
    {   // A trap stops job 1 before its draw: job 1 is not consumed, and the job the
        // acknowledgement posts parses the draw.  A store after that post: copied, the
        // draw's parse reads the old bytes; a store while the trap holds (job 2 not yet
        // posted) goes on as before: job 2 reads the new bytes.
        for (const bool before_ack : {false, true}) {
            Machine m(true, 0);
            setup(m);
            m.w32(0x30000, 0x11111111);
            m.r.read_at = 0x30000;
            m.r.read_n = 4;
            uint32_t put = 0;
            m.w32(PB_BASE + put, (1u << 18) | NV097_NO_OPERATION);   // (a trap)
            m.w32(PB_BASE + put + 4, 1);
            put += 8;
            for (const uint32_t op : {NV097_SET_BEGIN_END_OP_TRIANGLES, NV097_SET_BEGIN_END_OP_END}) {
                m.w32(PB_BASE + put, (1u << 18) | NV097_SET_BEGIN_END);
                m.w32(PB_BASE + put + 4, op);
                put += 8;
            }
            note_tex(m, 0x30000, 4, 4);
            m.kick(put);
            m.lag.walk_gap = false;
            m.lag.worker.wait_marked(1);
            check(m.r.ctl()->status == 2 && !m.lag.worker.marked(1, Nv2aRenderWorker::CONSUMED) && m.r.seen.empty(),
                  "copy, trap: job 1 stopped at the trap, not consumed, nothing read");
            for (int i = 0; i < 100 && !m.trap_visible(); ++i) m.advance(lag_ticks);
            m.r.hold = true;
            if (before_ack) {
                m.lag.store_parse(0x30000, 4);
                m.w32(0x30000, 0x22222222);
            }
            m.ack_trap();
            m.lag.walk_gap = false;
            if (!before_ack) {
                m.lag.store_parse(0x30000, 4);
                m.w32(0x30000, 0x22222222);
            }
            // (Before it, job 1's parse is all there is to wait for, and done: neither wait nor copy.)
            check(waits(m) == 0 && m.nv.s0.rt_store_copies.get() == (before_ack ? 0u : 1u), "copy, trap: the store does not wait");
            m.r.hold = false;
            m.lag.sync(Nv2aS0Stats::RT_STORE);
            uint32_t v = 0;
            if (m.r.seen.size() == 4) memcpy(&v, m.r.seen.data(), 4);
            check(m.lag.worker.marked(2, Nv2aRenderWorker::CONSUMED) && v == (before_ack ? 0x22222222u : 0x11111111u),
                  before_ack ? "copy, trap: a store before the acknowledgement: the draw reads the new bytes"
                             : "copy, trap: a store after it: the draw reads the old bytes");
            m.lag.barrier();
        }
    }
}

void test_flip_stall() {
    const uint64_t lag_ticks = render_lag_ticks();
    constexpr uint32_t CLEAR_VALUE = 0x186C;   // NV_PGRAPH_COLORCLEARVALUE
    for (uint32_t behind = 1; behind <= 3; ++behind) {
        Machine m(false, 0);   // READ_3D == WRITE_3D: FLIP_STALL stalls
        uint32_t at = 0;
        auto m1 = [&](uint32_t method, uint32_t d) { m.w32(PB_BASE + at, (1u << 18) | method); m.w32(PB_BASE + at + 4, d); at += 8; };
        m1(NV097_FLIP_STALL, 0);
        for (uint32_t i = 0; i < behind; ++i) m1(NV097_SET_COLOR_CLEAR_VALUE, 0x5A5A0000u | i);
        const uint32_t c1_get0 = m.nv.pfifo_regs[pfifo::CACHE1_GET / 4];
        m.kick(at);
        m.advance(lag_ticks);
        const auto& f = m.nv.pfifo_regs;
        check(f[pfifo::CACHE1_DMA_GET / 4] == at, "flip stall: GET reaches PUT");
        check(m.nv.pgraph_held == std::min(behind + 1, 2u) && !m.nv.lag_busy, "flip stall: PGRAPH holds FLIP_STALL");
        check(((f[pfifo::CACHE1_GET / 4] - c1_get0) & 0x3FCu) == 8, "flip stall: CACHE1 GET past FLIP_STALL and the method behind it");
        check(((f[pfifo::CACHE1_PUT / 4] - f[pfifo::CACHE1_GET / 4]) & 0x3FCu) == (behind - 1) * 4, "flip stall: CACHE1 holds the rest");
        check(f[pfifo::CACHE1_STATUS / 4] == (behind == 1 ? pfifo::STATUS_IDLE : 0u), "flip stall: CACHE1 empty with one method behind");
        check(m.nv.pgraph_regs[CLEAR_VALUE / 4] != 0x5A5A0000u, "flip stall: the method behind it has not run");
        m.increment();
        m.advance(lag_ticks);
        check(!m.nv.pgraph_held, "release: PGRAPH no longer holds FLIP_STALL");
        check(m.nv.pgraph_regs[CLEAR_VALUE / 4] == (0x5A5A0000u | (behind - 1)), "release: the methods behind it ran");
        check(((f[pfifo::CACHE1_GET / 4] - c1_get0) & 0x3FCu) == (behind + 1) * 4 && f[pfifo::CACHE1_PUT / 4] == f[pfifo::CACHE1_GET / 4] &&
              f[pfifo::CACHE1_STATUS / 4] == pfifo::STATUS_IDLE, "release: CACHE1 drained, a word per method");
    }
}

void test_mismatch() {
    Machine m(true, 0);
    uint32_t put = write_run(m, 0, 8);
    m.kick(put);
    put = write_run(m, put, 8);
    m.r.short_at = put;
    m.kick(put);                       // this job's parser ends 8 bytes short
    m.lag.sync(Nv2aS0Stats::RT_RDI);
    check(m.nv.s0.lag_mismatch.get() == 1 && m.lag.rt_mismatch.load(), "a job that disagrees with the scanner is counted");
    const uint32_t short_get = m.r.ctl()->dma_get;
    check(short_get == put - 8, "(the parser stopped short)");
    put = write_run(m, put, 8);
    m.kick(put);                       // the next input: a barrier first, then on from the parser's GET
    check(!m.lag.rt_mismatch.load(), "the next input starts over");
    m.lag.sync(Nv2aS0Stats::RT_RDI);
    m.advance(2 * render_lag_ticks());
    check(m.r.ctl()->dma_get == put && m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == put,
          "and the pusher goes on to PUT from where the parser was");
    check(m.nv.s0.lag_mismatch.get() == 1, "no further disagreement");
}

// A job whose effects differ from the scanner's (the stop agrees): counted,
// and the next input starts over from the parser's.
void test_effect_mismatch() {
    Machine m(true, 0);
    uint32_t put = write_run(m, 0, 8);
    m.r.ref_off_at = put;
    m.kick(put);
    m.advance(render_lag_ticks());
    m.lag.sync(Nv2aS0Stats::RT_RDI);
    check(m.nv.s0.lag_effect_mismatch.get() == 1 && m.nv.s0.lag_mismatch.get() == 0 && m.lag.rt_mismatch.load(),
          "a job whose effects differ from the scanner's is counted");
    check(m.nv.pfifo_regs[pfifo::CACHE1_REF / 4] == 0, "(the commit took the scanner's)");
    put = write_run(m, put, 8);
    m.kick(put);
    check(!m.lag.rt_mismatch.load() && m.nv.pfifo_regs[pfifo::CACHE1_REF / 4] == 0x5EED, "the next input starts over from the parser's effects");
    m.advance(2 * render_lag_ticks());
    m.lag.barrier();
    check(m.r.ctl()->dma_get == put && m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == put, "and the pusher goes on to PUT");
    check(m.nv.s0.lag_effect_mismatch.get() == 1, "no further disagreement");
}

} // namespace

void test_cost() {
    PlayStats now, late, late_rt, lag;
    bool moved = false;
    for (uint32_t seed = 1; seed <= 8; ++seed) {
        const std::vector<uint32_t> a = play(seed, false, 0, now, 300, false, 150000);
        const std::vector<uint32_t> b = play(seed, false, 0, late, 300, false, 150000, 400);
        const std::vector<uint32_t> c = play(seed, true, 0, late_rt, 300, false, 150000, 400);
        moved = moved || a != play(seed, false, 0, lag, 300);
        char what[112];
        std::snprintf(what, sizeof what, "seed %u: the GPU time model, counts late == counts at once (%zu dwords)", seed, a.size());
        check(a == b, what);
        std::snprintf(what, sizeof what, "seed %u: the GPU time model, counts late, thread on == counts at once", seed);
        check(a == c, what);
    }
    check(moved, "the GPU time model moves what the guest sees");
    check(now.cost_waits == 0 && late.cost_waits > 10 && late_rt.cost_waits > 10, "late counts: the CPU thread waited for them (cost counts)");
    check(late_rt.commits == now.commits && now.commits > 300, "the same commits, and many");
    {   // The two steps: a run's commit reads its counts once PTIMER has reached the run's lower bound, and
        // commits at its exact end; late counts change neither.
        const uint64_t lag_ticks = render_lag_ticks();
        const uint32_t v_ns = 500'000, px_ns = 1'000'000;   // (the pixel time: cost_ns plus a part from GET)
        uint64_t got[2] = {}, read[2] = {};
        for (int late_i = 0; late_i < 2; ++late_i) {
            Machine m(true, 0, px_ns, late_i ? 30000 : 0);
            m.r.vertex_ns = v_ns;
            m.advance(1000);
            uint32_t put = write_run(m, 0, 8);   // (and a report)
            m.w32(PB_BASE + put, (1u << 18) | NV097_GET_REPORT);
            m.w32(PB_BASE + put + 4, 0x01000000u);
            put += 8;
            const uint64_t kick = m.time;
            m.kick(put);
            while (m.nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] != put && m.time < kick + 100000) m.advance(1);
            got[late_i] = m.time - kick;
            read[late_i] = m.r.first_apply_at - kick;
            m.lag.barrier();
        }
        const uint64_t v_ticks = uint64_t(v_ns) * DEVICE_TICKS_PER_SECOND / 1'000'000'000u;
        const uint64_t px_max = 2ull * px_ns * DEVICE_TICKS_PER_SECOND / 1'000'000'000u;
        check(read[0] >= v_ticks && read[0] > lag_ticks && read[0] <= v_ticks + 2, "lower bound: the counts read once PTIMER reached it");
        check(got[0] > read[0] + px_max / 2 - 2 && got[0] <= v_ticks + px_max + 4, "exact: the commit at the run's end, pixels included");
        check(read[1] == read[0] && got[1] == got[0], "late counts: the same device times");
    }
}

int main() {
    test_worker();
    test_equivalence();
    test_sync_points();
    test_copy_on_write();
    test_flip_stall();
    test_mismatch();
    test_effect_mismatch();
    test_cost();
    std::printf("test_nv2a_render_thread: %s (%d failures)\n", g_bad ? "FAILED" : "all passed", g_bad);
    return g_bad ? 1 : 0;
}
