#pragma once
// ---------------------------------------------------------------------------
// frame_advance.hpp — run the guest a given number of frames, then pause.
//
// A frame ends at a vblank.  The pause is the host's callback, called on
// the CPU thread at the end of the device tick of that vblank, after every
// device has ticked (hw_tick_callback): the state is a whole tick's, and
// input the host sets during the pause (at device time D) is first seen by
// the devices in tick D + 1, as a recording replays it.  The callback
// returns when the host wants the guest to go on (after step() for the
// next frame, or off()).  The guest never sees the pause, so a run with
// frame advance is the same run as one without (device time stands still
// while it lasts).  A host that blocks there serves its own posted work
// meanwhile if it needs to.
//
// Threads: step() and off() from any thread.  Installing it (XboxHardware::
// frame_advance plus watch()) and removing it only while the CPU thread is
// not running the guest: before the run, or as work the emulation thread
// runs between slices (EmuThread::post).
// ---------------------------------------------------------------------------

#include <atomic>
#include <cstdint>

namespace systems::inline microsoft::xbox {

class FrameAdvance {
public:
    using PauseFn = void(*)(void* user, uint64_t vblank);

    // The vblank counter to follow (Nv2aState::vblank_count) and the pause.
    void watch(const uint64_t& vblank_count, PauseFn pause, void* user) {
        vblanks_ = &vblank_count;
        seen_ = vblank_count;
        pause_ = pause;
        user_ = user;
    }

    // Pause at the end of the `frames`-th frame from now (the next vblank
    // for 1).
    void step(uint32_t frames = 1) { left_.store(frames, std::memory_order_relaxed); }
    void off() { left_.store(0, std::memory_order_relaxed); }
    bool armed() const { return left_.load(std::memory_order_relaxed) != 0; }

    // The end of a device tick (hw_tick_callback), CPU thread.
    void end_of_tick() {
        if (*vblanks_ == seen_) return;
        seen_ = *vblanks_;
        uint32_t left = left_.load(std::memory_order_relaxed);
        if (left && left_.compare_exchange_strong(left, left - 1, std::memory_order_relaxed) && left == 1 && pause_)
            pause_(user_, seen_);
    }

private:
    const uint64_t* vblanks_ = nullptr;
    uint64_t seen_ = 0;
    PauseFn pause_ = nullptr;
    void* user_ = nullptr;
    std::atomic<uint32_t> left_{0};
};

} // namespace systems::xbox
