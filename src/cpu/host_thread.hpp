#pragma once
// ---------------------------------------------------------------------------
// host_thread.hpp — a joinable thread with the same stack on every host.
//
// The emulation workers (CPU, NV2A, device events) run JIT code, HLE
// handlers and device models.  Secondary threads get 8 MB of stack on
// Linux and 1 MB on Windows, but only 512 KB on macOS, and std::thread
// cannot ask for more.  On macOS HostThread is a pthread with an 8 MB
// stack; elsewhere it is a std::thread.  Interface: the subset of
// std::thread the workers use (construct, move, joinable, join).
// ---------------------------------------------------------------------------

#include <cstddef>
#include <exception>
#include <functional>
#include <utility>
#ifdef __APPLE__
#  include <pthread.h>
#  include <memory>
#  include <system_error>
#else
#  include <thread>
#endif

namespace platform {

class HostThread {
public:
    static constexpr size_t STACK_SIZE = 8u << 20;

    HostThread() = default;
    HostThread(const HostThread&) = delete;
    HostThread& operator=(const HostThread&) = delete;

#ifdef __APPLE__
    template <class F>
    explicit HostThread(F&& f) {
        auto fn = std::make_unique<std::function<void()>>(std::forward<F>(f));
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, STACK_SIZE);
        const int r = pthread_create(&thread_, &attr, &entry, fn.get());
        pthread_attr_destroy(&attr);
        if (r != 0) throw std::system_error(r, std::generic_category(), "pthread_create");
        fn.release();  // owned by the thread now
        joinable_ = true;
    }
    HostThread(HostThread&& o) noexcept : thread_(o.thread_), joinable_(std::exchange(o.joinable_, false)) {}
    HostThread& operator=(HostThread&& o) noexcept {
        if (joinable_) std::terminate();  // as std::thread
        thread_ = o.thread_;
        joinable_ = std::exchange(o.joinable_, false);
        return *this;
    }
    ~HostThread() {
        if (joinable_) std::terminate();  // as std::thread
    }
    bool joinable() const { return joinable_; }
    void join() {
        pthread_join(thread_, nullptr);
        joinable_ = false;
    }

private:
    static void* entry(void* p) {
        std::unique_ptr<std::function<void()>> fn(static_cast<std::function<void()>*>(p));
        (*fn)();
        return nullptr;
    }
    pthread_t thread_{};
    bool joinable_ = false;
#else
    template <class F>
    explicit HostThread(F&& f) : thread_(std::forward<F>(f)) {}
    HostThread(HostThread&&) noexcept = default;
    HostThread& operator=(HostThread&&) noexcept = default;
    bool joinable() const { return thread_.joinable(); }
    void join() { thread_.join(); }

private:
    std::thread thread_;
#endif
};

} // namespace platform
