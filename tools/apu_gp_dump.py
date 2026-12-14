#!/usr/bin/env python3
"""Read an XERMU_APU_GP_DUMP file (the GP's DMA transfers to guest memory, per frame).

  apu_gp_dump.py <dump>                       list the streams: (buffer, scratch base, ring size, DSP address)
  apu_gp_dump.py <dump> <base> <out.raw>      one ring's words in frame order (float32, 1.0 = full scale)

A record is 8 little-endian uint32 (GP frame, buffer, DSP address, scratch base, scratch offset,
ring size, item size, word count) followed by the words as int32 (24-bit full scale = 2**23).
Buffer: 0-3 output FIFO, 0xE circular scratch, 0xF scratch.  See McpxApu::gp_dump in
src/chip/sound/mcpx_apu/mcpx_apu.hpp and doc/design/apu.md.
"""
import struct
import sys
from collections import OrderedDict


def records(path):
    with open(path, 'rb') as f:
        while True:
            head = f.read(32)
            if len(head) < 32:
                return
            frame, buf, dsp, base, off, size, item, n = struct.unpack('<8I', head)
            data = f.read(4 * n)
            yield frame, buf, dsp, base, off, size, item, data


def main():
    if len(sys.argv) == 2:
        streams = OrderedDict()
        frames = set()
        for frame, buf, dsp, base, off, size, item, data in records(sys.argv[1]):
            k = (buf, base, size, dsp)
            s = streams.setdefault(k, [0, 0, 0])
            s[0] += 1
            s[1] += len(data) // 4
            peak = max((abs(v) for v in struct.unpack('<%di' % (len(data) // 4), data)), default=0)
            s[2] = max(s[2], peak)
            frames.add(frame)
        print('%d frames' % len(frames))
        print('buf  base     ring     dsp     transfers   words   peak')
        for (buf, base, size, dsp), (t, w, p) in streams.items():
            print('%3X  %06X  %06X  %05X  %9d  %7d  %.4f' % (buf, base, size, dsp, t, w, p / 8388608.0))
        return
    want = int(sys.argv[2], 0)
    out = []
    for frame, buf, dsp, base, off, size, item, data in records(sys.argv[1]):
        if base == want:
            out.extend(v / 8388608.0 for v in struct.unpack('<%di' % (len(data) // 4), data))
    with open(sys.argv[3], 'wb') as f:
        f.write(struct.pack('<%df' % len(out), *out))
    print('%d words' % len(out))


if __name__ == '__main__':
    main()
