#!/usr/bin/env python3
"""Scripted UI test of the frontend's front panel (ctest frontend_ui_*).

Builds a two-disc XISO set and a lone disc from a compiled XDK sample, then
runs xermu with SDL's dummy video driver and --ui-script: the hotkeys
(F7 eject, F8 next disc, F5 restart, F9 power), the quick menu's and the
running bar's items, Insert a disc... through a scripted file pick, the AV
pack (composite, none), the video modes, the presentation's picture size and
the UI scale in the settings, each checked in the machine's state, the
notices and the settings file.  The settings window's place (the right
65 % over the title, translucent: a screenshot check; the whole window
over the library), closing it over the library returns there, the restart
confirmation, and networked play (forced: the menus don't pause, Pause is
off).  The game patches: Settings > Patches' categories and a title's Game
patches window (mouse and gamepad), checked in its summary line, in
patches.ini and in the boot log; a trainer turned on in the library's
Patches cell, loaded at the launch (boot log).  Under HLE also input recording's end pictures: a title recorded,
another launched over it, powered off, launched again, then Xermu quit;
each recording gets a "# end:" line, and its <stem>.png unless powered off; and
the Input menu: frame advance, a recording replayed, Record input to....

usage: frontend_ui_test.py --xermu XERMU --sample DIR --work DIR [--xkernel KERNEL]
  DIR: a compiled sample folder (<Name>.xbe and media/).
  --xkernel: boot the discs under that kernel (the open kernel) instead of HLE.
Uses the GPU (Vulkan, rendering into images of its own: no display).
"""
import argparse, os, shutil, struct, subprocess, sys, zlib

HERE = os.path.dirname(os.path.abspath(__file__))


def mkxiso(out, xbe, media):
    args = [sys.executable, '-I', os.path.join(HERE, 'mkxiso.py'), out, 'default.xbe=' + xbe]
    if os.path.isdir(media):
        args.append('media=' + media)
    subprocess.run(args, check=True, stdout=subprocess.DEVNULL)


def read_png(path):
    """(width, height, rows of RGB bytes) of an 8-bit RGB / RGBA PNG."""
    with open(path, 'rb') as f:
        data = f.read()
    assert data[:8] == b'\x89PNG\r\n\x1a\n', path
    pos, idat, w = 8, b'', 0
    while pos < len(data):
        n, kind = struct.unpack('>I4s', data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        if kind == b'IHDR':
            w, h, depth, ctype = struct.unpack('>IIBB', body[:10])
            assert depth == 8 and ctype in (2, 6), (depth, ctype)
            bpp = 3 if ctype == 2 else 4
        elif kind == b'IDAT':
            idat += body
        pos += 12 + n
    raw = zlib.decompress(idat)
    stride = w * bpp
    rows, prev, i = [], bytearray(stride), 0
    for _ in range(h):
        ft, line = raw[i], bytearray(raw[i + 1:i + 1 + stride])
        i += 1 + stride
        for x in range(stride):
            a = line[x - bpp] if x >= bpp else 0
            b = prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            if ft == 1: line[x] = (line[x] + a) & 255
            elif ft == 2: line[x] = (line[x] + b) & 255
            elif ft == 3: line[x] = (line[x] + (a + b) // 2) & 255
            elif ft == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        prev = line
        rows.append(bytes(line) if bpp == 3 else bytes(v for k, v in enumerate(line) if k % 4 != 3))
    return w, h, rows


def check_side_panel(base_png, side_png):
    """The settings over the title: the left 35 % of the window still the
    game (unchanged), the right 65 % covered by a translucent panel (the
    game shows through: it follows the picture under it).  Middle rows only
    (the menu bar above, notices below)."""
    w, h, base = read_png(base_png)
    w2, h2, side = read_png(side_png)
    assert (w, h) == (w2, h2), 'screenshots differ in size'
    edge = int(w * 0.35)
    left_same = left_n = right_diff = right_n = 0
    pairs = []
    for y in range(int(h * 0.3), int(h * 0.7), 2):
        rb, rs = base[y], side[y]
        for x in range(0, w, 2):
            b, s = rb[x * 3:x * 3 + 3], rs[x * 3:x * 3 + 3]
            d = max(abs(b[k] - s[k]) for k in range(3))
            if x < edge - 8:
                left_n += 1
                left_same += d <= 8
            elif x > edge + 8:
                right_n += 1
                right_diff += d > 8
                pairs.append((sum(b), sum(s)))
    n = len(pairs)
    mb = sum(p[0] for p in pairs) / n
    ms = sum(p[1] for p in pairs) / n
    cov = sum((p[0] - mb) * (p[1] - ms) for p in pairs)
    vb = sum((p[0] - mb) ** 2 for p in pairs)
    vs = sum((p[1] - ms) ** 2 for p in pairs)
    corr = cov / (vb * vs) ** 0.5 if vb and vs else 0.0
    left = left_same / left_n
    right = right_diff / right_n
    print(f'settings panel screenshot: left unchanged {left:.3f}, right covered {right:.3f}, '
          f'right follows the picture (correlation) {corr:.2f}, brightness {mb / 3:.0f} -> {ms / 3:.0f}')
    return left >= 0.97 and right >= 0.5 and corr >= 0.3


def script(other, xkernel, work):
    # Under HLE the title boots in seconds; the open kernel takes longer.
    boot = 420 if xkernel else 90
    lines = [
        f'expect state running within {boot}',
        # The title is up (its first frames): the kernel then answers the buttons.
        f'expect picture within {boot}',
        'expect next Disc 2 of 2',
        'expect avpack 01',
        'expect ide accurate',
        'expect standard ntsc-m',   # Auto without an imported EEPROM
        'wait 3',
        # F1: the library over the paused title; F1 or Esc back to it.
        'key F1', 'expect library over', 'expect state running', 'expect paused yes', 'key Escape',
        'expect library closed', 'expect paused no',
        'key F1', 'expect library over', 'key F1', 'expect library closed',
        # The settings over the library: the whole window; closed (Esc, F2)
        # it is the library again, never the game.
        'key F1', 'expect library over', 'key F2', 'expect settings full', 'key Escape', 'expect settings closed',
        'expect library over', 'expect paused yes', 'settings', 'expect settings full', 'key F2',
        'expect settings closed', 'expect library over', 'key Escape', 'expect library closed', 'expect paused no',
        # Over the title: the right 65 %, translucent (paused first: the same
        # picture in both screenshots).
        'key F6', 'expect paused yes', 'wait 1', f'shot {work}/base.png', 'key F2', 'expect settings side', 'wait 1',
        f'shot {work}/side.png', 'key Escape', 'expect settings closed', 'expect paused yes', 'key F6',
        'expect paused no',
        # Restart asks first (the bar, the hotkey); Cancel / Esc keep the title.
        'click bar:Restart', 'expect confirm open', 'expect paused yes', 'click restart:Cancel', 'expect confirm closed',
        'expect paused no', 'key F5', 'expect confirm open', 'key Escape', 'expect confirm closed', 'expect state running',
        # The window in the background pauses the title (offline), back in
        # front it goes on; a pause of the user's stays.
        'focus lost', 'expect paused yes', 'focus gained', 'expect paused no',
        'focus minimized', 'expect paused yes', 'focus restored', 'expect paused no',
        'key F6', 'expect paused yes', 'focus lost', 'focus gained', 'wait 1', 'expect paused yes', 'key F6',
        'expect paused no',
        # Hotkeys: a modifiers-only chord is recorded when the last modifier is let go.
        'settings', 'click settings:tab=Hotkeys', 'click hotkey:overlay_alt',
        'keys +Left Ctrl,+Left Shift,-Left Shift,-Left Ctrl', 'expect setting overlay_alt Ctrl+Shift',
        'click hotkey:screenshot_alt', 'keys +Right Alt,-Right Alt,+Right Alt,+P,-P,-Right Alt',
        'expect setting screenshot_alt Alt+P', 'settings',
        # The controller menu offers what the menu bar and the mouse do:
        # Pause keeps the title paused once it closes, Resume lets it go;
        # the library over the title: back to it, from the menu too.
        'menu', 'expect paused yes', 'click menu:Pause', 'wait 1', 'expect paused yes', 'menu',
        'click menu:Resume', 'expect paused no', 'menu', 'click menu:Show the log',
        'click menu:Hide the log', 'menu', 'expect paused no', 'key F1', 'expect library over', 'menu', 'click menu:Back to the title',
        'expect library closed', 'expect paused no', 'menu', 'click menu:Restart...', 'expect confirm open',
        'click restart:Cancel', 'expect confirm closed', 'expect paused no',
        # The shortcut list: "?" (Shift+/), from the menus; it pauses like
        # the other menus; Esc closes it.
        'key Shift+/', 'expect shortcuts open', 'expect paused yes', 'key Escape', 'expect shortcuts closed',
        'expect paused no', 'menu', 'click menu:Shortcuts', 'expect shortcuts open', 'click shortcuts:Close',
        'expect shortcuts closed', 'expect paused no',
        # A controller that feeds a port pulled: paused until one is back.
        'pad attach', 'expect notice Controller connected', 'wait 1', 'pad detach',
        'expect notice paused until it is back', 'expect paused yes', 'pad attach', 'expect notice going on',
        'expect paused no',
        # The settings' sections by the shoulder buttons (Hotkeys, as left above).
        'settings', 'expect section Hotkeys', 'pad button rightshoulder down', 'wait 0.3', 'pad button rightshoulder up',
        'expect section Console', 'pad button leftshoulder down', 'wait 0.3', 'pad button leftshoulder up',
        'expect section Hotkeys', 'settings', 'expect paused no',
        # Networked play (forced here): the menus don't pause, Pause is off.
        'netplay on', 'expect netplay yes', 'key F6', 'expect notice Pause is off', 'expect paused no',
        'key F1', 'expect library over', 'wait 1', 'expect paused no', 'key F1', 'expect library closed',
        'key F2', 'expect settings side', 'wait 1', 'expect paused no', 'key F2', 'expect settings closed',
        'focus lost', 'wait 1', 'expect paused no', 'focus gained',
        'wait 1', 'pad detach', 'expect notice the title keeps running', 'expect paused no',
        'netplay auto', 'expect netplay no',
        # Hotkeys: eject, close, next disc.
        'key F7', 'expect tray open within 20',
        'key F7', 'expect tray closed within 20',
        'key F8', 'expect disc (Disc 2 of 2) within 30', 'expect tray closed within 30',
        'expect notice Disc 2 of 2', 'expect next Disc 1 of 2',
        # The quick menu.
        'menu', 'click menu:Eject', 'expect tray open within 20',
        'menu', 'click menu:Close the tray', 'expect tray closed within 20',
        'menu', 'click menu:Next disc (Disc 1 of 2)', 'expect disc (Disc 1 of 2) within 30',
        'expect tray closed within 30',
        f'pick {other}', 'menu', 'click menu:Insert a disc...', 'expect disc Other within 30',
        'expect tray closed within 30', 'expect next none',
        # The running bar.
        'click bar:Eject', 'expect tray open within 20',
        'click bar:Close tray', 'expect tray closed within 20',
        # The settings (they pause the title: the machine sees a change once
        # they close): AV pack (a cable swap while running), video modes.
        'settings', 'click settings:tab=Console', 'expect section Console',
        # Ctrl+PageDown / PageUp step through the sections.
        'key Ctrl+PageDown', 'expect section Drives', 'key Ctrl+PageUp', 'expect section Console',
        'click settings:AV pack=Composite (standard AV)', 'expect notice AV pack: Composite',
        'expect setting av_pack composite',
        'click settings:Video modes=480p', 'click settings:Video modes=Widescreen',
        'expect setting video_modes 480p, widescreen',
        'click settings:Override EEPROM', 'expect setting video_override true',
        'click settings:tab=Drives', 'click settings:Fast disc loading (inaccurate)', 'expect setting fast_disc true',
        # Display presets and a Custom knob (host-side, at once).
        'click settings:tab=Display', 'expect present faithful', 'click settings:Display=Authentic', 'expect present authentic consumer-crt-ntsc',
        'click settings:Display=Custom', 'expect present custom flat-panel',
        'click settings:Monitor=Professional monitor', 'expect present custom professional-monitor',
        'expect setting preset custom', 'expect setting monitor professional-monitor',
        # The picture's size in the 1280x720 window (640x480, a 4:3 console
        # at boot): fitted at 4:3, stretched, the largest whole multiple.
        'expect picture-rect 960 720',
        'click settings:Aspect=Stretch', 'expect picture-rect 1280 720',
        'click settings:Aspect=4:3', 'click settings:Scaling=Integer', 'expect picture-rect 640 480',
        'click settings:Display=Faithful', 'expect present faithful', 'expect setting preset faithful',
        'expect picture-rect 960 720',
        # The UI scale, at once (the font rebuilt at it).  Text size Small:
        # Auto is the display's (100 %; the dummy display is smaller than
        # 1280x720); a set scale times the text size.
        'click settings:tab=Interface', 'expect setting text_size normal', 'click settings:Text size=Small', 'expect setting text_size small',
        'expect uiscale 100', 'click settings:UI scale=150%', 'expect uiscale 150', 'expect setting ui_scale 150',
        'click settings:UI scale=200%', 'click settings:Text size=Large', 'expect uiscale 350',
        'click settings:UI scale=Auto', 'click settings:Text size=Small', 'expect uiscale 100',
        'expect setting ui_scale 0', 'click settings:Text size=Normal', 'expect setting text_size normal',
        # Video standard: PAL-I offers PAL 60 Hz.
        'click settings:tab=Console', 'click settings:Video standard=PAL-I', 'expect setting video_standard pal-i',
        'click settings:PAL 60 Hz', 'expect setting pal60 true',
        'settings', 'expect avpack 06 within 10',
        'settings', 'click settings:AV pack=None', 'expect setting av_pack none', 'settings',
        'expect avpack 07 within 10', 'expect noav yes',
        'settings', 'click settings:AV pack=HDTV (component)', 'settings',
        'expect avpack 01 within 10', 'expect noav no',
    ]
    if not xkernel:
        # Restart boots the disc in the drive (the lone disc now), with fast
        # disc loading in effect.
        # ("Restart now" in the settings: the video standard changed), with
        # the confirmation.
        lines += ['settings', 'click settings:Restart now', 'expect confirm open', 'click restart:Restart',
                  f'expect state running within {boot}', 'expect disc Other', 'expect ide instant',
                  'expect standard pal-i pal60',
                  # Widescreen (Video modes, Override EEPROM): Auto shows SD at 16:9.
                  'expect picture-rect 1280 720', 'wait 3']
    lines += [
        # The power button: the kernel shuts down, back to the library.
        'key F9', 'expect state menu within 60', 'expect notice Powered off',
        # A title that can't start: the error dialog says so; OK closes it.
        f'launch {os.path.join(work, "missing.xbe")}', 'expect error could not be started',
        'click error:OK', 'expect error none',
        'expect setting eject F7',
        'quit',
    ]
    return '\n'.join(lines) + '\n'


def check_record_ends(xermu, work, d1, other):
    """Recording on: launching another title and quitting save the
    title's last picture next to each recording, with its end line; a
    power-off ends one with a "no picture" line."""
    rec = os.path.join(work, 'rec')
    title = ['expect disc Other within 90', 'expect picture within 90', 'wait 2']
    lines = ['expect state running within 90', 'expect picture within 90', 'wait 2', f'launch {other}', *title,
             'key F9', 'expect state menu within 60', f'launch {other}', *title, 'quit']
    with open(os.path.join(work, 'record.txt'), 'w') as f:
        f.write('\n'.join(lines) + '\n')
    env = dict(os.environ, SDL_VIDEODRIVER='dummy', XERMU_HDD_DIR=os.path.join(work, 'hdd'), XERMU_AUDIO='0',
               XERMU_INPUT_RECORD=rec + '.txt')
    cmd = [xermu, '--config', os.path.join(work, 'xermu.ini'), '--log-level', 'info', '--log-console',
           '--windowed', '--ui-script', os.path.join(work, 'record.txt'), d1]
    r = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
    if r.returncode != 0:
        print('\n'.join(r.stdout.splitlines()[-40:]))
        print(f'recording run: xermu exited with {r.returncode}')
        return False
    for stem, shot in ((rec, True), (rec + '_2', False), (rec + '_3', True)):   # launched over, powered off, quit
        png = stem + '.png'
        with open(stem + '.txt') as f:
            ends = [l.split(None, 3) for l in f if l.startswith('# end:')]
        want = os.path.basename(png) if shot else 'no picture'
        if len(ends) != 1 or len(ends[0]) != 4 or ends[0][3].rstrip('\n') != want:
            print(f'{stem}.txt: end lines {ends}, expected one naming {want!r}')
            return False
        if not shot:
            if os.path.exists(png):
                print(f'{png} written for a power-off')
                return False
            print(f'recording end: no picture at guest {ends[0][2]} ms')
            continue
        if not os.path.isfile(png) or os.path.getsize(png) == 0:
            print(f'no {png}')
            return False
        w, h, _ = read_png(png)
        print(f'recording end: {os.path.basename(png)} {w}x{h} at guest {ends[0][2]} ms')
    return True


def check_input_tools(xermu, work, disc):
    """The running bar's Input menu: frame advance (on, the next frame by
    the menu and its hotkey, off), a recording replayed from a restart
    until controller 1 is the user's again, and Record input to... (a
    file of the user's) from the next restart."""
    rec = os.path.join(work, 'replay_me.txt')
    with open(rec, 'w') as f:
        f.write('# replay: XERMU_DEVICE_THREADS=0 XERMU_BOOT_TIME=1767225600 xermu_capture\n'
                '500:a=255\n1500:a=0\n2000:start=1\n2100:start=0\n')
    mine = os.path.join(work, 'mine.txt')
    lines = ['expect state running within 90', 'wait 2',
             'click bar:Frame advance', 'expect frameadv paused within 10', 'expect input Frame advance: paused at frame 1',
             'click bar:Next frame', 'expect input paused at frame 2 within 10',
             'key F10', 'expect input paused at frame 3 within 10',
             'key Shift+F6', 'expect frameadv off', 'expect input none',
             f'pick {rec}', 'click bar:Replay input...', 'expect notice Replays replay_me.txt', 'expect confirm open',
             'click restart:Restart', 'expect state running within 90', 'expect input Replaying replay_me.txt',
             'expect notice done: controller 1 is yours again within 60', 'expect input none',
             f'pick {mine}', 'click bar:Record input to...', 'expect confirm open', 'click restart:Restart',
             'expect input Recording mine.txt within 90', 'wait 1', 'quit']
    with open(os.path.join(work, 'input_tools.txt'), 'w') as f:
        f.write('\n'.join(lines) + '\n')
    data = os.path.join(work, 'data')   # perf/input (the dialogs' folder) goes here
    env = dict(os.environ, SDL_VIDEODRIVER='dummy', XERMU_HDD_DIR=os.path.join(work, 'hdd'), XERMU_AUDIO='0',
               XDG_DATA_HOME=data, LOCALAPPDATA=data)
    cmd = [xermu, '--config', os.path.join(work, 'xermu_i.ini'), '--log-level', 'info', '--log-console',
           '--windowed', '--ui-script', os.path.join(work, 'input_tools.txt'), disc]
    r = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
    if r.returncode != 0:
        print('\n'.join(r.stdout.splitlines()[-40:]))
        print(f'input tools run: xermu exited with {r.returncode}')
        return False
    with open(mine) as f:
        head = [l for l in f if l.startswith('# replay:')]
    if len(head) != 1:
        print(f'{mine}: no "# replay:" line')
        return False
    print('input tools: frame advance, a replay and Record input to... ok')
    return True


def xbe_ids(xbe):
    """(title id, certificate title name) of an XBE."""
    with open(xbe, 'rb') as f:
        data = f.read()
    base, cert = struct.unpack_from('<I', data, 0x104)[0], struct.unpack_from('<I', data, 0x118)[0]
    at = cert - base
    tid = struct.unpack_from('<I', data, at + 8)[0]
    name = data[at + 0x0C:at + 0x0C + 80].decode('utf-16-le', 'replace').split('\0')[0]
    return tid, name, data


def etm(code, texts, tids):
    """A trainer (.etm, src/systems/microsoft/xbox/hle/trainer.hpp): header,
    code (the entry), title IDs, option bytes, text table, strings."""
    f = bytearray(0x23) + code
    tid_at = len(f)
    f += b''.join(struct.pack('<I', t) for t in tids + [0])
    opt_at = len(f)
    f += bytes(max(len(texts) - 2, 0))
    table = len(f)
    f += bytes(4 * (len(texts) + 1))
    for i, t in enumerate(texts):
        struct.pack_into('<I', f, table + 4 * i, len(f))
        f += t.encode() + b'\0'
    struct.pack_into('<IHIIIII', f, 0, len(f), 1, 0x23, opt_at, table, tid_at, 0x23)
    return bytes(f)


def check_patches(xermu, work, xbe, iso):
    """The game patches UI: a patch folder with two rival widescreen
    patches, a fix and a frame rate patch for the title (each rewriting
    bytes the XBE already has, so the title still runs), the library over
    a folder with the disc.  Settings > Patches' categories, the Game
    patches window's choices (mouse clicks and the gamepad's X / B), its
    summary, patches.ini, then a launch: the boot log names the patches
    applied."""
    tid, name, data = xbe_ids(xbe)
    lib = os.path.join(work, 'lib')
    os.makedirs(lib, exist_ok=True)
    shutil.copyfile(iso, os.path.join(lib, 'Patched.iso'))
    shutil.copyfile(iso, os.path.join(lib, 'A.iso'))   # the library's columns: a second copy to sort
    title = name or 'Patched'
    pdir = os.path.join(work, 'patches')
    src = os.path.join(pdir, 'sources', 'uitest')
    os.makedirs(src, exist_ok=True)

    def jmp(fname, notes, off):
        same = data[off:off + 4].hex().upper()
        with open(os.path.join(src, fname), 'w') as f:
            f.write(f"#Jay's Magic Patcher\nsystem=Xbox\ngame-title={title}\nregion=Global\nversion={tid:08X}\n"
                    f"author=uitest\nnotes={notes}\n#Default.xbe - edit\n0x{off:X}:{same}\n")
    jmp('UI {Widescreen} (A) [uitest].JMP', 'test', 0x100)
    jmp('UI {Widescreen} (B) [uitest].JMP', 'test', 0x104)
    jmp('UI {Misc} (Fix) [uitest].JMP', 'Cutscene Bars Fix', 0x108)
    jmp('UI {Misc} (FPS) [uitest].JMP', '60 FPS', 0x10C)
    with open(os.path.join(src, 'UI p1.etm'), 'wb') as f:
        f.write(etm(b'\xC3', ['UI +1', 'Trainer By uitest', 'Nothing'], [tid]))
    with open(os.path.join(work, 'xermu_p.ini'), 'w') as f:
        f.write(f'[library]\ndir = {lib}\n')
    lines = [
        'wait 2',
        f'click library:patches={title}',
        # Defaults: Widescreen and Bug fixes automatic, the first rival used.
        'expect patches Widescreen, Fix (from Settings)',
        'click patches:pick:widescreen:2', f'expect patchini pick widescreen = sources/uitest/UI {{Widescreen}} (B) [uitest].JMP',
        'expect patches Fix (from Settings); Widescreen (this game)',
        'click patches:cat:widescreen=off', 'expect patchini widescreen = off', 'expect patches Fix (from Settings)',
        'click patches:cat:framerate=on', 'expect patchini framerate = on',
        'expect patches Fix (from Settings); Frame rate (this game)',
        'click patches:patch:bugfixes:1=off', 'expect patches Frame rate (this game)',
        'click patches:reset', 'expect patches Widescreen, Fix (from Settings)',
        'click patches:close', 'expect patches closed',
        # Settings > Patches: frame rate automatic, bug fixes only when picked.
        'settings', 'click settings:tab=Patches', 'expect page Sources', 'click settings:page=How they apply', 'expect page How they apply',
        'click patches:framerate=Use automatically', 'expect patchini framerate = auto',
        'click patches:bugfixes=Only for games I pick', 'expect patchini bugfixes = pick',
        'settings',
        # The gamepad: X on the library's title opens the window, B closes it.
        # (the first press puts the UI in gamepad mode, the selection focused; ImGui polls
        # the pad once a frame, so a button stays down a moment)
        'pad attach', 'wait 1', 'pad button dpdown down', 'wait 0.3', 'pad button dpdown up', 'wait 1', 'pad button x down', 'wait 0.3', 'pad button x up',
        'expect patches Widescreen, Frame rate (from Settings)',
        'pad button b down', 'wait 0.3', 'pad button b up', 'expect patches closed',
        'pad detach',
        # The library's Patches cell: its menu switches the game's patches (as the window does).
        'expect libpatches Widescreen, Frame rate', f'click libpatch:{title}',
        'click libpatch:bugfixes:1', 'expect libpatches Widescreen, Frame rate, Fix',
        'expect patchini on = sources/uitest/UI {Misc} (Fix) [uitest].JMP',
        'click libpatch:widescreen:off', 'expect patchini widescreen = off', 'expect libpatches Frame rate, Fix',
        'click libpatch:widescreen:2', 'expect patchini pick widescreen = sources/uitest/UI {Widescreen} (B) [uitest].JMP',
        'expect libpatches Widescreen, Frame rate, Fix',
        'click libpatch:reset', 'expect libpatches Widescreen, Frame rate', 'click libpatch:close',
        # A trainer (Cheats & trainers: never automatic) turned on for the game.
        f'click libpatch:{title}', 'click libpatch:cheats:1', 'expect patchini on = sources/uitest/UI p1.etm',
        'expect libpatches Widescreen, Frame rate, Cheat', 'click libpatch:close',
        # The library's columns: File shown (saved), sorted by it both ways.
        'click library:column=file', 'expect setting columns title,region,patches,last,file',
        'click library:sort=file', 'expect libfirst A.iso', 'click library:sort=file desc', 'expect libfirst Patched.iso',
        f'launch {os.path.join(lib, "Patched.iso")}', 'expect state running within 90', 'wait 2',
        # Last played: the one played first either way (never played sorts last).
        'key F9', 'expect state menu within 60',
        'click library:sort=last desc', 'expect libfirst Patched.iso', 'click library:sort=last', 'expect libfirst Patched.iso',
        'click library:sort=file', 'expect libfirst A.iso',
        'quit',
    ]
    with open(os.path.join(work, 'patches.txt'), 'w') as f:
        f.write('\n'.join(lines) + '\n')
    env = dict(os.environ, SDL_VIDEODRIVER='dummy', XERMU_HDD_DIR=os.path.join(work, 'hdd'), XERMU_AUDIO='0',
               XERMU_PATCH_DIR=pdir)
    cmd = [xermu, '--config', os.path.join(work, 'xermu_p.ini'), '--log-level', 'info', '--log-console',
           '--windowed', '--ui-script', os.path.join(work, 'patches.txt')]
    r = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
    out = r.stdout.splitlines()
    for line in out:
        if '[ui-script]' in line or '[patch]' in line:
            print(line)
    if r.returncode != 0:
        print('\n'.join(out[-40:]))
        print(f'patches run: xermu exited with {r.returncode}')
        return False
    if not any('[trainer] UI +1: 1 of 1 options on' in l for l in out):
        print('patches run: the trainer was not loaded')
        return False
    applied = [l for l in out if '[patch] applied' in l]
    off = [l for l in out if '[patch] not applied' in l]
    if len(applied) != 2 or off:   # widescreen A (first rival) and the frame rate patch
        print(f'patches run: {len(applied)} applied, {len(off)} not, expected 2 and 0')
        return False
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--xermu', required=True)
    ap.add_argument('--sample', required=True)
    ap.add_argument('--work', required=True)
    ap.add_argument('--xkernel')
    a = ap.parse_args()
    name = os.path.basename(os.path.normpath(a.sample))
    xbe = os.path.join(a.sample, name + '.xbe')
    if not os.path.isfile(xbe):
        print(f'no {xbe}: skipped')
        return 77
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(os.path.join(a.work, 'discs'))
    media = os.path.join(a.sample, 'media')
    d1 = os.path.join(a.work, 'discs', f'{name} (Disc 1 of 2).iso')
    d2 = os.path.join(a.work, 'discs', f'{name} (Disc 2 of 2).iso')
    other = os.path.join(a.work, 'discs', 'Other.iso')
    mkxiso(d1, xbe, media)
    shutil.copyfile(d1, d2)
    shutil.copyfile(d1, other)
    with open(os.path.join(a.work, 'script.txt'), 'w') as f:
        f.write(script(other, bool(a.xkernel), a.work))
    env = dict(os.environ, SDL_VIDEODRIVER='dummy', XERMU_HDD_DIR=os.path.join(a.work, 'hdd'),
               XERMU_AUDIO='0')
    cmd = [a.xermu, '--config', os.path.join(a.work, 'xermu.ini'), '--log-level', 'info', '--log-console',
           '--windowed', '--ui-script', os.path.join(a.work, 'script.txt')]
    cmd += ['--xkernel', a.xkernel, '--dvd', d1] if a.xkernel else [d1]
    r = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
    out = r.stdout.splitlines()
    if os.environ.get('XERMU_UI_TEST_LOG'):   # the whole output (e.g. validation layer messages)
        with open(os.environ['XERMU_UI_TEST_LOG'], 'w') as f:
            f.write(r.stdout)
    for line in out:
        if '[ui-script]' in line or '[ui]' in line:
            print(line)
    if r.returncode != 0:
        print('--- last log lines ---')
        print('\n'.join(out[-40:]))
        print(f'xermu exited with {r.returncode}')
        return 1
    if not check_side_panel(os.path.join(a.work, 'base.png'), os.path.join(a.work, 'side.png')):
        print('the settings panel over the title is not the right 65 %, translucent')
        return 1
    if not a.xkernel and not check_record_ends(a.xermu, a.work, d1, other):
        return 1
    if not a.xkernel and not check_input_tools(a.xermu, a.work, d1):
        return 1
    if not a.xkernel and not check_patches(a.xermu, a.work, xbe, other):
        return 1
    keep = os.environ.get('XERMU_UI_TEST_KEEP_SHOTS')
    if keep:   # the screenshots, for a look
        os.makedirs(keep, exist_ok=True)
        for n in ('base.png', 'side.png'):
            shutil.copyfile(os.path.join(a.work, n), os.path.join(keep, f'{"xkernel" if a.xkernel else "hle"}_{n}'))
    shutil.rmtree(a.work, ignore_errors=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
