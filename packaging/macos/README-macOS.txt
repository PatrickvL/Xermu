Xermu for macOS
===============

Drag Xermu.app to Applications.  It is built for macOS 12 (Monterey) and
newer, on Intel Macs and on Apple silicon.  On Apple silicon it runs under
Rosetta 2, because its CPU emulator generates x86-64 code; macOS offers to
install Rosetta when an x86-64 app starts without it.  Graphics use Vulkan
through MoltenVK (Metal), which is included in the app.

What has been tested
--------------------
Only in CI, on macOS 15 virtual machines:
  - the CPU and device tests pass on an Intel Mac and under Rosetta 2 on
    Apple silicon;
  - this disk image mounts, and the app starts on both; on Apple silicon it
    finds the Metal GPU and reports it as able to run the renderer.
Not yet tested: macOS 12 to 14, running a title, drawing frames, sound and
game controllers on a Mac.  On the Intel CI machine, an old Mac mini with a
patched macOS, MoltenVK stops while setting up its graphics device; Macs
that macOS 12 does not support may do the same.

First start
-----------
This build is not notarised by Apple, so macOS refuses to open it at first
("cannot be opened because the developer cannot be verified" or "Apple
could not verify ...").  Either

  - open it once, then go to System Settings > Privacy & Security and click
    "Open Anyway" next to the message about Xermu, or
  - remove the download quarantine in Terminal:
        xattr -dr com.apple.quarantine /Applications/Xermu.app

Files
-----
  Settings, logs   ~/Library/Application Support/Xermu/Xermu/
  Data folder      ~/Library/Application Support/Xermu/Xermu/data/
                   (kernels, BIOS images and keys for the boot modes that
                   need them; none are included: dump them from your own
                   console)
  Emulated disk    ~/Library/Application Support/xermu/hdd/

Titles run on Xermu's own high-level kernel emulation and need none of the
data folder's files.  The user guide has everything else:
https://github.com/PatrickvL/Xermu/blob/main/doc/guide/README.md

Keys: on a MacBook, hold Fn for F1, F2 and the other function keys, or turn
on "Use F1, F2, etc. keys as standard function keys" in System Settings >
Keyboard.
