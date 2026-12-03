#!/usr/bin/env python3
"""Query the BERPS introspection endpoint (UDP :3192).

Sends one request datagram and prints every reply line, tagged by source IP.
Default target is the subnet broadcast, so the whole fleet answers (each
node staggers its reply by announce rank x 2 ms); pass a node IP for a
single-board query.

The first reply's n= field says how many nodes should answer, so the
collect loop can stop early once all expected lines are in.

Usage: berps_status_query.py [target-ip] [timeout-s]
"""
import re
import socket
import sys
import time

TARGET = sys.argv[1] if len(sys.argv) > 1 else "10.100.1.255"
TIMEOUT_S = float(sys.argv[2]) if len(sys.argv) > 2 else 1.0
PORT = 3192

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
sock.settimeout(0.1)
sock.sendto(b"s", (TARGET, PORT))

# Collect for the whole window. A node's n= is its own view of the fleet, so in
# holdover (or any partitioned state) it counts only that node's cluster and is
# not a reply target to stop on. Waiting out TIMEOUT_S costs ~1 s and is the
# only way to hear every node.
replies = {}
t0 = time.monotonic()
while time.monotonic() - t0 < TIMEOUT_S:
    try:
        data, (ip, _) = sock.recvfrom(512)
    except socket.timeout:
        continue
    replies[ip] = data.decode("ascii", "replace").strip()

for ip in sorted(replies):
    print(f"{ip:<14} {replies[ip]}")
claimed = 0
for line in replies.values():
    m = re.search(r"\bn=(\d+)", line)
    if m:
        claimed = max(claimed, int(m.group(1)))
if claimed > len(replies):
    print(f"WARNING: {len(replies)} answered, but a node claims {claimed} members")
if not replies:
    print("no replies")
if not replies:
    print("no replies")
