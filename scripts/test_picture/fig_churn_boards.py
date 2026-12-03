#!/usr/bin/env python3
"""Churn seen per board: one row per board, its own resets marked, its own
divergence as the line.

For every cycle the sink's digests give a majority schedule; a board counts
one divergent cycle whenever its own digest differs from that majority. The
row is that count, cumulative over run time, on a two-cycle axis, so a split
brain -- the board rejoining with a private view of the fleet, or the fleet
admitting it late -- shows as a step at the reset marker of that row (or of
another row: a late-learning block steps on the rows of the boards that
learned late). A flat line through every marker is the absence of the
phenomenon, at one-cycle resolution.

Reset instants come from the run's events.txt (the ST-LINK reset commands);
each board's time from reset to its first reported digest is printed as the
rejoin time.

Usage:
    python3 scripts/test_picture/fig_churn_boards.py t166 [t119 ...]
"""
import csv
import glob
import os
import statistics as st
import sys
from collections import Counter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_style  # noqa: E402
from fig_style import plt, save, PRI_BY_UID  # noqa: E402

REC = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                   "..", "..", "thesis", "recordings")
YMAX = 2.0
CYC = 0.033


def run_dir(tag):
    hits = sorted(glob.glob(os.path.join(REC, f"*_test_{tag}_*")))
    if not hits:
        raise SystemExit(f"no recording directory for {tag}")
    return hits[-1]


def per_board_divergence(d):
    """digests.csv -> t0 [s], last cycle, per-cycle digests, per-board series,
    per-board counts, and the bursts with their group sizes.

    A board counts a divergent cycle when it is outside a STRICT majority: a
    digest shared by more than half of that cycle's reporters. When no such
    majority exists (a 5/5/1 split, say) every reporter counts, which is the
    truthful reading -- the fleet had no agreed schedule in that cycle."""
    per = {}
    with open(os.path.join(d, "digests.csv")) as f:
        for r in csv.reader(f):
            if r[0] == "cycle":
                continue
            per.setdefault(int(r[0]), {})[r[1]] = r[2]
    cycles = sorted(per)
    c0 = cycles[0]
    series, count, bursts = {}, Counter(), []
    for c in cycles:
        seen = per[c]
        if len(seen) < 2 or len(set(seen.values())) == 1:
            continue
        groups = Counter(seen.values())
        top, n_top = groups.most_common(1)[0]
        majority = top if 2 * n_top > len(seen) else None
        for u, h in seen.items():
            if h != majority:
                count[u] += 1
                series.setdefault(u, [(0.0, 0)]).append(
                    ((c - c0) * CYC / 60.0, count[u]))
        sizes = sorted(groups.values(), reverse=True)
        if bursts and c - bursts[-1][1] <= 3:
            bursts[-1][1] = c
            bursts[-1][2] = max(bursts[-1][2], sizes, key=len)
        else:
            bursts.append([c, c, sizes])
    return c0 * CYC, cycles[-1], per, series, count, bursts


def resets(d, t0):
    out = []
    with open(os.path.join(d, "events.txt")) as f:
        for l in f:
            p = l.split()
            if len(p) >= 3 and p[1] == "reset":
                out.append((int(p[2][3:]), float(p[0]) - t0))
    return out


def rejoin_times(per, c0_s, evs, uid_of_pri):
    """seconds from each reset to the board's first digest after its absence:
    from the reset instant, find the first cycle the board is missing from
    (it still reports for a few cycles until the reset takes hold), then the
    first cycle it reports again."""
    out = []
    last = max(per)
    for pri, t in evs:
        u = uid_of_pri[pri]
        c = int((c0_s + t) / CYC)
        while c <= last and (c in per and u in per[c]):
            c += 1                      # still reporting: not down yet
        while c <= last and not (c in per and u in per[c]):
            c += 1                      # absent
        if c <= last:
            out.append((pri, t, c * CYC - (c0_s + t)))
    return out


def draw(tag, ax_rows, color):
    d = run_dir(tag)
    c0_s, c_last, per, series, count, bursts = per_board_divergence(d)
    evs = resets(d, c0_s)
    uid_of_pri = {p: u for u, p in PRI_BY_UID.items()}
    rj = rejoin_times(per, c0_s, evs, uid_of_pri)
    total_min = (c_last * CYC - c0_s) / 60.0
    for pri in range(11):
        ax = ax_rows[pri]
        u = uid_of_pri[pri]
        ax.set_ylim(-0.25, YMAX)
        ax.set_xlim(0, 122)
        ax.grid(False)
        ax.axhline(1, color=fig_style.GRID, lw=0.6, zorder=0)
        ax.set_yticks([0, 2])
        ax.set_yticklabels(["0", "2"], fontsize=6)
        ax.tick_params(axis="y", length=2, pad=1.5)
        ax.tick_params(axis="x", labelsize=7, length=2)
        n = count.get(u, 0)
        if n:
            xs, ys = zip(*series[u])
            xs = list(xs) + [total_min]
            ys = list(ys) + [n]
            ax.step(xs, ys, where="post", color=color, lw=1.3)
            ax.text(121, YMAX - 0.15, f"{n}", color=color, fontsize=7,
                    va="top", ha="right")
        else:
            ax.plot([0, total_min], [0, 0], color=color, lw=1.5)
            ax.text(121, 0.6, "0", color=fig_style.TEXT2, fontsize=7,
                    va="center", ha="right")
        for p, t in evs:
            if p == pri:
                ax.plot([t / 60.0], [YMAX - 0.05], marker="v", ms=4.5,
                        color=fig_style.TEXT, clip_on=False, zorder=5)
        ax.text(-0.03, 0.4, f"pri{pri}", transform=ax.transAxes, ha="right",
                va="center", fontsize=7.5, color=fig_style.TEXT)
    for c_a, c_b, sizes in bursts:      # group sizes above the top row
        x = (c_a * CYC - c0_s) / 60.0
        ax_rows[0].annotate("|".join(str(n) for n in sizes), (x, YMAX),
                            xytext=(0, 9), textcoords="offset points",
                            ha="center", va="bottom", fontsize=6.5,
                            color=color, annotation_clip=False)
    ax_rows[-1].set_xlabel("run time [min]", fontsize=8)
    ax_rows[0].set_title(f"{tag}: {len(evs)} resets, {sum(count.values())} "
                         f"board-cycles outside a majority", fontsize=8.5,
                         loc="left", color=color, pad=14)
    if rj:
        secs = [x[2] for x in rj]
        print(f"  {tag}: {len(evs)} resets; per-board divergent cycles "
              f"{dict(sorted((PRI_BY_UID[u], c) for u, c in count.items()))}; "
              f"rejoin (reset -> first digest) min {min(secs):.2f} s, median "
              f"{st.median(secs):.2f} s, max {max(secs):.2f} s")


def main():
    tags = sys.argv[1:] or ["t166"]
    fig_style.setup()
    ncol = len(tags)
    fig, axes = plt.subplots(11, ncol, figsize=(5.9 if ncol == 1 else 8.6,
                                                 0.30 * 11 + 1.0),
                             sharex=True, squeeze=False)
    fig.subplots_adjust(left=0.10 if ncol == 1 else 0.075, right=0.985,
                        top=0.93, bottom=0.10, hspace=0.45, wspace=0.16)
    OLD_FIRMWARE = {"t106", "t114", "t119", "t131"}   # the join race: orange
    for j, tag in enumerate(tags):
        draw(tag, [axes[i][j] for i in range(11)],
             "#eb6834" if tag in OLD_FIRMWARE else "#2a78d6")
    save(fig, "fig_churn_boards_" + "_".join(tags))


if __name__ == "__main__":
    main()
