#!/usr/bin/env python3
"""Capture an ESP32 serial log for N seconds, optionally send keystrokes.
Usage: serial_capture.py PORT SECONDS [--reset] [--send "t@5,m@8"] [--out file.log]
  --send: comma list of CHAR@SECOND (e.g. t@5 sends 't' 5 s after start)
"""
import sys, time, argparse, serial
ap = argparse.ArgumentParser()
ap.add_argument("port"); ap.add_argument("seconds", type=float)
ap.add_argument("--reset", action="store_true", help="pulse EN via RTS to reboot the board")
ap.add_argument("--send", default=""); ap.add_argument("--out", default=None)
a = ap.parse_args()
sends = []
for item in filter(None, a.send.split(",")):
    ch, at = item.split("@"); sends.append((float(at), ch))
s = serial.Serial()
s.port, s.baudrate, s.timeout = a.port, 115200, 0.1
s.dtr = False; s.rts = False          # idle lines: don't hold EN/BOOT on open
s.open()
if a.reset:
    s.rts = True; time.sleep(0.15); s.rts = False   # pulse EN -> normal boot
t0 = time.time(); buf = []
while time.time() - t0 < a.seconds:
    now = time.time() - t0
    while sends and sends[0][0] <= now:
        s.write(sends.pop(0)[1].encode())
    line = s.readline().decode(errors="replace")
    if line:
        sys.stdout.write(line); sys.stdout.flush()
        if a.out: buf.append(line)
s.close()
if a.out:
    with open(a.out, "w") as out:
        out.writelines(buf)
