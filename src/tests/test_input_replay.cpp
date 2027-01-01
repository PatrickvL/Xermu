// test_input_replay.cpp — input replay at device ticks and frame advance
// (frontend/input_script.hpp InputReplay, systems/microsoft/xbox/frame_advance.hpp).
//   - A recording's µs stamp names one device tick, for every tick.
//   - A set stamped at device time D reaches controller 1 as tick D + 1
//     begins (before the devices tick), also stamped across a relaunch's
//     base; the presses stay on top.
//   - A replay records each set at its own tick.
//   - Frame advance pauses exactly at each vblank asked for, one frame
//     apart, at the end of the tick (after every device), and a run with
//     pauses is the same as one without; a pad change made during a pause
//     reaches the devices in the same tick as its replay does.
#include "frontend/input_replay.hpp"
#include "systems/microsoft/xbox/frame_advance.hpp"
#include "systems/microsoft/xbox/xbox_system.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <memory>

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  %s: %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

constexpr uint64_t TPS = systems::xbox::DEVICE_TICKS_PER_SECOND;

struct Machine {
    std::unique_ptr<Executor> exec = make_test_executor();
    std::unique_ptr<systems::xbox::XboxHardware> hw;
    Machine() {
        systems::xbox::XboxOptions opts;
        opts.device_threads = false;   // deterministic
        hw.reset(systems::xbox::xbox_setup(*exec, opts));
    }
    ~Machine() {
        if (hw) hw->stop_device_threads();
        exec->destroy();
    }
    void tick() { systems::xbox::hw_tick_callback(hw.get()); }
};

void test_stamps() {
    std::printf("stamps and ticks\n");
    bool ok = true;
    for (uint64_t t = 0; t < 3 * TPS && ok; ++t)
        ok = frontend::script_tick_of_us(frontend::script_us_of_tick(t, TPS), TPS) == t;
    for (uint64_t t = 1'000'000'000'000ull; t < 1'000'000'100'000ull && ok; ++t)
        ok = frontend::script_tick_of_us(frontend::script_us_of_tick(t, TPS), TPS) == t;
    check(ok, "every tick's stamp names that tick (3 s, and 100,000 ticks after 16 days)");
}

// Controller 1's A value after each tick from `from` to `to`.
void test_replay() {
    std::printf("replay at device ticks\n");
    Machine m;
    auto& pad = m.hw->pads[0];
    for (uint64_t base : {uint64_t(0), uint64_t(5000)}) {   // a first machine, one after a relaunch
        frontend::InputScript s;
        const uint64_t d = base + m.hw->device_time + 1000;   // guest ticks
        check(s.add(frontend::script_format_ms(frontend::script_us_of_tick(d, TPS)) + ":a=200"), "a set line");
        check(s.add(frontend::script_format_ms(frontend::script_us_of_tick(d + 1, TPS)) + ":b=100"), "one a tick later");
        check(s.add("0:x:100000"), "a press");
        frontend::InputReplay r;
        r.start(s, m.hw->events, pad, TPS, base);
        r.presses(0, 0);
        while (base + m.hw->device_time < d) m.tick();
        const bool before = pad.analog[0] == 0 && pad.analog[2] == 255;
        m.tick();   // tick D + 1
        const bool at = pad.analog[0] == 200 && pad.analog[1] == 0 && pad.analog[2] == 255;
        m.tick();
        const bool next = pad.analog[1] == 100;
        check(before, base ? "after a relaunch: up to device time D, the old value" : "up to device time D, the old value");
        check(at, "as tick D + 1 begins: the new value, the press still on top");
        check(next, "the next set at its own tick");
        pad = device::usb::XboxPadInput{};
    }
}

// A replay with a recorder: each set is recorded at the tick it names.
void test_replay_records() {
    std::printf("a replay records its sets at their ticks\n");
    Machine m;
    frontend::InputScript s;
    const uint64_t d = m.hw->device_time + 3000;
    const std::string line = frontend::script_format_ms(frontend::script_us_of_tick(d, TPS)) + ":a=77";
    s.add(line);
    const char* path = "test_input_replay_rec.txt";
    std::remove(path);
    frontend::InputRecorder rec;
    check(rec.open(path, ""), "recorder open");
    frontend::InputReplay r;
    r.start(s, m.hw->events, m.hw->pads[0], TPS, 0, &rec);
    r.presses(0, 0);
    for (int i = 0; i < 5000; ++i) m.tick();   // one "step": the set commits mid-way
    rec.close();
    std::string got;
    if (FILE* f = std::fopen(path, "r")) {
        char b[128];
        while (std::fgets(b, sizeof b, f)) got += b;
        std::fclose(f);
    }
    std::remove(path);
    check(got == line + "\n", "the recording holds the set at its own tick, not the step's");
}

struct Stops {
    systems::xbox::FrameAdvance fa;
    Machine* m = nullptr;
    int count = 0;
    uint64_t vblank[3]{}, tick[3]{}, wire[3]{};
    uint32_t counter[3]{};
};

void test_frame_advance() {
    std::printf("frame advance\n");
    Machine a, b, c;
    Stops st;
    st.m = &a;
    st.fa.watch(a.hw->nv2a.vblank_count, [](void* u, uint64_t vblank) {
        auto& s = *static_cast<Stops*>(u);
        if (s.count < 3) {
            s.vblank[s.count] = vblank;
            s.tick[s.count] = s.m->hw->device_time;
            s.counter[s.count] = s.m->hw->nv2a.vblank_counter;
            s.wire[s.count] = s.m->hw->nvnet.wire_now;
        }
        if (s.count == 0) s.m->hw->pads[0].analog[0] = 200;   // the host's input, during the pause
        if (++s.count < 3) s.fa.step(1);
    }, &st);
    a.hw->frame_advance = &st.fa;
    for (int i = 0; i < 5000; ++i) { a.tick(); b.tick(); c.tick(); }
    const uint64_t v0 = a.hw->nv2a.vblank_count;
    st.fa.step(1);
    uint64_t b_wire_at_stop = 0;
    while (st.count == 0) {
        a.tick();
        b.tick();
        c.tick();
        if (st.count) b_wire_at_stop = b.hw->nvnet.wire_now;
    }
    // Machine c replays the change made in the first pause, stamped at its tick.
    frontend::InputScript s;
    s.add(frontend::script_format_ms(frontend::script_us_of_tick(st.tick[0], TPS)) + ":a=200");
    frontend::InputReplay r;
    r.start(s, c.hw->events, c.hw->pads[0], TPS, 0);
    r.presses(0, 0);
    const bool c_old_at_d = c.hw->pads[0].analog[0] == 0;
    a.tick(); b.tick(); c.tick();                             // tick D + 1
    const bool same_next = c.hw->pads[0].analog[0] == 200 && a.hw->pads[0].analog[0] == 200;
    for (int i = 0; i < 100'000; ++i) { a.tick(); b.tick(); }
    const uint64_t period = a.hw->nv2a.vblank_period();
    check(st.count == 3, "three pauses, one at each vblank asked for");
    check(st.vblank[0] == v0 + 1 && st.vblank[1] == v0 + 2 && st.vblank[2] == v0 + 3, "each one frame after the last");
    check(st.counter[0] == 0 && st.counter[1] == 0 && st.counter[2] == 0, "each at its vblank's tick");
    auto one_period = [&](uint64_t d) { return d == period || d == period + 1 || d + 1 == period; };   // (11945 or 11946)
    check(one_period(st.tick[1] - st.tick[0]) && one_period(st.tick[2] - st.tick[1]), "a vblank period apart");
    check(st.wire[0] == b_wire_at_stop, "at the end of the tick: every device has ticked (the NIC's wire clock)");
    check(c_old_at_d && same_next,
          "a change made during the pause (device time D) and its replay both reach the devices in tick D + 1");
    a.hw->pads[0] = b.hw->pads[0];
    check(a.hw->nv2a.vblank_count == b.hw->nv2a.vblank_count && a.hw->device_time == b.hw->device_time &&
              a.hw->nv2a.pcrtc_regs[systems::xbox::pcrtc::INTR / 4] == b.hw->nv2a.pcrtc_regs[systems::xbox::pcrtc::INTR / 4],
          "the same machine state as a run without pauses");
    a.hw->frame_advance = nullptr;
}

} // namespace

int main() {
    test_stamps();
    test_replay();
    test_replay_records();
    test_frame_advance();
    std::printf(g_failures ? "FAILED (%d)\n" : "PASS\n", g_failures);
    return g_failures ? 1 : 0;
}
