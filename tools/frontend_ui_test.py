#!/usr/bin/env python3
"""Scripted UI test of the frontend's front panel (ctest frontend_ui_*).

Builds a two-disc XISO set and a lone disc from a compiled XDK sample, then
runs xermu with SDL's dummy video driver and --ui-script: the hotkeys
(F7 eject, F8 next disc, F5 restart, F9 power), the quick menu's and the
running bar's items, Insert a disc... through a scripted file pick, the AV
pack (composite, none), the video modes, the presentation's picture size and
the UI scale in the settings, each checked in the machine's state, the
notices and the settings file.

usage: frontend_ui_test.py --xermu XERMU --sample DIR --work DIR [--xkernel KERNEL]
  DIR: a compiled sample folder (<Name>.xbe and media/).
  --xkernel: boot the discs under that kernel (the open kernel) instead of HLE.
Uses the GPU (Vulkan, rendering into images of its own: no display).
"""
import argparse, os, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))


def mkxiso(out, xbe, media):
    args = [sys.executable, '-I', os.path.join(HERE, 'mkxiso.py'), out, 'default.xbe=' + xbe]
    if os.path.isdir(media):
        args.append('media=' + media)
    subprocess.run(args, check=True, stdout=subprocess.DEVNULL)


def script(other, xkernel):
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
        'key F1', 'expect library over', 'expect state running', 'key Escape', 'expect library closed',
        'key F1', 'expect library over', 'key F1', 'expect library closed',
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
        'settings',
        'click settings:AV pack=Composite (standard AV)', 'expect notice AV pack: Composite',
        'expect setting av_pack composite',
        'click settings:Video modes=480p', 'click settings:Video modes=Widescreen',
        'expect setting video_modes 480p, widescreen',
        'click settings:Override EEPROM', 'expect setting video_override true',
        'click settings:Fast disc loading (inaccurate)', 'expect setting fast_disc true',
        # Display presets and an Advanced knob (host-side, at once).
        'expect present faithful', 'click settings:Display=Authentic', 'expect present authentic consumer-crt-ntsc',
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
        # The UI scale, at once (the font rebuilt at it); Auto: the display's (100 %).
        'expect uiscale 100', 'click settings:UI scale=150%', 'expect uiscale 150', 'expect setting ui_scale 150',
        'click settings:UI scale=Auto', 'expect uiscale 100', 'expect setting ui_scale 0',
        # Video standard: PAL-I offers PAL 60 Hz.
        'click settings:Video standard=PAL-I', 'expect setting video_standard pal-i',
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
        lines += ['key F5', f'expect state running within {boot}', 'expect disc Other', 'expect ide instant',
                  'expect standard pal-i pal60',
                  # Widescreen (Video modes, Override EEPROM): Auto shows SD at 16:9.
                  'expect picture-rect 1280 720', 'wait 3']
    lines += [
        # The power button: the kernel shuts down, back to the library.
        'key F9', 'expect state menu within 60', 'expect notice Powered off',
        'expect setting eject F7',
        'quit',
    ]
    return '\n'.join(lines) + '\n'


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
        f.write(script(other, bool(a.xkernel)))
    env = dict(os.environ, SDL_VIDEODRIVER='dummy', XERMU_HDD_DIR=os.path.join(a.work, 'hdd'),
               XERMU_AUDIO='0')
    cmd = [a.xermu, '--config', os.path.join(a.work, 'xermu.ini'), '--log-level', 'info', '--log-console',
           '--windowed', '--ui-script', os.path.join(a.work, 'script.txt')]
    cmd += ['--xkernel', a.xkernel, '--dvd', d1] if a.xkernel else [d1]
    r = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
    out = r.stdout.splitlines()
    for line in out:
        if '[ui-script]' in line or '[ui]' in line:
            print(line)
    if r.returncode != 0:
        print('--- last log lines ---')
        print('\n'.join(out[-40:]))
        print(f'xermu exited with {r.returncode}')
        return 1
    shutil.rmtree(a.work, ignore_errors=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
