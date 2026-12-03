#!/usr/bin/env python3
"""The fair-share staircase figure: stacked per-node throughput over time.

Reads a staircase recording's sink_ts.csv (1 s cumulative bins) and renders
the stacked-area staircase -- each node's contribution appearing at its
staggered start, colors by priority from berps_nodes, landing on the
exact-fill line. Written for t108 (BERPS_STAGGER_S=600, FIXED-100 at pitch
123.05); works on any recording with the same columns.

Usage:
    python3 scripts/test_picture/fig_staircase.py <recording-dir> [out.png]
"""
import csv
import sys
import os
from collections import defaultdict

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
sys.path.insert(0, os.path.dirname(__file__))
import fig_style  # noqa: E402

fig_style.setup()
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402
import berps_nodes as bn  # noqa: E402

EXACT_FILL_MBIT = 94.2  # 264 ticks x 123.05 us per 33 ms cycle, payload metric


def main(rec_dir, out_path):
    """Render the staircase for one recording directory."""
    rate = defaultdict(dict)
    with open(os.path.join(rec_dir, "sink_ts.csv")) as f:
        for r in csv.DictReader(f):
            rate[r["uid_key"]][float(r["t_s"])] = int(r["cum_bytes"])
    keys = sorted(rate, key=lambda k: bn.PRI_BY_UID.get(k, 99))
    ts = sorted(next(iter(rate.values())))
    grid = np.arange(60, max(ts) - 30, 30.0)
    series = []
    for k in keys:
        tl = rate[k]
        xs = sorted(tl)
        cum = np.interp(grid, xs, [tl[x] for x in xs])
        series.append(np.clip(np.gradient(cum, grid) * 8 / 1e6, 0, None))

    fig, ax = plt.subplots(figsize=(9, 4))
    colors = [bn.color_for_pri(bn.PRI_BY_UID.get(k, 99)) for k in keys]
    labels = [f"pri {bn.PRI_BY_UID.get(k)}" for k in keys]
    ax.stackplot(grid / 60, series, colors=colors, labels=labels,
                 edgecolor="white", linewidth=0.4)
    ax.set_xlabel("run time (min)")
    ax.set_ylabel("aggregate throughput (Mbit/s)")
    ax.set_title("the fair-share staircase: one board joins the load "
                 "every 10 min", fontsize=10)
    ax.set_xlim(0, max(ts) / 60)
    ax.set_ylim(0, 100)
    ax.axhline(EXACT_FILL_MBIT, color="#b0afac", lw=0.8, ls="--")
    ax.annotate(f"{EXACT_FILL_MBIT} = exact fill", xy=(3, EXACT_FILL_MBIT),
                fontsize=8, color="#57565b", va="bottom")
    handles, lbls = ax.get_legend_handles_labels()
    ax.legend(handles[::-1], lbls[::-1], fontsize=7, frameon=False,
              loc="upper left", bbox_to_anchor=(1.005, 1.0))
    fig.tight_layout()
    fig.savefig(out_path, dpi=160)
    print("saved", out_path)


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    out = sys.argv[2] if len(sys.argv) > 2 else "thesis/figures/fig_staircase_t108.png"
    main(sys.argv[1], out)
