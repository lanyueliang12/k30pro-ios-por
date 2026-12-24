#!/usr/bin/env python3
"""Serial capture that survives USB re-enumeration: reopens the port on error.

Usage: python tools_serial_capture_resilient.py COM10 SECONDS OUT
"""
import sys
import time

import serial

port = sys.argv[1] if len(sys.argv) > 1 else 'COM10'
secs = float(sys.argv[2]) if len(sys.argv) > 2 else 60.0
out = sys.argv[3] if len(sys.argv) > 3 else r'E:\K30Pro-iOS\logs\resilient.log'
f = open(out, 'wb')
t0 = time.time()
total = 0
reopens = 0
ser = None
while time.time() - t0 < secs:
    if ser is None:
        try:
            ser = serial.Serial(port, 115200, timeout=0.05)
            reopen = 'open'
        except Exception:
            time.sleep(0.3)
            continue
    try:
        data = ser.read(65536)
        if data:
            f.write(data)
            f.flush()
            total += len(data)
    except Exception:
        try:
            ser.close()
        except Exception:
            pass
        ser = None
        reopens += 1
        time.sleep(0.3)
if ser is not None:
    try:
        ser.close()
    except Exception:
        pass
f.close()
print('captured %d bytes in %.1fs (%d reopens) -> %s' % (total, time.time() - t0, reopens, out))
