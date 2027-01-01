#pragma once
// ---------------------------------------------------------------------------
// input_replay.hpp — an input script (input_script.hpp) replayed at device
// ticks through a machine's device events.  Kept apart from the script
// format, which the frontend includes widely, so that the device event
// queue (and the platform headers behind it) stays out of those.
// ---------------------------------------------------------------------------

#include "core/device_events.hpp"
#include "frontend/input_script.hpp"

namespace frontend {

// The script's sets at their device ticks: a set stamped at device time D
// is applied when tick D + 1 begins (a device event, committed before the
// devices tick), so the guest reads it where the recording's did, however
// the run is sliced.  Presses stay with InputScript::apply between slices
// (the host passes them in with presses()).  CPU thread.
class InputReplay {
public:
    // Replay into `pad` on the machine whose events are `q`, whose device
    // time 0 is guest tick `base` (the ticks of machines before it, after
    // a relaunch: start again on the new one).
    // `rec`: also record each set as it is applied, at its own tick.
    void start(InputScript& s, DeviceEventQueue& q, device::usb::XboxPadInput& pad, uint64_t tps, uint64_t base,
               InputRecorder* rec = nullptr) {
        script_ = &s;
        rec_ = rec;
        events_ = &q;
        pad_ = &pad;
        tps_ = tps;
        base_ = base;
        post_next();
    }
    // Between slices: the presses held now on top of the sets.
    void presses(uint64_t now_us, uint64_t step) {
        now_us_ = now_us;
        step_ = step;
        script_->compose(now_us, step, *pad_);
    }

private:
    InputScript* script_ = nullptr;
    InputRecorder* rec_ = nullptr;
    DeviceEventQueue* events_ = nullptr;
    device::usb::XboxPadInput* pad_ = nullptr;
    uint64_t tps_ = 1, base_ = 0, now_us_ = 0, step_ = 0;

    void post_next() {
        if (script_->next >= script_->sets.size()) return;
        const uint64_t d = script_tick_of_us(script_->sets[script_->next].at, tps_);   // guest ticks
        const uint64_t due = d + 1 > base_ ? d + 1 - base_ : 0;
        events_->post(due, commit, this, d);
    }
    static void commit(void* user, uint64_t d) {
        auto& r = *static_cast<InputReplay*>(user);
        r.script_->apply_sets(script_us_of_tick(d, r.tps_));
        r.script_->compose(r.now_us_, r.step_, *r.pad_);
        if (r.rec_) r.rec_->record(script_us_of_tick(d, r.tps_), *r.pad_);
        r.post_next();
    }
};

} // namespace frontend
