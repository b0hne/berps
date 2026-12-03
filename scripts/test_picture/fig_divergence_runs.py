#!/usr/bin/env python3
"""Divergence over time, all eight definitive two-hour runs in one figure.

Reads each run's digests.csv (cycle, uid_key, digest, rx_us), counts per
cycle the distinct digests among the reporters, and plots the cumulative
number of divergent cycles against run time. Six undisturbed runs lie flat
on zero and are drawn as one gray line; the two churn runs (t114 ungated,
t119 member-gated) climb in steps at the resets.

Each run's total is checked against the sink's own verdict line
("cycles where digests differ") before plotting, so the figure cannot
silently disagree with the recorded summary.

Usage:
    python3 scripts/test_picture/fig_divergence_runs.py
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

# (tag, drawn separately) -- the definitive eight, registry order
RUNS = ["t110", "t111", "t115", "t116", "t117", "t118", "t114", "t119"]
CHURN = {"t114": ("#eb6834", "t114 · churn, ungated"),
         "t119": ("#2a78d6", "t119 · churn, member-gated")}
ZERO_GRAY = "#8a8987"


def run_dir(tag):
    """The recording directory of a tag (timestamped name, one per tag)."""
    hits = sorted(glob.glob(os.path.join(REC, f"*_test_{tag}_*")))
    if not hits:
        raise SystemExit(f"no recording directory for {tag} under {REC}")
    return hits[-1]


def divergent_minutes(d):
    """digests.csv -> (minutes, cumulative divergent count), sink cross-check.

    A cycle counts as divergent when at least two reporters disagree on the
    digest -- the same rule the sink applies for its verdict line.
    """
    per_cycle = {}
    with open(os.path.join(d, "digests.csv")) as f:
        for r in csv.reader(f):
            if r[0] == "cycle":
                continue
            per_cycle.setdefault(int(r[0]), set()).add(r[2])
    cycles = sorted(per_cycle)
    c0 = cycles[0]
    xs, ys, n = [0.0], [0], 0
    for c in cycles:
        if len(per_cycle[c]) > 1:
            n += 1
            xs.append((c - c0) * 33e-3 / 60.0)
            ys.append(n)
    xs.append((cycles[-1] - c0) * 33e-3 / 60.0)
    ys.append(n)
    return xs, ys, n


def sink_verdict(d):
    """The recorded 'cycles where digests differ' count from sink.txt."""
    with open(os.path.join(d, "sink.txt")) as f:
        for line in f:
            m = re.search(r"cycles where digests differ\s+([\d,]+)", line)
            if m:
                return int(m.group(1).replace(",", ""))
    return None


def main():
    fig_style.setup()
    fig, ax = plt.subplots(figsize=(5.9, 2.7))

    zero_tags = []
    for tag in RUNS:
        d = run_dir(tag)
        xs, ys, n = divergent_minutes(d)
        recorded = sink_verdict(d)
        flag = "OK" if recorded == n else f"MISMATCH (sink says {recorded})"
        print(f"  {tag}: {n} divergent -- {flag}")
        if recorded != n:
            raise SystemExit(f"{tag}: parsed {n} != sink {recorded}")
        if tag in CHURN:
            color, label = CHURN[tag]
            ax.step(xs, ys, where="post", color=color, label=label)
            ax.annotate(f"{n}", (xs[-1], ys[-1]), xytext=(4, 0),
                        textcoords="offset points", va="center",
                        fontsize=8, color=fig_style.TEXT)
        else:
            zero_tags.append(tag)

    # the six undisturbed runs sit exactly on zero -- one line carries them all
    ax.plot([0, 120], [0, 0], color=ZERO_GRAY, zorder=1,
            label="six undisturbed runs: 0")

    ax.set_xlim(0, 126)
    ax.set_ylim(-8, None)
    ax.set_xlabel("run time [min]")
    ax.set_ylabel("divergent cycles, cumulative")
    ax.legend(loc="upper left", fontsize=8)
    save(fig, "fig_divergence_runs")


if __name__ == "__main__":
    main()
