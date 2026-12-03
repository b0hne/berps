#!/usr/bin/env python3
"""The loss map as a bar chart: one bar per measured run, height = fleet loss.

The same data as fig_loss_map_3d.py, drawn as 3-D bars instead of a surface of
points over the model's wireframe. x = phase (slot offsets scaled, %), y = load
(frames per cycle), bar height = fleet loss (%). Bars carry a single-hue
sequential fill keyed to their own height, because at this projection height
alone is hard to compare between the front and back rows.

Lossless runs have no bar to draw, so they appear as rings on the floor. The
measured boundary is drawn from the five phases bisected to one frame, not from
the highest clean load per phase: the encasement probes sit deliberately far
below the edge, so that heuristic would draw the boundary through them and
understate it wherever sampling is sparse.

This is the ridge close-up, so the load axis starts at the 185-frame floor.
Probes lighter than that cannot overflow the 191-frame port queue at any phase
and are left to the full-plane figure.

CAVEAT the surface version does not have: the map is sampled irregularly (phase
0 % carries 51 runs from the one-frame sweep, phase 19 % carries one), so bar
spacing shows where probes were spent, not equal area. Do not read bar density
as data density in the load direction.

Usage:
    python3 scripts/test_picture/fig_loss_map_bars.py
"""
import datetime
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_loss_map as flm  # noqa: E402
import fig_style  # noqa: E402
from matplotlib.colors import LinearSegmentedColormap  # noqa: E402
from fig_style import plt, save  # noqa: E402

PHASE_MAX = 27
# Boundaries pinned to one frame by the bisection of 09-17 (tags t319-t368).
MEASURED_BOUNDARIES = {0: 211, 5: 221, 10: 233, 15: 245, 20: 258}
BAR_W = 0.62      # phase-axis footprint of one bar, in percent
BAR_D = 1.6       # load-axis footprint of one bar, in frames

# single hue, light -> dark, built from the measured-run blue
RAMP = LinearSegmentedColormap.from_list("loss", ["#dbe8f7", "#2a78d6", "#0e3560"])


def main():
    """Render the loss map as 3-D bars and write it to thesis/figures/."""
    os.chdir(flm.REPO)
    fig_style.setup()
    pts = [p for p in flm.runs()
           if p["phase"] <= PHASE_MAX and p["frames"] >= flm.ws.FLOOR_FRAMES]
    new = [p for p in pts if p["new"]]
    frames_lo = flm.ws.FLOOR_FRAMES - 4

    fig = plt.figure(figsize=(5.9, 4.8))
    ax = fig.add_subplot(projection="3d")
    fig.subplots_adjust(left=0.0, right=1.0, bottom=0.0, top=1.04)
    for axis in (ax.xaxis, ax.yaxis, ax.zaxis):
        axis.set_pane_color((1, 1, 1, 0))
        axis._axinfo["grid"]["linewidth"] = 0  # no backdrop grid: the bars carry the reading

    lossy = [p for p in pts if p["lossy"] and p["loss"] > 0]
    lossless = [p for p in pts if not p["lossy"]]

    if lossy:
        top = max(p["loss"] for p in lossy)
        xs = np.array([p["phase"] for p in lossy], dtype=float) - BAR_W / 2.0
        ys = np.array([p["frames"] for p in lossy], dtype=float) - BAR_D / 2.0
        hs = np.array([p["loss"] for p in lossy], dtype=float)
        cols = [RAMP(h / top) for h in hs]
        ax.bar3d(xs, ys, np.zeros_like(hs), BAR_W, BAR_D, hs,
                 color=cols, edgecolor=fig_style.SURFACE, linewidth=0.25,
                 shade=True, zsort="max")

    if lossless:
        ax.scatter([p["phase"] for p in lossless], [p["frames"] for p in lossless],
                   [0] * len(lossless), s=20, facecolors=fig_style.SURFACE,
                   edgecolors=flm.MEASURED, linewidths=1.0, depthshade=False)

    edge = sorted(MEASURED_BOUNDARIES.items())
    ax.plot([e[0] for e in edge], [e[1] for e in edge], zs=0, zdir="z",
            color=flm.MEASURED, linewidth=1.8)

    ax.set_xlim(0, PHASE_MAX)
    ax.set_ylim(frames_lo, flm.ws.TOP_FRAMES)
    ax.set_zlim(0, 21)
    ax.set_xlabel("phase [%]", labelpad=2)
    ax.set_ylabel("load [frames/cycle]", labelpad=6)
    ax.zaxis.set_rotate_label(False)
    ax.set_zlabel("loss [%]", labelpad=2, rotation=90)
    ax.tick_params(labelsize=7, pad=1)
    ax.view_init(elev=24, azim=-132)

    from matplotlib.lines import Line2D
    from matplotlib.patches import Patch
    ax.legend(handles=[Patch(facecolor=RAMP(0.75), edgecolor="none", label="measured loss"),
                       Line2D([], [], color=flm.MEASURED, linestyle="none", marker="o",
                              markersize=4.5, markerfacecolor=fig_style.SURFACE,
                              label="lossless run"),
                       Line2D([], [], color=flm.MEASURED, linewidth=1.8,
                              label="measured boundary")],
              loc="upper right", fontsize=7.5, bbox_to_anchor=(0.99, 0.92))
    fig.text(0.01, 0.99, f"Loss map as bars: {len(new)} runs", fontsize=10,
             color=fig_style.TEXT, va="top")
    fig.text(0.01, 0.955,
             f"bar height = fleet loss · irregular sampling · updated {datetime.datetime.now():%a %H:%M}",
             fontsize=7.5, color=fig_style.TEXT2, va="top")
    save(fig, "fig_loss_map_bars")


def shared_scale():
    """The first map in the frame of the Poisson bar chart, for a side-by-side comparison.

    Same axes, floor, camera and colour scale as fig_loss_map_poisson_3d.bars(): phase 0-100 %
    where that chart has spread W 0-100 %, load from 196 frames, loss 0-21 %. Runs lighter than
    the frame's floor are left out; the phase sweep's clean full-load runs at 30-90 % (t211-t217)
    come in with the wider phase axis. The bars keep this map's narrow footprint, since the
    phases below 25 % lie one percent apart. Writes thesis/figures/fig_loss_map_bars_common.
    """
    import fig_loss_map_poisson_3d as fp3
    os.chdir(flm.REPO)
    fig_style.setup()
    pts = [p for p in flm.runs() if p["frames"] >= fp3.F_LO - 4]
    new = [p for p in pts if p["new"]]

    fig = plt.figure(figsize=(5.9, 4.8))
    ax = fig.add_subplot(projection="3d", computed_zorder=False)   # the floor below everything, by hand
    fig.subplots_adjust(left=0.0, right=1.0, bottom=0.0, top=1.04)
    fp3.bar_floor(ax)

    lossy = [p for p in pts if p["lossy"] and p["loss"] > 0]
    lossless = [p for p in pts if not p["lossy"]]
    if lossy:
        xs = np.array([p["phase"] for p in lossy], dtype=float) - BAR_W / 2.0
        ys = np.array([p["frames"] for p in lossy], dtype=float) - BAR_D / 2.0
        hs = np.array([p["loss"] for p in lossy], dtype=float)
        ax.bar3d(xs, ys, np.zeros_like(hs), BAR_W, BAR_D, hs,
                 color=[fp3.RAMP(min(h / fp3.LOSS_TOP, 1.0)) for h in hs],
                 edgecolor=fig_style.SURFACE, linewidth=0.25, shade=True, zsort="max", zorder=3)
    if lossless:
        ax.scatter([p["phase"] for p in lossless], [p["frames"] for p in lossless],
                   [0] * len(lossless), s=20, facecolors=fig_style.SURFACE,
                   edgecolors=flm.MEASURED, linewidths=1.0, depthshade=False, zorder=2)
    edge = sorted(MEASURED_BOUNDARIES.items())
    ax.plot([e[0] for e in edge], [e[1] for e in edge], zs=0, zdir="z",
            color=flm.MEASURED, linewidth=1.8, zorder=2)
    fp3.bar_axes(ax, "phase p [%]")

    from matplotlib.lines import Line2D
    from matplotlib.patches import Patch
    ax.legend(handles=[Patch(facecolor=fp3.RAMP(0.75), edgecolor="none", label="measured loss"),
                       Line2D([], [], color=flm.MEASURED, linestyle="none", marker="o",
                              markersize=4.5, markerfacecolor=fig_style.SURFACE,
                              label="lossless run"),
                       Line2D([], [], color=flm.MEASURED, linewidth=1.8,
                              label="measured boundary")],
              loc="upper right", fontsize=7.5, bbox_to_anchor=(0.99, 0.92))
    fig.text(0.01, 0.99, f"Loss map as bars: {len(new)} runs", fontsize=10,
             color=fig_style.TEXT, va="top")
    fig.text(0.01, 0.955,
             "bar height = fleet loss · irregular sampling · same scale as the Poisson bar chart",
             fontsize=7.5, color=fig_style.TEXT2, va="top")
    # saved like the Poisson chart (no tight bounding box), so both pages show the frame at one size
    for ext, kw in (("png", {"dpi": 200}), ("pdf", {})):
        out = os.path.join(fp3.flp.FIGS, f"fig_loss_map_bars_common.{ext}")
        fig.savefig(out, **kw)
        print(out)
    plt.close(fig)


if __name__ == "__main__":
    main()
    shared_scale()
