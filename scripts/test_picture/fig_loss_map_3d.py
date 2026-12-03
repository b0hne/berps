#!/usr/bin/env python3
"""The loss map as a 3-D height map: the queue model's surface in red, the runs in blue.

x = phase (slot offsets scaled, %), y = load (frames per cycle), height = fleet
loss (%). The model is a red wireframe over phase 0-27 % and loads from just
below its phase-0 boundary up to the full cycle; finished runs are blue dots at
their measured loss (rings when lossless), so a dot above or below the
wireframe shows the model's error at that point. The model boundary (red,
dashed) and the measured boundary (blue) lie on the floor.

Same data as fig_loss_map.py, which this reuses.

Usage:
    python3 scripts/test_picture/fig_loss_map_3d.py
"""
import datetime
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_loss_map as flm  # noqa: E402
import fig_style  # noqa: E402
from fig_style import plt, save  # noqa: E402

PHASE_MAX = 27


def model_surface(frames_lo):
    """Meshgrid (phase, frames) and the model's loss on it, in percent."""
    phases = np.arange(0, PHASE_MAX + 1)
    frames = np.arange(frames_lo, flm.ws.TOP_FRAMES + 1)
    loss = np.array([[flm.model_loss(int(p), int(f)) for p in phases] for f in frames])
    grid_p, grid_f = np.meshgrid(phases, frames)
    return grid_p, grid_f, loss


def main():
    os.chdir(flm.REPO)
    fig_style.setup()
    pts = [p for p in flm.runs() if p["phase"] <= PHASE_MAX]
    new = [p for p in pts if p["new"]]
    frames_lo = min([flm.model_boundary(0)] + [p["frames"] for p in pts]) - 10

    fig = plt.figure(figsize=(5.9, 4.8))
    ax = fig.add_subplot(projection="3d")
    fig.subplots_adjust(left=0.0, right=1.0, bottom=0.0, top=1.04)
    for axis in (ax.xaxis, ax.yaxis, ax.zaxis):
        axis.set_pane_color((1, 1, 1, 0))
        axis._axinfo["grid"]["color"] = fig_style.GRID
        axis._axinfo["grid"]["linewidth"] = 0.5

    grid_p, grid_f, loss = model_surface(frames_lo)
    ax.plot_wireframe(grid_p, grid_f, loss, rstride=3, cstride=1, color=flm.EXPECTED,
                      linewidth=0.45, alpha=0.75)

    phase_axis = list(range(0, PHASE_MAX + 1))
    ax.plot(phase_axis, [flm.model_boundary(p) for p in phase_axis], zs=0, zdir="z",
            color=flm.EXPECTED, linewidth=1.2, linestyle=flm.DASH)
    clean_phases = sorted({p["phase"] for p in pts if not p["lossy"]})
    edge = [(ph, max(p["frames"] for p in pts if p["phase"] == ph and not p["lossy"])) for ph in clean_phases]
    if len(edge) > 1:
        ax.plot([e[0] for e in edge], [e[1] for e in edge], zs=0, zdir="z",
                color=flm.MEASURED, linewidth=1.8)

    lossy = [p for p in pts if p["lossy"]]
    lossless = [p for p in pts if not p["lossy"]]
    if lossy:
        ax.scatter([p["phase"] for p in lossy], [p["frames"] for p in lossy], [p["loss"] for p in lossy],
                   s=14, color=flm.MEASURED, edgecolors=fig_style.SURFACE, linewidths=0.4,
                   depthshade=False)
    if lossless:
        ax.scatter([p["phase"] for p in lossless], [p["frames"] for p in lossless], [0] * len(lossless),
                   s=22, facecolors=fig_style.SURFACE, edgecolors=flm.MEASURED, linewidths=1.0,
                   depthshade=False)

    ax.set_xlim(0, PHASE_MAX)
    ax.set_ylim(frames_lo, flm.ws.TOP_FRAMES)
    ax.set_zlim(0, 21)
    ax.set_xlabel("phase [%]", labelpad=2)
    ax.set_ylabel("load [frames/cycle]", labelpad=6)
    ax.zaxis.set_rotate_label(False)  # at this azimuth the auto-rotated label reads mirrored
    ax.set_zlabel("loss [%]", labelpad=2, rotation=90)
    ax.tick_params(labelsize=7, pad=1)
    ax.view_init(elev=24, azim=-132)

    from matplotlib.lines import Line2D
    ax.legend(handles=[Line2D([], [], color=flm.EXPECTED, linewidth=1.0, label="expected (queue model)"),
                       Line2D([], [], color=flm.MEASURED, linestyle="none", marker="o", markersize=4.5,
                              label="measured run")],
              loc="upper right", fontsize=7.5, bbox_to_anchor=(0.98, 0.9))
    fig.text(0.01, 0.99, f"Loss map in 3-D: {len(new)} of ~{flm.EXPECTED_RUNS} runs done", fontsize=10,
             color=fig_style.TEXT, va="top")
    fig.text(0.01, 0.955, f"height = fleet loss · updated {datetime.datetime.now():%a %H:%M}",
             fontsize=7.5, color=fig_style.TEXT2, va="top")
    save(fig, "fig_loss_map_3d")


if __name__ == "__main__":
    main()
