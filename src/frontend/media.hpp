#pragma once
// ---------------------------------------------------------------------------
// media.hpp — the console's front panel as the frontend drives it: the eject
// button (open / close the tray, put another disc in while it is open) and
// the power button.
//
// The frontend only presses the buttons (the SMC reports them, the kernel
// answers: the eject button with a tray command, the power button with its
// shutdown) and swaps the disc in the drive while the tray is open.  It
// never moves the tray itself: a kernel that does not answer leaves the
// tray where it is, and the user is told so.
//
// MediaControl and PowerWatch are SDL-free state machines (test_frontend);
// app_input.cpp implements MediaPort over the running machine and calls tick()
// every frame: MediaControl with guest time (the device clock in ms, so a
// host slower than real time doesn't cut the kernel's answer short),
// PowerWatch with the wall clock (it must also end when the machine hangs).
// Their waits stand still while the title is paused (the machine runs
// nothing then).
// ---------------------------------------------------------------------------

#include <cstdint>
#include <string>

namespace frontend {

// The machine side of the front panel.
struct MediaPort {
    virtual ~MediaPort() = default;
    virtual bool tray_open() const = 0;                    // the SMC's TRAY_STATE says open
    virtual void press_eject() = 0;                        // the eject button (SMC event)
    // Put `path` in the drive (the tray is open); false with `err` if it
    // can't be used.
    virtual bool insert(const std::string& path, std::string& err) = 0;
    // Guest time (ms) at which the machine took the last press_eject, 0
    // while it hasn't yet (a press posted to the emulation thread waits for
    // the end of its time slice, which can span seconds of guest time while
    // the guest idles); 0 always: the press is taken at once.
    virtual uint64_t press_taken_ms() const { return 0; }
};

class MediaControl {
public:
    // How long the kernel may take to answer a button press (guest time),
    // and a wall-clock backstop for an emulation that stalls (the device
    // clock then stands still).
    static constexpr uint64_t kAnswerMs = 3000;
    static constexpr uint64_t kWallBackstopMs = 30000;

    struct Event {
        std::string notice;     // for the user ("" none)
        std::string inserted;   // a disc went into the drive ("" none)
    };

    bool busy() const { return phase_ != Phase::Idle; }
    // The tray is opening or closing on our request, or a disc is being swapped.
    bool swapping() const { return phase_ == Phase::SwapOpen || phase_ == Phase::SwapClose; }

    // The eject button: the tray opens if closed, closes if open.  now_ms:
    // guest time; wall_ms: the wall clock (0: no backstop).
    Event eject(MediaPort& m, uint64_t now_ms, uint64_t wall_ms = 0) {
        settle(m);
        if (busy()) return {"The tray is still moving", {}};
        want_open_ = !m.tray_open();
        m.press_eject();
        begin(Phase::Toggle, now_ms, wall_ms);
        return {};
    }
    // Put `path` in the drive: open the tray (if closed), swap the disc,
    // close the tray.
    Event swap(MediaPort& m, const std::string& path, uint64_t now_ms, uint64_t wall_ms = 0) {
        settle(m);
        if (busy()) return {"The tray is still moving", {}};
        path_ = path;
        if (!m.tray_open()) {
            want_open_ = true;
            m.press_eject();
            begin(Phase::SwapOpen, now_ms, wall_ms);
            return {};
        }
        return insert_and_close(m, now_ms, wall_ms);
    }

    // Every frame.  `paused`: the machine runs nothing (the waits stand still).
    Event tick(MediaPort& m, uint64_t now_ms, bool paused, uint64_t wall_ms = 0) {
        if (phase_ == Phase::Idle) { last_ms_ = now_ms; last_wall_ = wall_ms; return {}; }
        if (paused && now_ms > last_ms_) deadline_ms_ += now_ms - last_ms_;
        if (paused && wall_ms > last_wall_) wall_deadline_ += wall_ms - last_wall_;
        last_ms_ = now_ms;
        last_wall_ = wall_ms;
        // The kernel's time to answer counts from when the press was taken.
        if (const uint64_t taken = m.press_taken_ms(); taken && taken + kAnswerMs > deadline_ms_)
            deadline_ms_ = taken + kAnswerMs;
        const bool open = m.tray_open();
        if (open == want_open_) {
            const Phase done = phase_;
            phase_ = Phase::Idle;
            if (done == Phase::SwapOpen) return insert_and_close(m, now_ms, wall_ms);
            return {};
        }
        if (now_ms < deadline_ms_ && (!wall_ms || wall_ms < wall_deadline_)) return {};
        const Phase failed = phase_;
        phase_ = Phase::Idle;
        if (failed == Phase::SwapClose)
            return {"The kernel didn't answer the eject button: the new disc is in, the tray stays open", {}};
        return {want_open_ ? "The kernel didn't answer the eject button: the tray stays closed"
                           : "The kernel didn't answer the eject button: the tray stays open", {}};
    }

    void reset() { phase_ = Phase::Idle; path_.clear(); }

private:
    enum class Phase { Idle, Toggle, SwapOpen, SwapClose };
    Phase       phase_ = Phase::Idle;
    bool        want_open_ = false;
    uint64_t    deadline_ms_ = 0, last_ms_ = 0;
    uint64_t    wall_deadline_ = 0, last_wall_ = 0;
    std::string path_;

    // A press may come before the next tick has seen the tray arrive (the UI
    // reads the tray state itself, and a menu click can follow in the same
    // frame): a toggle or the closing of a swap whose tray is where it was
    // sent is done, not still moving.  (The opening of a swap still needs its
    // tick: that inserts the disc.)
    void settle(const MediaPort& m) {
        if ((phase_ == Phase::Toggle || phase_ == Phase::SwapClose) && m.tray_open() == want_open_)
            phase_ = Phase::Idle;
    }
    void begin(Phase p, uint64_t now_ms, uint64_t wall_ms) {
        phase_ = p;
        deadline_ms_ = now_ms + kAnswerMs;
        last_ms_ = now_ms;
        wall_deadline_ = wall_ms + kWallBackstopMs;
        last_wall_ = wall_ms;
    }
    Event insert_and_close(MediaPort& m, uint64_t now_ms, uint64_t wall_ms) {
        std::string err;
        Event ev;
        if (!m.insert(path_, err)) {
            ev.notice = "Can't use that disc image: " + err + " (the tray stays open)";
            return ev;
        }
        ev.inserted = path_;
        want_open_ = false;
        m.press_eject();
        begin(Phase::SwapClose, now_ms, wall_ms);
        return ev;
    }
};

// The power button: pressed, the console powers off once its kernel has
// shut down.  A kernel that does not answer: the frontend offers to stop
// the machine.
class PowerWatch {
public:
    static constexpr uint64_t kAnswerMs = 5000;
    enum class Result { None, PoweredOff, NoAnswer };

    bool pending() const { return pending_; }
    void press(uint64_t now_ms) {
        if (pending_) return;
        pending_ = true;
        deadline_ms_ = now_ms + kAnswerMs;
        last_ms_ = now_ms;
    }
    // Every frame; `powered_off`: the machine has shut down.  NoAnswer once
    // a press (the wait then ends: keep_waiting starts another).
    Result tick(uint64_t now_ms, bool powered_off, bool paused) {
        if (!pending_) return Result::None;
        if (powered_off) { pending_ = false; return Result::PoweredOff; }
        if (paused && now_ms > last_ms_) deadline_ms_ += now_ms - last_ms_;
        last_ms_ = now_ms;
        if (now_ms < deadline_ms_) return Result::None;
        pending_ = false;
        return Result::NoAnswer;
    }
    // After NoAnswer: wait for the shutdown again (no new press).
    void keep_waiting(uint64_t now_ms) { pending_ = false; press(now_ms); }
    void reset() { pending_ = false; }

private:
    bool     pending_ = false;
    uint64_t deadline_ms_ = 0, last_ms_ = 0;
};

} // namespace frontend
