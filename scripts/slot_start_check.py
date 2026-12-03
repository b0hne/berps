#!/usr/bin/env python3
"""Do slots start where the clock says they start? From a recording's pkt_ts.bin (PKT_LOG=1).

Every data frame carries the sender's corrected-clock stamp, taken just before the hand-over.
The first frame of a slot should therefore carry the same phase in every cycle: the node's slot
offset plus a constant few microseconds. A cycle in which it does not is a slot whose timer
compare and clock disagreed. That happens when the clock steps between the arming of the
compare and the slot, i.e. once per sync, by that board's correction, unless a sync result is
made the clock only at the cycle task's pass (BERPS_SYNC_APPLY_AT_PASS).

Per board: the usual phase of the first frame (the mode), and how many cycles deviate from it by
more than the limit. Fixed-load profiles only: the slot offset must not change during the run.

Usage: slot_start_check.py [--limit US] [--trim N] <recording dir>     (defaults: 10 us, 100 cycles)
"""
import collections
import os
import struct
import sys

REC = struct.Struct("<IIQQ")  # uid_key, seq, tx_us (sender's corrected clock), rx_ns
CYCLE_US = 33000


def main():
    """Print one row per board."""
    args = sys.argv[1:]
    limit, trim = 10, 100
    while args and args[0].startswith("--"):
        if args[0] == "--limit":
            limit = int(args[1])
        elif args[0] == "--trim":
            trim = int(args[1])
        else:
            raise SystemExit(__doc__)
        args = args[2:]
    if len(args) != 1:
        raise SystemExit(__doc__)
    path = os.path.join(args[0], "pkt_ts.bin")
    first = collections.defaultdict(dict)
    with open(path, "rb") as f:
        data = f.read()
    for off in range(0, len(data) - REC.size + 1, REC.size):
        uid, _seq, tx_us, _rx = REC.unpack_from(data, off)
        cyc, ph = divmod(tx_us, CYCLE_US)
        if cyc not in first[uid] or ph < first[uid][cyc]:
            first[uid][cyc] = ph
    print(f"first frame of each slot against its usual phase, limit {limit} us, first and last {trim} cycles ignored")
    print(f"  {'board key':<10}{'cycles':>8}{'usual phase us':>16}{'off by > limit':>16}{'worst us':>10}   deviations beyond the limit (us: count)")
    total = 0
    for uid in sorted(first):
        cyc = sorted(first[uid])
        rng = [c for c in cyc if cyc[0] + trim <= c <= cyc[-1] - trim]
        if len(rng) < 10:
            continue
        ph = [first[uid][c] for c in rng]
        mode = collections.Counter(ph).most_common(1)[0][0]
        dev = [p - mode for p in ph if abs(p - mode) > limit and abs(p - mode) < CYCLE_US // 2]
        total += len(dev)
        hist = collections.Counter((d // 10) * 10 for d in dev)
        worst = max((abs(d) for d in dev), default=0)
        shown = ", ".join(f"{k:+d}: {v}" for k, v in sorted(hist.items())[:10])
        print(f"  {uid:08X}  {len(rng):>8}{mode:>16}{len(dev):>16}{worst:>10}   {shown}")
    print(f"  fleet: {total} slots started more than {limit} us off their usual phase")


if __name__ == "__main__":
    main()
