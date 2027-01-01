#!/usr/bin/env python3
"""Save states through xermu_capture and the frontend (ctest save_state_runs).

The XBE is test_save_state's generated HLE title (two threads, pool, events,
sleeps; no GPU or audio use), written by test_save_state --write-xbe.

xermu_capture:
  A: from boot, saves at M and at N, runs to E;
  B: a new process loads A's state at M, saves at N, runs to E;
  C: from boot to E, no states.
  B's state at N is byte-identical to A's; A, B and C end alike (guest time,
  EIP, the last picture's md5), and B's steps plus those before A's save at
  M are A's and C's.
xermu (with --xermu): a scripted UI run (SDL's dummy video driver) saves to
  slot 1 (Shift+F4), loads it (F4: the title restarts into the state), and
  an empty slot's load says so.

--title FILE (an XBE or disc image) runs the xermu_capture check on that
  title instead (saves at 3 and 5 s, ends at 6 s, a picture every second).
--cross-parser: A and C run the CPU command parser, B loads under the GPU
  parser (both in the sync GPU model, where the GPU parser is used).

usage: save_state_test.py --test-save-state EXE --capture EXE [--xermu EXE] --work DIR
                          [--title FILE] [--cross-parser]
Uses the GPU (Vulkan); exit 77 (skipped) without one.
"""
import argparse, hashlib, os, re, shutil, subprocess, sys

TEST_TIMES = (150, 400, 0.6, [])
TITLE_TIMES = (3000, 5000, 6.0, ['--capture-every-ms', '1000', '--steps', '2000000000'])


def capture(exe, xbe, work, name, args, env, times):
    out = os.path.join(work, name)
    os.makedirs(out, exist_ok=True)
    cmd = [exe, '--out', out, '--guest-seconds', str(times[2])] + times[3] + args + [xbe]
    r = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace',
                       timeout=900)
    lines = r.stdout.splitlines()
    result = next((l for l in reversed(lines) if '[capture] RESULT' in l), '')
    return r.returncode, lines, result, out


def field(result, name):
    m = re.search(r'\b' + name + r'=(\S+)', result)
    return m.group(1) if m else None


def last_png_md5(out):
    pngs = sorted(f for f in os.listdir(out) if f.endswith('.png'))
    if not pngs:
        return None
    with open(os.path.join(out, pngs[-1]), 'rb') as f:
        return hashlib.md5(f.read()).hexdigest()


def check_capture(exe, xbe, work, times=TEST_TIMES, cross_parser=False):
    M_MS, N_MS = times[0], times[1]
    env = dict(os.environ, XERMU_BOOT_TIME='1700000000', XERMU_HDD_DIR=os.path.join(work, 'hdd'), XERMU_AUDIO='0')
    if cross_parser:
        env.update(XERMU_GPU_MODEL='sync', XERMU_PUSHER='cpu')
    a_m, a_n, b_n = (os.path.join(work, n) for n in ('a_m.xsav', 'a_n.xsav', 'b_n.xsav'))
    rc, lines, ra, out_a = capture(exe, xbe, work, 'a', ['--save-state-at', str(M_MS), a_m,
                                                           '--save-state-at', str(N_MS), a_n], env, times)
    if 'end=vulkan-failed' in ra:
        print('no Vulkan device: skipped')
        return 77
    saved = [l for l in lines if 'state saved to' in l or 'state not saved' in l]
    print('\n'.join(saved))
    if rc != 0 or not os.path.isfile(a_m) or not os.path.isfile(a_n):
        print('\n'.join(lines[-30:]))
        print('A: the states were not saved')
        return 1
    m_step = int(re.search(r'step (\d+): state saved to .*a_m', '\n'.join(saved)).group(1))
    # B loads with no boot time of its own: the state's is used.
    env_b = dict(env)
    env_b.pop('XERMU_BOOT_TIME')
    if cross_parser:
        env_b['XERMU_PUSHER'] = 'gpu'
    rc, lines, rb, out_b = capture(exe, xbe, work, 'b', ['--load-state', a_m, '--save-state-at', str(N_MS), b_n], env_b,
                                   times)
    if rc != 0 or not os.path.isfile(b_n):
        print('\n'.join(lines[-30:]))
        print('B: not loaded or not saved')
        return 1
    rc, lines, rc_, out_c = capture(exe, xbe, work, 'c', [], env, times)
    print('A: ' + ra)
    print('B: ' + rb)
    print('C: ' + rc_)
    ok = True
    with open(a_n, 'rb') as f1, open(b_n, 'rb') as f2:
        if f1.read() != f2.read():
            print('FAIL: B\'s state at N differs from A\'s')
            ok = False
    for name in ('guest', 'eip', 'end'):
        if not (field(ra, name) == field(rb, name) == field(rc_, name)):
            print(f'FAIL: {name} differs: A {field(ra, name)}, B {field(rb, name)}, C {field(rc_, name)}')
            ok = False
    if not (int(field(ra, 'steps')) == m_step + int(field(rb, 'steps')) == int(field(rc_, 'steps'))):
        print(f'FAIL: steps: A {field(ra, "steps")}, M {m_step} + B {field(rb, "steps")}, C {field(rc_, "steps")}')
        ok = False
    md5 = [last_png_md5(o) for o in (out_a, out_b, out_c)]
    if not (md5[0] and md5[0] == md5[1] == md5[2]):
        print(f'FAIL: last pictures differ: {md5}')
        ok = False
    if ok:
        print(f'capture: save at {M_MS} ms, load in a new process, save at {N_MS} ms: byte-identical; '
              f'ends as a straight run ({field(ra, "steps")} steps, md5 {md5[0]})')
    return 0 if ok else 1


def check_frontend(exe, xbe, work):
    lines = ['expect state running within 90', 'wait 2',
             'key Shift+F4', 'expect notice Saved to slot 1 within 60',
             'wait 1',
             'key F4', 'expect notice Loaded slot 1 within 90', 'expect state running within 90', 'wait 1',
             'click bar:Slot 2', 'key F4', 'expect notice Slot 2 is empty', 'quit']
    script = os.path.join(work, 'ui.txt')
    with open(script, 'w') as f:
        f.write('\n'.join(lines) + '\n')
    # No controllers: a pad in a port changes the USB controller's state,
    # which a state does not hold yet (the save is refused).
    with open(os.path.join(work, 'xermu.ini'), 'w') as f:
        f.write('[input]\n' + ''.join(f'port{p} = none\n' for p in range(1, 5)))
    data = os.path.join(work, 'data')
    env = dict(os.environ, SDL_VIDEODRIVER='dummy', XERMU_HDD_DIR=os.path.join(work, 'hdd_ui'), XERMU_AUDIO='0',
               XDG_DATA_HOME=data, LOCALAPPDATA=data, APPDATA=data)
    cmd = [exe, '--config', os.path.join(work, 'xermu.ini'), '--log-level', 'info', '--log-console', '--windowed',
           '--ui-script', script, xbe]
    r = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace',
                       timeout=600)
    out = r.stdout.splitlines()
    for l in out:
        if '[ui-script]' in l or 'slot' in l.lower():
            print(l)
    # The title's slot folder (states/xbe-<sha1>: the XBE has no title id)
    # under the user data folder, which SDL picks (Windows and macOS ignore
    # the variables above): checked and removed, only this title's.
    with open(xbe, 'rb') as f:
        name = 'xbe-' + hashlib.sha1(f.read()).hexdigest()[:16]
    bases = [data, os.environ.get('APPDATA', ''), os.path.expanduser('~/Library/Application Support'),
             os.path.expanduser('~/.local/share')]
    folders = [d for b in bases if b for sub in (('Xermu', 'Xermu'), ('Xermu',))
               for d in [os.path.join(b, *sub, 'states', name)] if os.path.isfile(os.path.join(d, 'slot1.xsav'))]
    for d in folders:
        shutil.rmtree(d, ignore_errors=True)
    if r.returncode != 0:
        print('\n'.join(out[-40:]))
        print(f'frontend: xermu exited with {r.returncode}')
        return 1
    if not folders:
        print(f'frontend: no slot1.xsav in a states/{name} folder')
        return 1
    print('frontend: saved to slot 1, loaded it (a restart into the state), an empty slot named')
    return 0


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--test-save-state', required=True)
    p.add_argument('--capture', required=True)
    p.add_argument('--xermu')
    p.add_argument('--work', required=True)
    p.add_argument('--title')
    p.add_argument('--cross-parser', action='store_true')
    a = p.parse_args()
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(os.path.join(a.work, 'title'))
    if a.title:
        return check_capture(a.capture, os.path.abspath(a.title), a.work, TITLE_TIMES, a.cross_parser)
    xbe = os.path.join(a.work, 'title', 'default.xbe')
    subprocess.run([a.test_save_state, '--write-xbe', xbe], check=True)
    r = check_capture(a.capture, xbe, a.work, cross_parser=a.cross_parser)
    if r == 0 and a.xermu:
        r = check_frontend(a.xermu, xbe, a.work)
    if r == 0:
        shutil.rmtree(a.work, ignore_errors=True)
    return r


if __name__ == '__main__':
    sys.exit(main())
