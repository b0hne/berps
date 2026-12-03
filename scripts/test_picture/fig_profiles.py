#!/usr/bin/env python3
"""The seven evaluation profiles: what one board asks for and gets, over a run.

The profiles are named in every table of the thesis and of the talk, but their
shapes were never shown, and the fleet total hides them: it sits at the cycle's
capacity in almost every profile. Per board the difference is visible.

Each panel is one two-hour run of the second pass, read from announces.csv,
the contracts the boards broadcast. What a board asks for is its announced
slot divided by its period, in frames per cycle (one frame per 123.05 us tick):

  one thin line per board   its own demand; the board of priority 0 is drawn
                            darker, because in the ramps it is the one that
                            grows into the whole cycle.
  the dashed line           the equal share, 268/11 = 24.4 frames, and 268,
                            the whole cycle.

The scale is logarithmic: a node on the slowest multirate step asks for one
frame in thirty cycles, a node at a ramp's peak for 250 in every cycle, and
both have to be readable in the same panel.

Usage:
    python3 scripts/test_picture/fig_profiles.py [--tags=t475,t476,...]
"""
import csv
import glob
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_style  # noqa: E402
from fig_style import plt, save  # noqa: E402

REC = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                   "..", "..", "thesis", "recordings")
CYCLE_US = 33000.0
BIN_S = 20.0

# tag -> (title, what the profile does; kept to one line so the panel label fits)
PROFILES = [
    ("t475", "fixed", "every node the same rate, a full cycle"),
    ("t476", "multirate", "four rates, from every cycle to every 30th"),
    ("t477", "ramp", "demand climbs past the cycle, then folds back"),
    ("t478", "double ramp", "the same fold, twice in the run"),
    ("t479", "breathe", "demand swings around the cycle's capacity"),
    ("t480", "churn", "breathe, and a board reset every five minutes"),
    ("t481", "staircase", "one more node every ten minutes"),
]
TICK_US = 123.05


def run_dir(tag):
    """The recording folder of a tag, the newest if it was recorded more than once."""
    hits = sorted(glob.glob(os.path.join(REC, f"*_test_{tag}_*")))
    if not hits:
        raise SystemExit(f"no recording for {tag}")
    return hits[-1]


def series(path):
    """announces.csv -> (minutes, {board: demand in frames per cycle}, priorities).

    A board announces the slot it wants (est_us) and how often it wants it
    (period), so its demand per cycle is one divided by the other. The bins
    take the median per board; a board that has not joined yet, or is
    rebooting, has no announce in that bin and no point on its line.
    """
    bins, pri = {}, {}
    with open(os.path.join(path, "announces.csv"), errors="replace") as fh:
        for r in csv.DictReader(fh):
            ip = r["ip"]
            b = int(int(r["t_unix_us"]) / 1e6 / BIN_S)
            want = int(r["est_us"]) / TICK_US / max(1, int(r["period"]))
            bins.setdefault(b, {}).setdefault(ip, []).append(want)
            pri[ip] = int(r["pri"])
    if not bins:
        return [], {}, {}
    t0 = min(bins)
    boards = sorted(pri)
    x = [(b - t0) * BIN_S / 60.0 for b in sorted(bins)]
    out = {ip: [] for ip in boards}
    for b in sorted(bins):
        for ip in boards:
            v = sorted(bins[b].get(ip, []))
            out[ip].append(v[len(v) // 2] if v else float("nan"))
    return x, out, pri


def main():
    tags = [p[0] for p in PROFILES]
    for a in sys.argv[1:]:
        if a.startswith("--tags="):
            tags = a.split("=", 1)[1].split(",")
    rows = [p for p in PROFILES if p[0] in tags]

    fig_style.setup()
    fig, axes = plt.subplots(len(rows), 1, figsize=(9.0, 0.74 * len(rows) + 0.8),
                             sharex=True, sharey=True)
    if len(rows) == 1:
        axes = [axes]
    for ax, (tag, name, what) in zip(axes, rows):
        x, per, pri = series(run_dir(tag))
        first = True
        for ip, ys in sorted(per.items(), key=lambda kv: -pri[kv[0]]):
            top = pri[ip] == 0
            ax.plot(x, ys, color="#2a78d6" if top else "#9bb7d4",
                    lw=1.3 if top else 0.8, alpha=1.0 if top else 0.8,
                    zorder=3 if top else 2,
                    label=("priority 0" if top else ("the other ten" if first else None)))
            first = False if not top else first
        ax.axhline(268 / 11.0, color=fig_style.TEXT2, lw=0.8, ls=(0, (4, 3)), zorder=1,
                   label="equal share")
        ax.set_yscale("log")
        ax.set_ylim(0.03, 600)
        ax.set_yticks([0.1, 1, 24, 268])
        ax.set_yticklabels(["0.1", "1", "24", "268"])
        ax.minorticks_off()
        ax.set_ylabel(name, rotation=0, ha="right", va="center", labelpad=31)
        ax.text(0.995, 0.08, what, transform=ax.transAxes, ha="right", va="bottom",
                fontsize=7.5, color=fig_style.TEXT2)
    axes[0].legend(loc="upper left", ncol=3, fontsize=8, bbox_to_anchor=(0.0, 1.35))
    axes[-1].set_xlabel("minutes of the run")
    axes[-1].set_xlim(0, 120)
    # left to right: the profile names, then the quantity, then the scale itself
    fig.subplots_adjust(left=0.24)
    fig.supylabel("frames per cycle one board asks for", fontsize=8.5, x=0.186,
                  color=fig_style.TEXT2)
    save(fig, "fig_profiles")


if __name__ == "__main__":
    main()
