// Host performance meter: what the host spends on the emulated GPU, measured
// (never queried from the OS), so that a change of host speed (power plan,
// DVFS, thermal limits, other load) shows up the same way on every OS and
// GPU vendor.
//
// Per window of host time (WINDOW_S): the wall time, the GPU time of the
// renderer's submissions (Vulkan timestamps), the CPU time blocked in fence
// waits, the renderer's own CPU time apart from those waits, and the frames
// presented.  Each window's shares are smoothed (EWMA, ALPHA per window).
// Nothing here changes what is rendered or the guest's timing.
#pragma once

#include <chrono>
#include <cstdint>

namespace systems::inline microsoft::xbox {

struct HostPerfMeter {
    using clock = std::chrono::steady_clock;
    static constexpr double WINDOW_S = 0.5;
    static constexpr double ALPHA = 0.3;   // weight of the newest window

    // --- Accumulation (renderer thread) ---
    void add_gpu(double ns)    { if (ns > 0) cur.gpu_ns += ns; }
    void add_wait(double ns)   { if (ns > 0) cur.wait_ns += ns; }
    void add_render(double ns) { if (ns > 0) cur.render_ns += ns; }   // render() wall, waits included
    void add_frame()           { ++cur.frames; }

    // The smoothed shares of wall time, and the windows seen (0: none yet).
    struct Shares {
        double gpu = 0;      // GPU busy (submission spans)
        double wait = 0;     // CPU blocked on the GPU
        double render = 0;   // renderer CPU work (render() minus waits)
        double other = 0;    // the rest: guest emulation, frontend, idle
        double fps = 0;      // frames presented per second (0 headless)
        // The CPU blocked on the GPU while the GPU had nothing to do
        // (submission and wake-up latency, batch boundaries): an estimate,
        // wait minus GPU busy (GPU work outside the waits makes it low).
        double idle_wait() const { return wait > gpu ? wait - gpu : 0.0; }
    };
    const Shares& smoothed() const { return avg; }
    const Shares& last() const { return now_shares; }
    uint64_t windows() const { return n_windows; }

    // Closes the window when WINDOW_S has passed; true then (smoothed()
    // and last() updated).
    bool tick() {
        const clock::time_point t = clock::now();
        if (!started) { started = true; t0 = t; return false; }
        const double wall_ns = std::chrono::duration<double, std::nano>(t - t0).count();
        if (wall_ns < WINDOW_S * 1e9) return false;
        Shares s;
        s.gpu = cur.gpu_ns / wall_ns;
        s.wait = cur.wait_ns / wall_ns;
        s.render = (cur.render_ns > cur.wait_ns ? cur.render_ns - cur.wait_ns : 0.0) / wall_ns;
        s.other = 1.0 - s.wait - s.render;
        if (s.other < 0) s.other = 0;
        s.fps = cur.frames * 1e9 / wall_ns;
        now_shares = s;
        if (n_windows == 0) avg = s;
        else {
            auto mix = [](double& a, double b) { a += ALPHA * (b - a); };
            mix(avg.gpu, s.gpu); mix(avg.wait, s.wait); mix(avg.render, s.render);
            mix(avg.other, s.other); mix(avg.fps, s.fps);
        }
        ++n_windows;
        cur = {};
        t0 = t;
        return true;
    }

private:
    struct Acc { double gpu_ns = 0, wait_ns = 0, render_ns = 0; uint64_t frames = 0; };
    Acc cur;
    Shares avg, now_shares;
    uint64_t n_windows = 0;
    bool started = false;
    clock::time_point t0;
};

} // namespace systems::xbox
