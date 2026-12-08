#!/usr/bin/env python3
"""
Send NDJSON to the display over USB and print what comes back. The second
argument is either a JSON object or a path to an .ndjson file (e.g. the
device-<id>.ndjson a broker bundle's gen.sh emits); every line of a file
is sent.

    python tools/usb_send.py /dev/cu.usbmodem101 '{"type":"keygen"}'
    python tools/usb_send.py COM5 '{"type":"tunnel_status"}' --wait 10
    python tools/usb_send.py /dev/cu.usbmodem101 path/to/device-panel.ndjson

(On macOS prefer /dev/cu.* over /dev/tty.* — tty nodes wait on carrier
detect and can hang the open.)

Why not `screen` / `cat`: on the ESP32-S3's native USB port the DTR and RTS
lines drive reset and boot-mode selection (that's how esptool reboots the
chip). Generic terminal tools assert them on open, in an order the driver
chooses, and an out-of-phase RTS holds the chip in reset or drops it into
the ROM bootloader — silently. This script opens the port with both lines
held low, the way the bridge and esp-idf-monitor do.

Needs pyserial — present in the ESP-IDF python environment (`idf.py`'s
`python`), or `pip install pyserial`.
"""
import argparse
import os
import sys
import time

try:
    import serial
except ImportError:
    sys.exit("pyserial not found: run inside the ESP-IDF environment, or `pip install pyserial`")

ap = argparse.ArgumentParser()
ap.add_argument("port")
ap.add_argument("line", help="JSON object to send, or a path to an .ndjson file of them")
ap.add_argument("--wait", type=float, default=5.0, help="seconds to keep printing replies (default 5)")
args = ap.parse_args()

if args.line.lstrip().startswith("{"):
    lines = [args.line.strip()]
elif os.path.isfile(args.line):
    with open(args.line, "r", encoding="utf-8") as f:
        lines = [ln.strip() for ln in f if ln.strip()]
    if not lines:
        sys.exit(f"usb_send.py: {args.line} is empty")
else:
    sys.exit(
        f"usb_send.py: {args.line!r} is neither a JSON object nor an existing file"
    )

with serial.Serial(args.port, 115200, timeout=0.2, dsrdtr=False, rtscts=False) as s:
    s.dtr = False
    s.rts = False
    s.reset_input_buffer()
    for ln in lines:
        print(f"  << {ln[:80]}{'…' if len(ln) > 80 else ''}  ({len(ln)} bytes)")
        s.write(ln.encode("utf-8") + b"\n")
        s.flush()
    deadline = time.time() + args.wait
    while time.time() < deadline:
        raw = s.readline()
        if not raw:
            continue
        text = raw.decode("utf-8", errors="replace").rstrip()
        # Device log lines share the port with the JSON replies; mark the JSON.
        print(("  >> " if text.startswith("{") else "     ") + text)
