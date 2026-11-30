#!/usr/bin/env python3
"""Boot a compiled XDK sample from a disc image under the open kernel until
it presents frames (the ctests xkernel_<sample>).

usage: xkernel_title_test.py <test_xkernel_boot> <sample dir> <frames> [args...]

The sample directory holds <Name>.xbe and its media directories, as the
XDK's compiled samples do.  The disc gets the XBE as default.xbe and every
directory beside it (tools/mkxiso.py); test_xkernel_boot --dvd boots it
with --expect-frames <frames> and any further arguments.
"""
import os, subprocess, sys, tempfile

def main():
    test, sample, frames = sys.argv[1], sys.argv[2], sys.argv[3]
    name = os.path.basename(os.path.normpath(sample))
    xbe = os.path.join(sample, name + '.xbe')
    if not os.path.isfile(xbe):
        print(f'no {xbe}')
        return 77   # skipped
    args = ['default.xbe=' + xbe]
    for e in sorted(os.listdir(sample)):
        if os.path.isdir(os.path.join(sample, e)):
            args.append(e + '=' + os.path.join(sample, e))
    mkxiso = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'mkxiso.py')
    with tempfile.TemporaryDirectory() as tmp:
        iso = os.path.join(tmp, name + '.iso')
        subprocess.run([sys.executable, mkxiso, iso] + args, check=True)
        return subprocess.run([test, '--dvd', iso, '--expect-frames', frames] + sys.argv[4:]).returncode

sys.exit(main())
