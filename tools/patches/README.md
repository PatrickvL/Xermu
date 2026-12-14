# Game patches (widescreen, 720p, 480p, misc)

**In Xermu:** Settings > Patches fetches a source (with git, when it is
installed) or imports a folder or archive you downloaded (for example a
repository's "Download ZIP"). To turn patches on or off for one title,
right-click it in the library and choose "Game patches..." (gamepad: X).
That window checks each patch against the title's XBE and shows its notes,
author, source and license. `patch_db.py` below does the same from the
command line, using the same folder and files.

Xermu can apply community patches to a title's XBE as it loads (HLE boot),
without changing the file on disk. The patches are off while the network is on
(`online_safe_allows`), and nothing is applied unless you enable it.

No source states a license, so Xermu ships no patch data. `patch_db.py`
fetches the sources listed in `sources.json` into your patch directory
(`$XERMU_PATCH_DIR`, default `~/.local/share/xermu/patches`) and writes
`index.json`, recording each patch's source, commit, path, credited author and
license status.

```sh
tools/patches/patch_db.py sync                       # fetch / update, rebuild index.json
tools/patches/patch_db.py list --xbe path/to/default.xbe
tools/patches/patch_db.py show 470                   # records, notes, provenance
tools/patches/patch_db.py enable 470                 # adds it to enabled.txt
tools/patches/patch_db.py enable 283 -x "Limit RAM"  # with a record turned off
tools/patches/patch_db.py enable 712 --title-id 55530003   # an IPS: name its title
tools/patches/patch_db.py disable 470
```

`XERMU_PATCHES="a.JMP;b.JMP"` enables patches for one run without changing
`enabled.txt`.

A patch is applied only to the XBE it was made for. The title ID must match,
and the CRC32 must match when the patch gives one. Hard-disk or region-free
copies still match when only their certificate's allowed-media and region
fields differ. If any record fails, the patch is not applied at all. The boot
log shows one `[patch]` line per patch, saying whether it was applied or why
not. Read the author's notes (`show`): many patches are marked untested, and
some 720p patches need the 128 MB RAM setting.

Formats: Jay's Magic Patch (.JMP), IPS and BPS (`src/systems/microsoft/xbox/hle/game_patches.hpp`).
A BPS patch checks itself through the CRC32s of its source and target. An IPS
patch carries no check at all, so it applies only to the title it was enabled
for (`| title=XXXXXXXX` in enabled.txt; the UI adds it), and the UI marks it
"unverified".

Every kernel gets the patches. HLE and the open kernel's XBE hand-off patch
the XBE as it loads. A guest kernel reading the disc gets the patched XBEs
from the DVD drive (any directory); an XBE whose size the patch changes is
served from sectors past the image's end. nboxkrnl gets them through its
file I/O. Nothing is written to the disc or folder.

A patch whose file name marks it as widescreen, 720p, 1080i or 480p sets
that console video mode for the boot when it applies (720p and 1080i also
set widescreen), so no dashboard setting is needed, and the Auto display
aspect follows. The boot log says so (`[patch] console video modes ...`).
This covers HLE and open-kernel boots. BIOS boots and nboxkrnl don't set it
yet.

`xermu_patch_census [--dir <patch dir>] [--all] <title> ...` (built with the
tests) lists, tab-separated, which patches apply to which titles (images,
game folders, archives, XBEs), using the same checks as the UI. It only reads.
From archives it streams the XBEs and caches nothing; an archive that holds a
disc image is skipped.

Not supported: texture packs (none found for Xbox in the surveyed sources).
