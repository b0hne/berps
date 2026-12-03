#!/usr/bin/env python3
"""
BERPS cycle-boundary timing analysis.

Reads a sigrok VCD capture of the per-board cycle-boundary pulse (PB14, one
~1 us pulse per 33 ms cycle on each board) and characterises how the boards'
clocks relate. It separates the two physical effects:

  * drift   -- each board's cycle period differs slightly (crystal mismatch);
               measured as the slope of its boundary vs a reference board.
  * jitter  -- cycle-to-cycle noise once the linear drift is removed.

Free-run capture (no sync server): drift = the raw crystal mismatch, which
sizes the required sync cadence.  Synced capture: drift ~ 0 if the sync holds,
and the residual spread is the achieved schedule stability.

Usage:
    python3 berps_timing.py capture.vcd
    python3 berps_timing.py capture.vcd --map D3=.103,D4=.104,D5=.102
"""

import argparse
import re
import numpy as np
import matplotlib.pyplot as plt

NOMINAL_CYCLE_US = 33000.0     # BERPS_CYCLE_US
GLITCH_GAP_US = 2000.0         # collapse pulses closer than this (double-pulse noise)
MIN_EDGES = 8                  # channels with fewer rising edges are treated as idle


def parse_vcd(path):
    """Parse a sigrok VCD into {channel_name: np.array(rise_times_us)}.

    Returns the rising-edge timestamps (converted to microseconds via the
    file's $timescale) for every declared channel.
    """
    unit_to_us = {"s": 1e6, "ms": 1e3, "us": 1.0, "ns": 1e-3}
    sym_to_name, ts_us, rises, in_defs = {}, 1.0, {}, True
    for line in open(path):
        s = line.strip()
        if in_defs:
            m = re.match(r"\$timescale\s+(\d+)\s*(\w+)", s)
            if m:
                ts_us = int(m.group(1)) * unit_to_us[m.group(2)]
            m = re.match(r"\$var\s+\w+\s+\d+\s+(\S+)\s+(\S+)", s)
            if m:
                sym_to_name[m.group(1)] = m.group(2)
            if s.startswith("$enddefinitions"):
                in_defs = False
            continue
        if not s.startswith("#"):
            continue
        parts = s.split()
        t = int(parts[0][1:])
        for tok in parts[1:]:
            if tok[0] == "1" and tok[1:] in sym_to_name:
                rises.setdefault(sym_to_name[tok[1:]], []).append(t * ts_us)
    return {c: np.asarray(v, float) for c, v in rises.items()}


def collapse_glitches(times, min_gap_us=GLITCH_GAP_US):
    """Drop spurious extra edges (ringing / double-pulses) closer than min_gap."""
    if len(times) == 0:
        return times
    keep = [times[0]]
    for t in times[1:]:
        if t - keep[-1] > min_gap_us:
            keep.append(t)
    return np.asarray(keep)


def fit_period(times, nominal_cycle_us=NOMINAL_CYCLE_US):
    """Fit a straight line to (cycle index, edge time) for one board.

    The cycle index is recovered as round((t - t0) / nominal), which tolerates
    missed cycles (sparse captures). The fitted slope is the true mean period;
    the fit residuals are the per-cycle jitter.

    Returns (period_us, index, residual_us).
    """
    idx = np.round((times - times[0]) / nominal_cycle_us)
    slope, intercept = np.polyfit(idx, times, 1)
    residual = times - (slope * idx + intercept)
    return slope, idx, residual


def offset_to_reference(ref_times, times, cycle_us):
    """For each reference edge, the signed offset (us) to the nearest edge of
    another board within +/- half a cycle. Returns (ref_time, offset) arrays."""
    half = cycle_us / 2.0
    rt, off = [], []
    j = 0
    for tr in ref_times:
        # nearest edge in `times` to tr
        k = np.searchsorted(times, tr)
        cand = [times[i] for i in (k - 1, k) if 0 <= i < len(times)]
        if not cand:
            continue
        nearest = min(cand, key=lambda t: abs(t - tr))
        if abs(nearest - tr) < half:
            rt.append(tr)
            off.append(nearest - tr)
    return np.asarray(rt), np.asarray(off)


def main():
    ap = argparse.ArgumentParser(description="BERPS cycle-boundary timing analysis")
    ap.add_argument("vcd", help="sigrok VCD capture of PB14 across boards")
    ap.add_argument("--cycle-us", type=float, default=NOMINAL_CYCLE_US,
                    help="nominal cycle period in us (default 33000)")
    ap.add_argument("--map", default="",
                    help="channel labels, e.g. D3=.103,D4=.104")
    ap.add_argument("--out", default="berps_timing.png", help="figure file")
    args = ap.parse_args()

    label = dict(p.split("=") for p in args.map.split(",")) if args.map else {}

    raw = parse_vcd(args.vcd)
    boards = {c: collapse_glitches(v) for c, v in raw.items() if len(v) >= MIN_EDGES}
    if len(boards) < 2:
        raise SystemExit(f"need >=2 active channels, got {list(boards)}")

    # per-board mean period from the linear fit
    period, resid = {}, {}
    for c, t in boards.items():
        period[c], _, resid[c] = fit_period(t, args.cycle_us)

    # reference = board whose period is the median (a "typical" crystal)
    ref = sorted(boards, key=lambda c: period[c])[len(boards) // 2]

    print(f"capture: {args.vcd}")
    print(f"reference board: {label.get(ref, ref)}  "
          f"(period {period[ref]:.3f} us)\n")
    print(f"{'board':>8} {'edges':>6} {'period[us]':>11} "
          f"{'drift[ppm=us/s]':>16} {'jitter[us rms]':>15}")
    drifts = {}
    for c in boards:
        d_ppm = (period[c] - period[ref]) / period[ref] * 1e6   # = us per second
        drifts[c] = d_ppm
        print(f"{label.get(c, c):>8} {len(boards[c]):>6} {period[c]:>11.3f} "
              f"{d_ppm:>+16.2f} {resid[c].std():>15.2f}")

    worst = max(abs(d) for d in drifts.values())
    print(f"\nworst drift vs reference: {worst:.1f} ppm ({worst:.1f} us/s)")
    print("required max sync interval to bound inter-board alignment:")
    for target in (1000.0, 100.0, 50.0):
        print(f"  < {target:6.0f} us  ->  sync at least every "
              f"{target / worst:6.1f} s" if worst > 0 else "  (no drift)")

    # offset-to-reference traces (drift visible as slope, jitter as scatter)
    fig, ax = plt.subplots(figsize=(10, 5))
    for c in boards:
        if c == ref:
            continue
        rt, off = offset_to_reference(boards[ref], boards[c], args.cycle_us)
        if len(rt) == 0:
            continue
        ax.plot(rt / 1e6, off, ".", ms=3, label=label.get(c, c))
    ax.set_xlabel("time (s)")
    ax.set_ylabel(f"cycle-boundary offset to {label.get(ref, ref)} (µs)")
    ax.set_title(f"Inter-board cycle-boundary drift — {args.vcd}")
    ax.grid(True, alpha=0.3)
    ax.legend(loc="best", fontsize=8)
    fig.tight_layout()
    fig.savefig(args.out, dpi=150)
    print(f"\nsaved {args.out}")
    plt.show()


if __name__ == "__main__":
    main()
