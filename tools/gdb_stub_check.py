#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A scripted GDB remote client for Xermu's stub (src/tools/gdb_stub.hpp).

Connects, reads the target description and registers, sets a breakpoint,
continues to it, single-steps, reads memory at EIP, removes the breakpoint
and detaches.  Then, when gdb is installed and --serve is given, the same
with gdb itself against a fresh server.

usage:
  gdb_stub_check.py --serve <test_gdb_stub> [--break 0x1006]   (ctest)
  gdb_stub_check.py --port <N> [--break ADDR]                   (xermu_capture --gdb N)
Without --break against a port: run 3 s, interrupt (Ctrl-C), break where
the guest stood.
"""
import argparse
import os
import shutil
import socket
import subprocess
import sys
import time


class Rsp:
    def __init__(self, port):
        self.s = socket.create_connection(('127.0.0.1', port), timeout=60)
        self.buf = b''

    def _byte(self):
        while not self.buf:
            chunk = self.s.recv(4096)
            if not chunk:
                raise EOFError('connection closed')
            self.buf += chunk
        b, self.buf = self.buf[:1], self.buf[1:]
        return b

    def reply(self):
        while self._byte() != b'$':
            pass
        body = b''
        while (c := self._byte()) != b'#':
            body += c
        cs = self._byte() + self._byte()
        if int(cs, 16) != sum(body) & 0xFF:
            raise ValueError('bad checksum')
        self.s.sendall(b'+')
        return body.decode('latin-1')

    def ask(self, payload):
        data = payload.encode('latin-1')
        self.s.sendall(b'$' + data + b'#%02x' % (sum(data) & 0xFF))
        return self.reply()


def reg32(g, n):
    return int.from_bytes(bytes.fromhex(g[8 * n:8 * n + 8]), 'little')


def check(ok, what):
    print('  %-60s %s' % (what, 'ok' if ok else 'FAIL'))
    return ok


def session(port, brk):
    r = Rsp(port)
    ok = check('qXfer:features:read+' in r.ask('qSupported:swbreak+;xmlRegisters=i386'), 'qSupported')
    xml = ''
    while True:
        part = r.ask('qXfer:features:read:target.xml:%x,400' % len(xml))
        xml += part[1:]
        if part[:1] != 'm':
            break
    ok &= check('org.gnu.gdb.i386.core' in xml and xml.endswith('</target>'), 'target description')
    ok &= check(r.ask('?').startswith('T'), 'stopped at attach')
    g = r.ask('g')
    ok &= check(len(g) == 308 * 2, 'g: 308 bytes, EIP 0x%08x' % reg32(g, 8))
    if brk is None:   # run a while, interrupt, break where it stood
        r.s.sendall(b'$c#63')
        time.sleep(3)
        r.s.sendall(b'\x03')
        ok &= check(r.reply() == 'T02thread:1;', 'Ctrl-C: stopped (SIGINT)')
        brk = reg32(r.ask('g'), 8)
    ok &= check(r.ask('Z0,%x,1' % brk) == 'OK', 'Z0 at 0x%x' % brk)
    ok &= check(r.ask('c') == 'T05thread:1;swbreak:;', 'continue to the breakpoint')
    eip = reg32(r.ask('g'), 8)
    ok &= check(eip == brk, 'EIP 0x%08x at the breakpoint' % eip)
    ok &= check(r.ask('s') == 'T05thread:1;', 'single step')
    eip2 = int.from_bytes(bytes.fromhex(r.ask('p8')), 'little')
    ok &= check(eip2 != brk, 'EIP 0x%08x after the step' % eip2)
    mem = r.ask('m%x,10' % eip2)
    ok &= check(len(mem) == 32, 'm: 16 bytes at EIP: %s' % mem)
    ok &= check(r.ask('z0,%x,1' % brk) == 'OK', 'z0')
    ok &= check(r.ask('D') == 'OK', 'detach')
    return ok


def start_server(exe):
    p = subprocess.Popen([exe, '--serve', '0'], stdout=subprocess.PIPE, text=True)
    line = p.stdout.readline().split()
    return p, int(line[-1])


def with_gdb(exe, brk):
    gdb = shutil.which('gdb') or shutil.which('gdb-multiarch')
    if not gdb:
        print('  gdb not installed: skipped')
        return True
    if os.name == 'nt' and not os.environ.get('XERMU_GDB_CHECK'):
        # The gdb found on Windows CI runners (a MinGW build) never finished
        # this session (e3fc81c8's Windows job); not investigated yet.
        # XERMU_GDB_CHECK=1 runs it anyway.
        print('  gdb on Windows: skipped (XERMU_GDB_CHECK=1 runs it)')
        return True
    p, port = start_server(exe)
    try:
        r = subprocess.run([gdb, '-nx', '-batch', '-ex', 'set architecture i386',
                            '-ex', 'target remote 127.0.0.1:%d' % port, '-ex', 'break *0x%x' % brk,
                            '-ex', 'continue', '-ex', 'info registers eip', '-ex', 'stepi',
                            '-ex', 'info registers eip', '-ex', 'p $xmm0.uint128', '-ex', 'delete', '-ex', 'continue'],
                           capture_output=True, text=True, timeout=60)
        out = r.stdout
        p.wait(timeout=30)
    except subprocess.TimeoutExpired as e:
        print('  gdb session timed out: %s' % e)
        print(getattr(e, 'stdout', None) or '', getattr(e, 'stderr', None) or '')
        return check(False, 'gdb: session finished')
    finally:
        if p.poll() is None:
            p.kill()
            p.wait()
    ok = check('Breakpoint 1, 0x%08x' % brk in out, 'gdb: breakpoint hit')
    ok &= check('exited normally' in out, 'gdb: the guest ran to its end')
    if not ok:
        print(out, r.stderr)
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--serve')
    ap.add_argument('--port', type=int)
    ap.add_argument('--break', dest='brk', type=lambda v: int(v, 0))
    a = ap.parse_args()
    if a.serve:
        a.brk = 0x1006 if a.brk is None else a.brk
        p, port = start_server(a.serve)
        ok = session(port, a.brk)
        ok &= check(p.wait(timeout=30) == 0, 'server: the guest ran to its end')
        ok &= with_gdb(a.serve, a.brk)
    elif a.port:
        ok = session(a.port, a.brk)
    else:
        ap.error('--serve or --port')
    print('PASS' if ok else 'FAIL')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
