# Steel Battalion controller

The emulated controller is `device::usb::SteelBattalion`
(`src/devices/usb/steel_battalion.hpp`); the frontend's port setting
(`[input] portN_device = sbc`) or `XERMU_PORT_DEVICES=N:sbc` plugs it
into controller port N, and `frontend/sbc_map.hpp` feeds it from host input,
with the panel keys of `[steel_battalion]` (`SbcKeys`, rebindable in
Settings > Input; doc/guide/controls.md, "Other devices in a controller
port").

Sources: the public description in xboxdevwiki, "Xbox Input Devices",
section "Steel Battalion Controller" (page revision 7426), and what Steel
Battalion: Line of Contact does with the emulated device in Xermu
(`xermu_capture` with `--sbc`, a log of the requests and output reports).
Nothing here comes from another emulator's code. Each item says which:
**public** or **observed**.

## USB

| Item | Value | Source |
|---|---|---|
| IDs | 0A7B:D000, USB 1.10, bcdDevice 1.00, EP0 8 bytes, no strings, 1 configuration | public |
| Configuration | 1 interface, bus powered, 500 mA | public |
| Interface 0 | class 0x58, subclass 0x42 (XID), 2 endpoints | public |
| Endpoints | 0x82 interrupt IN and 0x01 interrupt OUT, 32 bytes, 4 ms | public; OUT on endpoint 1 observed |
| XID descriptor | XID 1.00, type 0x80, subtype 0x01, input report 26 bytes, output report 22 | public |
| Where it plugs | straight into a controller port, no hub | observed (the title enumerates it there) |
| Requests the title sends | device descriptor (8 bytes, then the address), configuration descriptor (80), SET_CONFIGURATION 1, XID descriptor (16), GET_REPORT (26) | observed |
| XID capabilities requests | answered with all bits set, as the gamepad does | not sent by the title; unverified |

## Input report (26 bytes)

| Bytes | Field | Source |
|---|---|---|
| 0-1 | 00 1A (report id, length) | public (as the other XID devices) |
| 2-6 | 39 buttons, in `SBC_*` order from byte 2 bit 0 (main weapon) to byte 6 bit 6 (VT location); byte 6 bit 7 unnamed | public; byte 2 bit 0 observed (it takes the title past "PRESS MAIN WEAPON BUTTON") |
| 7-8 | unnamed, sent as 0 | public |
| 9-10, 11-12 | aiming X, Y: unsigned, 0 left / top .. FFFF right / bottom | public |
| 13-14 | rotation lever, signed, ±7FFF | public |
| 15-16, 17-18 | sight change X, Y, signed (Y negative = top) | public |
| 19-24 | left, middle, right pedal, 16 bits each | public offsets uncertain: the description puts the right pedal on top of the tuner byte |
| 24, low nibble | tuner dial: 0 at 9 o'clock .. 12 at 6 o'clock, 13-15 the blank arc | public; overlaps the right pedal's high byte |
| 25 | gear lever, signed: R -2, N -1, 1-5, 0 between gears | public |

Not yet observed: the axes, pedals, tuner and gear. Their effects show
only in a mission, and the title's first menu waits on an Xbox Live
connection (the network is off in these runs), so the probes sent there
(aiming Y, sight change, rotation, tuner, gear, right pedal) changed
nothing visible.

## Output report (22 bytes)

| Bytes | Field | Source |
|---|---|---|
| 0-1 | 00 16 | public; observed |
| 2-20 | one 4-bit level per LED, both nibbles: 38 nibbles for the 37 LEDs the description lists (eject, hatch, ignition, start, the multi-monitor, zoom and function buttons, the weapon-control buttons, comm 1-5, the gear positions) | public; observed: all 38 nibbles driven, levels 0-F |
| 21 | always 0 | observed |

Observed LED use: at the title screen the title fades byte 18's low nibble
up (4, 7, A, D, then F, held); after the main weapon button every nibble of
bytes 2-20 runs a moving fade. Which nibble lights which LED is not
established (the description's order could not be matched to these
patterns), so `SbcInput::leds` keeps the bytes as sent.
