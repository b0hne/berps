#!/usr/bin/env python3
"""Sync-burst benefit and cost against burst depth, from the 9000 logs.

The burst-depth question has two halves and they pull in opposite directions.
skew_plot.py answers the benefit half from the VCDs (how well the boards agree).
This answers the cost half from the boards' own telemetry, and puts the two
quantities that bound the choice on one page:

  upper panel  the round trip the minimum filter selected. Deeper bursts search
               a larger sample and find a lower minimum, until the path floor
               is reached and further exchanges buy nothing.
  lower panel  how long the burst itself takes, against the rank slot it has to
               fit inside. Cost is linear in depth, so this is the ceiling.

Both are read from `rtt=` and `sdur=` in the per-stage 9000 log; depth comes
from depth.txt, written by run_depth_sweep.sh.

Usage:
  scripts/sync_depth_plot.py --out fig.png LABEL='dir-glob' ...

Quote the globs, or the shell expands them into separate arguments:
  scripts/sync_depth_plot.py --out fig.png \\
      quiet='thesis/recordings/*_quiet-depth*' \\
      breathe='thesis/recordings/*_breathe-depth*'
"""
import argparse
import glob
import os
import re
import statistics as st

import matplotlib
matplotlib.use("Agg")  # never try to open a display; this runs headless
import matplotlib.pyplot as plt  # noqa: E402

# Rank-slot geometry, from berps_protocol.h: the sub-epoch less the join window,
# divided by the members. A sync burst has to fit inside one of these.
SUBEPOCH_US = 500000 / 3
JOIN_WINDOW_US = 10000
SLOT_US = {n: (SUBEPOCH_US - JOIN_WINDOW_US) / n for n in (7, 16)}

LINE_RE = re.compile(r"rtt=(\d+).*?sdur=(\d+).*?n=(\d+)/(\d+)")


def depth_of(d):
    """Burst depth for one capture directory, from depth.txt or the name."""
    f = os.path.join(d, "depth.txt")
    if os.path.isfile(f):
        with open(f) as fh:
            for line in fh:
                key, _, val = line.strip().partition("=")
                if key == "sync_roundtrips":
                    return int(val)
    m = re.search(r"depth0*(\d+)", os.path.basename(d.rstrip("/")))
    if m:
        return int(m.group(1))
    raise SystemExit(f"cannot tell the burst depth of {d}")


def read_stage(d):
    """(depth, rtt_median, sdur_median, sdur_p99, short_bursts) for one capture."""
    logs = glob.glob(os.path.join(d, "*9000*.log"))
    if not logs:
        raise SystemExit(f"no 9000 log in {d}")
    rtt, sdur, short = [], [], 0
    with open(logs[0]) as fh:
        for line in fh:
            m = LINE_RE.search(line)
            if not m:
                continue
            rtt.append(int(m.group(1)))
            sdur.append(int(m.group(2)))
            if m.group(3) != m.group(4):
                short += 1
    if not sdur:
        raise SystemExit(f"no rtt=/sdur= lines in {logs[0]}")
    ss = sorted(sdur)
    p99 = ss[min(len(ss) - 1, int(0.99 * len(ss)))]
    return depth_of(d), st.median(rtt), st.median(sdur), p99, short


def resolve_group(spec):
    """Turn LABEL=glob[,glob...] into (label, [rows]) ordered by depth."""
    label, _, pattern = spec.partition("=")
    if not pattern:
        raise SystemExit(f"need LABEL=PATTERN, got {spec!r}")
    found = []
    for part in pattern.split(","):
        hits = [h for h in glob.glob(part) if os.path.isdir(h)]
        if not hits:
            raise SystemExit(f"{label}: nothing matched {part!r} "
                             f"(quote the glob so the shell leaves it alone)")
        found += hits
    rows = sorted((read_stage(d) for d in sorted(set(found))), key=lambda r: r[0])
    for depth, rtt, med, p99, short in rows:
        print(f"{label:<10} depth {depth:>2}  rtt_med={rtt:>4.0f} us  "
              f"sdur_med={med:>6.0f}  sdur_p99={p99:>6.0f}  "
              f"per_exchange={med / depth:>4.0f}  short={short}")
    return label, rows


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("groups", nargs="+", metavar="LABEL=GLOB")
    ap.add_argument("--out", default="sync_depth.png")
    a = ap.parse_args()

    groups = [resolve_group(spec) for spec in a.groups]

    fig, (ax_r, ax_d) = plt.subplots(2, 1, figsize=(7.5, 6.4), sharex=True)
    for i, (label, rows) in enumerate(groups):
        colour = f"C{i}"
        depths = [r[0] for r in rows]
        ax_r.plot(depths, [r[1] for r in rows], "o-", color=colour,
                  linewidth=1.6, markersize=4, label=label)
        # Durations are logged in microseconds; the slot budget is millimetres
        # of the same ruler, so the panel works in ms throughout.
        med_ms = [r[2] / 1000.0 for r in rows]
        p99_ms = [r[3] / 1000.0 for r in rows]
        ax_d.plot(depths, med_ms, "o-", color=colour,
                  linewidth=1.6, markersize=4, label=f"{label}, median")
        ax_d.fill_between(depths, med_ms, p99_ms,
                          color=colour, alpha=0.18, linewidth=0)
        ax_d.plot(depths, p99_ms, color=colour, linewidth=0.9,
                  linestyle="--", alpha=0.7, label=f"{label}, p99")

    ax_r.set_ylabel("selected round trip (µs)")
    ax_r.grid(alpha=0.3)
    ax_r.legend(fontsize=8)

    # The slot budget is the reason depth cannot grow without limit, so it
    # belongs on the axis rather than in the caption alone.
    for n, us in SLOT_US.items():
        ax_d.axhline(us / 1000.0, color="0.4", linewidth=0.9, linestyle=":")
        ax_d.annotate(f"rank slot, {n} nodes", (0.99, us / 1000.0),
                      xycoords=("axes fraction", "data"), ha="right",
                      va="bottom", fontsize=7.5, color="0.35")
    ax_d.set_ylabel("burst duration (ms)")
    ax_d.set_xlabel("burst depth (exchanges per sync)")
    ax_d.set_xticks(sorted({r[0] for _, rows in groups for r in rows}))
    ax_d.grid(alpha=0.3)
    ax_d.legend(fontsize=8, loc="upper left")

    fig.tight_layout()
    fig.savefig(a.out, dpi=150)
    print(f"saved -> {a.out}")


if __name__ == "__main__":
    main()
