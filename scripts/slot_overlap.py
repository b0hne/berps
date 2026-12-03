#!/usr/bin/env python3
"""Slot overlap from a BERPS_SLOT_PROBE capture: who transmits at the same time.

A slot-probe build drives PB14 high for the duration of a node's send, so each
VCD channel is that board's transmit interval rather than a boundary pulse. Two
channels high at once is therefore an overlap directly, with nothing inferred
from announced widths or from loss at the sink.

This is the measurement the schedule's central claim rests on, and until now
nothing produced it: every earlier capture probed the cycle boundary, which
shows the clock plane and says nothing about whether two nodes ever transmit
together. Zero loss was standing in for it, and the guard sweep showed why that
was never enough -- e99 held 0.0000 % loss while grazing 2.9 ms past a slot,
because a switch absorbs overlap as queueing rather than collision.

analize_vcd.parse_vcd is not reused here: it keeps rising edges only, and an
interval needs both. It is left untouched.

Two views:
  stats       counts, total overlapping time, worst depth, and the pairs
              involved. Answers "does the schedule ever double-book, and how
              badly".
  timeseries  overlapping microseconds per bin and the worst concurrent count,
              against capture time. Answers "does it get worse", which is the
              question a holdover run asks.

Usage:
  scripts/slot_overlap.py stats      LABEL=dir ...
  scripts/slot_overlap.py timeseries --out fig.png LABEL=dir ...

  --skip-s / --until-s cut a window, for captures that change regime partway
  through (a holdover run: synced, then drifting, then recovered).
"""
import argparse
import glob
import os
import re
import sys
from collections import Counter

import matplotlib
matplotlib.use("Agg")  # never try to open a display; this runs headless
import matplotlib.pyplot as plt  # noqa: E402

TS_MUL = {"s": 1e6, "ms": 1e3, "us": 1.0, "ns": 1e-3, "ps": 1e-6}


def resolve(spec):
    """Turn LABEL=path into (label, vcd_path), accepting a directory."""
    label, _, path = spec.partition("=")
    if not path:
        label, path = os.path.basename(spec.rstrip("/")), spec
    path = path.rstrip("/")
    if os.path.isdir(path):
        # Refuse a boundary capture, for the same reason skew_plot refuses a
        # probe one: both transition once per cycle and the waveform alone
        # cannot distinguish them, so guessing would produce a confident lie.
        if not os.path.isfile(os.path.join(path, "PROBE_SLOT_OCCUPANCY.txt")):
            raise SystemExit(
                f"{path} is not marked as a slot-occupancy capture. Overlap is "
                f"only defined for a BERPS_SLOT_PROBE=1 build; on a boundary "
                f"capture PB14 carries a 1 us pulse and every 'overlap' here "
                f"would be an artefact of two pulses landing together.")
        vcds = sorted(glob.glob(os.path.join(path, "*.vcd")))
        if not vcds:
            raise SystemExit(f"no .vcd in {path}")
        # A long run captures in segments, each its own sigrok invocation with
        # its own timebase starting at zero. The offset is in the filename
        # (seg003_+002min.vcd) and is the only thing that puts them back on one
        # axis. Taking just the biggest file would silently analyse 10 minutes
        # of a two-day run.
        out = []
        for v in vcds:
            m = re.search(r"_\+(\d+)min\.vcd$", os.path.basename(v))
            out.append((v, 60.0 * int(m.group(1)) if m else 0.0))
        return label, sorted(out, key=lambda x: x[1])
    return label, [(path, 0.0)]


def intervals(vcd, min_windows=100):
    """Return {channel: [(start_us, end_us), ...]} of high periods.

    A trailing high at end-of-capture is dropped rather than closed at the last
    timestamp: its length would be an artefact of when sigrok stopped.
    """
    sym2name, level, opened, out = {}, {}, {}, {}
    scale, t, in_defs = 1.0, 0.0, True
    with open(vcd) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            if in_defs:
                if line.startswith("$timescale"):
                    p = line.replace("$end", "").split()
                    try:
                        scale = float(p[1]) * TS_MUL[p[2]]
                    except (IndexError, KeyError, ValueError):
                        pass
                elif line.startswith("$var"):
                    p = line.split()
                    sym2name[p[3]] = p[4]
                    out[p[4]] = []
                    level[p[3]] = 0
                elif line.startswith("$enddefinitions"):
                    in_defs = False
                continue
            # sigrok packs a timestamp and every change at it onto one line:
            #   #19244 1#            or   #0 0! 0" 0# 0$ 0% 0& 0' 1(
            tok = line.split()
            if tok[0][0] == "#":
                t = float(tok[0][1:]) * scale
                tok = tok[1:]
            for item in tok:
                v, sym = item[0], item[1:]
                if sym not in sym2name or v not in "01":
                    continue
                if v == "1" and level[sym] == 0:
                    level[sym] = 1
                    opened[sym] = t
                elif v == "0" and level[sym] == 1:
                    level[sym] = 0
                    out[sym2name[sym]].append((opened[sym], t))
    # An unconnected analyzer channel (D7 here: 8 channels, 7 boards) sits at a
    # constant level or picks up noise. A constant one yields no intervals and
    # drops out below; a noisy one would otherwise overlap everything, so a
    # channel needs a plausible number of transmit windows to count.
    return {k: v for k, v in out.items() if len(v) >= min_windows}


def overlaps(chans, skip_s=0.0, until_s=0.0):
    """Sweep every interval boundary; return the periods with >= 2 channels high.

    Each element is (start_us, end_us, frozenset_of_channels). A sweep rather
    than pairwise comparison, because three-way overlaps happen once the clocks
    have drifted far enough and pairwise counting would report them as three
    separate events.
    """
    origin = min(s for iv in chans.values() for s, _ in iv)
    lo = origin + skip_s * 1e6
    hi = origin + until_s * 1e6 if until_s > 0 else float("inf")
    ev = []
    for name, iv in chans.items():
        for s, e in iv:
            if e < lo or s > hi:
                continue
            ev.append((max(s, lo), 1, name))
            ev.append((min(e, hi), -1, name))
    ev.sort(key=lambda x: (x[0], -x[1]))
    live, out, start = set(), [], None
    for t, d, name in ev:
        if d > 0:
            if len(live) == 1:
                start = t
            live.add(name)
        else:
            if len(live) >= 2 and start is not None:
                out.append((start, t, frozenset(live)))
                start = t if len(live) > 2 else None
            live.discard(name)
    return origin, out


def summarise(label, chans, origin, ov, span_s):
    """One block of headline numbers, and the per-pair breakdown behind them."""
    total = sum(e - s for s, e, _ in ov)
    worst = max((e - s for s, e, _ in ov), default=0.0)
    deepest = max((len(c) for _, _, c in ov), default=0)
    print(f"\n=== {label} ===")
    print(f"  channels          {len(chans)}")
    print(f"  transmit windows  {sum(len(v) for v in chans.values()):,}")
    print(f"  overlap events    {len(ov):,}")
    print(f"  overlapping time  {total / 1e6:.2f} s of {span_s:.0f} s "
          f"({100 * total / 1e6 / span_s:.3f} %)")
    print(f"  longest overlap   {worst:.0f} us")
    print(f"  most concurrent   {deepest} nodes")
    if ov:
        pairs = Counter()
        for s, e, c in ov:
            pairs[" + ".join(sorted(c))] += 1
        print("  worst offenders:")
        for k, n in pairs.most_common(6):
            print(f"    {k:<28} {n:>8,}")


def plot(series, out, bin_s=60.0):
    """Overlapping microseconds per bin, and the worst concurrency in it."""
    fig, (ax_t, ax_n) = plt.subplots(2, 1, figsize=(9, 5.6), sharex=True)
    for i, (label, origin, ov, span_s) in enumerate(series):
        binned, conc = {}, {}
        for s, e, c in ov:
            b = int((s - origin) / 1e6 // bin_s)
            binned[b] = binned.get(b, 0.0) + (e - s)
            conc[b] = max(conc.get(b, 0), len(c))
        xs = sorted(set(binned) | set(conc))
        mins = [x * bin_s / 60.0 for x in xs]
        ax_t.plot(mins, [binned.get(x, 0) / 1e3 for x in xs],
                  linewidth=1.2, color=f"C{i}", label=label)
        ax_n.plot(mins, [conc.get(x, 0) for x in xs], linewidth=1.0,
                  color=f"C{i}", drawstyle="steps-post")
    ax_t.set_ylabel(f"overlap (ms per {bin_s:.0f} s)")
    ax_t.grid(alpha=0.3); ax_t.legend(fontsize=8)
    ax_n.set_ylabel("concurrent senders")
    ax_n.set_xlabel("capture time (min)")
    ax_n.grid(alpha=0.3)
    fig.tight_layout(); fig.savefig(out, dpi=150)
    print(f"saved -> {out}")


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=["stats", "timeseries"])
    ap.add_argument("captures", nargs="+", metavar="LABEL=PATH")
    ap.add_argument("--out", default="slot_overlap.png")
    ap.add_argument("--bin-s", type=float, default=60.0)
    ap.add_argument("--min-windows", type=int, default=100,
                    help="a channel needs this many transmit windows to count, "
                         "which drops the unconnected analyzer input")
    ap.add_argument("--skip-s", type=float, default=0.0)
    ap.add_argument("--until-s", type=float, default=0.0)
    a = ap.parse_args()

    series = []
    for spec in a.captures:
        label, parts = resolve(spec)
        chans, captured_s = {}, 0.0
        for vcd, off in parts:
            seg = intervals(vcd, 1)          # filter after merging, not per segment
            if not seg:
                print(f"  ({os.path.basename(vcd)}: no high periods, skipped)")
                continue
            lo = min(s for iv in seg.values() for s, _ in iv)
            hi = max(e for iv in seg.values() for _, e in iv)
            captured_s += (hi - lo) / 1e6
            for name, iv in seg.items():
                chans.setdefault(name, []).extend(
                    (s - lo + off * 1e6, e - lo + off * 1e6) for s, e in iv)
        chans = {k: sorted(v) for k, v in chans.items() if len(v) >= a.min_windows}
        if len(parts) > 1:
            print(f"  ({label}: {len(parts)} segments, {captured_s / 60:.0f} min "
                  f"captured across the run)")
        if not chans:
            raise SystemExit(f"{label}: no high periods — is this a probe build, "
                             f"and did any node get a slot?")
        origin, ov = overlaps(chans, a.skip_s, a.until_s)
        # Captured seconds, not wall seconds: with segments the analyzer is on
        # for a third of the run, and dividing by wall time would understate the
        # overlap fraction by the same factor.
        span = captured_s
        if a.until_s > 0 or a.skip_s > 0:
            last = max(e for iv in chans.values() for _, e in iv)
            hi = min((last - origin) / 1e6, a.until_s or float("inf"))
            span = min(span, hi - a.skip_s)
        summarise(label, chans, origin, ov, span)
        series.append((label, origin, ov, span))

    if a.mode == "timeseries":
        plot(series, a.out, a.bin_s)


if __name__ == "__main__":
    main()
