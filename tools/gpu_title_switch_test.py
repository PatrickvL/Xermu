#!/usr/bin/env python3
"""Two titles in a row on one renderer (the ctest gpu_title_switch).

usage: gpu_title_switch_test.py <xermu_capture> <samples dir> [first [second [steps]]]

Runs the second sample (default Vertices) alone, then again after the first
(default Textures) in the same process (xermu_capture --first), as the
frontend does when another title is picked from the library.  The second
title must not see what the first left in the GPU-side state: both runs
process the same methods, draws and clears, without parse errors, and their
frames are identical.  (A first title stopped in a flip stall once left its
FLIP_STALL in CACHE1; the next title's pusher never got past it, and every
DMA_GET poll of the waiting title cost a whole GPU submission.)

The samples directory holds <Name>/<Name>.xbe, as the XDK's compiled
samples.  Uses the GPU: run it under the machine's GPU lock, if it has one.
"""
import hashlib, os, re, subprocess, sys, tempfile

def run(capture, out, steps, xbe, extra):
    env = dict(os.environ, XERMU_DEVICE_THREADS='0', XERMU_HDD_DIR=os.path.join(out, 'hdd'))
    os.makedirs(env['XERMU_HDD_DIR'])
    r = subprocess.run([capture, '--out', out, '--capture-at', str(steps), '--steps', str(steps),
                        '--time-limit', '240'] + extra + [xbe],
                       env=env, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    m = re.search(r'RESULT end=(\S+) steps=(\d+).* methods=(\d+) draws=(\d+) clears=(\d+) batches=\d+ errors=(\d+)',
                  r.stdout)
    if not m:
        print(r.stdout)
        return None
    png = os.path.join(out, 'step_%06u.png' % steps)
    digest = hashlib.sha256(open(png, 'rb').read()).hexdigest() if os.path.isfile(png) else None
    return (m.group(1),) + tuple(int(g) for g in m.groups()[1:]) + (digest,)

def main():
    capture, samples = sys.argv[1], sys.argv[2]
    first = sys.argv[3] if len(sys.argv) > 3 else 'Textures'
    second = sys.argv[4] if len(sys.argv) > 4 else 'Vertices'
    steps = int(sys.argv[5]) if len(sys.argv) > 5 else 150
    xbe = [os.path.join(samples, n, n + '.xbe') for n in (first, second)]
    for x in xbe:
        if not os.path.isfile(x):
            print(f'no {x}')
            return 77   # skipped
    with tempfile.TemporaryDirectory() as tmp:
        alone = run(capture, os.path.join(tmp, 'alone'), steps, xbe[1], [])
        after = run(capture, os.path.join(tmp, 'after'), steps, xbe[1], ['--first', xbe[0] + ':100'])
    names = ('end', 'steps', 'methods', 'draws', 'clears', 'errors', 'frame')
    for what, r in (('alone', alone), ('after ' + first, after)):
        print(f'{second} {what}:', dict(zip(names, r)) if r else 'no result')
    if not alone or not after:
        return 1
    if alone[0] == 'vulkan-failed':
        return 77   # no usable Vulkan device
    if alone[3] == 0 or alone[5] != 0 or alone[6] is None:
        print(f'{second} alone does not draw: pick another sample or more steps')
        return 1
    if alone != after:
        print(f'FAIL: {second} runs differently after {first}')
        return 1
    return 0

sys.exit(main())
