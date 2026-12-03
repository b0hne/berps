#!/usr/bin/env python3
"""Listen for BERPS UDP status broadcasts (port 9000) and print them
timestamped and tagged by source IP. Ctrl-C to stop."""
import socket, time

PORT = 9000

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
sock.bind(("0.0.0.0", PORT))

print(f"listening on UDP {PORT} (Ctrl-C to stop)")
try:
    while True:
        data, addr = sock.recvfrom(2048)
        now = time.time()
        ts = time.strftime("%H:%M:%S", time.localtime(now)) + f".{int(now*1000)%1000:03d}"
        line = data.decode(errors="replace").rstrip()
        print(f"{ts}  {addr[0]:<14}  {line}")
except KeyboardInterrupt:
    pass
