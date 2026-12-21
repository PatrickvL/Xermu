# Game patches (widescreen, 720p, 480p, misc)

**In Xermu:** Settings > Patches fetches a source (with git, when it is
installed; the trainer collection over HTTPS with curl) or imports a folder or archive you downloaded (for example a
repository's "Download ZIP"). Each patch falls in a category: Widescreen, HD
resolution, Frame rate, Bug fixes, Translations, Cheats & trainers, or Other
(the rules: `categorize()` in
`src/systems/microsoft/xbox/hle/game_patch_rules.hpp`). Settings > Patches
sets each category to "Use automatically" (every game that has one of its
patches gets it) or "Only for games I pick". By default Widescreen and Bug
fixes are automatic. Cheats & trainers and Other are never automatic: Other
holds patches that need more than the XBE (HDD / FATX file-name fixes,
downloads) and patches that change the field of view. A game's own choices
are in the library: right-click it, "Game patches..." (gamepad: X). There
each category, and each patch of Bug fixes, Cheats and Other, is "As in
Settings", "Always on for this game" or "Never for this game". Rival patches
of one category (two widescreen patches) are a single choice; by default the
first one that applies is used. "Reset to Settings" clears the game's choices.
The window checks each patch against the title's XBE and shows its notes,
author, source and license.

"Use automatically" applies only patches that check the XBE they were made
for (a JMP by title ID and CRC32, a BPS by its source CRC32). An IPS patch
carries no check, so it applies only to games you turn it on for. In online
play only Widescreen and HD resolution patches apply. The others show "off in
online play (fair play)", and the boot log names them.

The choices are kept in `patches.ini` in the patch directory
(`$XERMU_PATCH_DIR`, default `~/.local/share/xermu/patches`). An
`enabled.txt` from earlier versions is moved into it once: each patch it named
becomes "Always on for this game", and the file is renamed
`enabled.txt.migrated`.

No source states a license, so Xermu ships no patch data.

A patch is applied only to the XBE it was made for. The title ID must match,
and the CRC32 must match when the patch gives one. Hard-disk or region-free
copies still match when only their certificate's allowed-media and region
fields differ. If any record fails, the patch is not applied at all. The boot
log shows one `[patch]` line per patch, saying whether it was applied or why
not. Read the author's notes (`show`): many patches are marked untested, and
some 720p patches need the 128 MB RAM setting.

Formats: Jay's Magic Patch (.JMP), IPS and BPS (`src/systems/microsoft/xbox/hle/game_patches.hpp`).
A BPS patch checks itself through the CRC32s of its source and target. An IPS
patch carries no check at all, so it applies only to a title it was turned on
for, and the UI marks it "unverified".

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
tests) lists, tab-separated, which patches apply to which titles, with each
patch's category (images,
game folders, archives, XBEs), using the same checks as the UI. It only reads.
From archives it streams the XBEs and caches nothing; an archive that holds a
disc image is skipped.

## Trainers (.etm)

Settings > Patches > Sources fetches the Internet Archive's ETM trainer
collection (archive.org/details/ETMTrainers, about 3,000 files, 7 MB): the
file list from the item's metadata, then each `.etm` over HTTPS with curl
from the server holding the item, checked against the item's SHA-1, into
`sources/etm-trainers/`. Importing a folder or archive also takes `.etm`
files. Trainers are in Cheats & trainers: never automatic, off in online
play. A trainer is matched to a game by the title IDs inside it (not its file
name); several may match one game (regions, versions), and you turn one on in
the game's window or the library's Patches cell. Its options are listed under
it, all on when the trainer is on; untick one to leave it off (`records = ...
| -<option>` in `patches.ini`). One trainer runs per boot.

A trainer is x86 code: Xermu copies it with its option bytes into memory
kept for it and starts the title's main thread at a small start routine that
calls the trainer (EBP = EDX = its address) and then jumps to the XBE's entry
point (`src/systems/microsoft/xbox/hle/trainer.hpp`). Under HLE the memory
comes from the kernel's allocator; under the open kernel the loader passes the
code in `XkBootInfo.pre_entry_*` for the XBE it starts (handed over or the
disc's `default.xbe`). nboxkrnl and BIOS boots do not load trainers. The boot
log shows a `[trainer]` line. Most trainers check the XBE's timestamp
themselves and do nothing for another release.

Tested: Zapper +1 (HLE and the open kernel: the patched byte is in place at
the entry point; with its option off nothing is written), Gauntlet: Dark
Legacy +4 (HLE), Galleon +2 (HLE: its hook is written; the hooked code was not
reached within 60 s of play).

Not supported: XBTF trainers (scrambled), texture packs (none found for Xbox in the surveyed sources).
