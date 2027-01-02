#!/usr/bin/env python3
"""Save states through xermu_capture and the frontend (ctest save_state_runs).

The XBE is test_save_state's generated HLE title (two threads, pool, events,
sleeps; no GPU or audio use), written by test_save_state --write-xbe.

xermu_capture:
  A: from boot, saves at M and at N, runs to E;
  B: a new process loads A's state at M, saves at N, runs to E;
  C: from boot to E, no states.
  D: from boot, saves at N only, runs to E.
  B's and D's states at N are byte-identical to A's; A, B and C end alike (guest time,
  EIP, the last picture's md5), and B's steps plus those before A's save at
  M are A's and C's.
  G: rolling snapshots every 100 ms, 3 kept (the rest deleted); the one past
  400 ms is A's state there; H loads G's middle one and saves at 550 ms as G.
  M: --gdb: monitor save-state at attach, monitor load-state of G's middle
  snapshot in the running process; its save at 550 ms is G's.
xermu (with --xermu): a scripted UI run (SDL's dummy video driver, a controller
  in port 1) saves to
  slot 1 (Shift+F4), loads it (F4: the title restarts into the state), and
  an empty slot's load says so.  Then rolling snapshots (2 kept) and the
  control pipe: list, save, load (the title restarts into it), refusals; the
  State menu's newest snapshot.

--title FILE (an XBE or disc image) runs the xermu_capture check on that
  title instead (saves at 3 and 5 s, ends at 6 s, a picture every second),
  then the same with --save-state-barrier (saves with the GPU lag model's
  commit events queued: E saves at M and N, F loads E's M and saves at N).
--cross-parser: A and C run the CPU command parser, B loads under the GPU
  parser (both in the sync GPU model, where the GPU parser is used).
XERMU_SAVE_STATE_TITLE=FILE (ctest save_state_runs): the --title check on FILE
  too, after the test XBE's.

usage: save_state_test.py --test-save-state EXE --capture EXE [--xermu EXE] --work DIR
                          [--title FILE [--times M,N,END] [--m-when C] [--n-when C] [--no-queued]]
                          [--cross-parser]
Uses the GPU (Vulkan); exit 77 (skipped) without one.
"""
import argparse, hashlib, os, re, shutil, subprocess, sys, time

TEST_TIMES = (150, 400, 0.6, [])
TITLE_TIMES = (3000, 5000, 6.0, ['--capture-every-ms', '1000', '--steps', '2000000000'])


def capture(exe, xbe, work, name, args, env, times, hdd_from=None, hdd_in=None):
    out = os.path.join(work, name)
    os.makedirs(out, exist_ok=True)
    # Each run its own hard disk, new (as at boot) or a copy of another run's
    # (a load needs the hard disk as it was at the save: B takes that of A0,
    # which ends at A's save at M), or another run's itself (hdd_in).
    hdd = hdd_in or os.path.join(work, 'hdd_' + name)
    if not hdd_in:
        shutil.rmtree(hdd, ignore_errors=True)
    if hdd_from:
        shutil.copytree(hdd_from, hdd, copy_function=shutil.copy)   # new host times: the digest has none
    env = dict(env, XERMU_HDD_DIR=hdd)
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


def check_capture(exe, tss, xbe, work, times=TEST_TIMES, cross_parser=False, when=(None, None)):
    M_MS, N_MS = times[0], times[1]
    # --save-state-when for the saves at M and N (the first step from then
    # on where the condition holds: xermu_capture).
    wm, wn = (['--save-state-when', c] if c else [] for c in when)
    env = dict(os.environ, XERMU_BOOT_TIME='1700000000', XERMU_AUDIO='0')
    if cross_parser:
        env.update(XERMU_GPU_MODEL='sync', XERMU_PUSHER='cpu')
    a_m, a_n, b_n = (os.path.join(work, n) for n in ('a_m.xsav', 'a_n.xsav', 'b_n.xsav'))
    rc, lines, ra, out_a = capture(exe, xbe, work, 'a', wm + ['--save-state-at', str(M_MS), a_m] +
                                   wn + ['--save-state-at', str(N_MS), a_n], env, times)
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
    # A0 runs A to its save at M and ends there: B takes A0's hard disk, as
    # it was at the save (a title may write to it after M).
    a0_m = os.path.join(work, 'a0_m.xsav')
    rc, lines, _, _ = capture(exe, xbe, work, 'a0', wm + ['--save-state-at', str(M_MS), a0_m, '--end-after-saves'], env, times)
    if rc != 0 or not os.path.isfile(a0_m):
        print('\n'.join(lines[-30:]))
        print('A0: the state at M was not saved')
        return 1
    # B loads with no boot time of its own: the state's is used.
    env_b = dict(env)
    env_b.pop('XERMU_BOOT_TIME')
    if cross_parser:
        env_b['XERMU_PUSHER'] = 'gpu'
    rc, lines, rb, out_b = capture(exe, xbe, work, 'b', ['--load-state', a_m] + wn + ['--save-state-at', str(N_MS), b_n], env_b,
                                   times, hdd_from=os.path.join(work, 'hdd_a0'))
    if rc != 0 or not os.path.isfile(b_n):
        print('\n'.join(lines[-30:]))
        print('B: not loaded or not saved')
        return 1
    rc, lines, rc_, out_c = capture(exe, xbe, work, 'c', [], env, times)
    # D saves at N only: a save at M leaves the run as it was (D's state at
    # N is A's).
    d_n = os.path.join(work, 'd_n.xsav')
    capture(exe, xbe, work, 'd', wn + ['--save-state-at', str(N_MS), d_n], env, times)
    # G: as a user who saved and closed Xermu, then opened it again: a new
    # process loads A0's state onto A0's hard disk folder itself (its files
    # as A0's exit left them, its persisted contents hashes), not a copy.
    g_n = os.path.join(work, 'g_n.xsav')
    rc, lines, rg, _ = capture(exe, xbe, work, 'g', ['--load-state', a0_m] + wn + ['--save-state-at', str(N_MS), g_n],
                               env_b, times, hdd_in=os.path.join(work, 'hdd_a0'))
    # H (the test XBE only: a title may write its saves in between): the
    # next session boots with another boot time and formats its utility
    # drive, as Turok's XMountUtilityDrive does at every boot (a new FATX boot
    # sector with a clock-derived volume ID, new scratch files). The test XBE
    # formats nothing, so the format is written host-side after that run.
    # A0's state must still load onto the folder, and put Partition4 back.
    h_n = os.path.join(work, 'h_n.xsav')
    hdd_a0 = os.path.join(work, 'hdd_a0')
    boot4 = os.path.join(hdd_a0, 'Partition4.fatx')
    scratch = os.path.join(hdd_a0, 'Partition4', 'scratch.bin')
    rh = None
    if times is TEST_TIMES:
        before = open(boot4, 'rb').read() if os.path.isfile(boot4) else None
        capture(exe, xbe, work, 'r', [], dict(env, XERMU_BOOT_TIME='1800000000'), times, hdd_in=hdd_a0)
        with open(boot4, 'wb') as f:
            f.write(b'FATX' + os.urandom(4) + (32).to_bytes(4, 'little') + bytes(500))
        os.makedirs(os.path.dirname(scratch), exist_ok=True)
        with open(scratch, 'wb') as f:
            f.write(b'written by the next session')
        rc, hl, rh, _ = capture(exe, xbe, work, 'h', ['--load-state', a0_m] + wn + ['--save-state-at', str(N_MS), h_n],
                                env_b, times, hdd_in=hdd_a0)
        after = open(boot4, 'rb').read() if os.path.isfile(boot4) else None
        if not os.path.isfile(h_n):
            print('\n'.join(hl[-30:]))
            print('FAIL: H (after a session that formatted the utility drive) did not load or save')
            rh = False
        elif open(a_n, 'rb').read() != open(h_n, 'rb').read():
            print('FAIL: H\'s state at N differs from A\'s')
            rh = False
        elif after != before or os.path.exists(scratch):
            print('FAIL: H: the utility drive\'s boot sector or files were not put back')
            rh = False
    print('A: ' + ra)
    print('B: ' + rb)
    print('C: ' + rc_)
    ok = True
    with open(a_m, 'rb') as f1, open(a0_m, 'rb') as f2:
        if f1.read() != f2.read():
            print('FAIL: A0\'s state at M differs from A\'s')
            ok = False
    with open(a_n, 'rb') as f1, open(b_n, 'rb') as f2:
        if f1.read() != f2.read():
            print('FAIL: B\'s state at N differs from A\'s')
            ok = False
    if rh is False:
        ok = False
    if not os.path.isfile(g_n):
        print('\n'.join(lines[-30:]))
        print('FAIL: G (a new process, the saving run\'s own hard disk folder) did not load or save')
        ok = False
    else:
        with open(a_n, 'rb') as f1, open(g_n, 'rb') as f2:
            if f1.read() != f2.read():
                print('FAIL: G\'s state at N differs from A\'s')
                ok = False
    same = subprocess.run([tss, '--same-state', a_n, d_n], stdout=subprocess.PIPE, text=True)
    if same.returncode != 0:
        print(same.stdout.strip())
        print('FAIL: D\'s state at N (no save at M) differs from A\'s')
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
        print(f'capture: save at {M_MS} ms, load in a new process (on a copy of the hard disk, and on the saving run\'s '
              f'own folder{", and after a session that formatted the utility drive" if rh is not None else ""}), '
              f'save at {N_MS} ms: byte-identical; '
              f'ends as a straight run ({field(ra, "steps")} steps, md5 {md5[0]})')
    return 0 if ok else 1


def check_rolling(exe, tss, xbe, work, times=TEST_TIMES):
    """--snapshot-every: G takes a snapshot every 100 ms and keeps the newest
    3 (the others deleted), and saves at 550 ms.  Its snapshot at the first
    step past 400 ms is A's state at 400 ms (a snapshot leaves the run as it
    was); H loads G's middle snapshot in a new process and saves at 550 ms:
    byte-identical to G's, and both end alike.  Returns G's middle snapshot
    and its state at 550 ms for check_gdb_monitor."""
    env = dict(os.environ, XERMU_BOOT_TIME='1700000000', XERMU_AUDIO='0')
    gdir, g_550, h_550 = (os.path.join(work, n) for n in ('g_snaps', 'g_550.xsav', 'h_550.xsav'))
    rc, lines, rg, _ = capture(exe, xbe, work, 'g', ['--snapshot-every', '0.1', '--snapshot-keep', '3', '--snapshot-dir', gdir,
                                                     '--save-state-at', '550', g_550], env, times)
    wrote = [l for l in lines if '] step' in l and 'snapshot wrote' in l]
    print('\n'.join(l for l in lines if 'snapshot' in l))
    kept = sorted(f for f in os.listdir(gdir) if re.fullmatch(r'guest_\d{10}\.xsav', f)) if os.path.isdir(gdir) else []
    written = [re.search(r'(guest_\d{10}\.xsav)', l).group(1) for l in wrote]
    removed = sum(len(re.findall(r'guest_\d{10}\.xsav', l.split('; removed', 1)[1])) for l in wrote if '; removed' in l)
    ok = True
    if rc != 0 or len(written) < 5 or not os.path.isfile(g_550):
        print('\n'.join(lines[-30:]))
        print(f'FAIL: G: {len(written)} snapshots written (5 or more expected), state at 550 ms: {os.path.isfile(g_550)}')
        return 1, None, None
    if kept != sorted(written)[-3:] or removed != len(written) - 3:
        print(f'FAIL: G kept {kept}, wrote {written}, removed {removed}: the newest 3 should stay')
        ok = False
    ms = [int(f[6:16]) for f in kept]
    at_400 = next((f for f, m in zip(kept, ms) if 400 <= m < 500), None)
    if at_400:
        same = subprocess.run([tss, '--same-state', os.path.join(work, 'a_n.xsav'), os.path.join(gdir, at_400)],
                              stdout=subprocess.PIPE, text=True)
        if same.returncode != 0:
            print(same.stdout.strip())
            print(f'FAIL: G\'s snapshot {at_400} differs from A\'s state at 400 ms')
            ok = False
    else:
        print(f'FAIL: no kept snapshot between 400 and 500 ms: {kept}')
        ok = False
    middle = os.path.join(gdir, kept[1])
    env_h = dict(env)
    env_h.pop('XERMU_BOOT_TIME')
    rc, lines, rh, _ = capture(exe, xbe, work, 'h', ['--load-state', middle, '--save-state-at', '550', h_550], env_h, times,
                               hdd_from=os.path.join(work, 'hdd_g'))
    with open(g_550, 'rb') as f1, open(h_550, 'rb') if os.path.isfile(h_550) else open(os.devnull, 'rb') as f2:
        if f1.read() != f2.read():
            print('\n'.join(lines[-20:]))
            print(f'FAIL: H (loaded {kept[1]}) saved at 550 ms differently from G')
            ok = False
    for name in ('guest', 'eip', 'end'):
        if field(rg, name) != field(rh, name):
            print(f'FAIL: {name} differs: G {field(rg, name)}, H {field(rh, name)}')
            ok = False
    if ok:
        print(f'rolling: {len(written)} snapshots, the newest 3 kept ({", ".join(kept)}); the one at {at_400} is A\'s '
              f'state at 400 ms; {kept[1]} loaded in a new process saves at 550 ms byte-identical')
    return (0 if ok else 1), middle, g_550


def check_gdb_monitor(exe, xbe, work, middle, g_550, times=TEST_TIMES):
    """--gdb: `monitor save-state` at attach (with a breakpoint set that is
    never hit: the save lifts it), `monitor snapshots`, then `monitor
    load-state` of G's middle snapshot in the running process; after a
    detach the run saves at 550 ms: byte-identical to G's (the in-place
    load is exact).  Paths outside the snapshot folder are refused."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from gdb_stub_check import Rsp
    mdir = os.path.join(work, 'm_snaps')
    os.makedirs(mdir, exist_ok=True)
    shutil.copy(middle, os.path.join(mdir, 'mid.xsav'))
    m_550 = os.path.join(work, 'm_550.xsav')
    out = os.path.join(work, 'm')
    os.makedirs(out, exist_ok=True)
    hdd = os.path.join(work, 'hdd_m')
    shutil.rmtree(hdd, ignore_errors=True)
    shutil.copytree(os.path.join(work, 'hdd_g'), hdd, copy_function=shutil.copy)
    env = dict(os.environ, XERMU_BOOT_TIME='1700000000', XERMU_AUDIO='0', XERMU_HDD_DIR=hdd)
    cmd = [exe, '--out', out, '--guest-seconds', str(times[2]), '--gdb', '0', '--snapshot-dir', mdir,
           '--save-state-at', '550', m_550, xbe]
    p = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
    lines = []
    ok = True

    def hexs(s):
        return s.encode().hex()

    def monitor(r, text):
        reply = r.ask('qRcmd,' + hexs(text))
        return '' if reply == 'OK' else bytes.fromhex(reply).decode(errors='replace')

    def run_to_stop(r):   # c, then the console output up to the stop
        r.s.sendall(b'$c#63')
        said = ''
        while True:
            pk = r.reply()
            if pk.startswith('O') and pk != 'OK':
                said += bytes.fromhex(pk[1:]).decode(errors='replace')
            else:
                return pk, said

    try:
        port = None
        for line in p.stdout:
            lines.append(line.rstrip())
            m = re.search(r'gdb: listening on 127\.0\.0\.1:(\d+)', line)
            if m:
                port = int(m.group(1))
                break
        if port is None:
            print('\n'.join(lines[-20:]))
            print('FAIL: the capture did not listen')
            return 1
        r = Rsp(port)
        r.ask('qSupported:swbreak+')
        ok &= r.ask('?').startswith('T')
        ok &= r.ask('Z0,10,1') == 'OK'   # never reached: a hook the saves lift
        said = monitor(r, 'save-state first.xsav')
        ok &= 'queued' in said
        stop, said = run_to_stop(r)
        print(' ', said.strip(), '|', stop)
        first = os.path.join(mdir, 'first.xsav')
        ok &= stop.startswith('T05') and 'save-state: saved' in said and os.path.isfile(first)
        if os.path.isfile(first):
            with open(first, 'rb') as f:
                ok &= f.read(8) == b'XERMUSAV'
        listing = monitor(r, 'snapshots')
        ok &= 'snapshot folder' in listing
        for bad in ('load-state ../x.xsav', 'save-state ' + os.path.join(work, 'x.xsav'), 'save-state x.txt'):
            said = monitor(r, bad)
            print('  refused:', said.strip())
            ok &= 'queued' not in said
        said = monitor(r, 'load-state mid.xsav')
        ok &= 'queued' in said
        stop, said = run_to_stop(r)
        print(' ', said.strip(), '|', stop)
        ok &= stop.startswith('T05') and 'load-state: loaded' in said
        ok &= r.ask('z0,10,1') == 'OK'
        ok &= r.ask('D') == 'OK'
        rest, _ = p.communicate(timeout=600)
        lines += rest.splitlines()
    except Exception as e:   # noqa: BLE001 (any failure: report it with the log)
        print(f'FAIL: gdb session: {e!r}')
        ok = False
    finally:
        if p.poll() is None:
            p.kill()
            p.wait()
    result = next((l for l in reversed(lines) if '[capture] RESULT' in l), '')
    print('M: ' + result)
    with open(g_550, 'rb') as f1, open(m_550, 'rb') if os.path.isfile(m_550) else open(os.devnull, 'rb') as f2:
        if f1.read() != f2.read():
            print('\n'.join(l for l in lines if 'state' in l)[-3000:])
            print('FAIL: M (monitor load-state of G\'s middle snapshot) saved at 550 ms differently from G')
            ok = False
    if field(result, 'end') != 'guest-seconds':
        print('\n'.join(lines[-20:]))
        print('FAIL: M did not run to its end')
        ok = False
    if ok:
        print('gdb monitor: save-state at attach (a breakpoint set), snapshots, load-state in the running process: '
              'its save at 550 ms is G\'s; paths outside the folder refused')
    return 0 if ok else 1


def check_queued_commits(exe, tss, xbe, work, times):
    """--save-state-barrier: E's save at M lands where the GPU's lag model has
    runs pending and commits them early, so their commit events (NVLG) are
    queued in the state; E saves again at N.  F loads E's state at M and
    saves at N: byte-identical, and both end alike."""
    M_MS, N_MS = times[0], times[1]
    env = dict(os.environ, XERMU_BOOT_TIME='1700000000', XERMU_AUDIO='0')
    e_m, e_n, f_n = (os.path.join(work, n) for n in ('e_m.xsav', 'e_n.xsav', 'f_n.xsav'))
    rc, lines, re_, _ = capture(exe, xbe, work, 'e', ['--save-state-barrier', '--save-state-at', str(M_MS), e_m,
                                                       '--save-state-at', str(N_MS), e_n], env, times)
    print('\n'.join(l for l in lines if 'state saved to' in l or 'state not saved' in l))
    if not os.path.isfile(e_m) and not any('state not saved' in l for l in lines):
        print(f'queued commits: no step from {M_MS} ms on had GPU runs pending: skipped')
        return 0
    if not (os.path.isfile(e_m) and os.path.isfile(e_n)):
        print('E: the states were not saved')
        return 1
    m_at = re.search(r'state saved to .*e_m\.xsav at guest ([0-9.]+) s', '\n'.join(lines))
    if m_at and float(m_at.group(1)) * 1000 >= N_MS:
        print(f'queued commits: the first step from {M_MS} ms on with GPU runs pending came after {N_MS} ms: skipped')
        return 0
    # E0: E to its save at M, for F's hard disk (as A0 for B).
    capture(exe, xbe, work, 'e0', ['--save-state-barrier', '--save-state-at', str(M_MS), os.path.join(work, 'e0_m.xsav'),
                                   '--end-after-saves'], env, times)
    ev = subprocess.run([tss, '--events', e_m], stdout=subprocess.PIPE, text=True).stdout.strip()
    print(ev)
    env_f = dict(env)
    env_f.pop('XERMU_BOOT_TIME')
    rc, lines, rf, _ = capture(exe, xbe, work, 'f', ['--load-state', e_m, '--save-state-at',
                                                      str(N_MS), f_n], env_f, times, hdd_from=os.path.join(work, 'hdd_e0'))
    print('E: ' + re_)
    print('F: ' + rf)
    ok = 'NVLG' in ev
    if not ok:
        print('FAIL: no lag model commit event (NVLG) queued in the state at M')
    with open(e_n, 'rb') as f1, open(f_n, 'rb') if os.path.isfile(f_n) else open(os.devnull, 'rb') as f2:
        if f1.read() != f2.read():
            print('FAIL: F\'s state at N differs from E\'s')
            ok = False
    for name in ('guest', 'eip', 'end'):
        if field(re_, name) != field(rf, name):
            print(f'FAIL: {name} differs: E {field(re_, name)}, F {field(rf, name)}')
            ok = False
    if ok:
        print('queued commits: a state with NVLG events queued loads; the runs save alike at N and end alike')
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
    # The default ports (a controller in port 1: USB0 holds it in the state).
    with open(os.path.join(work, 'xermu.ini'), 'w') as f:
        f.write('[input]\n')
    data = os.path.join(work, 'data')
    env = dict(os.environ, SDL_VIDEODRIVER='dummy', XERMU_HDD_DIR=os.path.join(work, 'hdd_ui'), XERMU_AUDIO='0',
               XDG_DATA_HOME=data, LOCALAPPDATA=data, APPDATA=data)
    cmd = [exe, '--config', os.path.join(work, 'xermu.ini'), '--log-level', 'info', '--log-console', '--windowed',
           '--ui-script', script, xbe]
    r = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace',
                       timeout=600)
    out = r.stdout.splitlines()
    # Xermu closed and opened again: the title boots and runs, then slot 1
    # loads (a restart into the state) onto the hard disk folder as the
    # first process left it.
    if r.returncode == 0:
        script2 = os.path.join(work, 'ui2.txt')
        with open(script2, 'w') as f:
            f.write('\n'.join(['expect state running within 90', 'wait 2', 'key F4',
                               'expect notice Loaded slot 1 within 90', 'expect state running within 90', 'wait 1',
                               'quit']) + '\n')
        r = subprocess.run(cmd[:-2] + [script2, xbe], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           text=True, errors='replace', timeout=600)
        out += r.stdout.splitlines()
    # Then the utility drive formatted by the session in between (as
    # Turok's XMountUtilityDrive at every boot: a new boot sector with a
    # clock-derived volume ID, new scratch files; written host-side, as the
    # test XBE formats nothing): slot 1 still loads in a third process.
    if r.returncode == 0:
        hdd = os.path.join(work, 'hdd_ui')
        with open(os.path.join(hdd, 'Partition4.fatx'), 'wb') as f:
            f.write(b'FATX' + os.urandom(4) + (32).to_bytes(4, 'little') + bytes(500))
        os.makedirs(os.path.join(hdd, 'Partition4'), exist_ok=True)
        with open(os.path.join(hdd, 'Partition4', 'scratch.bin'), 'wb') as f:
            f.write(b'written by the session in between')
        r = subprocess.run(cmd[:-2] + [script2, xbe], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           text=True, errors='replace', timeout=600)
        out += r.stdout.splitlines()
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
    print('frontend: saved to slot 1, loaded it (a restart into the state), an empty slot named; '
          'loaded slot 1 in a new process, and again after the utility drive was formatted in between')
    return 0


def control_request(name, line, timeout=150):
    """One command on xermu's control pipe (frontend/control_pipe.hpp); its answer."""
    if os.name == 'nt':
        deadline = time.time() + 30
        while True:
            try:
                f = open('\\\\.\\pipe\\' + name, 'r+b', buffering=0)
                break
            except OSError:
                if time.time() > deadline:
                    raise
                time.sleep(0.2)
        with f:
            f.write((line + '\n').encode())
            answer = b''
            while not re.search(rb'(^|\n)(ok|error)[^\n]*\n$', answer):
                chunk = f.read(4096)
                if not chunk:
                    break
                answer += chunk
        return answer.decode(errors='replace')
    import socket
    base = (os.environ.get('XDG_RUNTIME_DIR') or os.environ.get('TMPDIR') or '/tmp').rstrip('/') or '/'
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    deadline = time.time() + 30
    while True:
        try:
            s.connect(os.path.join(base, name + '.sock'))
            break
        except OSError:
            if time.time() > deadline:
                raise
            time.sleep(0.2)
    with s:
        s.sendall((line + '\n').encode())
        answer = b''
        while not re.search(rb'(^|\n)(ok|error)[^\n]*\n$', answer):
            chunk = s.recv(4096)
            if not chunk:
                break
            answer += chunk
    return answer.decode(errors='replace')


def check_frontend_snapshots(exe, xbe, work):
    """xermu --snapshot-every 1 --snapshot-keep 2 --snapshot-dir DIR
    --control-pipe NAME: the rolling snapshots (2 kept), the control pipe's
    list, save and load (the title starts again into the state) and its
    refusals, then the State menu's newest snapshot."""
    import threading
    snaps = os.path.join(work, 'fe_snaps')
    name = 'xermu-save-state-test-%d' % os.getpid()
    lines = ['expect state running within 90', 'expect notice Loaded ctl.xsav within 240', 'expect state running within 90',
             'wait 4', 'click bar:Snapshot 1', 'expect notice Loaded guest_ within 90', 'expect state running within 90',
             'wait 1', 'quit']
    script = os.path.join(work, 'ui_snap.txt')
    with open(script, 'w') as f:
        f.write('\n'.join(lines) + '\n')
    with open(os.path.join(work, 'xermu_snap.ini'), 'w') as f:
        f.write('[input]\n')
    data = os.path.join(work, 'data')
    env = dict(os.environ, SDL_VIDEODRIVER='dummy', XERMU_HDD_DIR=os.path.join(work, 'hdd_ui2'), XERMU_AUDIO='0',
               XDG_DATA_HOME=data, LOCALAPPDATA=data, APPDATA=data)
    cmd = [exe, '--config', os.path.join(work, 'xermu_snap.ini'), '--log-level', 'info', '--log-console', '--windowed',
           '--snapshot-every', '1', '--snapshot-keep', '2', '--snapshot-dir', snaps, '--control-pipe', name,
           '--ui-script', script, xbe]
    p = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
    out = []
    reader = threading.Thread(target=lambda: out.extend(l.rstrip() for l in p.stdout), daemon=True)
    reader.start()
    ok = True
    ctl = os.path.join(snaps, 'ctl.xsav')
    try:
        listing = ''
        for _ in range(120):   # two rolling snapshots first
            listing = control_request(name, 'list')
            if listing.count('\nsnapshot ') >= 2:
                break
            time.sleep(1)
        print('  list:', listing.strip().splitlines()[-1])
        ok &= listing.count('\nsnapshot ') >= 2 and listing.splitlines()[-1].startswith('ok')
        for bad in ('load ../x.xsav', 'save ' + os.path.join(work, 'x.xsav'), 'load nothing.txt', 'frobnicate'):
            a = control_request(name, bad)
            print('  refused:', a.strip())
            ok &= a.startswith('error')
        a = control_request(name, 'save ' + ctl)
        print('  save:', a.strip())
        ok &= a.startswith('ok saved') and os.path.isfile(ctl)
        a = control_request(name, 'load ' + ctl)
        print('  load:', a.strip())
        ok &= a.startswith('ok loaded')
        p.wait(timeout=600)
    except Exception as e:   # noqa: BLE001 (any failure: report it with the log)
        print(f'FAIL: control pipe: {e!r}')
        ok = False
    finally:
        if p.poll() is None:
            p.kill()
            p.wait()
    reader.join(timeout=10)
    for l in out:
        if '[ui-script]' in l or 'napshot' in l or 'control' in l:
            print(l)
    kept = [f for f in os.listdir(snaps) if re.fullmatch(r'guest_\d{10}\.xsav', f)] if os.path.isdir(snaps) else []
    with open(xbe, 'rb') as f:
        title = 'xbe-' + hashlib.sha1(f.read()).hexdigest()[:16]
    for b in (data, os.environ.get('APPDATA', ''), os.path.expanduser('~/Library/Application Support'),
              os.path.expanduser('~/.local/share')):   # the title's own states folder (the test XBE's only)
        for sub in (('Xermu', 'Xermu'), ('Xermu',)):
            if b:
                shutil.rmtree(os.path.join(b, *sub, 'states', title), ignore_errors=True)
    if p.returncode != 0:
        print('\n'.join(out[-40:]))
        print(f'frontend snapshots: xermu exited with {p.returncode}')
        ok = False
    if len(kept) != 2:
        print(f'FAIL: {len(kept)} rolling snapshots kept (2 expected): {kept}')
        ok = False
    if ok:
        print('frontend: rolling snapshots (2 kept), control pipe list / save / load and refusals, the menu\'s newest snapshot')
    return 0 if ok else 1


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--test-save-state', required=True)
    p.add_argument('--capture', required=True)
    p.add_argument('--xermu')
    p.add_argument('--work', required=True)
    p.add_argument('--title')
    p.add_argument('--cross-parser', action='store_true')
    p.add_argument('--times', help='M,N,END for --title: save at M and N ms, end at END s')
    p.add_argument('--m-when', help='the save at M waits for: reads, usb or voice')
    p.add_argument('--n-when', help='the save at N waits for: reads, usb or voice')
    p.add_argument('--no-queued', action='store_true', help='--title: skip the queued-commits check')
    a = p.parse_args()
    global TITLE_TIMES
    if a.times:
        m, n, end = a.times.split(',')
        TITLE_TIMES = (int(m), int(n), float(end), TITLE_TIMES[3])
    shutil.rmtree(a.work, ignore_errors=True)
    os.makedirs(os.path.join(a.work, 'title'))
    if a.title:
        title = os.path.abspath(a.title)
        r = check_capture(a.capture, a.test_save_state, title, a.work, TITLE_TIMES, a.cross_parser, (a.m_when, a.n_when))
        if r == 0 and not a.cross_parser and not a.no_queued:
            r = check_queued_commits(a.capture, a.test_save_state, title, a.work, TITLE_TIMES)
        return r
    xbe = os.path.join(a.work, 'title', 'default.xbe')
    subprocess.run([a.test_save_state, '--write-xbe', xbe], check=True)
    r = check_capture(a.capture, a.test_save_state, xbe, a.work, cross_parser=a.cross_parser)
    if r == 0 and not a.cross_parser:
        r, middle, g_550 = check_rolling(a.capture, a.test_save_state, xbe, a.work)
        if r == 0:
            r = check_gdb_monitor(a.capture, xbe, a.work, middle, g_550)
    if r == 0 and a.xermu:
        r = check_frontend(a.xermu, xbe, a.work)
    if r == 0 and a.xermu and not a.cross_parser:
        r = check_frontend_snapshots(a.xermu, xbe, a.work)
    title = os.environ.get('XERMU_SAVE_STATE_TITLE')
    if r == 0 and title:
        if not os.path.isfile(title):
            print(f'XERMU_SAVE_STATE_TITLE={title}: no such file')
            return 1
        work = os.path.join(a.work, 'title_check')   # (its own runs' folders)
        os.makedirs(work)
        r = check_capture(a.capture, a.test_save_state, os.path.abspath(title), work, TITLE_TIMES)
        if r == 0:
            r = check_queued_commits(a.capture, a.test_save_state, os.path.abspath(title), work, TITLE_TIMES)
    if r == 0:
        shutil.rmtree(a.work, ignore_errors=True)
    return r


if __name__ == '__main__':
    sys.exit(main())
