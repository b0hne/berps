#!/usr/bin/env python3
"""Does every board send its full slot in every cycle? From a recording's pkt_ts.bin (PKT_LOG=1).

The sink's totals cannot see a slot that was never sent: nothing is lost, the sender's shed
counters stay flat, and the run mean drops by a few hundredths of a Mbit/s. t457 lost one whole
slot per sync on three boards that way. This groups every received frame by its sender's send
stamp into cycles and counts frames per board and cycle:

  usual     the board's most common frames-per-cycle (its slot)
  full      cycles with exactly that many
  empty     cycles with no frame at all (a slot that was not sent)
  short     cycles with fewer, but not zero
  over      cycles with more (a frame stamped across a cycle boundary; pairs with a short one)

Only meaningful for fixed-load profiles, where every cycle carries the same slot. The first and
last --trim cycles of each board are ignored (join and stop). Exit status 1 if any board has an
empty or short cycle beyond the over/short pairs, so a launcher can gate on it.

Usage: slot_fill_check.py [--trim N] <recording dir>      (N defaults to 100 cycles)
"""
import collections
import os
import struct
import sys

REC = struct.Struct("<IIQQ")  # uid_key, seq, tx_us (sender's corrected clock), rx_ns
CYCLE_US = 33000


def load(path):
    """Count frames per board and cycle.

    Args:
        path: pkt_ts.bin of a recording.
    Returns:
        dict uid_key -> Counter(cycle number -> frames).
    """
    per = collections.defaultdict(collections.Counter)
    with open(path, "rb") as f:
        data = f.read()
    for off in range(0, len(data) - REC.size + 1, REC.size):
        uid, _seq, tx_us, _rx = REC.unpack_from(data, off)
        per[uid][tx_us // CYCLE_US] += 1
    return per


def main():
    """Print one row per board and set the exit status."""
    args = sys.argv[1:]
    trim = 100
    if args[:1] == ["--trim"]:
        trim = int(args[1])
        args = args[2:]
    if len(args) != 1:
        raise SystemExit(__doc__)
    path = os.path.join(args[0], "pkt_ts.bin")
    if not os.path.exists(path):
        raise SystemExit(f"{path} not found: was the run recorded with PKT_LOG=1?")
    per = load(path)
    print(f"slot fill per board, first and last {trim} cycles ignored")
    print(f"  {'board key':<10}{'cycles':>8}{'usual':>7}{'full':>8}{'empty':>7}{'short':>7}{'over':>6}")
    bad = 0
    for uid in sorted(per):
        c = per[uid]
        lo, hi = min(c), max(c)
        rng = range(lo + trim, hi - trim + 1)
        if len(rng) < 10:
            print(f"  {uid:08X}  too few cycles")
            continue
        dist = collections.Counter(c.get(k, 0) for k in rng)
        usual = max((n for n in dist if n > 0), key=lambda n: dist[n])
        full = dist[usual]
        empty = dist.get(0, 0)
        short = sum(v for n, v in dist.items() if 0 < n < usual)
        over = sum(v for n, v in dist.items() if n > usual)
        unpaired = empty + max(0, short - over)
        bad += unpaired
        flag = "" if unpaired == 0 else "   <-- slots not sent in full"
        print(f"  {uid:08X}  {len(rng):>8}{usual:>7}{full:>8}{empty:>7}{short:>7}{over:>6}{flag}")
    print("  verdict: " + ("every slot sent in full" if bad == 0 else f"{bad} slots NOT sent in full"))
    sys.exit(0 if bad == 0 else 1)


if __name__ == "__main__":
    main()
