#pragma once
// ---------------------------------------------------------------------------
// netplay.hpp — "networked play active": the frontend's one predicate for
// online and system-link play, which keeps the title running behind the
// library and the settings (no pause: the other players' consoles do not
// wait), disables Pause, and locks the fairness settings (settings_class.hpp).
//
// The signal: the emulated NIC (nvnet.hpp) has a cable (a network backend
// attached: today the user-mode NAT, a system-link bridge later) AND it
// sent or received an Ethernet frame within the last kWindowMs (10 s) of
// wall-clock time: NvNetState::stat_tx_frames + stat_rx_frames moved.  A
// network that is on but idle (a title that never starts its network
// stack, a paused title) is not networked play.
//
// Not systems::xbox::online_session_active() alone: that holds for any machine with
// the NAT attached, idle or not (online_session.hpp's gate, which keeps
// guest timing and code original whenever the network is on, stays as it is).
//
// SDL-free (test_frontend).
// ---------------------------------------------------------------------------

#include <cstdint>

namespace frontend {

class NetPlayWatch {
public:
    static constexpr uint64_t kWindowMs = 10000;

    // Each frame: whether the NIC has a cable, its frame count (sent +
    // received), the wall clock.  Returns active().
    bool update(bool connected, uint64_t frames, uint64_t now_ms) {
        if (!connected) {
            seen_ = false;
            have_count_ = false;
            active_ = false;
            return false;
        }
        if (!have_count_) {          // a new machine (or cable): its first count is the base
            have_count_ = true;
            count_ = frames;
        } else if (frames != count_) {
            count_ = frames;
            seen_ = true;
            last_ms_ = now_ms;
        }
        active_ = seen_ && now_ms - last_ms_ <= kWindowMs;
        return active_;
    }
    void reset() { *this = NetPlayWatch{}; }
    bool active() const { return active_; }

private:
    bool     have_count_ = false;
    bool     seen_ = false;
    bool     active_ = false;
    uint64_t count_ = 0;
    uint64_t last_ms_ = 0;
};

} // namespace frontend
