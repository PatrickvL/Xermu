#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the Xbox kernel test suite (github.com/Cxbx-Reloaded/xbox_kernel_test_suite)
under the HLE kernel and count its results.

usage: hle_suite_test.py <test_runner> <suite default.xbe or ""> <min passed> [--key-bios <bios.bin>]
                         [env var] [config lines...]

The XBE comes from the argument, else from the environment variable (default
XERMU_TEST_KERNEL_SUITE_XBE); exit 77 (skipped) without one.  Config lines
(the expanded suite's config.txt, e.g. disable-video=1) are written to
config.txt next to the XBE.  The suite writes its
log to D:\\kernel_tests.log and stops at once if it cannot, so it is
launched as if it were on the hard disk's data partition
(XERMU_XKERNEL_LAUNCH_PATH; the HLE copies the XBE there), with a hard disk
of its own that is deleted afterwards.  Its results are read from its debug
output.  Fails unless the suite reaches its end within 600 guest seconds and
at least <min passed> tests pass.

Two tests need the retail XBE public key, which only the user's own BIOS
provides (--key-bios, else XERMU_KEY_BIOS; the boot finds the key in it):
without it their failures are reported as skipped (needs user data) and
not counted; with it the HLE must have taken the key and both must pass,
on top of <min passed>.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

# Tests that need the retail public key (from the user's BIOS).
NEEDS_KEY = {'XcVerifyPKCS1Signature', 'XePublicKeyData'}


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 2
    runner, xbe, min_passed = sys.argv[1], sys.argv[2], int(sys.argv[3])
    rest = sys.argv[4:]
    key_bios = os.environ.get('XERMU_KEY_BIOS', '')
    if len(rest) >= 2 and rest[0] == '--key-bios':
        key_bios, rest = rest[1], rest[2:]
    var = rest[0] if rest else 'XERMU_TEST_KERNEL_SUITE_XBE'
    config = rest[1:]
    xbe = xbe or os.environ.get(var, '')
    if not xbe or not os.path.isfile(xbe):
        print(f"no kernel test suite XBE ({xbe or var + ' unset'})")
        return 77
    hdd = tempfile.mkdtemp(prefix='xermu_hle_suite_')
    try:
        if config:
            os.makedirs(os.path.join(hdd, 'Partition1'))
            with open(os.path.join(hdd, 'Partition1', 'config.txt'), 'w', newline='') as f:
                f.write(''.join(line + '\r\n' for line in config))
        env = dict(os.environ, XERMU_XKERNEL_LAUNCH_PATH='\\Device\\Harddisk0\\Partition1\\default.xbe',
                   XERMU_HDD_DIR=hdd, XERMU_LOG='info')
        env.pop('XERMU_KEY_BIOS', None)
        if key_bios:
            env['XERMU_KEY_BIOS'] = key_bios
        run = subprocess.run([runner, '--guest-seconds', '600', '--run-steps', '100000000', xbe],
                             env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    finally:
        shutil.rmtree(hdd, ignore_errors=True)
    out = run.stdout.decode('latin-1')
    passed = re.findall(r'(\d{3}) - (\w+): All tests PASSED', out)
    failed = re.findall(r'(\d{3}) - (\w+): One or more tests FAILED', out)
    finished = 'End of Tests' in out
    have_key = "XePublicKeyData from the user's BIOS" in out
    ok = finished and len(passed) >= min_passed
    counted = []
    for num, name in failed:
        if name in NEEDS_KEY and not have_key:
            print(f"SKIPPED {num} {name} (needs user data: the retail public key from the user's BIOS)")
        else:
            counted.append((num, name))
            print(f"FAILED {num} {name}")
    if key_bios:
        print(f"public key from {key_bios}: {'taken by the HLE' if have_key else 'NOT found'}")
        passed_names = {name for _, name in passed}
        ok = ok and have_key and NEEDS_KEY <= passed_names and len(passed) >= min_passed + len(NEEDS_KEY)
    print(f"{len(passed)} passed, {len(counted)} failed, {len(failed) - len(counted)} skipped (needs user data), "
          f"end of tests {'reached' if finished else 'NOT reached'}")
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
