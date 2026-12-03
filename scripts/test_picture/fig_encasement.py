#!/usr/bin/env python3
"""Plan view of the phase x load plane: the measured edge, and the probes that bound it.

Looking straight down at the plane instead of at the height map, because the
question here is coverage rather than magnitude: where has loss been seen, and
how much of the plane has never been measured at all.

  blue filled  = measured lossy run, area scaled by loss
  blue ring    = measured lossless run
  blue line    = the measured boundary, highest lossless load per phase
  red          = planned encasement probes, every one expected lossless

The map has never measured a load below 210 frames at any phase, so everything
under the boundary is believed clean by a monotonicity argument rather than by
measurement. The red points test that at the corners, in the middle, and from
just below the edge at the worst phase.

Usage:
    python3 scripts/test_picture/fig_encasement.py
"""
import datetime
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_loss_map as flm  # noqa: E402
import fig_style  # noqa: E402
from fig_style import plt, save  # noqa: E402

# the eight planned probes, kept in step with thesis/recordings/encase.py
PLANNED = [(0, 190), (7, 208), (13, 222), (25, 244),
           (100, 231), (50, 223), (75, 168),
           (0, 110), (10, 154), (25, 200), (50, 132), (100, 154),
           (27, 74), (78, 77), (0, 11), (100, 11)]


def main():
    """Draw the plan view and write it to thesis/figures/."""
    os.chdir(flm.REPO)
    fig_style.setup()
    pts = flm.runs()
    lossy = [p for p in pts if p["lossy"]]
    clean = [p for p in pts if not p["lossy"]]

    fig, ax = plt.subplots(figsize=(6.4, 4.3))

    # the region no probe has ever entered: below the lowest load ever run
    lowest = min(p["frames"] for p in pts)
    ax.axhspan(0, lowest, color=fig_style.GRID, alpha=0.45, linewidth=0, zorder=0)
    ax.text(50, lowest / 2.0, "never measured before today",
            ha="center", va="center", fontsize=8, color=fig_style.TEXT2, zorder=1)

    if lossy:
        top = max(p["loss"] for p in lossy)
        ax.scatter([p["phase"] for p in lossy], [p["frames"] for p in lossy],
                   s=[8 + 60 * (p["loss"] / top) for p in lossy],
                   color=flm.MEASURED, alpha=0.70, linewidths=0, zorder=3,
                   label=f"DONE, lossy  ({len(lossy)} runs, area = loss)")
    if clean:
        ax.scatter([p["phase"] for p in clean], [p["frames"] for p in clean],
                   s=34, facecolors="none", edgecolors=flm.MEASURED,
                   linewidths=1.4, zorder=4,
                   label=f"DONE, lossless  ({len(clean)} runs)")

    clean_phases = sorted({p["phase"] for p in clean})
    edge = [(ph, max(p["frames"] for p in pts if p["phase"] == ph and not p["lossy"]))
            for ph in clean_phases]
    edge = [e for e in edge if e[0] <= 25]
    if len(edge) > 1:
        ax.plot([e[0] for e in edge], [e[1] for e in edge],
                color=flm.MEASURED, linewidth=1.8, zorder=5,
                label="measured boundary")

    ax.scatter([p[0] for p in PLANNED], [p[1] for p in PLANNED],
               s=95, facecolors="none", edgecolors=flm.EXPECTED, marker="s",
               linewidths=1.9, zorder=6,
               label=f"PLANNED, not yet run  ({len(PLANNED)})")

    # the top row is already done at every phase from 25 % up - say so on the plot
    toprow = sorted(p["phase"] for p in clean if p["frames"] == flm.ws.TOP_FRAMES and p["phase"] >= 25)
    if toprow:
        ax.annotate(
            f"full cycle already measured lossless at\nphase {', '.join(str(t) for t in toprow)} %",
            xy=(62, flm.ws.TOP_FRAMES), xytext=(46, 236),
            fontsize=7.5, color=fig_style.TEXT2, ha="center",
            arrowprops=dict(arrowstyle="-", color=fig_style.TEXT2, linewidth=0.7))

    ax.set_xlim(-3, 103)
    ax.set_ylim(0, 276)
    ax.set_xlabel("phase [%]   (0 = all bursts stacked, 100 = scheduled spacing)")
    ax.set_ylabel("load [frames per cycle]")
    ax.legend(loc="lower right", fontsize=7.5, framealpha=0.95)
    fig.text(0.015, 0.975, "Encasing the edge: where loss lives, and what bounds it",
             fontsize=10.5, color=fig_style.TEXT, va="top")
    fig.text(0.015, 0.932,
             f"{len(pts)} runs measured · {len(PLANNED)} probes planned · "
             f"updated {datetime.datetime.now():%a %H:%M}",
             fontsize=7.5, color=fig_style.TEXT2, va="top")
    fig.subplots_adjust(top=0.88)
    save(fig, "fig_encasement")


if __name__ == "__main__":
    main()
