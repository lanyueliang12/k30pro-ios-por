#!/usr/bin/env python3
"""Take a kernel 'shot [N]' screenshot from the USB serial console and write a PNG.

Usage:  python tools_shot_to_png.py COM10 out.png [N]

Protocol (bsd/dev/hakios.usb.c): send "shot N\\r" (or "shot\\r"); the console answers after
the pending log with  "SHOT w h stride rgb888 bytes\\n" + background/pixels + "END\\n".
Pixels are rows top to bottom, R G B.  Writes the PNG next to the script's out path and
prints the header, the byte count and the mean brightness / non-black fraction.
"""
import sys
import time

import serial
from PIL import Image


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else 'COM10'
    out = sys.argv[2] if len(sys.argv) > 2 else r'E:\K30Pro-iOS\logs\shot_current.png'
    n = sys.argv[3] if len(sys.argv) > 3 else '2'
    s = serial.Serial(port, 115200, timeout=0.2)
    try:
        s.reset_input_buffer()
        s.write(('shot %s\r' % n).encode())
        buf = bytearray()
        deadline = time.time() + 60
        start = None
        while time.time() < deadline:
            c = s.read(65536)
            if c:
                buf.extend(c)
            if start is None:
                i = buf.find(b'SHOT ')
                if i >= 0:
                    j = buf.find(b'\n', i)
                    if j > 0:
                        start = j + 1
            if start is not None:
                # need header + pixels + "END\n"
                try:
                    hdr = bytes(buf[buf.find(b'SHOT '):start]).decode('ascii', 'replace').strip()
                    parts = hdr.split()
                    w, h = int(parts[1]), int(parts[2])
                    total = int(parts[5])
                except Exception:
                    continue
                if len(buf) - start >= total + 4:
                    med = bytes(buf[start:start + total])
                    tail = bytes(buf[start + total:start + total + 4])
                    print('header:', hdr)
                    print('pixel bytes:', len(med), 'tail:', tail)
                    if tail.startswith(b'END'):
                        im = Image.frombytes('RGB', (w, h), med)
                        im.save(out)
                        # basic stats (use a coarse sample only)
                        px = im.resize((64, 64)).getdata()
                        vals = [p for p in px]
                        lum = sum((r * 3 + g * 6 + b) // 10 for r, g, b in vals) / max(1, len(vals))
                        nonblack = sum(1 for p in vals if max(p) > 8) / max(1, len(vals))
                        print('saved', out, im.size, 'mean luminance %.1f/255' % lum, 'non-black %.1f%%' % (nonblack * 100))
                        return 0
        print('timeout; got %d bytes; head: %r' % (len(buf), bytes(buf[:120])))
        return 1
    finally:
        s.close()


if __name__ == '__main__':
    sys.exit(main())
