#!/usr/bin/env python3
"""Run a compiled XDK sample under the HLE kernel for a number of scheduler
steps and check that device (guest) time advanced at least so far (the
ctests hle_time_<sample>).

usage: hle_guest_time_test.py <test_runner> <sample dir> <steps> <min guest seconds>

A step that ends at once with no device time passing (a GPU that is
released by an ISR and traps again a tick later, with no time charged for
its work) once let ZSprite render without its clock moving.
"""
import os, re, subprocess, sys, tempfile

def main():
    runner, sample, steps, min_s = sys.argv[1], sys.argv[2], sys.argv[3], float(sys.argv[4])
    name = os.path.basename(os.path.normpath(sample))
    xbe = os.path.join(sample, name + '.xbe')
    if not os.path.isfile(xbe):
        print(f'no {xbe}')
        return 77   # skipped
    with tempfile.TemporaryDirectory() as hdd:
        env = dict(os.environ, XERMU_HDD_DIR=hdd, XERMU_BOOT_TIME='0')
        out = subprocess.run([runner, '--time', '--run-steps', steps, xbe], env=env,
                             capture_output=True, text=True).stdout
    m = re.search(r'guest ([0-9.]+) s', out)
    if not m:
        print(out)
        print('no guest time in the output')
        return 1
    guest = float(m.group(1))
    print(f'{name}: {steps} steps, guest {guest:.3f} s (at least {min_s} s expected)')
    return 0 if guest >= min_s else 1

sys.exit(main())
