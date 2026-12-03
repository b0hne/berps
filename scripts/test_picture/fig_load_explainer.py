#!/usr/bin/env python3
"""What one point on the loss map actually is: who sends when, and what the port queue does.

The loss map's two axes are easy to misread. This figure unpacks them at the four
corners of the plane.

Load is counted in frames per cycle across the whole fleet. The floor is 11,
one frame per board, because below that some board would be sending nothing. The
ceiling is 268, which is one frame per tick: the 33 ms cycle divides into
33000 / 123.05 = 268 ticks, so at 268 frames the cycle is tiled end to end and
there is no idle tick left.

Phase is how much of the ideal stagger each board applies. At 0 % every board
starts at the cycle boundary, so all eleven transmit at once. At 100 % board k
starts exactly where board k-1 finished, so the fleet is spread back to back.

Each cell shows the eleven boards' send windows on top, and underneath the frames
waiting in the switch port. The port holds 191 frames; what does not fit is
dropped, and that is the only place loss comes from.

Usage:
    python3 scripts/test_picture/fig_load_explainer.py
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_loss_map as flm  # noqa: E402
import fig_phase_sweep as fps  # noqa: E402
import fig_style  # noqa: E402
from fig_style import plt, save  # noqa: E402

CORNERS = [(11, 0), (11, 100), (268, 0), (268, 100)]
TICK_US = 123.05       # BERPS_TICK_CENTI_US 12305
CYCLE_TICKS = 268      # 33 ms / 123.05 us, rounded down: the load ceiling
LANE_COLOR = "#7d8794"


def trace(pkts, phase_pct):
    """Per-tick arrivals and port occupancy for one (load, phase) point.

    Mirrors fig_phase_sweep.model_loss_pct step for step, but keeps the
    intermediate series instead of only the loss total.

    Args:
        pkts: packet counts in priority (slot) order, one entry per board.
        phase_pct: BERPS_PHASE_PCT, 0..100.

    The model itself stops once the last board has finished offering, since no
    further loss can occur. For the picture the queue is then drained at the
    port's one frame per tick until it is empty, so the cell shows the backlog
    clearing instead of disappearing.

    Returns:
        (offsets, arrivals, depth, loss_pct) where offsets is each board's first
        tick, arrivals is frames offered per tick, depth is frames left waiting
        after each tick, and loss_pct is the percentage dropped.
    """
    offsets, acc = [], 0
    for n in pkts:
        offsets.append(acc * phase_pct // 100)
        acc += n
    arrivals = [0] * (max(o + n for o, n in zip(offsets, pkts)) + 1)
    for o, n in zip(offsets, pkts):
        for t in range(o, o + n):
            arrivals[t] += 1
    queue = lost = 0
    depth = []
    for a in arrivals:
        queue += a
        if queue > fps.QUEUE_CAP:
            lost += queue - fps.QUEUE_CAP
            queue = fps.QUEUE_CAP
        queue = max(queue - 1, 0)
        depth.append(queue)
    while queue > 0 and len(depth) < CYCLE_TICKS:
        queue -= 1
        depth.append(queue)
    return offsets, arrivals, depth, 100.0 * lost / sum(pkts)


def cell(fig, gs, row, col, frames, phase):
    """Draw one corner of the plane into a two-part cell.

    Args:
        fig: the figure.
        gs: the gridspec the cell sits in.
        row: which pair of gridspec rows to use (0 for the top pair).
        col: gridspec column.
        frames: load in frames per cycle.
        phase: BERPS_PHASE_PCT.
    """
    pkts = flm.ws.boards(frames)
    offsets, _, depth, loss = trace(pkts, phase)

    ax_send = fig.add_subplot(gs[row * 2, col])
    for pri, (off, n) in enumerate(zip(offsets, pkts)):
        ax_send.broken_barh([(off, n)], (pri - 0.38, 0.76), facecolor=LANE_COLOR,
                            edgecolor="none")
    ax_send.set_ylim(11, -1)
    ax_send.set_yticks([0, 10])
    ax_send.set_yticklabels(["prio 0", "prio 10"], fontsize=6.5)
    ax_send.set_xlim(0, CYCLE_TICKS)
    ax_send.set_xticks([])
    for side in ("top", "right", "bottom"):
        ax_send.spines[side].set_visible(False)
    ax_send.tick_params(length=0)
    ax_send.set_title(f"{frames} frames/cycle, phase {phase} %", fontsize=9,
                      color=fig_style.TEXT, pad=4)

    ax_q = fig.add_subplot(gs[row * 2 + 1, col])
    ax_q.fill_between(range(len(depth)), depth, color=flm.MEASURED, alpha=0.25, linewidth=0)
    ax_q.plot(range(len(depth)), depth, color=flm.MEASURED, linewidth=1.2)
    ax_q.axhline(fps.QUEUE_CAP, color=flm.EXPECTED, linewidth=1.0, linestyle=flm.DASH)
    ax_q.set_xlim(0, CYCLE_TICKS)
    ax_q.set_ylim(0, 260)
    ax_q.set_yticks([0, 100, 191])
    ax_q.set_yticklabels(["0", "100", "191"], fontsize=7)
    ax_q.tick_params(labelsize=7)
    for side in ("top", "right"):
        ax_q.spines[side].set_visible(False)
    verdict = "no loss" if loss == 0 else f"{loss:.2f} % lost"
    ax_q.text(0.97, 0.92, f"peak {max(depth)} frames waiting, {verdict}",
              transform=ax_q.transAxes, ha="right", va="top", fontsize=7.5,
              color=fig_style.TEXT if loss == 0 else flm.EXPECTED)
    if col == 0:
        ax_q.set_ylabel("in port queue", fontsize=7.5)
    if row == 0 and col == 0:
        ax_q.text(0.03, fps.QUEUE_CAP + 8, "port queue holds 191 frames; the rest is dropped",
                  transform=ax_q.get_yaxis_transform(), fontsize=7, color=flm.EXPECTED)
    if row == 1:
        ax_q.set_xlabel(f"tick of the cycle (1 tick = {TICK_US} µs)", fontsize=7.5)


def main():
    """Render the four-corner explainer to thesis/figures/fig_load_explainer."""
    os.chdir(flm.REPO)
    fig_style.setup()
    fig = plt.figure(figsize=(7.4, 6.2))
    gs = fig.add_gridspec(4, 2, height_ratios=[0.85, 1.5, 0.85, 1.5],
                          hspace=0.45, wspace=0.18,
                          left=0.09, right=0.98, bottom=0.08, top=0.87)
    for i, (frames, phase) in enumerate(CORNERS):
        cell(fig, gs, i // 2, i % 2, frames, phase)

    fig.text(0.02, 0.985, "The two axes of the loss map, at their four corners",
             fontsize=11, color=fig_style.TEXT, va="top")
    fig.text(0.02, 0.945,
             "load 11 = one frame per board, the least the fleet can offer; "
             "load 268 = one frame per tick, the cycle tiled end to end",
             fontsize=8, color=fig_style.TEXT2, va="top")
    fig.text(0.02, 0.915,
             "phase 0 % = every board starts at the cycle boundary; "
             "phase 100 % = each board starts where the previous one finished",
             fontsize=8, color=fig_style.TEXT2, va="top")
    save(fig, "fig_load_explainer")


if __name__ == "__main__":
    main()
