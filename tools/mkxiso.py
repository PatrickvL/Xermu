#!/usr/bin/env python3
"""Build a minimal XDVDFS image (XISO) from files and directories.

Used to test oxkrnl's DVD path, e.g. boot an XBE from a disc image:
  tools/mkxiso.py cd.iso default.xbe=path/to/default.xbe
  build/test_xkernel_boot --dvd cd.iso
or a title with its media:
  tools/mkxiso.py cd.iso default.xbe=Textures/Textures.xbe media=Textures/media

usage: mkxiso.py out.iso name=path [name=path ...]
A path that is a directory becomes a directory of that name with its whole
tree.  Each directory is a balanced binary tree sorted by upper-cased name,
its entries in breadth-first order (the tree's root at offset 0), none
crossing a sector.  Sectors: volume descriptor at 32, the root directory at
33, the other directories after it, then the file data.
"""
import os, struct, sys

SECTOR = 2048
ATTR_DIRECTORY, ATTR_NORMAL = 0x10, 0x20


class Node:
    def __init__(self, name, data=None, children=None):
        self.name, self.data, self.children = name, data, children
        self.sector, self.size = 0, 0          # where the data or the table is
        self.offsets = {}                      # directory: child index -> byte offset in the table


def load(name, path):
    if os.path.isdir(path):
        kids = [load(n, os.path.join(path, n)) for n in os.listdir(path)]
        return Node(name, children=kids)
    with open(path, 'rb') as f:
        return Node(name, data=f.read())


def entry_size(name):
    return (14 + len(name.encode()) + 3) & ~3


def layout_table(d):
    """Sort the children, place them in breadth-first order of a balanced tree."""
    d.children.sort(key=lambda n: n.name.upper())
    acc = []
    def build(lo, hi, depth):
        if lo > hi:
            return
        mid = (lo + hi) // 2
        acc.append((depth, mid))
        build(lo, mid - 1, depth + 1)
        build(mid + 1, hi, depth + 1)
    build(0, len(d.children) - 1, 0)
    acc.sort(key=lambda t: t[0])
    off = 0
    for _, i in acc:
        es = entry_size(d.children[i].name)
        if (off % SECTOR) + es > SECTOR:
            off = (off // SECTOR + 1) * SECTOR
        d.offsets[i] = off
        off += es
    d.size = max(1, (off + SECTOR - 1) // SECTOR) * SECTOR


def sectors_of(n):
    return (n.size + SECTOR - 1) // SECTOR


def main():
    out = sys.argv[1]
    root = Node('', children=[load(*arg.split('=', 1)) for arg in sys.argv[2:]])

    # Directories first (breadth-first from the root at 33), then the files.
    dirs, files, queue = [], [], [root]
    while queue:
        d = queue.pop(0)
        layout_table(d)
        dirs.append(d)
        for c in d.children:
            (queue if c.children is not None else files).append(c)
    next_sector = 33
    for d in dirs:
        d.sector = next_sector
        next_sector += sectors_of(d)
    for f in files:
        f.size = len(f.data)
        f.sector = next_sector
        next_sector += max(1, sectors_of(f))
    total = next_sector

    img = bytearray(total * SECTOR)
    magic = b'MICROSOFT*XBOX*MEDIA'
    vd = 32 * SECTOR
    img[vd:vd + 20] = magic
    struct.pack_into('<IIQ', img, vd + 20, root.sector, root.size, 0x01C0FFEE2A3B4C5D)
    img[vd + 0x7EC:vd + 0x7EC + 20] = magic

    for d in dirs:
        base = d.sector * SECTOR
        img[base:base + d.size] = b'\xff' * d.size
        def child(lo, hi):
            return 0 if lo > hi else d.offsets[(lo + hi) // 2] // 4
        def emit(lo, hi):
            if lo > hi:
                return
            mid = (lo + hi) // 2
            c = d.children[mid]
            nb = c.name.encode()
            attr = ATTR_DIRECTORY if c.children is not None else ATTR_NORMAL
            o = base + d.offsets[mid]
            struct.pack_into('<HHIIBB', img, o, child(lo, mid - 1), child(mid + 1, hi), c.sector, c.size, attr, len(nb))
            img[o + 14:o + 14 + len(nb)] = nb
            emit(lo, mid - 1)
            emit(mid + 1, hi)
        emit(0, len(d.children) - 1)
    for f in files:
        s = f.sector * SECTOR
        img[s:s + len(f.data)] = f.data
    with open(out, 'wb') as fp:
        fp.write(img)
    print(f'{out}: {total} sectors, {len(files)} files, {len(dirs) - 1} directories')


main()
