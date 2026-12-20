#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the Xbox kernel test suite (github.com/Cxbx-Reloaded/xbox_kernel_test_suite)
under the open kernel and count its results.

usage: xkernel_suite_test.py <test_xkernel_boot> <suite default.xbe> <min passed> [--key-bios <bios.bin>] [args...]

The suite writes its log to D:\\kernel_tests.log (D: is the XBE's directory)
and stops at once if it cannot, so the XBE is booted as if it were on the
hard disk's data partition (XERMU_XKERNEL_LAUNCH_PATH; test_xkernel_boot
places the XBE there).  A config.txt next to it (XERMU_XKERNEL_HDD_FILES)
turns off the suite's video output, its per-check OK lines and its timings,
which would otherwise take most of the run.  Its results are read from its
debug output.  Fails unless the suite reaches its end and at
least <min passed> tests pass.  Exit 77 (skipped) without the XBE.

Two tests need the retail XBE public key, which only the user's own BIOS
provides (--key-bios, else XERMU_KEY_BIOS; the boot finds the key in it):
with it the kernel must have taken the key and both must pass, on top of
<min passed>.  Without it the run uses Xermu's test stub key
(XERMU_STUB_PUBKEY=1, not a console key; XERMU_STUB_PUBKEY=0 in the
environment turns it off): XePublicKeyData then counts like any test, and
XcVerifyPKCS1Signature, whose first check verifies a signature made with
the retail key, is reported as skipped (needs user data) when that check is
its only error.  With neither key both failures are reported as skipped
and <min passed> is one lower.
"""
import os
import re
import subprocess
import sys
import tempfile

# Tests that need the retail public key (from the user's BIOS).
NEEDS_KEY = {'XcVerifyPKCS1Signature', 'XePublicKeyData'}
# The one check the test stub key cannot pass: a retail-key signature.
RETAIL_SIGNATURE_ERROR = 'Expected XcVerifyPKCS1Signature return = 0x1, Got = 0x0'


def needs_user_key(out, name, have_key, stub):
    """Whether a failed test failed only for want of the retail key."""
    if name not in NEEDS_KEY or have_key:
        return False
    if not stub:
        return True
    if name != 'XcVerifyPKCS1Signature':
        return False
    m = re.search(r'XcVerifyPKCS1Signature: Tests Starting(.*?)XcVerifyPKCS1Signature: One or more', out, re.S)
    return bool(m) and m.group(1).count('ERROR(') == 1 and RETAIL_SIGNATURE_ERROR in m.group(1)


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 2
    test, xbe, min_passed = sys.argv[1], sys.argv[2], int(sys.argv[3])
    extra = sys.argv[4:]
    key_bios = os.environ.get('XERMU_KEY_BIOS', '')
    if len(extra) >= 2 and extra[0] == '--key-bios':
        key_bios, extra = extra[1], extra[2:]
    if not os.path.isfile(xbe):
        print(f"no kernel test suite XBE at {xbe}")
        return 77
    with tempfile.TemporaryDirectory() as tmp:
        config = os.path.join(tmp, 'config.txt')
        with open(config, 'w', newline='') as f:
            f.write('disable-video=1\r\ndisable-verbose=1\r\ndisable-timing=1\r\n')
            if os.environ.get('XERMU_SUITE_TESTS'):   # only these tests (the suite's tests= list)
                f.write('tests=' + os.environ['XERMU_SUITE_TESTS'] + '\r\n')
        env = dict(os.environ, XERMU_XKERNEL_LAUNCH_PATH='\\Device\\Harddisk0\\Partition1\\default.xbe',
                   XERMU_XKERNEL_HDD_FILES='config.txt=' + config)
        env.pop('XERMU_KEY_BIOS', None)
        if key_bios:
            env['XERMU_KEY_BIOS'] = key_bios
        else:
            env.setdefault('XERMU_STUB_PUBKEY', '1')
        # XERMU_SUITE_ARGS: more arguments (e.g. --board 1.0)
        run = subprocess.run([test, '--xbe', xbe, '--steps', '20000000000'] + extra
                             + os.environ.get('XERMU_SUITE_ARGS', '').split(),
                             env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if run.returncode == 77:
        return 77
    out = run.stdout.decode('latin-1')
    if os.environ.get('XERMU_SUITE_LOG'):   # the whole output, for comparing runs
        with open(os.environ['XERMU_SUITE_LOG'], 'w') as f:
            f.write(out)
    passed = re.findall(r'(\d{3}) - (\w+): All tests PASSED', out)
    failed = re.findall(r'(\d{3}) - (\w+): One or more tests FAILED', out)
    finished = 'End of Tests' in out
    # The kernel says where its key came from only as "the loader": without
    # a BIOS key, that is the stub key (load_kernel_public_key).
    loader_key = 'XePublicKeyData from the loader' in out
    have_key = loader_key and bool(key_bios)
    stub = loader_key and not key_bios
    if not have_key and not stub:
        min_passed -= 1   # <min passed> counts XePublicKeyData, which passes with the stub key
    ok = finished and len(passed) >= min_passed
    counted = []
    for num, name in failed:
        if needs_user_key(out, name, have_key, stub):
            print(f"SKIPPED {num} {name} (needs user data: the retail public key from the user's BIOS)")
        else:
            counted.append((num, name))
            print(f"FAILED {num} {name}")
    if key_bios:
        print(f"public key from {key_bios}: {'taken by the kernel' if have_key else 'NOT found'}")
        passed_names = {name for _, name in passed}
        ok = ok and have_key and NEEDS_KEY <= passed_names and len(passed) >= min_passed + len(NEEDS_KEY)
    print(f"{len(passed)} passed, {len(counted)} failed, {len(failed) - len(counted)} skipped (needs user data), "
          f"end of tests {'reached' if finished else 'NOT reached'}")
    return 0 if ok else 1

if __name__ == '__main__':
    sys.exit(main())
