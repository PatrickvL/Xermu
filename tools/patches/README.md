# Game patches (widescreen, 720p, 480p, misc)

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

Format: Jay's Magic Patch (.JMP), see `src/xbox/hle/game_patches.hpp`.
Not supported yet: IPS/BPS patches, guest-kernel boots (the patch is applied
in the HLE loader), and texture packs (none found for Xbox in the surveyed
sources).
