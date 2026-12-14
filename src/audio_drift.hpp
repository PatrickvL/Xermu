#pragma once
// ---------------------------------------------------------------------------
// audio_drift.hpp — keeps a host audio ring around half full by playing a
// little faster or slower.
//
// The emulator produces audio in device time, the host device consumes it
// at its own clock; even at full speed the two drift apart by a fraction of
// a percent, so a ring between them slowly fills up (then drops) or runs dry
// (then underruns).  The controller turns the ring's fill into a playback
// rate ratio for the host-side resampler: a PI controller on the smoothed
// fill, the ratio limited to 1 +- max_adjust (0.5%: under 9 cents, not
// heard as a pitch change), the integral limited the same way (no wind-up
// while emulation runs behind and the ring stays empty).  Host side only:
// nothing of it reaches the guest's timing.
//
// Tuning (fill f in ring lengths, consumer rate c frames/s, ring C frames,
// updates every T seconds): f' = (d - kp e - I) c/C, I' = (ki/T) e.  With a
// 120 ms ring at 48 kHz (c/C = 8.3/s) and T ~ 5 ms the defaults give a
// critically damped loop with a time constant of about 5 s.
// ---------------------------------------------------------------------------
#include <algorithm>

namespace systems::inline microsoft::xbox {

struct AudioDriftControl {
    double target = 0.5;          // wanted fill (fraction of the ring)
    double max_adjust = 0.005;    // ratio limit: 1 +- this
    double kp = 0.048;            // proportional gain (per unit of fill error)
    double ki = 2.6e-5;           // integral gain, per update
    double smooth = 0.01;         // fill smoothing, per update (time constant ~100 updates)

    double avg = 0.5, integral = 0.0, ratio = 1.0;

    // One update with the ring's fill (0-1); returns the playback ratio
    // (> 1: consume faster).
    double update(double fill) {
        fill = std::clamp(fill, 0.0, 1.0);
        avg += smooth * (fill - avg);
        const double err = avg - target;
        integral = std::clamp(integral + ki * err, -max_adjust, max_adjust);
        ratio = 1.0 + std::clamp(kp * err + integral, -max_adjust, max_adjust);
        return ratio;
    }
    void reset() { avg = target; integral = 0.0; ratio = 1.0; }
};

} // namespace systems::xbox
