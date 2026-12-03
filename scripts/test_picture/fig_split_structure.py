#!/usr/bin/env python3
"""Who held which schedule during each split-brain burst: the anatomy of the
join race on the old firmware, one matrix per run.

Columns are the divergence bursts of a churn run (consecutive divergent
cycles), rows the eleven boards by priority. A cell's colour is the schedule
the board reported at the burst's middle cycle, ranked by how many boards
shared it: the largest group, the second, a third. A marker names the board
whose hardware reset preceded the burst. Every burst of the old firmware is
a three-way split -- a block that admitted the rejoiner on time, a block
that learned an epoch late, and the rejoiner with its private view -- which
is what the arrival-time booking and the join discipline removed.

Usage:
    python3 scripts/test_picture/fig_split_structure.py t119 [t114 t131 ...]
"""
import csv
import glob
import os
import sys
from collections import Counter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_style  # noqa: E402
from fig_style import plt, save, PRI_BY_UID  # noqa: E402

REC = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                   "..", "..", "thesis", "recordings")
CYC = 0.033
COLORS = ["#2a78d6", "#eb6834", "#3c8a5a", "#8a8987"]   # group rank 0,1,2,3+
ABSENT = "#e8e7e3"


def run_dir(tag):
    hits = sorted(glob.glob(os.path.join(REC, f"*_test_{tag}_*")))
    if not hits:
        raise SystemExit(f"no recording directory for {tag}")
    return hits[-1]


def bursts_of(d):
    per = {}
    with open(os.path.join(d, "digests.csv")) as f:
        for r in csv.reader(f):
            if r[0] == "cycle":
                continue
            per.setdefault(int(r[0]), {})[r[1]] = r[2]
    cycles = sorted(per)
    c0 = cycles[0]
    div = [c for c in cycles
           if len(per[c]) >= 2 and len(set(per[c].values())) > 1]
    bursts = []
    for c in div:
        if bursts and c - bursts[-1][-1] <= 3:
            bursts[-1].append(c)
        else:
            bursts.append([c])
    t0 = c0 * CYC
    evs = []
    with open(os.path.join(d, "events.txt")) as f:
        for l in f:
            p = l.split()
            if len(p) >= 3 and p[1] == "reset":
                evs.append((float(p[0]) - t0, int(p[2][3:])))
    out = []
    for b in bursts:
        mid = b[len(b) // 2]
        seen = per[mid]
        rank = {h: i for i, (h, _) in
                enumerate(Counter(seen.values()).most_common())}
        cell = {PRI_BY_UID[u]: rank[h] for u, h in seen.items()}
        t_min = (b[0] - c0) * CYC / 60.0
        # the reset that preceded this burst (within 20 s)
        rej = [p for t, p in evs if 0 <= t_min * 60 - t <= 20]
        out.append((t_min, len(b), cell, rej,
                    sorted(Counter(cell.values()).values(), reverse=True)))
    return out


def main():
    tags = sys.argv[1:] or ["t119"]
    fig_style.setup()
    data = {t: bursts_of(run_dir(t)) for t in tags}
    widths = [max(len(data[t]), 1) for t in tags]
    fig, axes = plt.subplots(1, len(tags), figsize=(0.42 * sum(widths) + 1.6 * len(tags), 4.0),
                             gridspec_kw={"width_ratios": widths}, squeeze=False)
    for ax, tag in zip(axes[0], tags):
        bl = data[tag]
        ax.set_xlim(-0.5, len(bl) - 0.5)
        ax.set_ylim(10.5, -0.5)
        ax.set_yticks(range(11))
        ax.set_yticklabels([f"pri{p}" for p in range(11)], fontsize=7.5)
        ax.set_xticks(range(len(bl)))
        ax.set_xticklabels([f"{t:.0f} min\n{n} cyc\n" + "|".join(map(str, sizes))
                            for t, n, cell, rej, sizes in bl], fontsize=6.5)
        ax.grid(False)
        ax.tick_params(length=0)
        for spine in ax.spines.values():
            spine.set_visible(False)
        for j, (t, n, cell, rej, sizes) in enumerate(bl):
            for p in range(11):
                col = COLORS[min(cell[p], 3)] if p in cell else ABSENT
                ax.add_patch(plt.Rectangle((j - 0.42, p - 0.42), 0.84, 0.84,
                                           color=col, lw=0))
                if p in rej:
                    ax.plot([j], [p], marker="v", ms=5, color="white",
                            markeredgecolor=fig_style.TEXT, mew=0.8, zorder=5)
        total = sum(n for _, n, *_ in bl)
        ax.set_title(f"{tag}: {len(bl)} bursts, {total} divergent cycles",
                     fontsize=8.5, loc="left")
        for t, n, cell, rej, sizes in bl:
            print(f"  {tag} {t:6.1f} min {n:3d} cycles  groups {sizes}  rejoiner {rej}  "
                  + "  ".join(f"g{g}:{[p for p in range(11) if cell.get(p) == g]}"
                              for g in sorted(set(cell.values()))))
    handles = [plt.Rectangle((0, 0), 1, 1, color=COLORS[i]) for i in range(3)]
    handles.append(plt.Rectangle((0, 0), 1, 1, color=ABSENT))
    fig.legend(handles, ["largest group", "second group", "third group",
                         "not reporting"], loc="lower center", ncol=4,
               fontsize=7.5, frameon=False, bbox_to_anchor=(0.5, -0.02))
    fig.subplots_adjust(bottom=0.24, top=0.9, wspace=0.35)
    save(fig, "fig_split_structure_" + "_".join(tags))


if __name__ == "__main__":
    main()
