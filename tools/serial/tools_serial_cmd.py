#!/usr/bin/env python3
"""Send one or more console commands to the iOS serial console and print text back.

Usage: python tools_serial_cmd.py "touch 500 500" ["shot 2"] ...
Sends each argument + CR, waits SETTLE seconds (env CMD_SETTLE, default 1.2)
and prints any text lines received (SHOT binary frames are summarised, not printed).
"""
import os
import re
import sys
import time

import serial

port = os.environ.get('SHOT_PORT', 'COM10')
settle = float(os.environ.get('CMD_SETTLE', '1.2'))
s = serial.Serial(port, 115200, timeout=0.05)
try:
    for cmd in sys.argv[1:]:
        s.reset_input_buffer()
        s.write((cmd + '\r').encode())
        s.flush()
        buf = bytearray()
        t0 = time.time()
        while time.time() - t0 < settle:
            c = s.read(65536)
            if c:
                buf.extend(c)
        text = bytes(buf).decode('utf-8', 'replace')
        # hide binary shot payload: cut anything between "SHOT ..." header line and END
        text = re.sub(r'SHOT [^\n]*\n.*?END\n', 'SHOT <binary frame>\n', text, flags=re.S)
        lines = [l for l in text.splitlines() if l and not l.startswith('SHOT ')]
        print('>>>', cmd)
        for l in lines[:25]:
            print('  ', l[:200])
finally:
    s.close()
