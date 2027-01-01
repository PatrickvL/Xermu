#pragma once
// Device threads and the CPU thread's commit point.
//
// Device emulation that runs on its own thread (the APU's frames, later the
// GPU's command processing) never changes guest-visible state itself:
// interrupts, status registers, trap state, counters and the like are
// published as events and committed on the CPU thread.  Device threads
// advance on the CPU's virtual clock, never wall-clock: the CPU thread hands
// them work at a device time, and each result carries the device time at
// which it becomes visible.
//
// Device time counts the machine's device ticks (DeviceTime), which the
// CPU thread advances (the machine's tick callback).  The queue commits an event once
// device time has reached its due time:
//   - after the CPU thread advances device time (the device tick), and
//   - at the next trace boundary after a device thread publishes an event
//     that is already due (Executor::signal_device_events, a flag test per
//     dispatch).
// An event may be reserved before its work is done (DeviceEventQueue::
// reserve); when device time reaches its due time the CPU thread waits for
// the device thread to publish it.  That wait bounds how far a device
// thread may lag the CPU: never past the due time it was given.
//
// Deterministic mode (XERMU_DEVICE_THREADS=0, or the machine's device-threads
// option off) runs the same code with every job run inline on the CPU thread
// when it is submitted: results are published at once and still committed
// at their due time, so guest-visible state is the same at every device
// time in both modes (what device threads read from or write to guest RAM
// while the CPU runs is the exception: that races as DMA does).
#include "cpu/executor.hpp"
#include "cpu/log.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <mutex>
#include <thread>
#include <vector>
#include "core/device_time.hpp"
#include "cpu/host_thread.hpp"

// Machine-independent runtime: the global namespace, as cermu's src/core.

// How long the CPU thread waits for a device thread before it says so in
// the log (it keeps waiting).
static constexpr std::chrono::milliseconds DEVICE_WAIT_WARN_INTERVAL{2000};

// XERMU_DEVICE_THREADS=0 (or off / false / no): device emulation stays on
// the CPU thread.  Default: device threads.
inline bool device_threads_from_env() {
    const char* e = std::getenv("XERMU_DEVICE_THREADS");
    if (!e || !*e) return true;
    for (const char* off : {"0", "off", "false", "no", "OFF", "FALSE", "NO"})
        if (std::strcmp(e, off) == 0) return false;
    return true;
}

// ---------------------------------------------------------------------------
// Events: guest-visible results, committed on the CPU thread in order of
// due time (ties in order of reservation).
class DeviceEventQueue {
public:
    using CommitFn = void(*)(void* user, uint64_t arg);
    using WakeFn   = void(*)(void* user);
    using HelpFn   = void(*)(void* user);

    DeviceEventQueue() = default;
    DeviceEventQueue(const DeviceEventQueue&) = delete;
    DeviceEventQueue& operator=(const DeviceEventQueue&) = delete;

    // Called (on the publishing thread) when an event that is already due is
    // published, so that the CPU thread commits it at its next trace
    // boundary: Executor::signal_device_events.
    void set_wake(WakeFn fn, void* user) {
        std::lock_guard<std::mutex> lock(m_);
        wake_fn_ = fn;
        wake_user_ = user;
    }

    // Reserve an event due at `due` whose work is still being done; it is
    // committed (fn(user, arg)) once published and due.  Any thread.  If it
    // is due and still unpublished, the CPU thread calls help(help_user)
    // before it waits (e.g. DeviceWorker::help: run the work itself if no
    // device thread has started it).
    uint64_t reserve(DeviceTime due, CommitFn fn, void* user, uint64_t arg = 0,
                     HelpFn help = nullptr, void* help_user = nullptr) {
        std::lock_guard<std::mutex> lock(m_);
        return insert_locked(due, fn, user, arg, false, help, help_user);
    }

    // The work behind a reserved event is done.  Any thread; everything the
    // publishing thread wrote before is visible to the commit.
    void publish(uint64_t ticket) {
        WakeFn wake = nullptr;
        void* wake_user = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_);
            for (Event& e : q_)
                if (e.seq == ticket) {
                    e.ready = true;
                    if (e.due <= now_) { wake = wake_fn_; wake_user = wake_user_; }
                    break;
                }
        }
        cv_.notify_all();
        if (wake) wake(wake_user);
    }

    // reserve + publish.  Any thread.
    void post(DeviceTime due, CommitFn fn, void* user, uint64_t arg = 0) {
        WakeFn wake = nullptr;
        void* wake_user = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_);
            insert_locked(due, fn, user, arg, true, nullptr, nullptr);
            if (due <= now_) { wake = wake_fn_; wake_user = wake_user_; }
        }
        if (wake) wake(wake_user);
    }

    // CPU thread: commit every event due at or before `now`, waiting for
    // the ones still unpublished.  Commit functions run without the lock and
    // may post further events (a re-entrant commit() returns at once).
    void commit(DeviceTime now) {
        if (committing_) return;
        committing_ = true;
        std::unique_lock<std::mutex> lock(m_);
        if (now > now_) now_ = now;
        while (!q_.empty() && q_.front().due <= now) {
            if (!q_.front().ready) {
                ++waits_;
                const uint64_t seq = q_.front().seq;
                if (const HelpFn help = q_.front().help) {
                    void* help_user = q_.front().help_user;
                    lock.unlock();
                    help(help_user);
                    lock.lock();
                }
                auto ready = [&] { return q_.empty() || q_.front().seq != seq || q_.front().ready; };
                while (!cv_.wait_for(lock, DEVICE_WAIT_WARN_INTERVAL, ready))
                    xlog::print(xlog::Level::warning,
                                "[dev] CPU waiting for a device thread (event due at %llu)\n",
                                (unsigned long long)q_.front().due);
                continue;
            }
            const Event e = q_.front();
            q_.pop_front();
            update_next_due_locked();
            lock.unlock();
            e.fn(e.user, e.arg);
            lock.lock();
        }
        committing_ = false;
    }

    // Whether commit(now) has anything to do (a lock-free test).
    bool has_due(DeviceTime now) const {
        return now >= next_due_.load(std::memory_order_acquire);
    }
    size_t size() const {
        std::lock_guard<std::mutex> lock(m_);
        return q_.size();
    }
    // Commits that had to wait for a device thread (CPU thread).
    uint64_t waits() const { return waits_; }

    // Save states (systems/microsoft/xbox/save_state.hpp): the queue as it
    // is, events in (due, seq) order, and the queue's counters.  CPU thread,
    // with no device thread running.  restore() replaces the queue with
    // `events`, each with its saved sequence number, so that ties commit in
    // the saved order.
    struct Record {
        DeviceTime due;
        uint64_t   seq;
        CommitFn   fn;
        void*      user;
        uint64_t   arg;
        bool       ready;
        HelpFn     help;
        void*      help_user;
    };
    void save(std::vector<Record>& events, uint64_t& seq, DeviceTime& now) const {
        std::lock_guard<std::mutex> lock(m_);
        events.clear();
        for (const Event& e : q_) events.push_back({e.due, e.seq, e.fn, e.user, e.arg, e.ready, e.help, e.help_user});
        seq = seq_;
        now = now_;
    }
    void restore(const std::vector<Record>& events, uint64_t seq, DeviceTime now) {
        std::lock_guard<std::mutex> lock(m_);
        q_.clear();
        for (const Record& r : events)
            q_.push_back(Event{r.due, r.seq, r.fn, r.user, r.arg, r.ready, r.help, r.help_user});
        seq_ = seq;
        now_ = now;
        update_next_due_locked();
    }

private:
    struct Event {
        DeviceTime due;
        uint64_t   seq;
        CommitFn   fn;
        void*      user;
        uint64_t   arg;
        bool       ready;
        HelpFn     help;
        void*      help_user;
    };

    uint64_t insert_locked(DeviceTime due, CommitFn fn, void* user, uint64_t arg, bool ready,
                           HelpFn help, void* help_user) {
        const uint64_t seq = ++seq_;
        auto it = q_.end();
        while (it != q_.begin() && std::prev(it)->due > due) --it;
        q_.insert(it, Event{due, seq, fn, user, arg, ready, help, help_user});
        update_next_due_locked();
        return seq;
    }
    void update_next_due_locked() {
        next_due_.store(q_.empty() ? ~DeviceTime(0) : q_.front().due, std::memory_order_release);
    }

    mutable std::mutex       m_;
    std::condition_variable  cv_;
    std::deque<Event>        q_;
    uint64_t                 seq_ = 0;
    DeviceTime               now_ = 0;      // the latest commit() time
    std::atomic<DeviceTime>  next_due_{~DeviceTime(0)};
    WakeFn                   wake_fn_ = nullptr;
    void*                    wake_user_ = nullptr;
    bool                     committing_ = false;   // CPU thread only
    uint64_t                 waits_ = 0;            // CPU thread only
};

// ---------------------------------------------------------------------------
// A device thread: runs submitted jobs in order.  Not threaded (the
// deterministic mode), submit() runs the job at once on the caller's thread.
class DeviceWorker {
public:
    explicit DeviceWorker(const char* name) : name_(name) {}
    DeviceWorker(const DeviceWorker&) = delete;
    DeviceWorker& operator=(const DeviceWorker&) = delete;
    ~DeviceWorker() { stop(); }

    // Start the thread (threaded) or switch to inline jobs.  Call while no
    // job is pending.
    void start(bool threaded) {
        stop();
        if (!threaded) return;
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

    void submit(std::function<void()> job) {
        ++jobs_submitted_;
        if (!threaded()) { job(); return; }
        {
            std::lock_guard<std::mutex> lock(m_);
            jobs_.push_back(std::move(job));
            ++pending_;
        }
        cv_.notify_all();
    }

    // Whether a job is queued or running (any thread; a hint).
    bool busy() const { return pending_.load(std::memory_order_acquire) != 0; }

    // Run the next job on the caller's thread if the device thread has not
    // started it (and is not running one): a thread about to wait for the
    // job does it rather than wait for the device thread to wake.  Returns
    // whether it ran one.
    bool help() {
        if (pending_.load(std::memory_order_acquire) == 0) return false;
        std::unique_lock<std::mutex> lock(m_);
        if (running_ || jobs_.empty()) return false;
        ++helped_;
        run_front_locked(lock);
        return true;
    }
    static void help_fn(void* worker) { static_cast<DeviceWorker*>(worker)->help(); }

    // Wait until every submitted job has finished; everything they wrote is
    // visible afterwards.
    void wait_idle() {
        if (pending_.load(std::memory_order_acquire) == 0) return;
        ++waits_;
        while (help()) {}
        std::unique_lock<std::mutex> lock(m_);
        auto idle = [&] { return pending_.load(std::memory_order_relaxed) == 0; };
        while (!idle_cv_.wait_for(lock, DEVICE_WAIT_WARN_INTERVAL, idle))
            xlog::print(xlog::Level::warning, "[dev] CPU waiting for the %s thread\n", name_);
    }
    // Jobs submitted, wait_idle() calls that had to wait, and jobs help()
    // ran (the submitting thread's counts).
    uint64_t jobs() const { return jobs_submitted_; }
    uint64_t waits() const { return waits_; }
    uint64_t helped() const { return helped_; }
    const char* name() const { return name_; }

private:
    void loop() {
        // Writes from this thread into pages with translated code take the
        // cross-thread path even between runs of the CPU.
        Executor::tl_device_thread = true;
        std::unique_lock<std::mutex> lock(m_);
        for (;;) {
            // One job at a time, in order, here or in help().
            cv_.wait(lock, [&] { return !running_ && (stop_ || !jobs_.empty()); });
            if (jobs_.empty()) break;   // stop_, and nothing left to do
            run_front_locked(lock);
        }
    }

    void run_front_locked(std::unique_lock<std::mutex>& lock) {
        std::function<void()> job = std::move(jobs_.front());
        jobs_.pop_front();
        running_ = true;
        lock.unlock();
        job();
        lock.lock();
        running_ = false;
        pending_.fetch_sub(1, std::memory_order_release);
        idle_cv_.notify_all();
        cv_.notify_all();
    }

    const char*                       name_;
    platform::HostThread              thread_;   // 8 MB stack (macOS: 512 KB otherwise)
    std::mutex                        m_;
    std::condition_variable           cv_;
    std::condition_variable           idle_cv_;
    std::deque<std::function<void()>> jobs_;
    std::atomic<uint32_t>             pending_{0};
    bool                              stop_ = false;
    bool                              running_ = false;      // a job is running
    uint64_t                          jobs_submitted_ = 0;   // submitting thread only
    uint64_t                          helped_ = 0;           // submitting thread only
    uint64_t                          waits_ = 0;            // waiting thread only
};

