#!/usr/bin/env python3
"""fig_loss_map_poisson.py -- the Poisson loss map so far: measured loss rate per spread and load (2026-09-25).

Reads thesis/recordings/poisson_results.tsv (one row per 5-minute probe, written by poisson_fill.py) and
the queue model's prior (poisson_prior.json). Measured probes are dots coloured by their loss rate on a
single-hue sequential scale (darker = more loss); probes without loss are hollow and only bound the
rate (< 3 / frames sent). The model's rate appears as thin grey contours for orientation.
Writes thesis/recordings/poisson_map.png and, in the style of fig_loss_map_3d_full.py, the 3-D view
thesis/recordings/poisson_map_3d.png: height = log10 of the loss rate, so the small rates near the
edge stay visible; probes without loss lie as rings on the floor; the model is a faint wireframe.
"""
import csv
import json
import math
import os

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.colors import LinearSegmentedColormap, Normalize  # noqa: E402
import numpy as np  # noqa: E402

REC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "thesis", "recordings")
RESULTS = os.path.join(REC, "poisson_results.tsv")
PRIOR = os.path.join(REC, "poisson_prior.json")
OUT = os.path.join(REC, "poisson_map.png")
OUT3D = os.path.join(REC, "poisson_map_3d.png")
FIGS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "thesis", "figures")
Z_FLOOR = -7.0            # log10 loss rate of the floor: "no loss seen in 5 min"
SURFACE, INK, MUTED, GRID = "#fcfcfb", "#0b0b0b", "#6b6b6b", "#e4e4e2"
BLUES = ["#cde2fb", "#9ec5f4", "#6da7ec", "#3987e5", "#256abf", "#184f95", "#0d366b"]   # sequential 100..700
LOG_MIN, LOG_MAX = -7.0, -0.5


def load():
    """Measured probes as lists (spread, frames, rate, sent)."""
    if not os.path.exists(RESULTS):
        return []
    with open(RESULTS) as f:
        return [(int(r["spread"]), int(r["frames"]), float(r["rate"]), int(r["sent_after_10s"]))
                for r in csv.DictReader(f, delimiter="\t")]


def main():
    """Draw the map and write the PNG."""
    rows = load()
    cmap = LinearSegmentedColormap.from_list("seqblue", BLUES)
    norm = Normalize(LOG_MIN, LOG_MAX)
    fig, ax = plt.subplots(figsize=(9.5, 6.2), dpi=150, facecolor=SURFACE)
    ax.set_facecolor(SURFACE)
    # the model, as recessive contours
    if os.path.exists(PRIOR):
        with open(PRIOR) as f:
            grid = {tuple(map(int, k.split(","))): v for k, v in json.load(f).items()}
        ws = sorted({k[0] for k in grid}); fs = sorted({k[1] for k in grid})
        z = np.array([[math.log10(max(grid[(w, fr)], 1e-9)) for w in ws] for fr in fs])
        cs = ax.contour(ws, fs, z, levels=[-6, -4, -2], colors=MUTED, linewidths=0.8, linestyles="--")
        ax.clabel(cs, fmt={-6: "model 1e-6", -4: "model 1e-4", -2: "model 1e-2"}, fontsize=7, colors=MUTED)
    lossy = [r for r in rows if r[2] > 0]
    clean = [r for r in rows if r[2] == 0]
    if clean:
        ax.scatter([r[0] for r in clean], [r[1] for r in clean], s=64, facecolors=SURFACE, edgecolors=MUTED,
                   linewidths=1.6, zorder=3, label="no loss in 5 min (rate < 3 / frames sent)")
    if lossy:
        sc = ax.scatter([r[0] for r in lossy], [r[1] for r in lossy], s=72,
                        c=[math.log10(r[2]) for r in lossy], cmap=cmap, norm=norm,
                        edgecolors=SURFACE, linewidths=1.5, zorder=4, label="loss (colour = rate)")
    sm = plt.cm.ScalarMappable(cmap=cmap, norm=norm)
    cb = fig.colorbar(sm, ax=ax, pad=0.02)
    cb.set_label("lost frames per frame sent (log10)", color=INK)
    cb.outline.set_visible(False)
    ax.set_xlim(-3, 103); ax.set_ylim(197, 271)
    ax.set_xlabel("spread W: each board's random burst start lies within W % of the cycle", color=INK)
    ax.set_ylabel("load, frames per cycle (268 = the full cycle)", color=INK)
    n = len(rows)
    ax.set_title(f"Poisson loss map: {n} probe{'s' if n != 1 else ''} of 5 min so far "
                 f"({len(lossy)} with loss, {len(clean)} without)", color=INK, loc="left", fontsize=11)
    ax.grid(color=GRID, linewidth=0.6); ax.set_axisbelow(True)
    for s in ax.spines.values():
        s.set_color(GRID)
    ax.tick_params(colors=MUTED)
    if rows:
        ax.legend(loc="lower left", frameon=False, fontsize=8, labelcolor=INK)
    fig.tight_layout()
    fig.savefig(OUT, facecolor=SURFACE)
    print(OUT)


def main3d():
    """The same probes as a 3-D height map (log10 loss rate over spread and load)."""
    rows = load()
    fig = plt.figure(figsize=(7.4, 5.6), dpi=150, facecolor=SURFACE)
    ax = fig.add_subplot(projection="3d")
    ax.set_facecolor(SURFACE)
    for axis in (ax.xaxis, ax.yaxis, ax.zaxis):
        axis.set_pane_color((1, 1, 1, 0))
        axis._axinfo["grid"]["color"] = GRID
        axis._axinfo["grid"]["linewidth"] = 0.5
    fp, ff = np.meshgrid([0, 100], [200, 268])
    ax.plot_surface(fp, ff, np.full_like(fp, Z_FLOOR, dtype=float), color="#dfe3e8", alpha=0.5,
                    linewidth=0, shade=False)
    if os.path.exists(PRIOR):
        with open(PRIOR) as f:
            grid = {tuple(map(int, k.split(","))): v for k, v in json.load(f).items()}
        ws = sorted({k[0] for k in grid}); fs = sorted({k[1] for k in grid})
        W, F = np.meshgrid(ws, fs)
        Z = np.array([[max(math.log10(max(grid[(w, fr)], 1e-12)), Z_FLOOR) for w in ws] for fr in fs])
        ax.plot_wireframe(W, F, Z, color=MUTED, linewidth=0.4, alpha=0.45)
    lossy = [r for r in rows if r[2] > 0]
    clean = [r for r in rows if r[2] == 0]
    cmap = LinearSegmentedColormap.from_list("seqblue", BLUES)
    norm = Normalize(LOG_MIN, LOG_MAX)
    for w, f, rate, _ in lossy:
        ax.plot([w, w], [f, f], [Z_FLOOR, math.log10(rate)], color=BLUES[3], linewidth=0.8, alpha=0.7)
    if lossy:
        ax.scatter([r[0] for r in lossy], [r[1] for r in lossy], [math.log10(r[2]) for r in lossy], s=26,
                   c=[math.log10(r[2]) for r in lossy], cmap=cmap, norm=norm, edgecolors=SURFACE,
                   linewidths=0.6, depthshade=False)
    if clean:
        ax.scatter([r[0] for r in clean], [r[1] for r in clean], [Z_FLOOR] * len(clean), s=30,
                   facecolors=SURFACE, edgecolors=BLUES[4], linewidths=1.0, depthshade=False)
    ax.set_xlim(0, 100); ax.set_ylim(200, 268); ax.set_zlim(Z_FLOOR, 0)
    ax.set_zticks([-7, -6, -5, -4, -3, -2, -1, 0])
    ax.set_zticklabels(["floor", "1e-6", "1e-5", "1e-4", "1e-3", "1e-2", "1e-1", "1"])
    ax.set_xlabel("spread W [%]", labelpad=4, color=INK)
    ax.set_ylabel("load [frames/cycle]", labelpad=8, color=INK)
    ax.tick_params(labelsize=7, pad=1, colors=MUTED)
    ax.view_init(elev=28, azim=-105)
    ax.set_box_aspect((1.0, 1.0, 0.7))
    from matplotlib.lines import Line2D
    ax.legend(handles=[Line2D([], [], color=BLUES[4], linestyle="none", marker="o", markersize=5,
                              label="loss (height = rate, log scale)"),
                       Line2D([], [], color=BLUES[4], linestyle="none", marker="o", markersize=5,
                              markerfacecolor=SURFACE, label="no loss in 5 min"),
                       Line2D([], [], color=MUTED, linewidth=0.8, label="queue model")],
              loc="upper left", fontsize=7.5, frameon=False, labelcolor=INK)
    fig.text(0.02, 0.97, f"Poisson loss map, 3-D: {len(rows)} probes of 5 min "
             f"({len(lossy)} with loss, {len(clean)} without)", fontsize=10, color=INK, va="top")
    fig.text(0.02, 0.5, "loss per frame sent", rotation=90, va="center", fontsize=9, color=INK)
    fig.subplots_adjust(left=0.04, right=1.0, bottom=0.0, top=0.95)
    fig.savefig(OUT3D, facecolor=SURFACE)
    print(OUT3D)
    pdf = os.path.join(FIGS, "fig_loss_map_poisson_3d.pdf")
    fig.savefig(pdf, facecolor=SURFACE)
    print(pdf)


if __name__ == "__main__":
    main()
    main3d()
    import fig_loss_map_poisson_3d   # the two views in the deterministic map's styles (dots, bars)
    fig_loss_map_poisson_3d.main()
