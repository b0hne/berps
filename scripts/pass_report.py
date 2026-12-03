#!/usr/bin/env python3
"""How long the cycle task's pass takes, per board, from the 'pass' lines of a :9000 log
(BERPS_WAKE_PROBE builds since 2026-09-21).

The pass is what restructure step 6 moves to a fixed lead before every cycle boundary, where it
gets a deadline. Three durations, WALL time in microseconds (what a deadline has to cover
includes whatever preempts the pass):

  pas  the whole pass: from the end of the step-aside to the next cycle's compares being armed
  drn  of that, draining the announce FIFO
  bld  of that, candidates -> sort -> offsets -> digest -> own slot

Count, sum and histogram are cumulative; the report differences the first line after a
settling time against the last line of each board. max is per log line in the firmware, so
the maximum shown is the largest over the lines of the window. Percentiles are bin upper
edges (<4 <8 <16 <32 <64 <128 <256 <512 <1024 >=1024 us).

Usage: pass_report.py [--settle S] <9000.log> [more.log ...]      (S defaults to 30 s)
"""
import re
import sys

KV = re.compile(r"(\w+)=(\S+)")
STAMP = re.compile(r"^(\d\d):(\d\d):(\d\d)\.(\d+)")
EDGES = [4, 8, 16, 32, 64, 128, 256, 512, 1024, None]
WRAP = 1 << 32
NAMES = {"pas": "the whole pass (end of step-aside -> compares armed)",
         "drn": "draining the announce FIFO",
         "bld": "building the schedule (filter, sort, offsets, digest, own slot)"}


def seconds(line):
    """Time of day of a log line in seconds, or None if it has no stamp.

    Args:
        line: one line of a :9000 log, starting with HH:MM:SS.mmm.
    Returns:
        Seconds since midnight as a float, or None.
    """
    m = STAMP.match(line)
    if not m:
        return None
    h, mi, s, frac = m.groups()
    return int(h) * 3600 + int(mi) * 60 + int(s) + int(frac) / (10 ** len(frac))


def pct(hist, q):
    """Upper edge of the bin holding quantile q.

    Args:
        hist: list of bin counts.
        q: quantile in 0..1.
    Returns:
        The bin's upper edge as a string, '>=1024' for the last bin, '-' if empty.
    """
    total = sum(hist)
    if total == 0:
        return "-"
    need, run = q * total, 0
    for c, e in zip(hist, EDGES):
        run += c
        if run >= need:
            return f"<={e}" if e else ">=1024"
    return ">=1024"


def grow(prev, cur):
    """Growth of a cumulative counter between two lines; a counter that falls is a reboot.

    Args:
        prev: earlier value.
        cur: later value.
    Returns:
        cur - prev, or cur if the board rebooted in between.
    """
    return cur - prev if cur >= prev else cur


def load(paths):
    """Collect the 'pass' lines per board, in file order.

    Args:
        paths: list of :9000 log files.
    Returns:
        dict ip -> list of (t_seconds, kv dict).
    """
    boards = {}
    for path in paths:
        for ln in open(path, errors="replace"):
            if " pass " not in ln or "pas_n=" not in ln:
                continue
            t = seconds(ln)
            kv = dict(KV.findall(ln))
            if t is None or "ip" not in kv:
                continue
            rows = boards.setdefault(kv["ip"], [])
            if rows and t < rows[-1][0] - 43200:
                t += 86400
            rows.append((t, kv))
    return boards


def main():
    """Print one table per duration, one row per board, and the fleet's worst case."""
    args = sys.argv[1:]
    settle = 30.0
    if args[:1] == ["--settle"]:
        settle = float(args[1])
        args = args[2:]
    if not args:
        raise SystemExit(__doc__)
    boards = load(args)
    if not boards:
        raise SystemExit("no 'pass' lines found: is this a BERPS_WAKE_PROBE build with the pass probe?")
    order = sorted(boards, key=lambda s: int(s.rsplit(".", 1)[1]))
    print(f"cycle task pass, {len(boards)} boards, first {settle:.0f} s of each board skipped, wall time in us")
    for key, title in NAMES.items():
        print(f"\n{key}: {title}")
        print(f"  {'board':<6}{'n':>8}{'mean':>8}{'p50':>8}{'p99':>8}{'p99.9':>8}{'max':>7}   "
              f"histogram <4 <8 <16 <32 <64 <128 <256 <512 <1024 >=1024")
        tot, worst = [0] * len(EDGES), 0
        for ip in order:
            rows = boards[ip]
            win = [r for r in rows if r[0] >= rows[0][0] + settle]
            if len(win) < 2:
                print(f"  .{ip.rsplit('.', 1)[1]:<5} too few lines after the settling time")
                continue
            hist, dn, ds = [0] * len(EDGES), 0, 0
            for (_, a), (_, b) in zip(win, win[1:]):      # line by line, so a reboot is no wrap
                h0 = [int(x) for x in a[f"{key}_h"].split("/")]
                h1 = [int(x) for x in b[f"{key}_h"].split("/")]
                hist = [h + grow(x, y) for h, x, y in zip(hist, h0, h1)]
                dn += grow(int(a[f"{key}_n"]), int(b[f"{key}_n"]))
                ds += grow(int(a[f"{key}_sum"]), int(b[f"{key}_sum"]))
            mx = max(int(kv[f"{key}_max"]) for _, kv in win[1:])
            worst = max(worst, mx)
            tot = [x + y for x, y in zip(tot, hist)]
            print(f"  .{ip.rsplit('.', 1)[1]:<5}{dn:>8}{ds / dn if dn else 0:>8.1f}{pct(hist, 0.5):>8}"
                  f"{pct(hist, 0.99):>8}{pct(hist, 0.999):>8}{mx:>7}   {' '.join(str(x) for x in hist)}")
        n = sum(tot)
        if n:
            print(f"  fleet: n {n}, p50 {pct(tot, 0.5)}, p99 {pct(tot, 0.99)}, p99.9 {pct(tot, 0.999)}, "
                  f"worst {worst} us; {100.0 * sum(tot[7:]) / n:.3f} % at 256 us or more")


if __name__ == "__main__":
    main()
