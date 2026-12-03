#!/usr/bin/env python3
"""Per-board wake latencies from the 'wake' lines of a :9000 log (BERPS_WAKE_PROBE builds).

Three paths, all in microseconds, cumulative since boot (the last line per board wins):
  isr  compare event -> first instruction of the TIM2 handler (read from TIM2 itself)
  snd  CH3 handler   -> sender running again      (the lead wake)
  brp  CH2 handler   -> BERPS task running again  (the slot start)
Percentiles are bin upper edges from the firmware's histogram
(<4 <8 <16 <32 <64 <128 <256 <512 <1024 >=1024 us), so "p99 <= 8" means the 99th
percentile fell in the 4..8 us bin.

Usage: wake_report.py <9000.log> [more.log ...]
"""
import re
import sys

EDGES = [4, 8, 16, 32, 64, 128, 256, 512, 1024, None]
KV = re.compile(r"(\w+)=(\S+)")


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


def main():
    """Print one table per path, one row per board."""
    last = {}
    for path in sys.argv[1:]:
        for ln in open(path, errors="replace"):
            if " wake " not in ln:
                continue
            kv = dict(KV.findall(ln))
            if "ip" in kv:
                last[kv["ip"]] = kv
    if not last:
        raise SystemExit("no 'wake' lines found: is this a BERPS_WAKE_PROBE build?")
    mode = {kv.get("mode", "?") for kv in last.values()}
    print(f"wake probe mode {'/'.join(sorted(mode))}, {len(last)} boards")
    names = {"isr": "compare event -> TIM2 handler",
             "snd": "CH3 handler -> sender running (lead wake)",
             "brp": "CH2 handler -> BERPS task running (slot start)"}
    for k, title in names.items():
        print(f"\n{k}: {title}  [us]")
        print(f"  {'board':<6}{'n':>8}{'mean':>7}{'p50':>8}{'p99':>8}{'p99.9':>8}{'max':>7}   histogram <4 <8 <16 <32 <64 <128 <256 <512 <1024 >=1024")
        means, maxes = [], []
        for ip in sorted(last, key=lambda s: int(s.rsplit('.', 1)[1])):
            kv = last[ip]
            h = [int(x) for x in kv.get(f"{k}_h", "0").split("/")]
            n, mean, mx = int(kv.get(f"{k}_n", 0)), int(kv.get(f"{k}_mean", 0)), int(kv.get(f"{k}_max", 0))
            means.append(mean); maxes.append(mx)
            print(f"  .{ip.rsplit('.', 1)[1]:<5}{n:>8}{mean:>7}{pct(h, 0.5):>8}{pct(h, 0.99):>8}{pct(h, 0.999):>8}{mx:>7}   {' '.join(str(x) for x in h)}")
        print(f"  fleet: mean of means {sum(means)/len(means):.1f} us, board-to-board spread of the mean {min(means)}..{max(means)} us, worst max {max(maxes)} us")


if __name__ == "__main__":
    main()
