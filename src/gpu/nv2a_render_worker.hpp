#pragma once
// ---------------------------------------------------------------------------
// nv2a_render_worker.hpp — the NV2A render thread's job queue
// (XERMU_VK_RENDER_THREAD=1; render-thread design slice S5).
//
// The guest's CPU thread posts pusher jobs (one per input event of the lag
// model: a kick or a stall release, Nv2aLagModel) and goes on; one worker
// thread runs them in the order posted.  Each job has a sequence number
// (1, 2, ...).  The CPU thread waits only where it needs a job's results:
// wait(seq) returns once job `seq` and every earlier one are done, and
// everything they wrote is visible to the caller.  Unlike DeviceWorker, the
// waiting thread never runs a job itself (the jobs record Vulkan commands;
// a wait may come from the CPU's fault handler).
//
// Without a thread (start() not called, or stop()ped) post() runs the job at
// once on the caller's thread: the same jobs in the same order.
//
// XERMU_RENDER_SPIN_US=N (default 0: off): the worker polls for the next job
// for up to N us before it sleeps (design 5.2: kicks arrive hundreds of times
// a second; unmeasured, so off by default).
//
// Vulkan-free and executor-free (test_nv2a_render_thread).
// ---------------------------------------------------------------------------

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include "cpu/host_thread.hpp"

namespace systems::inline microsoft::xbox {

class Nv2aRenderWorker {
public:
    using RunFn   = void (*)(void* user, void* job);
    using StartFn = void (*)(void* user);

    Nv2aRenderWorker() = default;
    Nv2aRenderWorker(const Nv2aRenderWorker&) = delete;
    Nv2aRenderWorker& operator=(const Nv2aRenderWorker&) = delete;
    ~Nv2aRenderWorker() { stop(); }

    static int64_t spin_ns_from_env() {
        const char* e = std::getenv("XERMU_RENDER_SPIN_US");
        return e && *e ? std::max<int64_t>(0, std::strtoll(e, nullptr, 10)) * 1000 : 0;
    }

    // run(user, job) runs one job.  `on_start(user)` (optional) runs first on
    // the worker thread.  Call with no job pending.
    void start(RunFn run, void* user, StartFn on_start = nullptr, int64_t spin_ns = spin_ns_from_env()) {
        stop();
        run_ = run;
        user_ = user;
        on_start_ = on_start;
        spin_ns_ = spin_ns;
        stop_ = false;
        thread_ = platform::HostThread([this] { loop(); });
    }
    // Finish the pending jobs and end the thread (back to inline jobs).
    void stop() {
        if (!thread_.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(m_);
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    bool threaded() const { return thread_.joinable(); }
    // Inline jobs (no thread): what post() calls.
    void set_inline(RunFn run, void* user) { run_ = run; user_ = user; }

    // Posting thread: queue `job`; returns its sequence number.
    uint64_t post(void* job) {
        const uint64_t seq = posted_.load(std::memory_order_relaxed) + 1;
        if (!threaded()) {
            posted_.store(seq, std::memory_order_release);
            run_(user_, job);
            done_.store(seq, std::memory_order_release);
            return seq;
        }
        {
            std::lock_guard<std::mutex> lock(m_);
            jobs_.push_back(job);
            posted_.store(seq, std::memory_order_release);
        }
        cv_.notify_one();
        return seq;
    }

    // The last job posted / done (any thread).
    uint64_t posted() const { return posted_.load(std::memory_order_acquire); }
    uint64_t done() const { return done_.load(std::memory_order_acquire); }
    bool done(uint64_t seq) const { return done() >= seq; }
    bool idle() const { return done() >= posted(); }

    // Wait until job `seq` is done (any thread but the worker's).  True if
    // it had to wait.  Never ends early: a job always finishes (the
    // renderer's own waits end through its lost-device path).
    bool wait(uint64_t seq) {
        if (done(seq)) return false;
        std::unique_lock<std::mutex> lock(m_);
        done_cv_.wait(lock, [&] { return done_.load(std::memory_order_relaxed) >= seq; });
        return true;
    }
    bool wait_idle() { return wait(posted()); }

    // Points inside a job (the NV2A: its parse is done, k = PARSED; its
    // results are final, k = READY; the GPU may still run it): the worker
    // marks the job it runs; wait_marked(seq, k) returns once job `seq` and
    // every earlier one are marked k or done.  (Jobs that never mark k:
    // their end counts.)  CONSUMED (the NV2A: what every draw so far reads
    // is read, none left open) counts only marks, not a job's end: a job
    // can end with a draw, or methods, that a later job parses.
    enum Mark : uint32_t { PARSED, READY, CONSUMED, MARKS };
    void mark_running(Mark k = PARSED) { mark(done_.load(std::memory_order_relaxed) + 1, k); }
    // (The worker) Job `seq`, the running one or an earlier one, marked k.
    void mark(uint64_t seq, Mark k) {
        if (!threaded()) return;
        {
            std::lock_guard<std::mutex> lock(m_);
            if (marked_[k].load(std::memory_order_relaxed) < seq) marked_[k].store(seq, std::memory_order_release);
        }
        done_cv_.notify_all();
    }
    bool marked(uint64_t seq, Mark k = PARSED) const {
        return (k != CONSUMED && done(seq)) || marked_[k].load(std::memory_order_acquire) >= seq;
    }
    bool wait_marked(uint64_t seq, Mark k = PARSED) { return wait_marked_any(seq, k, seq, k); }
    // Until job `a` is marked ka or job `b` is marked kb.
    bool wait_marked_any(uint64_t a, Mark ka, uint64_t b, Mark kb) {
        if (marked(a, ka) || marked(b, kb)) return false;
        std::unique_lock<std::mutex> lock(m_);
        done_cv_.wait(lock, [&] { return marked(a, ka) || marked(b, kb); });
        return true;
    }

    // service(user) on the worker thread between jobs, or at once when it
    // is idle, after each wake_service() (any thread; the worker must be
    // running).  Set before start().
    void set_service(StartFn service) { service_ = service; }
    void wake_service() {
        {
            std::lock_guard<std::mutex> lock(m_);
            service_wanted_ = service_ != nullptr;
        }
        cv_.notify_one();
    }
    // The worker thread's id (to tell its own accesses apart).
    bool on_worker_thread() const {
        return threaded() && std::this_thread::get_id() == worker_id_.load(std::memory_order_acquire);
    }

private:
    void loop() {
        worker_id_.store(std::this_thread::get_id(), std::memory_order_release);
        if (on_start_) on_start_(user_);
        std::unique_lock<std::mutex> lock(m_);
        for (;;) {
            if (jobs_.empty() && !stop_ && spin_ns_ > 0) {
                // A bounded poll before the sleep (without the lock).
                lock.unlock();
                const auto t0 = std::chrono::steady_clock::now();
                while (posted_.load(std::memory_order_acquire) == done_.load(std::memory_order_relaxed) &&
                       std::chrono::steady_clock::now() - t0 < std::chrono::nanoseconds(spin_ns_)) {
                }
                lock.lock();
            }
            cv_.wait(lock, [&] { return stop_ || !jobs_.empty() || service_wanted_; });
            if (service_wanted_) {   // (between jobs, or idle)
                service_wanted_ = false;
                lock.unlock();
                service_(user_);
                lock.lock();
                continue;
            }
            if (jobs_.empty()) break;   // stop_, and nothing left to do
            void* job = jobs_.front();
            jobs_.pop_front();
            lock.unlock();
            run_(user_, job);
            lock.lock();
            done_.store(done_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
            done_cv_.notify_all();
        }
    }

    platform::HostThread    thread_;   // 8 MB stack (macOS: 512 KB otherwise)
    std::atomic<std::thread::id> worker_id_{};
    std::mutex              m_;
    std::condition_variable cv_, done_cv_;
    std::deque<void*>       jobs_;
    std::atomic<uint64_t>   posted_{0}, done_{0}, marked_[MARKS] = {};
    RunFn                   run_ = nullptr;
    StartFn                 on_start_ = nullptr;
    void*                   user_ = nullptr;
    int64_t                 spin_ns_ = 0;
    bool                    stop_ = false;
    StartFn                 service_ = nullptr;
    bool                    service_wanted_ = false;
};

} // namespace systems::xbox
