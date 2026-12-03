#!/usr/bin/env python3
"""
vcd_divergence.py - BERPS cross-board cycle-alignment from a sigrok VCD.

Each digital channel is one board's cycle-boundary probe (PB14/LD3, ~1 us high
once per BERPS cycle). Plots how each board's boundary diverges from a reference
over time (schedule-stability view) and prints per-board period + skew stats.

Usage:
    python3 vcd_divergence.py capture.vcd [--ref D0] [--cycle-us 33000] [--save out.png]
"""
import sys, argparse, bisect, statistics as st

try:
    import matplotlib.pyplot as plt
    import numpy as np
    HAVE_MPL = True
except ImportError:
    HAVE_MPL = False
    np = None


def parse_vcd(path):
    """Return (timescale_us, {channel_name: [rising_edge_us, ...]})."""
    sym2name, rising, last = {}, {}, {}
    timescale_us, t, in_defs = 1.0, 0, True
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            if in_defs:
                if line.startswith("$timescale"):
                    p = line.replace("$end", "").split()
                    try:
                        timescale_us = float(p[1]) * {"s":1e6,"ms":1e3,"us":1.0,"ns":1e-3}[p[2]]
                    except (IndexError, KeyError, ValueError):
                        pass
                elif line.startswith("$var"):
                    p = line.split()
                    sym, name = p[3], p[4]
                    sym2name[sym] = name; rising[sym] = []; last[sym] = 0
                elif line.startswith("$enddefinitions"):
                    in_defs = False
                continue
            if line.startswith("#"):
                tok = line.split(); t = int(tok[0][1:]); rest = tok[1:]
            elif line.startswith("$"):
                continue
            else:
                rest = line.split()
            for tk in rest:
                if len(tk) >= 2 and tk[0] in "01":
                    v, sym = int(tk[0]), tk[1]
                    if sym in rising:
                        if v == 1 and last[sym] == 0:
                            rising[sym].append(t)
                        last[sym] = v
    return timescale_us, {sym2name[s]: [e * timescale_us for e in ev]
                          for s, ev in rising.items()}


def active_channels(edges, cycle_us, min_edges):
    """Keep channels that mostly pulse at ~cycle_us (the cycle-boundary probes)."""
    lo, hi, keep = 0.75 * cycle_us, 1.25 * cycle_us, {}
    for name, ev in edges.items():
        if len(ev) < min_edges:
            continue
        d = [ev[i+1] - ev[i] for i in range(len(ev)-1)]
        if d and sum(lo < x < hi for x in d) > 0.5 * len(d):
            keep[name] = ev
    return keep


def nearest(sorted_edges, x):
    i = bisect.bisect_left(sorted_edges, x)
    c = []
    if i < len(sorted_edges): c.append(sorted_edges[i])
    if i > 0:                 c.append(sorted_edges[i-1])
    return min(c, key=lambda e: abs(e - x))


def offsets_over_time(cyc, ref, cycle_us):
    half = cycle_us / 2.0
    times, series, skew = [], {n: [] for n in cyc}, []
    for tr in cyc[ref]:
        row = {}
        for name, ev in cyc.items():
            b = nearest(ev, tr)
            if abs(b - tr) >= half:
                row = None; break
            row[name] = b - tr
        if row is None:
            continue
        times.append(tr / 1e6)
        for name in cyc:
            series[name].append(row[name])
        skew.append(max(row.values()) - min(row.values()))
    return times, series, skew


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("vcd")
    ap.add_argument("--ref", default=None)
    ap.add_argument("--cycle-us", type=float, default=33000.0)
    ap.add_argument("--min-edges", type=int, default=200)
    ap.add_argument("--save", default=None)
    ap.add_argument("--y-percentile", type=float, default=99.0,
                    help="clip y-axis to this percentile of skew (ignore outliers); 100=auto")
    a = ap.parse_args()

    _, edges = parse_vcd(a.vcd)
    cyc = active_channels(edges, a.cycle_us, a.min_edges)
    if len(cyc) < 2:
        sys.exit("need >=2 cycle channels; found: %s" % {k: len(v) for k, v in edges.items()})
    ref = a.ref if a.ref in cyc else max(cyc, key=lambda k: len(cyc[k]))

    print("capture:", a.vcd, "| ref:", ref, "| boards:", ", ".join(sorted(cyc)))
    for n in sorted(cyc):
        ev = cyc[n]; d = [ev[i+1]-ev[i] for i in range(len(ev)-1)]
        g = [x for x in d if 0.75*a.cycle_us < x < 1.25*a.cycle_us]
        print(f"  {n}: n={len(ev)} period={st.mean(g):.1f}us sd={st.pstdev(g):.1f}us")

    times, series, skew = offsets_over_time(cyc, ref, a.cycle_us)
    n = len(skew); srt = sorted(skew); pct = lambda q: srt[min(n-1, int(n*q))]
    tail = max(1, n//10); k = int(n*0.7)
    print(f"\nskew (max-min/cycle), {n} cycles: mean={st.mean(skew):.0f} median={st.median(skew):.0f} "
          f"p90={pct(.9):.0f} p99={pct(.99):.0f} max={max(skew):.0f} us")
    print(f"  first10%={st.mean(skew[:tail]):.0f}us  last10%={st.mean(skew[-tail:]):.0f}us")
    print("steady-state offset vs ref (last 30%):")
    for nm in sorted(cyc):
        s = series[nm][k:]; print(f"  {nm}: {st.mean(s):+.0f}us (sd {st.pstdev(s):.0f})")

    if not HAVE_MPL:
        print("\n(install matplotlib for the plot: pip install matplotlib)"); return

    fig, (ax1, ax2) = plt.subplots(2, 1, figsize=(11, 7), sharex=True,
                                   gridspec_kw={"height_ratios": [3, 1]})
    for nm in sorted(cyc, key=lambda x: (x != ref, x)):
        ax1.plot(times, [v/1000 for v in series[nm]], lw=0.8,
                 label=nm + (" (ref)" if nm == ref else ""))
    ax1.axhline(0, color="k", lw=0.5, alpha=0.4)
    ax1.set_ylabel(f"offset from {ref} (ms)")
    ax1.set_title(f"BERPS cross-board cycle-boundary divergence\n{a.vcd}")
    ax1.legend(ncol=4, fontsize=8); ax1.grid(alpha=0.3)
    ax2.plot(times, [v/1000 for v in skew], color="crimson", lw=0.8)
    ax2.set_ylabel("spread (ms)"); ax2.set_xlabel("time (s)"); ax2.grid(alpha=0.3)

    # clip y-axis to percentile to ignore outlier blips
    if 0 < a.y_percentile < 100 and np is not None:
        skew_p = np.percentile(skew, a.y_percentile)
        ax2.set_ylim(0, skew_p / 1000 * 1.1)  # 10% headroom

    fig.tight_layout()
    if a.save:
        fig.savefig(a.save, dpi=130); print("saved ->", a.save)
    else:
        plt.show()


if __name__ == "__main__":
    main()
