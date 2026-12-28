# Device threads

Some device work can run on its own host thread without making the
emulation non-deterministic. The rule: **a device thread never changes
guest-visible state itself.** Its results are committed on the CPU thread at
the device time they are due, so the guest sees the same state at every
device time whether threads are on or off.

## Switch

`XERMU_DEVICE_THREADS` (and **Settings → Emulation → Device threads**) is
**on by default**; `0`, `off`, `false` or `no` turns it off
(`src/systems/microsoft/xbox/device_events.hpp`). With it off, the same jobs run inline when
they are submitted, and their results are still committed at their due
time. Every ctest runs in both modes.

## What runs on a device thread

- **The NV2A render thread** (on by default with device threads,
  `XERMU_VK_RENDER_THREAD`): under the lag model each kick's parse and
  render run as a job; their guest-visible effects commit at their due
  device time ([nv2a-renderer.md](nv2a-renderer.md#lag-model-and-render-thread)).

The renderer's other helper threads only compile pipelines.

The APU's frames (voice-list scan, sample generation, the GP and EP DSPs)
ran on a device thread until 82a44dd1; they now run on the CPU thread,
because on the APU thread a frame read guest RAM when the host got to it,
not at a guest time (Ford Racing 2 reached its first kick at a different
step on a loaded machine). The APU's worker and its threaded mode remain
for the unit tests (`test_apu_dsp`).

## How results are committed

- A device job's results are events in a `DeviceEventQueue`, each due at a
  device time (`src/systems/microsoft/xbox/device_events.hpp`).
- The CPU thread commits due events after each device tick
  (`hw_tick_callback` → `commit_device_events`), or at the next trace
  boundary when an event that is already due is published
  (`Executor::signal_device_events`).
- Events can be reserved ahead of time. If an event is due but its work is
  not finished, the CPU thread waits for it, so a device thread never falls
  behind the time it was given.
- APU results commit a fixed lag later (at most one audio frame); the GP's
  and EP's writes to guest RAM are logged and applied at the commit
  (`ApuDmaLog`).

The one known difference between the modes: device-thread RAM reads can
race with the guest as real DMA would.

## Determinism

With device threads off the whole machine is deterministic: the guest
clocks (RDTSC, PTIMER, kernel time) run on emulated time
([cpu-jit.md](cpu-jit.md#214-guest-time)), and a regression test checks that
two runs end in the same state. Use `XERMU_DEVICE_THREADS=0` when comparing
runs or bisecting.
