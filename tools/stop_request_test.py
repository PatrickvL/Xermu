#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""SIGTERM during hard disk writes: the writer (test_stop_request write) must
end cleanly (exit 0, "wrote N") and leave a consistent qcow2 image with a
consistent FATX volume: test_stop_request check reopens it for writing and
verifies the N files; `qemu-img check` must report no errors when it is
installed.  POSIX only (exit 77 elsewhere).
usage: stop_request_test.py <test_stop_request>
"""
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time


def main():
    if os.name != 'posix':
        return 77
    exe = sys.argv[1]
    with tempfile.TemporaryDirectory() as d:
        img = os.path.join(d, 'disk.qcow2')
        p = subprocess.Popen([exe, 'write', img], stdout=subprocess.PIPE, text=True)
        if p.stdout.readline().strip() != 'ready':
            print('FAIL: the writer did not start')
            p.kill()
            return 1
        time.sleep(0.2)   # well into the writes
        p.send_signal(signal.SIGTERM)
        out, _ = p.communicate(timeout=60)
        if p.returncode != 0 or 'wrote ' not in out:
            print(f'FAIL: writer exit {p.returncode}, output {out!r}')
            return 1
        if 'full' in out:
            print('NOTE: the volume filled before the stop (the stop came after the writes)')
        n = out.split('wrote ')[1].split()[0]
        r = subprocess.run([exe, 'check', img, n], capture_output=True, text=True)
        print((r.stdout + r.stderr).strip())
        if r.returncode != 0:
            print('FAIL: the image or its FATX volume is inconsistent')
            return 1
        if shutil.which('qemu-img'):
            q = subprocess.run(['qemu-img', 'check', img], capture_output=True, text=True)
            print(q.stdout.strip())
            if q.returncode != 0:
                print(f'FAIL: qemu-img check exit {q.returncode}')
                return 1
        print(f'PASS: stopped after {n} files, image consistent')
    return 0


if __name__ == '__main__':
    sys.exit(main())
