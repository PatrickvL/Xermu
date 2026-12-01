#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the Xbox kernel test suite (github.com/Cxbx-Reloaded/xbox_kernel_test_suite)
under the HLE kernel and count its results.

usage: hle_suite_test.py <test_runner> <suite default.xbe or ""> <min passed> [env var] [config lines...]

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
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile


def main():
    if len(sys.argv) < 4:
        print(__doc__)
        return 2
    runner, xbe, min_passed = sys.argv[1], sys.argv[2], int(sys.argv[3])
    var = sys.argv[4] if len(sys.argv) > 4 else 'XERMU_TEST_KERNEL_SUITE_XBE'
    config = sys.argv[5:]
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
                   XERMU_HDD_DIR=hdd)
        run = subprocess.run([runner, '--guest-seconds', '600', '--run-steps', '100000000', xbe],
                             env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    finally:
        shutil.rmtree(hdd, ignore_errors=True)
    out = run.stdout.decode('latin-1')
    passed = re.findall(r'(\d{3}) - (\w+): All tests PASSED', out)
    failed = re.findall(r'(\d{3}) - (\w+): One or more tests FAILED', out)
    finished = 'End of Tests' in out
    for num, name in failed:
        print(f"FAILED {num} {name}")
    print(f"{len(passed)} passed, {len(failed)} failed, end of tests {'reached' if finished else 'NOT reached'}")
    return 0 if finished and len(passed) >= min_passed else 1


if __name__ == '__main__':
    sys.exit(main())
