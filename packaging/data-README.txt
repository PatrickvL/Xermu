Xermu data folder
=================

Xermu ships without any Xbox system software.  Titles run on Xermu's own
high-level kernel emulation (HLE) and need nothing else.

For the other boot modes, put files you dumped from your own console here:

  nboxkrnl.exe        the nboxkrnl kernel (open source, build it yourself)
  <dashboard>/xboxdash.xbe
  BIOS / MCPX images  for the BIOS (LLE) boot mode, see --bios / --mcpx
  EEPROM / keys       where the boot mode needs them

None of these are included, and they must not be redistributed.
