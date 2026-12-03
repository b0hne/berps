#!/usr/bin/env python3
"""Capture BERPS status broadcasts (UDP :9000) to a timestamped log file.

Each received datagram is written as one line:
    HH:MM:SS.mmm <source-ip> <payload>
Stops automatically after the capture window and prints a summary; Ctrl-C
stops early.

Usage: berps_9000_log.py [output-file] [seconds]
  output-file  defaults to berps_9000_<timestamp>.log
  seconds      capture window, defaults to 3600 (60 min)
"""

import socket
import sys
import time
import datetime

PORT = 9000
DEFAULT_DURATION_S = 3600  # 60 min capture window if no duration is given

fname = sys.argv[1] if len(sys.argv) > 1 else \
    datetime.datetime.now().strftime("berps_9000_%Y%m%d_%H%M%S.log")
DURATION_S = int(sys.argv[2]) if len(sys.argv) > 2 else DEFAULT_DURATION_S

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("", PORT))
s.settimeout(1.0)  # wake regularly so the deadline is honored without traffic

t0 = time.monotonic()
start_wall = datetime.datetime.now()
lines = 0
sources = set()
print(f"logging UDP :{PORT} -> {fname}  for {DURATION_S/60:.0f} min  (Ctrl-C stops early)")

with open(fname, "a", buffering=1) as f:
    f.write(f"# capture start {start_wall.isoformat(timespec='seconds')}, window {DURATION_S}s\n")
    try:
        while time.monotonic() - t0 < DURATION_S:
            try:
                data, (ip, _) = s.recvfrom(2048)
            except socket.timeout:
                continue
            line = data.decode("ascii", "replace").rstrip("\r\n")
            stamp = datetime.datetime.now().strftime("%H:%M:%S.%f")[:-3]
            out = f"{stamp} {ip} {line}"
            print(out)
            f.write(out + "\n")
            lines += 1
            sources.add(ip)
    except KeyboardInterrupt:
        pass
    elapsed = time.monotonic() - t0
    summary = (f"# capture end, elapsed {elapsed:.1f}s, "
               f"{lines} lines from {len(sources)} sources: {sorted(sources)}")
    f.write(summary + "\n")
    print(summary)
