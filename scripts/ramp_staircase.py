#!/usr/bin/env python3
"""Graceful-degradation staircase from a ramp status log (status_poll_log.py).

For each poll round, classifies every board as served (its deny counter did
not climb since the previous round) or starved, and prints served-node count
vs the current load. Load proxy is the highest-priority board's `used` slot
width, which tracks the ramp continuously because that node always sends.

Confirms strict-priority admission: the served set should always be a
priority prefix {0..k}, tightening as load rises.

Usage: ramp_staircase.py <ramp_status.log> [bin_seconds]
"""
import re
import statistics as st
import sys
from collections import defaultdict

# host octet -> priority (0 = highest); adjust if the mapping changes
IP2PRI = {101: 0, 102: 1, 103: 2, 104: 3, 105: 4, 106: 5, 107: 6}
LINE = re.compile(
    r"([\d.]+) 10\.100\.1\.(\d+) .* \bpri=(\d+).* \bdeny=(\d+).* \bused=(\d+)")
DENY_RATE_SERVED = 5.0  # deny increments/s below this = getting slots


def main(path, binsec):
    """Print the served-count staircase binned over time."""
    rows = defaultdict(list)
    for line in open(path):
        m = LINE.match(line)
        if m:
            rows[int(m.group(2))].append(
                (float(m.group(1)), int(m.group(4)), int(m.group(5))))
    for oct_ in rows:
        rows[oct_].sort()
    t0 = min(r[0][0] for r in rows.values())

    served = defaultdict(dict)
    for oct_, recs in rows.items():
        for (ta, da, _), (tb, db, _) in zip(recs, recs[1:]):
            served[oct_][round(tb - t0)] = \
                (db - da) / max(tb - ta, 1e-3) < DENY_RATE_SERVED

    top = min(IP2PRI, key=IP2PRI.get)  # highest-priority board = load proxy
    load = {round(t - t0): u for t, _, u in rows[top]}

    print(f"{'t/min':>6}{'load(ms)':>9}{'#srv':>5}  served priorities")
    for tb in range(0, int(max(load)), binsec):
        win = [tt for tt in load if tb <= tt < tb + binsec]
        if not win:
            continue
        ld = st.median(load[tt] for tt in win) / 1000
        ok = []
        for oct_ in rows:
            v = [served[oct_][tt] for tt in win if tt in served[oct_]]
            if v and sum(v) > len(v) * 0.5:
                ok.append(IP2PRI[oct_])
        print(f"{tb // 60:>6}{ld:>9.1f}{len(ok):>5}  "
              f"{sorted(ok)} {'#' * len(ok)}")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    main(sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 120)
