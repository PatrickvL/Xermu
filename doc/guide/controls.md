# Controls

## Keyboard and mouse

Click in the game to capture the mouse; Esc releases it. In fullscreen a
title starts with the mouse captured, so the menu bar stays hidden. The default
mapping for controller 1 (primary key, alternate key):

| Xbox control | Keys and mouse |
|---|---|
| Left stick | W A S D, or the arrow keys |
| Right stick | the mouse, or I J K L |
| Left / right stick click | Left Shift / middle mouse button or V |
| Left trigger | right mouse button, or F |
| Right trigger | left mouse button, or G |
| A, B, X, Y | Space, C (or Left Ctrl), R, E |
| Black / White | Q / Z |
| D-pad | 1 2 3 4, or the mouse wheel (up / down) |
| Start / Back | Return / Tab (or Backspace) |

Everything can be rebound under **Settings → Input → Bindings**: click a
cell, then press the key, mouse button or gamepad control. The same tab
sets which input drives each of the four controller ports, the mouse
sensitivity, Y inversion, key smoothing (how fast keys sweep a stick) and
the gamepad dead zone.

## Hotkeys

Frontend shortcuts never reach the title. Each action has a primary and an
alternative key; on a Mac keyboard the function keys may need Fn.

| Windows / Linux | macOS | Action |
|---|---|---|
| Esc, Ctrl+Alt | Esc, Ctrl+Cmd | release the mouse |
| Ctrl+O, F1 | Cmd+O, F1 | the library over the running title (which pauses, except in network play); Esc goes back to it, starting another title replaces it; without a title: open a title |
| Ctrl+Comma, F2 | Cmd+Comma, F2 | settings; Esc closes them, back to what was behind |
| F3 | F3 | FPS / emulation speed / activity overlay |
| Ctrl+R, F5 | Cmd+R, F5 | restart the title, after a confirmation (unsaved progress is lost) |
| F6, Pause | F6, Cmd+Shift+P | pause / resume (off during network play) |
| Shift+F6 | Shift+F6 | frame advance on / off (off during network play; see [Frame advance](#frame-advance)) |
| F10 | F10 | frame advance: the next frame |
| Shift+F4 | Shift+F4 | save state to the State menu's slot (see [Save states](#save-states)) |
| F4 | F4 | load state from that slot: the title starts again from it (unsaved progress is lost) |
| F7 | F7 | the console's eject button: open / close the DVD tray |
| F8 | F8 | next disc of a multi-disc set |
| F9 | F9 | the console's power button |
| F11, Alt+Enter | Ctrl+Cmd+F, F11 | fullscreen |
| F12 | F12, Cmd+Shift+S | screenshot (PNG in the `screenshots` folder next to `xermu.ini`) |
| Alt+F4 (Windows), Ctrl+Q (Linux) | Cmd+Q | quit |
| ?, Help | ?, Help | the list of shortcuts with their current keys (also from the `?` in the menu bar and the library, and from the controller menu) |

The overlay (F3, top right) shows the frames presented per second, the
emulation speed (100 % = a console's), and what the emulated console does,
each over the last half second: `CPU` the share of time the emulation
thread works (the rest it waits to keep real-time speed), `GPU` the host
GPU busy with the title's graphics, `APU` the host time of the audio
processor's work; `DVD` the disc reads and `HDD` the hard disk reads /
writes in MB/s. A title that stalls shows all of them going quiet. The last
line is the network: `Net: off` (no cable), `Net: NAT, link up`, or with a
bridge `Net: tap:NAME up` or `down` (in orange: on Windows and macOS it says
`Linux only so far`), then the console's MAC address.

Restart works only with a title running, and always asks first ("Restart
<title>? Unsaved progress is lost.", Cancel focused; B or Esc cancels). A
restarted title starts with the current settings, so settings that apply
after a restart take effect.

The keys can be changed under **Settings → Hotkeys**: a key, a chord with
Ctrl / Alt / Shift / Super (Cmd / Option on macOS, Win on Windows), or
modifiers alone (Ctrl+Alt). F-keys and Ctrl / Alt / Super chords also work
while the library's search box has the keyboard. Settings files from older
versions keep their custom keys.

### Network play

Xermu treats a title as in network play when the emulated network card has
a cable (a network backend is attached) and has sent or received a frame in
the last 10 seconds; a network that is on but idle does not count. During
network play:

- the library, the settings and the other menus do not pause the title (its
  controllers rest while the menus have them);
- Pause is greyed out with the reason, and its hotkey only says why;
- settings held fair online (fast disc loading) keep the console's
  behaviour and are read-only (see [fair play](settings.md#fair-play-online));
- a **Network play** badge in the top-left corner says "No pause; fairness
  settings locked".

### Window in the background, controller unplugged

With its window in the background (no focus, or minimised) Xermu pauses the
title and goes on when the window is back, unless you or a menu paused it.
The sound follows **Settings → Audio → In the background**: keep, lower (to
a quarter) or mute (the default). Both are settings and apply at once; the
pause never happens during network play.

A gamepad that feeds a controller port and is unplugged while a title runs
shows a notice and pauses the title until as many gamepads are connected
again; resuming by hand ends the wait. During network play there is only
the notice.

## Gamepad and the controller menu

Gamepads that SDL supports work as Xbox controllers (port 1 takes the
keyboard and mouse plus gamepad 1, port N gamepad N, unless set otherwise).

A gamepad also drives Xermu itself:

- In the library the D-pad picks a title and A starts it.
- **Hold Back + Start for a second** (or press the Guide button) to open the
  controller menu. Until the hold completes the buttons reach the title as
  usual, so a game's own Back + Start combinations still work.
- The menu pauses the title and offers what the menu bar does: back to the
  library (or to the game), Pause / Resume (Pause keeps the title paused once
  the menu closes; off during network play), restart (after the
  confirmation), screenshot, eject or close the tray, the next disc, insert a
  disc, power off, settings, the shortcut list, fullscreen, the FPS overlay,
  show / hide the log and quit; with the library over a title also back to
  the title and stop the title; in the library also opening a title or disc
  image, adding a library folder and rescanning.
- In the settings, Y on a binding or hotkey opens its menu (clear, default),
  as a right click does.
- B closes the menu, the settings and the file browser. While they are open
  the gamepad drives them, not the title.
- While a gamepad is in use, files are picked in Xermu's own browser
  instead of the desktop's dialog, and the bar over a running title stays
  hidden until the mouse moves.

`--fullscreen` and `--windowed` choose how Xermu starts.

## Recording controller input

Xermu can write what you play on controller 1 to a script that the headless
capture tool replays, for example to get an automated run to a game's
menu or a scene:

- Turn on **Settings > Emulation > Record controller input**, or start Xermu
  with `XERMU_INPUT_RECORD=1` (or `XERMU_INPUT_RECORD=<file>` for a file of
  your choice; `0` turns it off).
- Or, for one start, **Input > Record input to...** in the menu bar over a
  running title (or the same button in Settings > Emulation) asks for a
  file; the next start records there (with a title running, Xermu offers to
  restart it), whatever the setting says. Xermu's own file browser (with a
  controller, in Gaming Mode) cannot name a new file: use the setting there.
- Each title start writes a new file,
  `~/.local/share/xermu/perf/input/<Title>.txt` on Linux (the `perf/input`
  folder of Xermu's data folder elsewhere). `<Title>` is the archive's,
  image's or folder's name; an existing file is never overwritten, a number
  is added instead (`<Title>_2.txt`).
- While it records, the title runs with device threads off (deterministic
  mode) and with a fixed boot clock; the window title and a notice say so.
- Every change of the buttons, triggers and sticks is a line `T:B=V`: from
  guest millisecond `T` on, control `B` reads `V` (the exact analog value).
  `T` carries the µs of the device tick the change took effect at, and a
  replay applies it at that same tick.
  The header names the Xermu version and the settings, and ends with a
  `# replay:` line with the `xermu_capture` command that replays it with the
  same settings (`--input-script <file>`).
- When the recorded title ends (another title started, Stop, Restart, or
  Xermu closed), its last picture, without the menus, is saved next to the
  recording as `<Title>.png`, and a line `# end: <guest ms> <Title>.png`
  (`no picture` if it showed none, or if it ended another way: a power-off,
  a reset, or a picture that could not be saved) goes into the recording. A title that
  switches to another XBE by itself goes on in the same recording.

Limits: only controller 1 is recorded. A replay was checked to reach the
same screen as the session it came from with the same Xermu build, under
HLE; another build, other settings (language, EEPROM, a hard disk with
other saves) or a guest kernel may take the title elsewhere.

### Replaying a recording

**Input > Replay input...** (or the button in Settings > Emulation) picks a
recording; the next title start replays it into controller 1 (with a title
running, Xermu offers to restart it). Each change goes in at the device tick
it was recorded at, with device threads off and the recording's boot clock
(`XERMU_BOOT_TIME` from its `# replay:` line, unless the environment sets
one). A badge at the top left says "Replaying <file>: N of M changes" with
the guest time; your controller 1 does not reach the title until the
replay's last change is in, then a notice says it is yours again. A title
that switches to another XBE goes on replaying. The title starts with the
settings of now, not those in the recording's header: set them as the
header says for the replay to reach the same point. A replay is not
recorded again (one or the other per start), and a replay or recording
chosen this way applies once.

## Frame advance

**Input > Frame advance** (Shift+F6) pauses the running title at the end of
each frame: **Input > Next frame** (F10) runs it to the end of the next one.
The badge at the top left says "Frame advance: paused at frame N". The
guest never sees the pauses (its clocks count device time, which stands
still), so a run with frame advance is the same run as without; input you
give while it is paused is seen from the next frame on, and a recording
stamps it there too. Frame advance is off during network play, and goes
off when the title stops, restarts or is replaced.

## Save states

The running bar's **State** menu saves the running title to a slot and
loads it back: **Save state** (Shift+F4) and **Load state** (F4) use the
slot ticked below them (Slot 1 to 4); each slot's line says when it was
saved, or that it is empty. The usual F5 / F7 pair is Restart and Eject in
Xermu. A save keeps a small picture of the frame shown with the state,
works while paused, and replaces what the slot held. A load starts the
title again and puts it where the state was; whatever was not saved is
lost.

Save states are early work. A save or load that cannot be exact is
refused, and the notice gives the reason. Every emulated chip is saved, so
a title that draws, plays sound and has a controller in its port saves and
loads: Ford Racing 2 and The Simpsons: Road Rage were saved, loaded and ran
on exactly as an unbroken run would, and Turok: Evolution was saved in
gameplay, Xermu closed and started again, and the state loaded into the same
scene. Titles run by the built-in HLE kernel or by Xermu's own guest kernel
(oxkrnl) can be saved. What is refused today: the network or an online
session; a USB device passed through from the host (Linux); a title started
through nboxkrnl; a replayed recording; and a save while the emulated
graphics chip still has work queued that cannot be stopped yet (the save
tries again for a moment, then says so). Loading is also off while input is
recorded or replayed.

A state loads only into a Xermu that runs the title the same way: the same
build's state layout (a newer build that changed it refuses older states,
naming both versions) and the same settings that decide the title's timing,
such as HLE kernel call time (`XERMU_HLE_CALL_TIME`). A load was tested only
on the computer that saved the state.

States live in the `states` folder next to `xermu.ini`, one folder per
title (its title ID), `slot1.xsav` to `slot4.xsav`. The title's saves on its
hard disk are not in them: a state holds the disk's scratch partitions, but
loads only onto the save partitions as they were when it was saved. Once the
title has written a game save there, older states are refused, and the
message says so. A state from a title another one
started (a dashboard's launch, a disc's second program) is refused too, as
the load starts the first one again.

### Rolling snapshots

Settings > Emulation > **Rolling snapshots** saves a state on its own every
so many seconds of the title's time (0, the default, is off) and keeps the
newest ones (**kept**, 8 by default, at most 64), deleting older ones. The
line next to it shows the space they take, or will take once that many are
kept. They go in the title's `states` folder under `auto`, and are not saved
when the disk would have less than 1 GB free: the snapshots then stop with
a notice, as they do when a save is refused, until the title starts again.
The **State** menu's **Snapshots** lists them, newest first, with the
title's time and when each was written; choosing one loads it as a slot
loads. For one session, `--snapshot-every SECONDS`, `--snapshot-keep N`
and `--snapshot-dir DIR` set them on the command line instead.

`--control-pipe NAME` lets a tool on the same computer, run by the same user,
ask for a save or a load (debugging, tests): `list`, `save [FILE]` and
`load FILE`, one per line, on the named pipe `\\.\pipe\NAME` (Windows) or the
socket `NAME.sock` in the runtime folder (elsewhere). Files are only read or
written in the title's `states` folder or the `--snapshot-dir` folder.
Nothing listens without the option.

## Other devices in a controller port

Settings > Input > Ports, **Devices in the ports**, puts another device in a
controller port instead of the Xbox controller: the Steel Battalion
controller. Every port holds the Xbox controller by default. The choice is
saved in `xermu.ini` (`[input]`, `port1_device` to `port4_device`:
`controller`, `sbc` or `usb:VID:PID`) and applies when the title starts.

`XERMU_PORT_DEVICES`, when set, decides instead (the settings window shows
its devices, greyed out), as a comma-separated list of `PORT:KIND`
(port 1-4):

- `sbc`: the Steel Battalion controller, emulated. Its sticks, pedals and
  main buttons come from that port's controller bindings: left stick aims,
  right stick changes the sight, D-pad left / right turns the rotation lever,
  D-pad up / down shifts gears (one gear per press), the left and right
  triggers are the left and right pedals, A main weapon, B fire, X lock-on,
  Y sight change, Black sub weapon, White magazine change, Start start, Back
  ignition. The panel's other buttons are keys: keypad 7-9 F1-F3, 5-9 comm
  1-5, End eject, H hatch, O open / close, M map zoom, N mode select, U sub
  monitor, Page Up / Page Down main monitor zoom, keypad 1-6 chaff,
  extinguisher, washing, tank detach, override, night scope, T FSS,
  Y manipulator, P line colour, keypad 0 . / * - the five toggles (filter,
  oxygen, fuel flow, buffer material, VT location). Settings > Input >
  **Steel Battalion** rebinds them (a key, a mouse button or the wheel for
  each panel button; right-click a cell to clear it), and can give keys to
  the buttons the controller bindings drive as well. They are saved in
  `xermu.ini` under `[steel_battalion]`, and can differ per game.
- `usb:VID:PID`: a USB device of the host, passed through (Linux; see
  below), for example `2:usb:045e:0202` for an original controller on a
  USB adapter. The settings window has no choice for it: set it in
  `xermu.ini` or with the variable.

A port with such a device stays with it while Xermu runs: connecting the
port in the settings does not put a controller there.

### USB passthrough (Linux)

Xermu talks to the device through libusb-1.0 (the `libusb-1.0-0` package;
tested with 1.0.26), loaded when a device is passed through. The device
must be accessible to your user; Xermu changes nothing on the system, so add
a udev rule yourself, for example `/etc/udev/rules.d/70-xermu-usb.rules`
with one line per device:

```
SUBSYSTEM=="usb", ATTR{idVendor}=="045e", ATTR{idProduct}=="0202", MODE="0660", TAG+="uaccess"
```

then `sudo udevadm control --reload` and plug the device in again (this
rule has not been tried here). While Xermu holds the device, libusb detaches
a kernel driver bound to it (such as `xpad`) and attaches it again when
Xermu lets go (libusb's auto-detach; not tried here either).

What is passed through: the guest's control requests as sent (its address
and configuration stay local, the configuration is also set on the
device) and the interrupt endpoints, read and written by background
threads. Bulk and isochronous endpoints are not. A control request waits
for the device, and interrupt data arrives on the device's schedule, so
runs with a passed-through device are not reproducible.

Tested so far: against a fake device in the unit test, and opening a host
device through libusb and reading its device descriptor. Not tried yet: a
title with a passed-through controller.
