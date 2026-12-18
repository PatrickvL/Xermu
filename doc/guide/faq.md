# FAQ and troubleshooting

**Can I download Xermu?**
Not as a release yet. Releases for end users wait until Xermu runs faster
than the real console, is fully accurate, and runs every title out of the
box. Until then, [build it](getting-started.md#getting-xermu) from the
source, or use a CI test package.

**Do I need a BIOS, a kernel or keys?**
No. HLE mode, the default, emulates the kernel. BIOS images, kernels and
keys from your own console are only for the [other boot modes](running-titles.md#kernels-and-boot-modes),
and your own EEPROM for [online play](settings.md#network-and-online-play).

**A title shows only a black screen.**
Most often the title cannot find its data: open the complete game folder's
`default.xbe`, or the disc image, not a copied `.xbe`. Xermu shows a notice
naming the first file the title could not find, or says so when nothing
appears after 15 seconds of emulated time. Otherwise the title may not work
yet; see [Compatibility](compatibility.md).

**A title stopped by itself.**
Xermu's dialog says how it stopped (a crash or halt, or under HLE a reboot
to the dashboard, which titles use for their disc and system error screens,
when no dashboard is set up in **Settings > General > Dashboards**),
and names only causes Xermu detected: files it could not open on its disc,
an XBE that fails its own digests (a patched game), or a relaunch into an
XBE that is not there. Without any of these it says it does not know why.
The dialog ends with the log file's path, or where to turn logging on.

**A title runs slowly.**
Many do; speed is being worked on. **Fast disc loading** shortens loading
(offline only, and inaccurate). The overlay (F3) shows the emulation
speed and the CPU, GPU, APU, disc and hard disk activity.

**Xermu says the GPU device was lost.**
A GPU operation took longer than 60 seconds; Xermu stops instead of hanging.
Please report it with your GPU and driver.

**Does it run on ARM (Apple silicon without Rosetta, Raspberry Pi, phones)?**
Not yet: a native ARM64 CPU backend is planned, not started.

**Can I use 60 FPS patches or cheats online?**
No; see [Fair play online](settings.md#fair-play-online).

**Will it upscale or replace textures?**
Planned. Upscaling is presentation-only and allowed online; texture
replacement will be off online.

## Logging

For now the log goes to the console at debug level, as during development.
**Settings → General → Logging → Log level** (or `--log-level`) changes the
level and also writes `xermu.log` next to `xermu.ini` (8 MB, the previous
one kept as `xermu.log.1`); the setting shows the file's path and opens its
folder.

```bash
xermu --log-level info game.xbe     # error, warning, info, debug (and xermu.log); off
xermu --log-file my.log game.xbe    # write the log to this file
xermu --debug game.xbe              # the console, whatever the settings
```

Planned for releases: no logging by default, the log file alone when it is
turned on, and `--debug` for the console.

## Reporting a problem

Include your OS, GPU and driver, the Xermu version (`xermu --version`), the
title, and a log of the run: set the log level to Info or Debug (or start
with `xermu --log-level info path/to/default.xbe`) and attach `xermu.log`.
Open an issue at <https://github.com/PatrickvL/Xermu/issues>.
