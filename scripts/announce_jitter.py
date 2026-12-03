#!/usr/bin/env python3
"""Announce-placement jitter from a tcpdump capture of UDP :3191.

Input: `tcpdump -i eth0 -n -tt port 3191` text output. For each node, takes
consecutive announce arrival times and measures the deviation of their spacing
from the nearest multiple of the sub-epoch (166666.667 us). Reports median /
p90 / max per node.

Reading notes: each interval folds in the placement error of BOTH endpoints
plus the PC's RX timestamping noise, so absolute values overstate a single
announce's jitter — use this for before/after comparisons of the same fleet
on the same PC, where those terms cancel.

Usage: announce_jitter.py <tcpdump.txt> [<tcpdump.txt> ...]
"""
import re
import statistics as st
import sys
from collections import defaultdict

SUBEPOCH_US = 500000.0 / 3.0  # BERPS_EPOCH_US / BERPS_SUBEPOCH_COUNT

LINE = re.compile(r"([\d.]+) IP (10\.100\.1\.\d+)\.\d+ >")


def analyze(path):
    """Print per-node grid-deviation stats for one capture file."""
    per = defaultdict(list)
    with open(path) as f:
        for line in f:
            m = LINE.match(line)
            if m:
                per[m.group(2)].append(float(m.group(1)))

    print(f"== {path}")
    print(f"{'node':<14}{'n':>5}{'dev med':>9}{'p90':>8}{'max':>8}  (us vs sub-epoch grid)")
    fleet = []
    for ip in sorted(per):
        t = per[ip]
        devs = []
        for a, b in zip(t, t[1:]):
            d_us = (b - a) * 1e6
            k = round(d_us / SUBEPOCH_US)
            if k >= 1:
                devs.append(abs(d_us - k * SUBEPOCH_US))
        if devs:
            s = sorted(devs)
            print(f"{ip:<14}{len(devs):>5}{st.median(devs):>9.0f}"
                  f"{s[int(len(s) * 0.9)]:>8.0f}{max(devs):>8.0f}")
            fleet += devs
    if fleet:
        s = sorted(fleet)
        print(f"{'fleet':<14}{len(fleet):>5}{st.median(fleet):>9.0f}"
              f"{s[int(len(s) * 0.9)]:>8.0f}{max(fleet):>8.0f}\n")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    for p in sys.argv[1:]:
        analyze(p)
