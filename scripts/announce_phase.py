#!/usr/bin/env python3
"""Announce phase-in-sub-epoch analysis from a tcpdump capture of :3191.

Where announce_jitter.py measures spacing regularity, this maps each node's
announce POSITION inside the 166.667 ms sub-epoch — which rank slot it
occupies, and whether a joiner is announcing in the join window (the last
10 ms). The phase anchor is the median phase of the lowest-UID node (rank 0).

Prints per-node median phase for a chosen interval plus the full timeline of
any node that vanishes and returns (drop / rejoin events).

Usage: announce_phase.py <tcpdump.txt> [interval_start_s] [interval_end_s]
"""
import re
import sys
from collections import defaultdict

SUB_S = 500000 / 3 / 1e6  # sub-epoch, seconds
LINE = re.compile(r"([\d.]+) IP (10\.100\.1\.\d+)\.\d+ >")


def main(path, lo, hi):
    """Print phase table for [lo, hi) seconds and drop/rejoin timelines."""
    pkts = []
    with open(path) as f:
        for line in f:
            m = LINE.match(line)
            if m:
                pkts.append((float(m.group(1)), m.group(2)))
    if not pkts:
        sys.exit("no announce lines found")

    t0 = pkts[0][0]
    anchor_ip = min(set(ip for _, ip in pkts))  # lowest IP ~ lowest UID here
    aph = sorted(((t - t0) % SUB_S) for t, ip in pkts if ip == anchor_ip)
    anchor = aph[len(aph) // 2]

    def phase_ms(t):
        return ((t - t0 - anchor) % SUB_S) * 1000

    print(f"anchor: {anchor_ip} (median phase -> 0 ms)")
    print(f"== median phase per node, {lo:.0f}..{hi:.0f} s ==")
    win = defaultdict(list)
    for t, ip in pkts:
        if lo <= t - t0 < hi:
            win[ip].append(phase_ms(t))
    for ip in sorted(win):
        v = sorted(win[ip])
        print(f"  {ip}: {v[len(v) // 2]:7.1f} ms  (n={len(v)})")

    print("== drop / rejoin events (gap > 1 s) ==")
    per = defaultdict(list)
    for t, ip in pkts:
        per[ip].append(t)
    for ip in sorted(per):
        ts = per[ip]
        for a, b in zip(ts, ts[1:]):
            if b - a > 1:
                print(f"  {ip}: gone {b - a:6.2f} s "
                      f"(t+{a - t0:.3f} -> t+{b - t0:.3f})")
                for t in [x for x in ts if x >= b][:6]:
                    print(f"    t+{t - t0:8.3f}s  phase {phase_ms(t):7.1f} ms")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    lo = float(sys.argv[2]) if len(sys.argv) > 2 else 0.0
    hi = float(sys.argv[3]) if len(sys.argv) > 3 else 10.0
    main(sys.argv[1], lo, hi)
