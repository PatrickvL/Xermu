Xermu for macOS
===============

Drag Xermu.app to Applications.  It needs macOS 12 (Monterey) or newer and
runs on Intel Macs and on Apple silicon.  Older Macs running a newer macOS
through a patcher are not supported: their graphics drivers may lack Metal
features that MoltenVK needs, and Xermu then stops at start-up.  On Apple silicon, Xermu runs
under Rosetta 2, because its CPU emulator generates x86-64 code; macOS
offers to install Rosetta on the first start if it is missing.

Graphics use Vulkan through MoltenVK (Metal), which is included in the app.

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
data folder's files.  See README.md in the source for everything else:
https://github.com/PatrickvL/Xermu

Keys: on a MacBook, hold Fn for F1, F2 and the other function keys, or turn
on "Use F1, F2, etc. keys as standard function keys" in System Settings >
Keyboard.
