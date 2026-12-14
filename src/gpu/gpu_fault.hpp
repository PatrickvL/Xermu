// gpu_fault.hpp — a lost Vulkan device, latched once for the process.
//
// When the driver resets the GPU (VK_ERROR_DEVICE_LOST from a submit, a
// fence wait, an acquire or a present), every later call fails the same
// way.  The first report wins: it is logged once at error level with the
// GPU and driver and which call failed, the renderer and the presenter stop
// submitting, and the frontend tells the user (main.cpp).  No device
// recreation.  A fence wait that runs past its slice is logged once too.
// No Vulkan types here, so the latching is testable without a GPU
// (test_frontend).
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "cpu/log.hpp"

namespace systems::inline microsoft::xbox::gpu_fault {

struct State {
    std::atomic<bool>     lost{false};
    std::atomic<bool>     notice_pending{false};   // for the frontend, taken once
    std::atomic<bool>     timeout_logged{false};
    std::atomic<uint32_t> timeouts{0};
    std::mutex            m;
    std::string           where;                   // the call that saw the loss first
    std::string           gpu;                     // "name (driver ...)", set at start-up
};
inline State& state() {
    static State s;
    return s;
}

// The GPU and driver, for the messages (main.cpp, once the device is chosen).
inline void set_gpu_description(std::string desc) {
    std::lock_guard<std::mutex> lock(state().m);
    state().gpu = std::move(desc);
}
inline std::string gpu_description() {
    std::lock_guard<std::mutex> lock(state().m);
    return state().gpu;
}

inline bool device_lost() { return state().lost.load(std::memory_order_acquire); }

// A call returned VK_ERROR_DEVICE_LOST.  True for the first report only,
// which is logged.
inline bool report_device_lost(const char* where) {
    State& s = state();
    bool expected = false;
    if (!s.lost.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return false;
    std::string gpu;
    {
        std::lock_guard<std::mutex> lock(s.m);
        s.where = where ? where : "";
        gpu = s.gpu;
    }
    s.notice_pending.store(true, std::memory_order_release);
    xlog::print(xlog::Level::error,
                "[gpu] Vulkan device lost (VK_ERROR_DEVICE_LOST) in %s: the GPU driver reset the device; "
                "rendering stops. GPU: %s\n",
                where ? where : "?", gpu.empty() ? "unknown" : gpu.c_str());
    return true;
}
inline std::string lost_where() {
    std::lock_guard<std::mutex> lock(state().m);
    return state().where;
}
// The frontend's notice: true once after the loss.
inline bool take_notice() { return state().notice_pending.exchange(false, std::memory_order_acq_rel); }

// A bounded fence wait timed out (it goes on waiting).  True the first time,
// which is logged.
inline bool report_fence_timeout(const char* where, double seconds) {
    State& s = state();
    s.timeouts.fetch_add(1, std::memory_order_relaxed);
    if (s.timeout_logged.exchange(true, std::memory_order_relaxed)) return false;
    xlog::print(xlog::Level::warning, "[gpu] %s: GPU work not finished after %.0f s; still waiting\n",
                where ? where : "?", seconds);
    return true;
}

// A fence wait gives up after STUCK_SECONDS: the GPU work it waits for is
// treated as lost (logged, latched like VK_ERROR_DEVICE_LOST: rendering
// stops, the frontend tells the user) instead of blocking the emulator
// forever.  Far beyond any submission the renderer makes (it splits its
// work to about 50 ms; the longest measured is a 0.57 s Halo - Combat
// Evolved draw) and beyond driver hang checks (Windows' TDR is 2 s).
inline constexpr double STUCK_SECONDS = 60.0;
// After `seconds` of waiting at `where`: true when the wait should give up
// (the loss is then reported, once).
inline bool fence_wait_gives_up(const char* where, double seconds) {
    if (seconds < STUCK_SECONDS) return false;
    if (!device_lost()) {
        const std::string w = std::string(where ? where : "?") + " (GPU work not finished after " +
                              std::to_string(int(seconds)) + " s)";
        report_device_lost(w.c_str());
    }
    return true;
}

// The user-facing text.
inline std::string notice_text() {
    const std::string gpu = gpu_description(), where = lost_where();
    return "The GPU driver reset the device (Vulkan device lost" + (where.empty() ? std::string() : " in " + where) +
           "), so Xermu cannot draw any more.\n\nGPU: " + (gpu.empty() ? std::string("unknown") : gpu) +
           "\n\nPlease report this with the log (Settings > General > Logging) and restart Xermu.";
}

// Test hook: back to the start state.
inline void reset_for_test() {
    State& s = state();
    s.lost.store(false);
    s.notice_pending.store(false);
    s.timeout_logged.store(false);
    s.timeouts.store(0);
    std::lock_guard<std::mutex> lock(s.m);
    s.where.clear();
    s.gpu.clear();
}

} // namespace systems::xbox::gpu_fault
