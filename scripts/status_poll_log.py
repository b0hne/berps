#!/usr/bin/env python3
"""Continuously log BERPS status broadcasts for long experiments (e19 ramp).

Every INTERVAL_S seconds, sends one broadcast request to :3192 and appends
every reply as one line to the output file:

    <unix-ts> <board-ip> <stat line>

Timestamps are the PC's clock; since the PC is also the fleet's NTP server,
they align with the boards' corrected time (and thus the ramp phase) to
within milliseconds. Runs until DURATION_S elapses or Ctrl-C; flushes every
round so a crash loses at most one poll.

Usage: status_poll_log.py <outfile> [duration_s] [interval_s]
"""
import socket
import sys
import time

if len(sys.argv) < 2:
    sys.exit(__doc__)
OUT = sys.argv[1]
DURATION_S = float(sys.argv[2]) if len(sys.argv) > 2 else 4200.0
INTERVAL_S = float(sys.argv[3]) if len(sys.argv) > 3 else 5.0
PORT = 3192

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
sock.settimeout(0.25)

t0 = time.monotonic()
rounds = 0
print(f"polling :{PORT} every {INTERVAL_S}s for {DURATION_S/60:.0f} min -> {OUT}")
with open(OUT, "a", buffering=1) as f:
    try:
        while time.monotonic() - t0 < DURATION_S:
            t_round = time.time()
            sock.sendto(b"s", ("10.100.1.255", PORT))
            deadline = time.monotonic() + 1.0
            while time.monotonic() < deadline:
                try:
                    data, (ip, _) = sock.recvfrom(512)
                except socket.timeout:
                    continue
                line = data.decode("ascii", "replace").strip()
                f.write(f"{t_round:.3f} {ip} {line}\n")
            rounds += 1
            time.sleep(max(0.0, INTERVAL_S - (time.time() - t_round)))
    except KeyboardInterrupt:
        pass
print(f"done: {rounds} polls")
