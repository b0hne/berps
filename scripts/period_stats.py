#!/usr/bin/env python3
"""Per-board cycle-period jitter, separated from logic-analyzer capture loss.

Why this exists: analize_vcd.py reports a raw period standard deviation. A
dropped pulse in the fx2lafw USB stream merges two cycles into one sample of
~2x the period, and a single such outlier across ~200k samples contributes tens
of microseconds to a naive sd. That makes the "period sd" column a mixture of
clock quality and capture quality.

This reports both, plus the dropped-pulse count implied by the outliers, so the
two can be told apart. It never modifies analize_vcd.py; it reuses its parser.

Usage:
  scripts/period_stats.py <recording-dir-or-vcd> [more...]
  CYCLE_US=33000 scripts/period_stats.py thesis/recordings/2026-07-30_*
"""
import glob
import os
import statistics as st
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from analize_vcd import parse_vcd, active_channels  # noqa: E402

CYCLE_US = float(os.environ.get("CYCLE_US", 33000))
# A gap this far above the nominal cycle cannot be a clock excursion: the sync
# loop's largest observed offset step is ~124 us. It is a merged cycle, i.e. a
# lost pulse. Anything below stays in, so genuine jitter is never trimmed.
OUTLIER_FACTOR = 1.5


def stats_for(vcd):
    _, edges = parse_vcd(vcd)
    chans = active_channels(edges, CYCLE_US, 200)
    if not chans:
        return None
    rows, total_lost = [], 0
    for name in sorted(chans):
        ev = chans[name]
        per = [ev[i + 1] - ev[i] for i in range(len(ev) - 1)]
        keep = [p for p in per if p < OUTLIER_FACTOR * CYCLE_US]
        lost = len(per) - len(keep)
        total_lost += lost
        # each merged cycle hides (round(gap/cycle) - 1) pulses
        hidden = sum(round(p / CYCLE_US) - 1 for p in per if p >= OUTLIER_FACTOR * CYCLE_US)
        rows.append((name, len(per), st.pstdev(per), st.pstdev(keep) if len(keep) > 1 else 0.0,
                     lost, hidden))
    return rows, total_lost


def main():
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__)
    targets = []
    for a in args:
        a = a.rstrip("/")
        if a.endswith(".vcd"):
            targets.append(a)
        elif os.path.isdir(a):
            v = sorted(glob.glob(os.path.join(a, "*.vcd")), key=os.path.getsize)
            if v:
                targets.append(v[-1])

    print(f"{'capture':<46} {'ch':<4} {'raw sd':>8} {'clean sd':>9} "
          f"{'merged':>7} {'lost':>5}")
    print("-" * 84)
    for vcd in targets:
        name = os.path.basename(os.path.dirname(vcd)) or os.path.basename(vcd)
        out = stats_for(vcd)
        if not out:
            print(f"{name:<46} (no cycle channels)")
            continue
        rows, _ = out
        raw = [r[2] for r in rows]
        clean = [r[3] for r in rows]
        lost = sum(r[5] for r in rows)
        for i, (ch, n, rsd, csd, nout, hid) in enumerate(rows):
            label = name if i == 0 else ""
            print(f"{label:<46} {ch:<4} {rsd:>7.1f}u {csd:>8.1f}u "
                  f"{nout:>7} {hid:>5}")
        print(f"{'':<46} {'ALL':<4} {min(raw):>6.1f}-{max(raw):<.1f} "
              f"{min(clean):>6.1f}-{max(clean):<.1f}  pulses lost: {lost}")
        print()


if __name__ == "__main__":
    main()
