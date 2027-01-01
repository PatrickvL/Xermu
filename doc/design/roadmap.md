# Roadmap: planned work

This page lists work that is planned but not finished. Anything not marked
otherwise has **not been started**. What already works is described in the
[user guide](../guide/README.md) and the
[design notes](README.md); design notes for each area are linked from the items.

Every item follows these rules:

- **Faithful by default.** Guest-visible behaviour follows the hardware. An
  enhancement is an option, off in the Faithful preset, and must not change
  what a title sees unless it is meant to (and is then labelled as a hack).
- **Online play stays fair.** Anything that changes game logic or speed
  (patches, cheats, frame-rate unlocks, fast-forward, overclocking) goes
  through `xbox::online_safe_allows()` and is refused while online.
  Presentation-only options (render scale, filters, presets) stay available.
- **New shaders are single-source.** They also compile as C++, with a
  conformance test, from the start.
- **Only tested facts in the docs.** When an item lands, the docs state
  what was tested; the rest is labelled untested.

## 1. Planned or under way

| Area | Plan | State |
|---|---|---|
| Titles in-game | Both kernels (HLE and oxkrnl) run available titles to gameplay without crashes, slowdowns or endless loops, with correct graphics and sound. This comes before everything else | Under way |
| Cycle-time default | Cycle-time timing (`XERMU_CYCLE_TIME=1`, P6 cycle table) is the default under guest kernels since c3f5ff7, under HLE since d5c16be2 and for BIOS boots since af99a5ed. The table is not yet calibrated against hardware | Done (guest kernels, HLE, BIOS boots) |
| Device threads | Device emulation on its own threads, advancing on the CPU's virtual clock; guest-visible effects committed on the CPU thread. Threaded by default, with a deterministic single-threaded opt-out for debugging and tests. The GPU's parse and render run on a render thread (default since da419de3); the APU's frames went back to the CPU thread (82a44dd1), where their guest RAM reads happen at a guest time | Partly done |
| Host-independent determinism | The same title, inputs and settings give the same guest run on every host. Open items found by save states ([save-states.md](save-states.md)): guest time depends on the JIT's trace shapes (self-check pages end a trace after every store, which moves where an HLE quantum ends); the HLE kernel lays out guest memory by the host's fastmem granule (4 KB on Windows 10 1803+ and x86 Linux; 64 KB views under Wine, per platform.hpp; larger host pages, as on ARM64 hosts, would differ too), so states carry `hle_host_granule` in their key meanwhile. Ford Racing 2's Windows and Linux runs differed (20 guest s: 23307 vs 23293 steps) because the two hosts ran different CCI files: the same files, but directory tables in the old balanced-tree layout on one and in b9e5eec7's sorted right chains on the other. The HLE path walk reads the directory sectors it visits through the file system cache, so the cache's history, and with it the drive waits, follows the image's table layout (the same CCI on Windows gives the Linux run exactly). Fixed: a synchronous unbuffered hard disk read's stand-in position on the disk came from a hash of the host path (where the hard disk's folder lies); it now comes from the partition and the guest path | Open items |
| Tiled memory | Memory stays linear; exact read-back of the PFB/PGRAPH tile, pitch and Z-compression registers; the renderer uses them as hints | Planned |
| Renderer placement | Each bit-exact stage runs on whichever processor (CPU or GPU) measures faster on the machine, as the push buffer parser already does. Guest results never depend on the placement | Partly under way |
| Presentation presets | The Faithful / Authentic / Custom settings exist; the effects do not yet. Core set first: geometry, cable softness, colour, gamma and levels, scanlines, mask, bloom, curvature, vignette, generic monitor presets. Later: persistence, convergence, dot crawl, noise. Encoder and composite models are labelled approximations until hardware captures exist | Settings in, effects planned |
| Ring 3 | Optional user-mode support in the CPU core (Xbox Linux user space, homebrew), with no cost on ring-0-only runs, confirmed by measurement | Planned, after the items above |
| Production logging | Release builds: no console output, logging off by default, a log file when turned on, `--debug` for the console | Switch in place (`kProductionLogging`), not yet turned on |
| Guest kernel | The remaining subsystems of the oxkrnl port plan | See [oxkrnl.md](oxkrnl.md#port-plan-phase-2-on) |
| HLE vs oxkrnl | A measured comparison (how far each title gets, host speed, HLE-only features) before deciding whether oxkrnl replaces HLE | Deferred |
| ARM64 hosts | Portable tree, golden vectors, interpreter, AArch64 DSP and CPU JITs, packaging; Android after that | M1 started; see [arm64-host.md](arm64-host.md) |
| Steam Deck | Gaming Mode (fullscreen, controller UI) is written; try it on a Deck | Not yet tried |

## 2. From a comparison with other Xbox emulators (December 2026)

The Emulation General Wiki's
[Xbox emulators](https://emulation.gametechwiki.com/index.php/Xbox_emulators)
page compares the emulators it recommends (xemu, xbased and Cxbx-Reloaded)
in enhancement and peripheral tables. The items below are features one of
them has, or none has, that Xermu lacks. "Who has it" repeats the wiki's
cells as of 2026-12-04; we have not checked them ourselves. Android is left
out here (see [arm64-host.md](arm64-host.md)).

### 2.0 Compatibility

The wiki lists xemu at about 81 % of reported titles playable; when this
section was written (2026-12-04), Xermu had shown seven commercial titles
reaching gameplay, and more than thirty by 2026-12 ([compatibility
list](../guide/compatibility.md)). That is the "Titles in-game" item above
and comes first. The website has a gallery of every title tested, with how
far each got.

### 2.1 High reward, moderate effort

| Feature | Who has it | Plan |
|---|---|---|
| Save states | xemu, xbased | A versioned per-device serialiser: CPU, RAM, NV2A registers, video memory read back from the GPU, APU (voice processor, DSP), USB, IDE, timers, kernel state. Taken only at a quiet point (GPU drained, device threads parked); the JIT cache is flushed on restore. Guest kernels first (oxkrnl, nboxkrnl), since their state is in guest memory; HLE kernel objects after. The file is sectioned per device, each section CRC-checked and versioned, so a newer Xermu can load or cleanly refuse an older state. Test: snapshot, restore and run must give the same state hash as an uninterrupted run in deterministic mode. Today only the CPU and RAM can be snapshotted, through the lib86cpu-compatible API |
| Memory unit | xemu, Cxbx-Reloaded | A USB mass-storage device in the controller's expansion slot, backed by a FATX image or a host folder. Import of xemu's memory-unit images and of saves from an xemu hard disk image (unscheduled) |
| Save manager | none fully (Cxbx-Reloaded partly) | Frontend list, import, export and delete of saves per title ID, on the hard disk and memory units, built on the existing FATX code |
| Widescreen and frame-rate hacks | xemu, xbased, Cxbx-Reloaded (frame rate); xemu, Cxbx-Reloaded (widescreen) | **Written:** community game patches (.JMP, IPS, BPS) fetched on request, by category, widescreen and HD resolution only for the games picked, frame-rate patches off online ([Settings > Patches](../guide/settings.md#game-patches)). The on-screen effect of the patches has not been tested |
| Per-title profiles | xbased | **Written:** settings overlays keyed by the title ID in the XBE certificate, in `profiles/<title ID>.ini` beside `xermu.ini` with only the keys that differ; console, push buffer parser, display, volume and input bindings can differ per game, paths and the network cannot; while online only presentation and volume apply ([settings for one game](../guide/settings.md#settings-for-one-game)). Tested by `test_frontend` (layers, file round trip, kept and ignored lines, the online rule, the title ID of an XBE in a disc image or archive) and scripted UI runs (the switch, a per-game AV pack, network play, reset, a relaunch into the dashboard keeping the console's hardware, Restart) |
| Overrides database | none | A shipped database of per-title fixes and known-good settings, applied through the profiles. The seam is written: a read-only layer from `data/profiles/<title ID>.ini`, below the user's own; no data is shipped |
| Post-processing | xbased (filters, FXAA/SMAA, sharp bilinear, Lanczos, FSR 1) | Scaling to the window (integer, sharp bilinear, Lanczos, FSR 1) and optional FXAA or SMAA, next to the presentation presets. Consider librashader, so that RetroArch shader chains work without ReShade |
| Better texture filtering | xemu (in progress) | An anisotropic filtering override, offered when the render scale is above 1 |
| Supersampling | none | Render at N× and box-filter down to native output, reusing the render scale |

### 2.2 Input and peripherals

| Feature | Who has it | Plan |
|---|---|---|
| USB passthrough | xemu (in progress), Cxbx-Reloaded (partly) | **Written (Linux):** `XERMU_PORT_DEVICES=N:usb:VID:PID` puts a host device in a controller port through libusb (loaded at run time): control requests as sent, interrupt endpoints on background threads (`UsbPassthrough`). Tested against a fake device and with libusb reading a host device's descriptor; not yet with a title. The port's device is also `[input] portN_device = usb:VID:PID` in `xermu.ini` (no choice in the settings window). Planned: Windows and macOS backends, light guns |
| Steel Battalion controller | Cxbx-Reloaded; xemu partly | **Written:** Settings > Input, a port's device (or `XERMU_PORT_DEVICES=N:sbc`), an emulated XID device (`SteelBattalion`, layout in [steel-battalion.md](steel-battalion.md)) fed from the port's controller bindings and panel keys (rebindable, per game too). Steel Battalion: Line of Contact enumerates it, drives its LEDs and takes its main weapon button past the title screen. Planned: checking the pedals, tuner and gear |
| Light gun | Cxbx-Reloaded; xemu partly (a fork) | Emulated device driven by the mouse or a pointing gamepad |
| Arcade stick | Cxbx-Reloaded; xemu partly | Emulated device |
| Xbox Live Communicator | xemu | Headset device using the host microphone and speaker through SDL audio, for in-game and Insignia voice |
| DVD remote | xemu (partly) | The IR receiver dongle as a USB device, with a user-supplied ROM dump |
| USB keyboard | unknown for all three | Emulated HID keyboard on the existing USB code |
| Controller hotplug | none | **Written:** the frontend re-routes the ports every frame and plugs or pulls the emulated controller on the USB root hub (a port status change) when a host gamepad comes or goes. Still to do: try it with a title, which has not been done |
| Turbo button, mouse injector | xbased (mouse injector) | Offline-only, lower priority |

### 2.3 System link

| Feature | Who has it | Plan |
|---|---|---|
| System link (XLink Kai, XBSlink) | xemu, Cxbx-Reloaded | **Written (Linux):** `XERMU_NET=tap:NAME` bridges NVNet to a tap device the user set up ([xbox-machine.md](xbox-machine.md)); tested with socket pairs standing in for the tap, not yet with a real tap, a title or a console. A MAC per install: done, each settings file (per user account) gets its own random, locally administered address at the first start and keeps it (Settings → Network, with **New random**; an imported EEPROM keeps its own; `xermu_capture` and the tests keep the fixed one unless `XERMU_MAC` gives one), so Xermus on two computers on one segment no longer share the built-in EEPROM's MAC; two processes of one user share it unless one gets `--config other.ini` or `XERMU_MAC` (which wins over the settings); a recording's replay line carries it; `test_console_mac`, `test_eeprom`. The frontend's status (Network > Connection, the FPS overlay): NAT or tap:NAME up / down with the reason, the link, frames, the MAC; "Linux only so far" on other hosts. Still to do: Windows (TAP-Windows6 or Npcap), macOS (BPF on a feth pair, or vmnet), a frontend setting for the bridge, two instances on one segment tried |
| Built-in tunnel | none | Ethernet frames over UDP between Xermu instances |
| Incoming connections | – | Optional port forwards for the NAT |

The online timing rule (guest clocks held to the wall clock) applies to all of them.

### 2.4 System features

| Feature | Who has it | Plan |
|---|---|---|
| Dashboard, Xbox Live Arcade | xemu, Cxbx-Reloaded | Test the dashboard's settings and memory screens and Arcade titles under oxkrnl and HLE; fix what fails; document what passes |
| EEPROM editor | Cxbx-Reloaded; xemu in progress | Edit region, video standard, language, parental controls and HDTV modes next to the existing EEPROM import |
| Automatic region switching | none | Pick the region (and, optionally, the video standard) from the regions the XBE certificate allows |
| Debug kit mode | all partly | A debug-kit machine mode (128 MB is already offered) and XBDM reachable through a NAT port forward |
| Debugger | xemu, Cxbx-Reloaded | A GDB remote stub: in `xermu_capture --gdb` ([gdb-stub.md](gdb-stub.md)); next: watchpoints, HLE threads, the frontend |
| Chihiro | xemu; Cxbx-Reloaded partly | 128 MB, media board, JVS baseboard, GD-ROM/DIMM images. Large; after retail titles are in-game |
| DVD Movie Playback Kit, host optical drive | xemu partly (kit); none (drive) | Low priority |

### 2.5 Quality of life

| Feature | Who has it | Plan |
|---|---|---|
| Update check | xbased | Preview setups are published (v0.1.0-preview.1), but the update check waits for the project's release bar: faster than real hardware and fully accurate, so every title works out of the box; plan in [releases.md](releases.md) |
| Variable refresh rate | xemu | More Vulkan present modes, with frame pacing tied to the emulated vblank. Only FIFO is used today |
| Compressed disc images | xemu in progress | **Written:** CCI and CSO (split ones too), and CHD through libchdr (876aad6b), read a block at a time ([running titles](../guide/running-titles.md)), as image wrappers in the VFS format registry. Titles boot from CCI images made by Xermu's test scripts. Still to do: try images made by Repackinator, `ciso.py` and `chdman` (compressed CHD hunks are untested), and check the licences of the code libchdr bundles. A game folder as a disc already works: it is read as an XDVDFS image built on the fly |
| Preload disc to RAM | none | Optional |
| Disc speed | – | A choice between the drive's real timing, today's instant loading and steps between (unscheduled; never faster than real while online) |
| Clear title caches | – | A frontend action that empties the hard disk's X, Y and Z cache partitions, which titles rebuild (unscheduled) |
| Big Picture / Gaming Mode | xemu partly | Test Xermu's on a Deck (see section 1) |

### 2.6 Speedrunning and recording tools

None of the three has any of these. Xermu's deterministic mode (device
threads off) and the scripted controller input of the headless tool make
them cheaper here than elsewhere. All are offline-only.

| Feature | Plan |
|---|---|
| Input recording and playback | **Written:** the frontend records controller 1 to an input script (**Record controller input**, `XERMU_INPUT_RECORD`) that `xermu_capture --input-script` replays headless, each change at the device tick it was recorded at (`frontend::InputReplay`: a device event as tick D + 1 begins, independent of the run slices); `xermu_capture --record-input` records what its own presses and a replayed script set. Playback in the frontend: **Input > Replay input...** replays a recording from the next start (device threads off, the recording's boot clock), controller 1 back to the user after its last change; **Record input to...** records one start to a file of the user's. Planned: the machine configuration from the recording's header |
| Frame advance | **Core written:** `systems::xbox::FrameAdvance` pauses at the end of the next frame (or the n-th): the host's callback runs on the CPU thread at the end of that vblank's device tick, after every device has ticked, and returns when the guest may go on, so a run with pauses is the same run as one without; `xermu_capture --frame-advance T:N` logs N such pauses. **Frontend written:** Input > Frame advance (Shift+F6) and Next frame (F10), installed between slices; input given while paused goes in at that tick, also while recording; off in network play. Checked with a scripted UI run (the frames counted), not yet for its picture frame by frame in a title |
| Fast forward | Run unthrottled; refused while online |
| Rewind | A ring of save states (needs 2.1 Save states) |

### 2.7 Extras

| Feature | Plan |
|---|---|
| Drive sounds | Disc drive and hard disk sounds for the Authentic preset, driven by the IDE timing model's seek and spin events |
| Rich presence | Opt-in Discord status with the title name |
| Disc file browser | Browse an XISO's or archive's files, reusing the VFS |
| Texture dumping and replacement | Keyed on texture hashes on the GPU side. Later |
| RetroAchievements | Depends on RetroAchievements supporting the Xbox |
| CPU overclock | Conflicts with exact timing; offline-only, low priority |

### 2.8 From a survey of other projects (December 2026)

A survey of other original-Xbox projects (hakuX, an Android emulator, and
its forks such as xbased; static recompilers) found these further
features. hakuX and xbased are GPL-3: we read their descriptions and
change notes to learn, and copy no code. Everything below is unscheduled.

| Feature | Plan |
|---|---|
| Pipeline prebuild | Record the NV2A pipeline keys a title used, and build those pipelines before its first frame on the next start, so it does not stutter while they compile |
| Fast pipeline linking | Use `VK_EXT_graphics_pipeline_library`, where the driver has it, to link pipelines from prebuilt parts; detected at run time with the current path as fallback |
| Driver quirks | A per-driver bitmask of known Vulkan driver problems and their work-arounds, chosen from the driver's ID and version at start-up |
| Mods and cheats | IPS patches and ETM trainers are written (game patches, above). Planned: patches to guest virtual addresses and an overlay that replaces a title's files without touching the disc. Offline only, never in the Faithful defaults |
| Headset | The Xbox Live Communicator (see 2.2) |

Not to adopt: hacks keyed on title IDs, and fixes that search guest memory
for byte patterns. Both hide emulation bugs instead of fixing them.

### 2.9 From other projects' issue trackers (January 2027)

A read of the open and closed issues of xemu (about 2,100), Cxbx-Reloaded
(about 1,000), xqemu and xbased (about 950 in its first two months), on
2027-01-01. The items below are problems those projects keep meeting, or
requests they have not met, that the sections above do not cover yet. The
issue numbers are theirs; we have not reproduced the problems in Xermu.
The other projects are references to learn from: no code is copied.
Everything below is unscheduled.

| Area | What the trackers show | Plan |
|---|---|---|
| Guest timing under host stalls | The largest bug class of 2026. Shader compiles, window drags and a present loop running at the monitor's rate starve or jump the guest clock; titles then miss PTIMER alarms or vblanks and freeze ([xemu #1124](https://github.com/xemu-project/xemu/issues/1124), [#2790](https://github.com/xemu-project/xemu/issues/2790), [#2845](https://github.com/xemu-project/xemu/issues/2845)) | An audit of Xermu's PTIMER alarm, vblank and TV-encoder field timing against the device-thread clock, with tests that stall the host on purpose. Offline, the guest clock does not advance while the host is stalled; online, the wall-clock rule above still holds |
| PAL 50 Hz presentation | PAL movies drift from their audio and subtitles when the host presents at 60 Hz ([xemu #3191](https://github.com/xemu-project/xemu/issues/3191)) | Present at the emulated field rate (50 Hz for PAL), with the variable refresh rate item in 2.5 |
| Drive query answers | A wrong answer to a DVD drive query gives "problem with the disc" errors ([xbased #363](https://github.com/crazyriddler/xbased/issues/363)); some titles need realistic disc and hard disk read speeds ([xemu #3157](https://github.com/xemu-project/xemu/issues/3157)) | Check the IDE/ATAPI answers against hardware traces or the test ROMs; the disc speed choice in 2.5 covers the rest |
| Hard disk cache after a crash | Titles such as Halo, MechAssault, Ninja Gaiden Black and Jet Set Radio Future break on a corrupted X/Y/Z cache partition ([xemu #2100](https://github.com/xemu-project/xemu/issues/2100)) | The "Clear title caches" action in 2.5, offered when a title fails after an unclean stop, and writes to the hard disk image that survive a host crash |
| Audio events | Missing or late APU and DSP events hang titles, not only their sound ([xemu #904](https://github.com/xemu-project/xemu/issues/904)) | Tests of the voice processor's and the DSP's interrupts and completion flags against the test ROMs, before accuracy work on the sound itself. Dolby Digital (AC-3) output for 5.1 later |
| System link key | An HLE kernel that leaves the system-link key empty can talk only to copies of itself ([xbased #642](https://github.com/crazyriddler/xbased/issues/642)) | Done: the HLE kernel and oxkrnl derive XboxLANKey, XboxSignatureKey and XboxAlternateSignatureKeys from the title's certificate as the kernel does ([kernels.md](kernels.md)), under the user's certificate key (a key file, else, opt-in and off by default, found in the user's own BIOS: `bios_cert_key.hpp`, MCPX 1.0 BIOSes; opt-in because saves signed under one key do not verify under the other), else under a zero key (copies of Xermu then agree with one another, not with consoles). `test_cert_keys` checks what a title reads through its imports. Two instances in one system-link game are untested: the NAT keeps LAN broadcasts inside, so that waits for the bridged backend in 2.3 |
| Save signatures | Saves are signed per title and per console; importing them needs the right keys, and an EEPROM from the console for console-locked saves | Part of the save manager (2.1): check and re-sign on import, with the user's own EEPROM and keys, never shipped ones |
| State compatibility | Save states that a newer version cannot load ([xemu #1159](https://github.com/xemu-project/xemu/issues/1159)) | Already in the save state plan (2.1): sections versioned and checked. Add a test that loads states kept from older builds |
| Shader fallback | A GPU accuracy change tested on one fast GPU made Intel and some AMD GPUs much slower; xbased reverted it and now draws with a generic shader while the exact one compiles | Measure each renderer change on an Intel iGPU and on one discrete GPU before it lands. A generic draw while a pipeline compiles only if it gives the same image; otherwise the pipeline prebuild in 2.8 |
| Hardware test ROMs and a debugger | Every hard fix in xemu and xbased leaned on test ROMs checked on a console, a GDB stub and tracing | The GDB stub (2.4) moves up. More test programs in the style of the pgraph tests, for timers, the APU and the IDE, run on hardware once and kept as golden results |
| Translations | Requested in xemu ([#150](https://github.com/xemu-project/xemu/issues/150)); xbased ships 11 languages | Strings of the frontend in one table, so translations can be added |
| Screen readers | Requested in xemu ([#2760](https://github.com/xemu-project/xemu/issues/2760)), which points to AccessKit for immediate-mode UIs; no Xbox emulator has it | Look at AccessKit for the frontend once its layout settles |
| RetroAchievements | The most-voted xemu issue ([#582](https://github.com/xemu-project/xemu/issues/582)); no Xbox emulator has it | As in 2.7: depends on RetroAchievements supporting the Xbox |
| Regression runs | Per-title issues did not scale in Cxbx-Reloaded; users ask for a list of glitches that also happen on a real console | The title runs that feed the website's titles.json, repeated on each main as a regression check, with a column for glitches seen on hardware |

Lessons seen on the trackers, not features: upgrading SDL broke PS5 and
Bluetooth controllers and AppImage audio; fast releases brought
regressions; issue comments offering malware as a "fix" are circulating on
GitHub; and fixes that treat a symptom were refused as hacks. Xermu
already follows the last point (see the rules at the top).

## 3. Suggested order

The order weighs what players ask for most on the other projects'
trackers (2.9): first that a title runs correctly and without stutter or
freezes; then better looks (render scale, widescreen, 60 fps); playing
with friends; controllers and saves that just work; and RetroAchievements,
the single most-voted request there.

1. Compatibility (section 1, Titles in-game), ongoing, with speed on
   weak GPUs (Intel iGPUs, Steam Deck) measured on every renderer change.
2. Guest timing under host stalls, with the test ROMs and the GDB stub
   that make such fixes safe (2.9).
3. Per-title profiles (per-game settings) and the overrides database; the
   patch database comes through them, with the widescreen, HD and 60 fps
   patches checked on screen.
4. Controllers: controller remapping is written (Settings > Input >
   Bindings, keyboard, mouse and gamepads); still to do: try DualSense
   and Bluetooth pads and a wheel through SDL, and offer a
   binding set per title through the profiles.
5. Save states, with the hash test.
6. Memory unit and save manager, with save signatures (2.9).
7. Playing with friends: the system link key (done), then bridged
   networking for system link and XLink Kai, then Insignia tried end to end.
8. Presentation: preset effects, supersampling, anisotropic filtering,
   post-processing.
9. Library: cover art beside the XBE's own title image, and translations
   of the frontend (2.9).
10. RetroAchievements, as soon as RetroAchievements supports the Xbox (2.7).
11. Input recording and frame advance, then rewind.
12. USB passthrough and the Communicator; then the Steel Battalion
    controller and light guns (2.2).
13. Chihiro.

Small items can be taken up at any point: automatic region switching, the
EEPROM editor, the USB keyboard. Region switching and
the EEPROM editor touch the EEPROM model (devices) and the HLE kernel's
settings, so they go with those areas' owners. Preview setups are
published since v0.1.0-preview.1; the update check still waits for the
release bar (2.5).
