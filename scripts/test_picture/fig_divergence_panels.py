#!/usr/bin/env python3
"""Divergence over time, one panel per run, all on the same one-cycle scale.

The claim this figure has to carry is a negative one -- the fleet never
disagrees about its schedule -- and a shared axis tall enough to hold the old
firmware's bursts would flatten every zero into the same line as a run with a
handful of divergent cycles. So every panel gets the same tight y-axis of two
cycles: a single divergent cycle is a visible step, and a flat line means
zero rather than "too small to see".

Three groups, in reading order:
  1. the join race, on the old firmware: the churn runs whose rejoins split
     the fleet for about one epoch each. Their curves leave the top of the
     panel within minutes; the annotation gives the total they reach.
  2. the same workload on the fixed firmware (stamped arrival FIFO + the
     join discipline): the same 24 hardware resets per run, flat on zero.
  3. the undisturbed profiles of the evaluation set, also flat on zero.

Only runs with a nonzero verdict are read from digests.csv (a two-hour
recording is ~100 MB); for the rest the sink's own verdict line is the whole
curve, which also keeps this cheap to render while the fleet is recording.

Usage:
    python3 scripts/test_picture/fig_divergence_panels.py [--with-before]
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

EVENTS = ("with events: resets (dark), staggered starts (light blue)", "#2a78d6", [
    ("t166", "churn, 24 resets"),
    ("t167", "staircase, 10 start-ups"),
])
UNDISTURBED = ("undisturbed", "#3c8a5a", [
    ("t162", "multirate"),
    ("t163", "max load"),
    ("t164", "ramp"),
    ("t165", "breathe"),
    ("t168", "double ramp"),
])
BEFORE = ("the join race, firmware before the fix", "#eb6834", [
    ("t114", "churn, ungated"),
    ("t119", "churn, member-gated"),
    ("t131", "churn, second night"),
])
# default: the evaluation set alone; --with-before prepends the old churn runs
GROUPS = ([BEFORE, EVENTS, UNDISTURBED] if "--with-before" in sys.argv
          else [EVENTS, UNDISTURBED])
YMAX = 2.0


def run_dir(tag):
    hits = sorted(glob.glob(os.path.join(REC, f"*_test_{tag}_*")))
    if not hits:
        raise SystemExit(f"no recording directory for {tag} under {REC}")
    return hits[-1]


def verdict(d):
    """(divergent cycles, run seconds) from the sink's own summary."""
    s = open(os.path.join(d, "sink.txt")).read()
    m = re.search(r"cycles where digests differ\s+([\d,]+)", s)
    t = re.search(r"sink ran ([\d.]+)s", s)
    return (int(m.group(1).replace(",", "")) if m else None,
            float(t.group(1)) if t else 0.0)


def resets(d):
    """Hardware reset instants of a recording, in run minutes (events.txt)."""
    ev = os.path.join(d, "events.txt")
    if not os.path.exists(ev):
        return []
    t0 = None
    with open(os.path.join(d, "digests.csv")) as f:
        next(f)
        t0 = int(next(f).split(",")[0]) * 33e-3
    out = []
    with open(ev) as f:
        for l in f:
            p = l.split()
            if len(p) >= 3 and p[1] == "reset":
                out.append((float(p[0]) - t0) / 60.0)
    return out


def startups(d):
    """Boards that began sending later than a minute into the run (the
    staircase's staggered starts), as run minutes of their first packet."""
    first = {}
    with open(os.path.join(d, "sink_ts.csv")) as f:
        for r in csv.DictReader(f):
            if int(r["cum_pkts"]) > 0 and r["uid_key"] not in first:
                first[r["uid_key"]] = float(r["t_s"])
    return [t / 60.0 for t in first.values() if t > 60.0]


def members(d):
    """status.log -> (minutes, min members seen, max members seen) per poll.

    Every board answers the same poll, so the entries sharing a timestamp are
    one fleet-wide sample. The spread between the lowest and highest answer is
    what matters: all eleven agreeing is a flat line, and a board that has just
    been reset shows up as the minimum dropping while the rest hold.

    @param d: recording directory holding status.log.
    @return: (minutes, lo, hi) lists, one entry per poll instant.
    """
    per = {}
    with open(os.path.join(d, "status.log"), errors="replace") as f:
        for line in f:
            p = line.split()
            if len(p) < 3 or p[2] != "stat":
                continue
            n = next((int(x[2:]) for x in p if x.startswith("n=")), None)
            if n is not None:
                per.setdefault(round(float(p[0]), 1), []).append(n)
    ts = sorted(per)
    if not ts:
        return [], [], []
    t0 = ts[0]
    return ([(t - t0) / 60.0 for t in ts],
            [min(per[t]) for t in ts],
            [max(per[t]) for t in ts])


def curve(d):
    """digests.csv -> (minutes, cumulative divergent). Only for nonzero runs."""
    per = {}
    with open(os.path.join(d, "digests.csv")) as f:
        for r in csv.reader(f):
            if r[0] == "cycle":
                continue
            per.setdefault(int(r[0]), set()).add(r[2])
    cycles = sorted(per)
    c0 = cycles[0]
    xs, ys, n = [0.0], [0], 0
    for c in cycles:
        if len(per[c]) > 1:
            n += 1
            xs.append((c - c0) * 33e-3 / 60.0)
            ys.append(n)
    xs.append((cycles[-1] - c0) * 33e-3 / 60.0)
    ys.append(n)
    return xs, ys, n


def main():
    fig_style.setup()
    rows = sum(len(g[2]) for g in GROUPS)
    total = rows + len(GROUPS) - 1          # a spacer row above every group but the first
    fig, axes = plt.subplots(total, 2, figsize=(9.4, 0.30 * total + 0.95),
                             sharex=True)
    fig.subplots_adjust(left=0.19, right=0.99, top=0.985, bottom=0.10,
                        hspace=0.5, wspace=0.13)
    i = 0
    for gi, (title, color, runs) in enumerate(GROUPS):
        if gi:                                # blank row carrying the heading
            axes[i][1].set_axis_off()
            axes[i][0].set_axis_off()
            axes[i][0].text(0.0, 0.12, title, transform=axes[i][0].transAxes,
                         ha="left", va="bottom", fontsize=8, color=color)
            i += 1
        for k, (tag, label) in enumerate(runs):
            ax, axm = axes[i][0], axes[i][1]
            d = run_dir(tag)
            n, secs = verdict(d)
            ax.set_ylim(-0.2, YMAX)
            ax.set_xlim(0, 122)
            ax.grid(False)
            ax.axhline(1, color=fig_style.GRID, lw=0.6, zorder=0)
            ax.set_yticks([0, 2])
            ax.set_yticklabels(["0", "2"], fontsize=6.5)
            ax.tick_params(axis="y", length=2, pad=2)
            ax.tick_params(axis="x", labelsize=7.5, length=2)
            if gi == 0 and k == 0:
                ax.text(0.0, 1.5, title, transform=ax.transAxes,
                        ha="left", va="bottom", fontsize=8, color=color)
                axm.text(0.0, 1.5,
                         "if a poll catches a reset: peers 10, "
                         "rebooting board 0 (\u25bc)",
                         transform=axm.transAxes, ha="left", va="bottom",
                         fontsize=8, color=color)
            if n:
                xs, ys, parsed = curve(d)
                if parsed != n:
                    raise SystemExit(f"{tag}: parsed {parsed} != sink {n}")
                ax.step(xs, ys, where="post", color=color, lw=1.4)
                cross = next(x for x, y in zip(xs, ys) if y >= YMAX)
                ax.annotate("", (cross, YMAX + 0.5), (cross, YMAX - 0.25),
                            arrowprops=dict(arrowstyle="-|>", color=color,
                                            lw=1.1, shrinkA=0, shrinkB=0),
                            annotation_clip=False)
                ax.text(cross + 2.5, YMAX - 0.15, f"{n:,}", color=color,
                        fontsize=7.5, va="top", ha="left")
            else:
                ax.plot([0, secs / 60.0], [0, 0], color=color, lw=1.6,
                        solid_capstyle="butt")
            for t_min in resets(d):
                ax.plot([t_min], [YMAX - 0.05], marker="v", ms=4,
                        color=fig_style.TEXT, clip_on=False, zorder=5)
            for t_min in startups(d):
                ax.plot([t_min], [YMAX - 0.05], marker="v", ms=4,
                        color="#8fc1ee", clip_on=False, zorder=5)
                ax.text(121, 0.6, "0", color=fig_style.TEXT2, fontsize=7.5,
                        va="center", ha="right")
            xs_m, lo, hi = members(d)
            # Zoomed to 9..11: a rejoin costs the fleet ONE member for about
            # two seconds, and on a 0..11 axis that 1/11 step is invisible.
            # The handful of samples where the rebooting board answers about
            # itself land at 0, far below the floor, and are drawn as markers
            # on it rather than allowed to set the scale.
            axm.set_ylim(8.6, 11.45)
            axm.set_xlim(0, 122)
            axm.grid(False)
            axm.axhline(11, color=fig_style.GRID, lw=0.6, zorder=0)
            axm.set_yticks([9, 11])
            axm.set_yticklabels(["9", "11"], fontsize=6.5)
            axm.tick_params(axis="y", length=2, pad=2)
            axm.tick_params(axis="x", labelsize=7.5, length=2)
            if xs_m:
                # Off-scale samples keep their stem: the trace plunges to the
                # floor and is clipped there, and the marker sits on it as the
                # head, so a sample the panel cannot show still reads as a
                # sample rather than as a gap.
                axm.fill_between(xs_m, lo, hi, color=color, alpha=0.35, lw=0,
                                 step="post")
                axm.step(xs_m, lo, where="post", color=color, lw=1.0)
                for x, y in zip(xs_m, lo):
                    if y < 8.6:
                        axm.plot([x], [8.95], marker="v", ms=4, color=color,
                                 zorder=5)
                n_off = sum(1 for y in lo if y < 8.6)
                if n_off:
                    print(f"  {tag}: {n_off} poll(s) with the rebooting "
                          f"board answering before it had rejoined")
            ax.text(-0.045, 0.35, f"{tag}  {label}", transform=ax.transAxes,
                    ha="right", va="center", fontsize=7.5,
                    color=fig_style.TEXT)
            i += 1
    axes[-1][0].set_xlabel("run time [min]", fontsize=8.5)
    axes[-1][1].set_xlabel("run time [min]", fontsize=8.5)
    fig.text(0.012, 0.53, "divergent cycles, cumulative", rotation=90,
             va="center", ha="center", fontsize=8.5, color=fig_style.TEXT)
    fig.text(0.585, 0.53, "members seen", rotation=90, va="center",
             ha="center", fontsize=8.5, color=fig_style.TEXT)
    save(fig, "fig_divergence_panels" + ("_before" if "--with-before" in sys.argv else ""))


if __name__ == "__main__":
    main()
