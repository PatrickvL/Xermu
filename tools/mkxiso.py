#!/usr/bin/env python3
"""Build a minimal XDVDFS image (XISO) from a flat list of files.

Used to test oxkrnl's DVD path, e.g. boot an XBE from a disc image:
  tools/mkxiso.py cd.iso default.xbe=path/to/default.xbe
  build/test_xkernel_boot --dvd cd.iso

usage: mkxiso.py out.iso name=path [name=path ...]
All files go in the root directory, as a balanced binary tree sorted by
upper-cased name.  Sectors: volume descriptor at 32, root directory at 33,
file data from 34 on.
"""
import struct, sys

SECTOR = 2048

def main():
    out = sys.argv[1]
    files = []
    for arg in sys.argv[2:]:
        name, path = arg.split('=', 1)
        with open(path, 'rb') as f:
            files.append((name, f.read()))
    files.sort(key=lambda t: t[0].upper())

    # Root directory entries laid out in sorted order; tree = balanced BST by index.
    def entry_size(name):
        return (14 + len(name) + 3) & ~3
    offsets, off = [], 0
    for name, _ in files:
        if (off % SECTOR) + entry_size(name) > SECTOR:
            off = (off // SECTOR + 1) * SECTOR
        offsets.append(off)
        off += entry_size(name)
    root_size = ((off + SECTOR - 1) // SECTOR) * SECTOR
    root_sectors = root_size // SECTOR

    # Tree: pick the middle of each range as the node; the root must sit at offset 0,
    # so reorder: the entry at offset 0 must be the tree root.  Simplest: emit entries
    # in BFS order of the balanced tree instead of sorted order.
    order = []
    def build(lo, hi, depth, acc):
        if lo > hi:
            return
        mid = (lo + hi) // 2
        acc.append((depth, mid))
        build(lo, mid - 1, depth + 1, acc)
        build(mid + 1, hi, depth + 1, acc)
    acc = []
    build(0, len(files) - 1, 0, acc)
    acc.sort(key=lambda t: t[0])
    order = [i for _, i in acc]   # BFS-ish: root first
    offsets, off = {}, 0
    for i in order:
        name = files[i][0]
        if (off % SECTOR) + entry_size(name) > SECTOR:
            off = (off // SECTOR + 1) * SECTOR
        offsets[i] = off
        off += entry_size(name)
    root_size = ((off + SECTOR - 1) // SECTOR) * SECTOR
    root_sectors = root_size // SECTOR

    data_sector = 33 + root_sectors
    sectors = {}
    for i, (name, data) in enumerate(files):
        sectors[i] = data_sector
        data_sector += (len(data) + SECTOR - 1) // SECTOR or 1
    total = data_sector

    img = bytearray(total * SECTOR)
    magic = b'MICROSOFT*XBOX*MEDIA'
    vd = 32 * SECTOR
    img[vd:vd + 20] = magic
    struct.pack_into('<IIQ', img, vd + 20, 33, root_size, 0x01C0FFEE2A3B4C5D)
    img[vd + 0x7EC:vd + 0x7EC + 20] = magic

    root = 33 * SECTOR
    img[root:root + root_size] = b'\xff' * root_size
    def child(lo, hi):
        if lo > hi:
            return 0
        return offsets[(lo + hi) // 2] // 4
    def emit(lo, hi):
        if lo > hi:
            return
        mid = (lo + hi) // 2
        name, data = files[mid]
        o = root + offsets[mid]
        nb = name.encode()
        struct.pack_into('<HHIIBB', img, o, child(lo, mid - 1), child(mid + 1, hi), sectors[mid], len(data), 0x20, len(nb))
        img[o + 14:o + 14 + len(nb)] = nb
        emit(lo, mid - 1)
        emit(mid + 1, hi)
    emit(0, len(files) - 1)
    for i, (name, data) in enumerate(files):
        s = sectors[i] * SECTOR
        img[s:s + len(data)] = data
    with open(out, 'wb') as f:
        f.write(img)
    print(f'{out}: {total} sectors, {len(files)} files')

main()
