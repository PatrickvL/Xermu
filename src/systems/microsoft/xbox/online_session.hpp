#pragma once
// ---------------------------------------------------------------------------
// online_session.hpp — the online-safe gate.
//
// Networked play needs every console in a session to run the original game
// logic at the original speed: a title patched to tick faster (a 60 or 120
// FPS unlock, a physics or tick-rate patch) moves in steps the unmodified
// games of the other players cannot follow, and a machine running faster
// than real time does the same.  So while a machine has its network
// connected (the NAT; system link later), Xermu
//
//  * applies no code patches, cheats or framerate unlocks to the guest: any
//    such feature asks online_safe_allows() first and refuses (with the
//    reason, for a toast) when it says no;
//  * keeps guest time at hardware speed: the guest's clocks (733 MHz TSC,
//    59.94 Hz vblank, kernel time) follow the device clock as always, and
//    the device clock is held to the wall clock (RealtimePacer) instead of
//    running ahead on a fast host (the frontend's emulation thread does that
//    offline too; xermu_capture only online); there is no fast-forward;
//  * still allows presentation-only enhancements (render scale, and later
//    upscaling, anti-aliasing and filtering) that change neither guest code
//    nor guest timing and reveal nothing new.  Of the game patches only the
//    aspect-ratio and HD resolution ones apply (FOV patches do not: a wider
//    view is an advantage); game_patch_rules.hpp names the rest as off.
//    Planned texture or mesh replacement packs are to be off as well.
//
// A title on disk that is already modified (an XBE whose sections do not
// match the digests in its headers) gets a warning before it goes online,
// not a block: xbe_integrity.hpp.
// ---------------------------------------------------------------------------
#include "core/s0_counter.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

namespace systems::inline microsoft::xbox {

namespace detail {
inline std::atomic<int>& online_session_count() {
    static std::atomic<int> n{0};
    return n;
}
} // namespace detail

// True while an emulated machine with its network connected exists.
inline bool online_session_active() {
    return detail::online_session_count().load(std::memory_order_acquire) > 0;
}

// Held by a networked machine (XboxHardware) for its lifetime.
class OnlineSession {
public:
    OnlineSession() = default;
    ~OnlineSession() { end(); }
    OnlineSession(const OnlineSession&) = delete;
    OnlineSession& operator=(const OnlineSession&) = delete;
    void begin() {
        if (!active_) { active_ = true; detail::online_session_count().fetch_add(1, std::memory_order_acq_rel); }
    }
    void end() {
        if (active_) { active_ = false; detail::online_session_count().fetch_sub(1, std::memory_order_acq_rel); }
    }
    bool active() const { return active_; }
private:
    bool active_ = false;
};

// The gate for anything that would change guest code or guest timing
// (patches, cheats, framerate unlocks, speed-up, fast-forward).  False while
// online, with `why` set to a sentence for the user.
inline bool online_safe_allows(const char* feature, std::string* why = nullptr) {
    if (!online_session_active()) return true;
    if (why)
        *why = std::string(feature) + " is off while the network is on: everyone in an online "
               "game must run the original game at its original speed.";
    return false;
}

// The host's wall clock for RealtimePacer: a monotonic clock and a sleep.
// (Tests put a fake one in its place to stall the host on purpose.)
struct SteadyHostClock {
    using time_point = std::chrono::steady_clock::time_point;
    static time_point now() { return std::chrono::steady_clock::now(); }
    static void sleep_for(std::chrono::nanoseconds d) { std::this_thread::sleep_for(d); }
};

// Holds a device clock to the wall clock: pace() sleeps while the guest is
// ahead of real time.  It cannot help a host that is behind.  After a host
// stall (a page fault, a shader compile, the scheduler) of up to
// MAX_CATCH_UP the guest runs unslowed until it is back on time; after a
// longer one (pause, a slow stretch) it starts over instead of letting the
// guest race to catch up.  Either way only the host sees it: the guest's
// clocks count device time, which a stall does not move.
template <class HostClock = SteadyHostClock>
class BasicRealtimePacer {
public:
    static constexpr std::chrono::milliseconds MAX_CATCH_UP{250};
    static constexpr std::chrono::milliseconds MAX_NAP{100};
    explicit BasicRealtimePacer(uint64_t ticks_per_second) : hz_(ticks_per_second) {}
    void reset(uint64_t device_ticks) {
        start_ticks_ = device_ticks;
        start_wall_ = HostClock::now();
        started_ = true;
    }
    // Returns how long it slept.
    std::chrono::nanoseconds pace(uint64_t device_ticks) {
        using namespace std::chrono;
        if (!started_ || device_ticks < start_ticks_) { reset(device_ticks); return nanoseconds(0); }
        const auto guest = nanoseconds(int64_t(double(device_ticks - start_ticks_) * 1e9 / double(hz_)));
        const auto wall = HostClock::now() - start_wall_;
        const auto ahead = guest - duration_cast<nanoseconds>(wall);
        if (ahead < -MAX_CATCH_UP) { reset(device_ticks); return nanoseconds(0); }   // fell behind
        if (ahead <= nanoseconds(0)) return nanoseconds(0);
        const auto nap = std::min<nanoseconds>(ahead, MAX_NAP);
        HostClock::sleep_for(nap);
        slept_ns.add(uint64_t(nap.count()));
        return nap;
    }
    S0Counter slept_ns;   // all it slept (the frontend's CPU load: the rest of the time)
private:
    uint64_t hz_;
    uint64_t start_ticks_ = 0;
    typename HostClock::time_point start_wall_{};
    bool started_ = false;
};
using RealtimePacer = BasicRealtimePacer<>;

} // namespace systems::xbox
