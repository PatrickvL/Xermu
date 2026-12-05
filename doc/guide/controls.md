# Controls

## Keyboard and mouse

Click in the game to capture the mouse; Esc releases it. The default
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

Frontend shortcuts never reach the title. They are the same on every OS
(on a Mac keyboard the function keys may need Fn), and can be changed under
**Settings → Hotkeys**:

| Key | Action |
|---|---|
| Esc | release the mouse |
| F1 | the library over the running title, which pauses; F1 or Esc goes back to it, starting another title replaces it |
| F2 | settings (pauses the title while open) |
| F3 | FPS / emulation speed overlay |
| F5 | restart the title |
| F6 | pause / resume |
| F7 | the console's eject button: open / close the DVD tray |
| F8 | next disc of a multi-disc set |
| F9 | the console's power button |
| F11 | fullscreen |
| F12 | screenshot (PNG in the `screenshots` folder next to `xermu.ini`) |

Planned: the usual shortcuts of each OS as alternatives (for example
Ctrl+O / Cmd+O for the library, Ctrl+, / Cmd+, for settings, Alt+Enter for
fullscreen, Ctrl+Q / Cmd+Q to quit).

## Gamepad and the controller menu

Gamepads that SDL supports work as Xbox controllers (port 1 takes the
keyboard and mouse plus gamepad 1, port N gamepad N, unless set otherwise).

A gamepad also drives Xermu itself:

- In the library the D-pad picks a title and A starts it.
- **Hold Back + Start for a second** (or press the Guide button) to open the
  controller menu. Until the hold completes the buttons reach the title as
  usual, so a game's own Back + Start combinations still work.
- The menu pauses the title and offers: resume, restart, screenshot, eject
  or close the tray, the next disc, insert a disc, power off, the library,
  settings, fullscreen, the FPS overlay and quit; in the library also
  opening a title or disc image, adding a library folder and rescanning.
- B closes the menu, the settings and the file browser. While they are open
  the gamepad drives them, not the title.
- While a gamepad is in use, files are picked in Xermu's own browser
  instead of the desktop's dialog, and the bar over a running title stays
  hidden until the mouse moves.

`--fullscreen` and `--windowed` choose how Xermu starts.
