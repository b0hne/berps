#!/usr/bin/env python3
"""The measured loss map as a 3-D height map over the whole operating plane.

Measurements only: there is no queue model in this figure. The corner close-up
fig_loss_map_3d.py still carries the model wireframe for comparison against it.

The plane is every phase the scheduler accepts (0-100 %) and every load the cycle
carries (11 frames up to the full cycle). Drawn at that size the point is how
little of it carries loss: the probes away from the ridge all sit flat on the
floor.

x = phase (slot offsets scaled, %), y = load (frames per cycle), height = fleet
loss (%). Blue dots are finished runs, rings when lossless. The grey sheet is the
zero-loss floor, drawn only so the rings read as lying on it rather than
floating. On the floor in blue: the five boundaries bisected to one frame.

Usage:
    python3 scripts/test_picture/fig_loss_map_3d_full.py [--thesis]
"""
import datetime
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_loss_map as flm  # noqa: E402
import fig_style  # noqa: E402
from fig_style import plt, save  # noqa: E402

LOW_FRAMES = 11        # one frame per board: the lightest load the fleet can offer
ELEV = 28              # camera
AZIM = -105            # phase then reads left to right along the front edge
# The 3-D projection overflows its own bounding box, so matplotlib puts the z
# axis label off the canvas; main() places it by hand on the side the z axis
# lands on, which at this azimuth is the left.
ZLABEL_X = 0.015
FLOOR_COLOR = "#dfe3e8"
# Boundaries pinned to one frame by the bisection of 09-17 (tags t319-t368).
MEASURED_BOUNDARIES = {0: 211, 5: 221, 10: 233, 15: 245, 20: 258}


def lossy_share_pct(pts):
    """Share of the probes that lost at least one packet, in percent.

    Args:
        pts: run dicts from fig_loss_map.runs().
    Returns:
        Percentage of probes with a lossy verdict, or 0.0 if there are none.
    """
    if not pts:
        return 0.0
    return 100.0 * sum(1 for p in pts if p["lossy"]) / len(pts)


def draw(ax, pts, elev=ELEV, azim=AZIM, legend=True):
    """Draw the full-plane height map into one 3-D axes.

    Args:
        ax: a matplotlib axes created with projection="3d".
        pts: run dicts from fig_loss_map.runs().
        elev: camera elevation in degrees.
        azim: camera azimuth in degrees.
        legend: False leaves the legend off, for montages.
    """
    for axis in (ax.xaxis, ax.yaxis, ax.zaxis):
        axis.set_pane_color((1, 1, 1, 0))
        axis._axinfo["grid"]["color"] = fig_style.GRID
        axis._axinfo["grid"]["linewidth"] = 0.5

    floor_p, floor_f = np.meshgrid([0, 100], [LOW_FRAMES, flm.ws.TOP_FRAMES])
    ax.plot_surface(floor_p, floor_f, np.zeros_like(floor_p, dtype=float),
                    color=FLOOR_COLOR, alpha=0.5, linewidth=0, shade=False)

    edge = sorted(MEASURED_BOUNDARIES.items())
    ax.plot([e[0] for e in edge], [e[1] for e in edge], zs=0, zdir="z",
            color=flm.MEASURED, linewidth=1.8)

    lossy = [p for p in pts if p["lossy"]]
    lossless = [p for p in pts if not p["lossy"]]
    if lossy:
        ax.scatter([p["phase"] for p in lossy], [p["frames"] for p in lossy],
                   [p["loss"] for p in lossy], s=13, color=flm.MEASURED,
                   edgecolors=fig_style.SURFACE, linewidths=0.4, depthshade=False)
    if lossless:
        ax.scatter([p["phase"] for p in lossless], [p["frames"] for p in lossless],
                   [0] * len(lossless), s=18, facecolors=fig_style.SURFACE,
                   edgecolors=flm.MEASURED, linewidths=0.9, depthshade=False)

    ax.set_xlim(0, 100)
    ax.set_ylim(LOW_FRAMES, flm.ws.TOP_FRAMES)
    ax.set_zlim(0, 21)
    ax.set_zticks([0, 5, 10, 15, 20])
    ax.set_xlabel("phase [%]", labelpad=4)
    ax.set_ylabel("load [frames/cycle]", labelpad=8)
    # The z label is placed by main(); see ZLABEL_X.
    ax.tick_params(labelsize=7, pad=1)
    ax.view_init(elev=elev, azim=azim)

    from matplotlib.lines import Line2D
    if not legend:
        return
    ax.legend(handles=[Line2D([], [], color=flm.MEASURED, linestyle="none", marker="o",
                              markersize=4.5, label="measured loss"),
                       Line2D([], [], color=flm.MEASURED, linestyle="none", marker="o",
                              markersize=4.5, markerfacecolor=fig_style.SURFACE,
                              label="lossless run"),
                       Line2D([], [], color=flm.MEASURED, linewidth=1.8,
                              label="measured boundary")],
              loc="upper right", fontsize=7.5, bbox_to_anchor=(0.99, 0.9))


def main():
    """Render the full-plane height map to thesis/figures/fig_loss_map_3d_full.

    With --thesis the progress header (probe count, time of the update) is left out, since the
    caption carries it, and the figure is saved as fig_loss_map_3d_full_thesis.
    """
    thesis = "--thesis" in sys.argv[1:]
    os.chdir(flm.REPO)
    fig_style.setup()
    pts = flm.runs()
    new = [p for p in pts if p["new"]]

    fig = plt.figure(figsize=(6.4, 4.9))
    ax = fig.add_subplot(projection="3d")
    fig.subplots_adjust(left=0.06, right=1.0, bottom=0.0, top=1.0)
    ax.set_box_aspect((1.0, 1.0, 0.62), zoom=1.0)  # the plane is wide and the ridge low
    draw(ax, pts)

    fig.text(ZLABEL_X, 0.50, "loss [%]", rotation=90, va="center", ha="left",
             fontsize=9, color=fig_style.TEXT)
    print(f"  {len(new)} probes, {lossy_share_pct(pts):.0f} % of them lossy")
    if thesis:
        save(fig, "fig_loss_map_3d_full_thesis")
        return
    fig.text(0.06, 0.99, f"Loss map over the whole plane: {len(new)} probes", fontsize=10,
             color=fig_style.TEXT, va="top")
    fig.text(0.06, 0.955,
             f"measured runs only, {lossy_share_pct(pts):.0f} % of them lossy, "
             f"updated {datetime.datetime.now():%a %H:%M}",
             fontsize=7.5, color=fig_style.TEXT2, va="top")
    save(fig, "fig_loss_map_3d_full")


if __name__ == "__main__":
    main()
