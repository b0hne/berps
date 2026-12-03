#!/usr/bin/env python3
"""The Poisson loss map in the two styles of the deterministic map.

  poisson_map_3d_full.png   like fig_loss_map_3d_full.py: dots at their loss (%), rings on the floor
                            for probes without loss, grey zero-loss floor, same camera
  poisson_map_bars.png      like fig_loss_map_bars.py: one bar per probe, height = loss (%), single-hue
                            fill keyed to the bar's own height, rings for probes without loss

x = spread W (%): each board's random burst start lies within W % of the cycle, fresh every cycle;
y = load (frames per cycle); height = fleet loss in % of the frames sent after the first 10 s.
Linear in %, as the deterministic figures are: rates of 1e-5 and below are invisible at this scale;
the log-scale view is poisson_map_3d.png (fig_loss_map_poisson.py). Both images go to
thesis/recordings/ (not thesis/figures: placement in the thesis is the LaTeX side's call).
"""
import datetime
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_style  # noqa: E402
from fig_style import plt  # noqa: E402
from matplotlib.colors import LinearSegmentedColormap  # noqa: E402
from matplotlib.lines import Line2D  # noqa: E402
from matplotlib.patches import Patch  # noqa: E402
import fig_loss_map_poisson as flp  # noqa: E402

MEASURED = "#2a78d6"
FLOOR_COLOR = "#dfe3e8"
RAMP = LinearSegmentedColormap.from_list("loss", ["#dbe8f7", "#2a78d6", "#0e3560"])
F_LO, F_HI = 200, 268
BAR_W, BAR_D = 2.3, 1.6          # footprint of one bar: spread %, frames
LOSS_TOP = 20.0                  # loss drawn in the darkest blue; fig_loss_map_bars.shared_scale() uses it too


def points():
    """Probes as dicts: spread, frames, loss (%), lossy."""
    return [{"w": w, "f": f, "loss": 100.0 * r, "lossy": r > 0} for w, f, r, _ in flp.load()]


def panes(ax, grid=True):
    """Transparent panes; the backdrop grid only where the figure it copies has one."""
    for axis in (ax.xaxis, ax.yaxis, ax.zaxis):
        axis.set_pane_color((1, 1, 1, 0))
        axis._axinfo["grid"]["color"] = fig_style.GRID
        axis._axinfo["grid"]["linewidth"] = 0.5 if grid else 0


def full(pts, stamp):
    """Dots over the whole plane, the style of fig_loss_map_3d_full.py."""
    fig = plt.figure(figsize=(6.4, 4.9))
    ax = fig.add_subplot(projection="3d")
    fig.subplots_adjust(left=0.06, right=1.0, bottom=0.0, top=1.0)
    ax.set_box_aspect((1.0, 1.0, 0.62))
    panes(ax)
    fp, ff = np.meshgrid([0, 100], [F_LO, F_HI])
    ax.plot_surface(fp, ff, np.zeros_like(fp, dtype=float), color=FLOOR_COLOR, alpha=0.5, linewidth=0, shade=False)
    lossy = [p for p in pts if p["lossy"]]
    clean = [p for p in pts if not p["lossy"]]
    if lossy:
        ax.scatter([p["w"] for p in lossy], [p["f"] for p in lossy], [p["loss"] for p in lossy], s=13,
                   color=MEASURED, edgecolors=fig_style.SURFACE, linewidths=0.4, depthshade=False)
    if clean:
        ax.scatter([p["w"] for p in clean], [p["f"] for p in clean], [0] * len(clean), s=18,
                   facecolors=fig_style.SURFACE, edgecolors=MEASURED, linewidths=0.9, depthshade=False)
    ax.set_xlim(0, 100); ax.set_ylim(F_LO, F_HI); ax.set_zlim(0, 21); ax.set_zticks([0, 5, 10, 15, 20])
    ax.set_xlabel("spread W [%]", labelpad=4); ax.set_ylabel("load [frames/cycle]", labelpad=8)
    ax.tick_params(labelsize=7, pad=1)
    ax.view_init(elev=28, azim=-105)
    ax.legend(handles=[Line2D([], [], color=MEASURED, linestyle="none", marker="o", markersize=4.5, label="measured loss"),
                       Line2D([], [], color=MEASURED, linestyle="none", marker="o", markersize=4.5,
                              markerfacecolor=fig_style.SURFACE, label="no loss in 5 min")],
              loc="upper right", fontsize=7.5, bbox_to_anchor=(0.99, 0.9))
    fig.text(0.015, 0.50, "loss [%]", rotation=90, va="center", ha="left", fontsize=9, color=fig_style.TEXT)
    fig.text(0.06, 0.99, f"Poisson loss map: {len(pts)} probes of 5 min", fontsize=10, color=fig_style.TEXT, va="top")
    fig.text(0.06, 0.955, f"random burst start per board and cycle, {sum(p['lossy'] for p in pts)} of {len(pts)} "
             f"probes lossy · {stamp}", fontsize=7.5, color=fig_style.TEXT2, va="top")
    out = os.path.join(flp.REC, "poisson_map_3d_full.png")
    fig.savefig(out, dpi=200); plt.close(fig); print(out)


def bar_floor(ax):
    """The floor of the bar charts: the grey zero-loss plane of the dot view, with grid lines at the
    axis ticks, drawn on the floor only so the walls stay clear.

    Shared with fig_loss_map_bars.shared_scale(), so both maps sit in one frame.

    Args:
        ax: a 3-D axis made with computed_zorder=False (the floor goes below everything, by hand).
    """
    panes(ax, grid=False)
    fp, ff = np.meshgrid([0, 100], [F_LO - 4, F_HI])
    ax.plot_surface(fp, ff, np.zeros_like(fp, dtype=float), color=FLOOR_COLOR, alpha=0.5, linewidth=0, shade=False, zorder=0)
    for x in range(0, 101, 20):
        ax.plot([x, x], [F_LO - 4, F_HI], [0, 0], color=fig_style.GRID, linewidth=0.6, zorder=1)
    for y in range(F_LO, F_HI + 1, 10):
        ax.plot([0, 100], [y, y], [0, 0], color=fig_style.GRID, linewidth=0.6, zorder=1)


def bar_axes(ax, xlabel):
    """Limits, labels and camera of the bar charts, set after the data is drawn.

    Args:
        ax: the 3-D axis.
        xlabel: the label of the spread axis (spread W or phase p).
    """
    ax.set_xlim(0, 100); ax.set_ylim(F_LO - 4, F_HI); ax.set_zlim(0, 21)
    ax.set_xlabel(xlabel, labelpad=2); ax.set_ylabel("load [frames/cycle]", labelpad=6)
    ax.zaxis.set_rotate_label(False); ax.set_zlabel("loss [%]", labelpad=2, rotation=90)
    ax.tick_params(labelsize=7, pad=1)
    ax.view_init(elev=28, azim=-105)


def bars(pts, stamp):
    """One bar per probe, the style of fig_loss_map_bars.py."""
    fig = plt.figure(figsize=(5.9, 4.8))
    ax = fig.add_subplot(projection="3d", computed_zorder=False)   # the floor below everything, by hand
    fig.subplots_adjust(left=0.0, right=1.0, bottom=0.0, top=1.04)
    bar_floor(ax)
    lossy = [p for p in pts if p["lossy"]]
    clean = [p for p in pts if not p["lossy"]]
    if lossy:
        xs = np.array([p["w"] for p in lossy], dtype=float) - BAR_W / 2
        ys = np.array([p["f"] for p in lossy], dtype=float) - BAR_D / 2
        hs = np.array([p["loss"] for p in lossy], dtype=float)
        ax.bar3d(xs, ys, np.zeros_like(hs), BAR_W, BAR_D, hs, color=[RAMP(min(h / LOSS_TOP, 1.0)) for h in hs],
                 edgecolor=fig_style.SURFACE, linewidth=0.25, shade=True, zsort="max", zorder=3)
    if clean:
        ax.scatter([p["w"] for p in clean], [p["f"] for p in clean], [0] * len(clean), s=20,
                   facecolors=fig_style.SURFACE, edgecolors=MEASURED, linewidths=1.0, depthshade=False, zorder=2)
    bar_axes(ax, "spread W [%]")
    ax.legend(handles=[Patch(facecolor=RAMP(0.75), edgecolor="none", label="measured loss"),
                       Line2D([], [], color=MEASURED, linestyle="none", marker="o", markersize=4.5,
                              markerfacecolor=fig_style.SURFACE, label="no loss in 5 min")],
              loc="upper right", fontsize=7.5, bbox_to_anchor=(0.99, 0.92))
    fig.text(0.01, 0.99, f"Poisson loss map as bars: {len(pts)} probes", fontsize=10, color=fig_style.TEXT, va="top")
    fig.text(0.01, 0.955, f"bar height = fleet loss · irregular sampling · {stamp}", fontsize=7.5,
             color=fig_style.TEXT2, va="top")
    out = os.path.join(flp.REC, "poisson_map_bars.png")
    fig.savefig(out, dpi=200); print(out)
    pdf = os.path.join(flp.FIGS, "fig_loss_map_poisson_bars.pdf")
    fig.savefig(pdf); plt.close(fig); print(pdf)


def main():
    """Both views."""
    fig_style.setup()
    pts = points()
    stamp = f"updated {datetime.datetime.now():%a %H:%M}"
    full(pts, stamp)
    bars(pts, stamp)


if __name__ == "__main__":
    main()
