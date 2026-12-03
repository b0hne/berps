#!/usr/bin/env python3
"""What runs at which priority through one 33 ms cycle on a single node.

Two panels of the same cycle, x = time, y = FreeRTOS priority:

  top     an ordinary slot (a node of rank 3, 24 ticks wide): the lead wake, the
          send, the BERPS task's step-aside, the bookkeeping, and the held sync
          burst all fit inside the cycle with room to spare.
  bottom  a slot of nearly the whole cycle, which is what the ramp peak hands the
          top-priority node (t432: 252 of 268 ticks). The step-aside would sleep
          past the next cycle's lead point, both arms would roll back, and no
          wake would be armed again -- the t432 stall. The cap that fixes it is
          drawn as the solid end of the step-aside, the old behaviour dashed.

Drawn from the constants, not from a recording: this is the design, and the
numbers come from berps_protocol.h and main.c.

Usage:
    python3 scripts/test_picture/fig_cycle_timeline.py
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_style  # noqa: E402
from fig_style import CAT, GRAYS, plt, save  # noqa: E402

CYCLE_MS = 33.0
LEAD_MS = 0.5          # BERPS_GRID_PREP_LEAD_US
TICK_MS = 0.12305      # BERPS_TICK_CENTI_US = 12305
SYNC_GUARD_MS = 1.0    # BERPS_SYNC_SLOT_GUARD_US
SYNC_BURST_MS = 4.5    # measured sdur in the evaluation runs
BOOKKEEP_MS = 0.103    # sync digestion, announces, schedule build, next arm.
                       # MEASURED 2026-09-20 on board .111 with the DWT counter,
                       # 100 runs per stage at 11 members: 102.6 us with every
                       # node fitting, 123.3 us under overload. The bar is drawn
                       # to scale, which is why it is a sliver.
CAP_MS = CYCLE_MS - 4  # the step-aside cap of the fix

# priority lanes, by FreeRTOS level
LANE = {"Idle": 0, "Low": 1, "BelowNormal": 2, "Normal": 3,
        "AboveNormal": 4, "High": 5, "Realtime": 6}
SENDER, BERPS, SYNC, SERV = CAT[0], CAT[1], CAT[2], GRAYS[1]
BAR = 0.30             # half-height of a run bar


def bar(ax, x0, x1, lane, color, label=None, alpha=1.0, hatch=None):
    """One task running: a filled bar at its priority lane.

    Args:
        ax: target axes.
        x0, x1: start and end in milliseconds.
        lane: priority lane name, a key of LANE.
        color: fill colour.
        label: legend label, once per colour.
        alpha: fill alpha.
        hatch: optional hatch for a "would have been" bar.
    """
    y = LANE[lane]
    ax.fill_between([x0, x1], y - BAR, y + BAR, color=color, alpha=alpha,
                    linewidth=0.8, edgecolor=fig_style.SURFACE, hatch=hatch,
                    label=label, zorder=3)


def blocked(ax, x0, x1, lane, color):
    """A task that exists but is blocked: a thin dotted line in its lane."""
    ax.plot([x0, x1], [LANE[lane]] * 2, color=color, linewidth=1.0,
            linestyle=(0, (1, 2)), alpha=0.75, zorder=2)


def event(ax, x, text, row=0, color=None, ha="center"):
    """A timer event: dashed vertical with a label above the lanes.

    Args:
        ax: target axes.
        x: time in ms.
        text: short label.
        row: 0 or 1, staggering the labels so neighbours do not collide.
        color: label and line colour.
        ha: horizontal alignment of the label against the line.
    """
    color = color or fig_style.TEXT2
    ax.axvline(x, color=color, linewidth=0.9, linestyle=(0, (4, 2)), alpha=0.8,
               ymax=0.80, zorder=1)
    ax.text(x + (0.25 if ha == "left" else -0.25 if ha == "right" else 0),
            6.55 + 0.72 * row, text, fontsize=7, color=color, ha=ha, va="bottom")


def panel(ax, offset, width_ms, wide=False):
    """Draw one cycle for a node whose slot starts at offset and is width_ms long.

    Args:
        ax: target axes.
        offset: slot start inside the cycle, ms after the boundary.
        width_ms: slot width in ms.
        wide: True draws the near-full-cycle case with the cap and the old sleep.
    """
    slot0, slot1 = offset, offset + width_ms
    lead = slot0 - LEAD_MS
    step_end = min(slot0 + width_ms + 2.0, slot0 + CAP_MS) if wide else slot0 + width_ms + 2.0

    ax.axvspan(slot0, slot1, color=SENDER, alpha=0.07, zorder=0)

    # sender
    blocked(ax, -1.5, lead, "Normal", SENDER)
    bar(ax, lead, slot0, "High", SENDER, label="sender")
    bar(ax, slot0, slot1, "AboveNormal", SENDER)
    blocked(ax, slot1, CYCLE_MS + 1.0, "Normal", SENDER)

    # BERPS task: wakes at the slot start, steps aside, then books and arms
    bar(ax, slot0, slot0 + 0.25, "AboveNormal", BERPS, label="BERPS task")
    blocked(ax, slot0 + 0.25, step_end, "AboveNormal", BERPS)
    bar(ax, step_end, step_end + BOOKKEEP_MS, "AboveNormal", BERPS)
    blocked(ax, step_end + BOOKKEEP_MS, CYCLE_MS + 1.0, "AboveNormal", BERPS)

    # sync burst, held until the slot has closed (BERPS_SYNC_AFTER_SLOT)
    s0 = slot1 + SYNC_GUARD_MS
    bar(ax, s0, min(s0 + SYNC_BURST_MS, CYCLE_MS + 1.0), "Normal", SYNC, label="sync burst")

    # services fill whatever is left of the Normal lane
    first = True
    for a, b in ((-1.5, lead), (slot1, CYCLE_MS + 2.0)):
        if b - a > 0.3:
            bar(ax, a, b, "Normal", SERV, alpha=0.30,
                label="services (lwIP, status, epoch plane)" if first else None)
            first = False

    event(ax, 0, "cycle boundary (CH4)", row=1, ha="left" if offset < 2 else "center")
    event(ax, lead, "CH3 lead wake", row=0, color=SENDER, ha="right")
    event(ax, slot0, "CH2 slot start, window opens", row=1 if offset >= 2 else 0,
          color=BERPS, ha="left")
    event(ax, CYCLE_MS - LEAD_MS, "next CH3", row=0, color=SENDER, ha="right")
    event(ax, CYCLE_MS, "next cycle", row=1, ha="left")

    ax.annotate("", xy=(slot0, -0.85), xytext=(slot1, -0.85),
                arrowprops=dict(arrowstyle="<->", color=fig_style.TEXT2, linewidth=0.9))
    ax.text((slot0 + slot1) / 2, -1.2,
            f"slot: {round(width_ms / TICK_MS)} ticks = {width_ms:.1f} ms",
            fontsize=7.5, color=fig_style.TEXT2, ha="center", va="top")

    if wide:
        old_end = slot0 + width_ms + 2.0
        y_old = LANE["AboveNormal"] + BAR + 0.32
        ax.plot([step_end, old_end], [y_old, y_old], color=BERPS, linewidth=1.4,
                linestyle=(0, (3, 2)), alpha=0.9, zorder=3)
        ax.plot([old_end], [y_old], marker="|", color=BERPS, markersize=7, zorder=3)
        ax.annotate("before the fix it slept to here, past the next lead point:\n"
                    "both arms roll back, no CH3 is armed, and the sender\n"
                    "waits through every following cycle (t432)",
                    xy=(old_end, y_old), xytext=(11.0, LANE["High"] + 0.15),
                    fontsize=7, color=fig_style.TEXT, ha="left",
                    arrowprops=dict(arrowstyle="->", color=fig_style.TEXT2, linewidth=0.9))
        ax.annotate("", xy=(slot0 + 0.25, LANE["AboveNormal"] - BAR - 0.25),
                    xytext=(step_end, LANE["AboveNormal"] - BAR - 0.25),
                    arrowprops=dict(arrowstyle="<->", color=BERPS, linewidth=0.9))
        ax.text((slot0 + step_end) / 2, LANE["AboveNormal"] - BAR - 0.22,
                "step-aside, capped at one cycle - 4 ms", fontsize=7, color=BERPS,
                ha="center", va="bottom")
        ax.annotate("the held sync burst no longer fits:\n"
                    "it is pushed into the next cycle",
                    xy=(s0 + 0.8, LANE["Normal"] - BAR),
                    xytext=(17.0, LANE["BelowNormal"] + 0.1),
                    fontsize=7, color=SYNC, ha="left",
                    arrowprops=dict(arrowstyle="->", color=SYNC, linewidth=0.9))
    else:
        ax.annotate("sync digest, announces,\nthe next cycle's schedule,\n"
                    "then arm CH3 and CH2:\n103 us measured, to scale",
                    xy=(step_end + BOOKKEEP_MS / 2, LANE["AboveNormal"] + BAR),
                    xytext=(step_end + 2.0, LANE["Realtime"] - 0.55),
                    fontsize=7, color=fig_style.TEXT2, ha="left",
                    arrowprops=dict(arrowstyle="->", color=fig_style.TEXT2, linewidth=0.9))
        ax.annotate("", xy=(slot0 + 0.25, LANE["AboveNormal"] - BAR - 0.25),
                    xytext=(step_end, LANE["AboveNormal"] - BAR - 0.25),
                    arrowprops=dict(arrowstyle="<->", color=BERPS, linewidth=0.9))
        ax.text((slot0 + step_end) / 2, LANE["AboveNormal"] - BAR - 0.22,
                "step-aside: width + 2 ms", fontsize=7, color=BERPS,
                ha="center", va="bottom")

    ax.set_xlim(-1.5, CYCLE_MS + 2.0)
    ax.set_ylim(-2.0, 8.2)
    ax.set_yticks(list(LANE.values()))
    ax.set_yticklabels(list(LANE), fontsize=7.5)
    ax.grid(axis="y", alpha=0.5)
    ax.grid(axis="x", alpha=0.0)


def main():
    """Render both panels to thesis/figures/fig_cycle_timeline."""
    fig_style.setup()
    fig, axes = plt.subplots(2, 1, figsize=(8.6, 7.0))

    panel(axes[0], offset=6.0, width_ms=24 * TICK_MS)
    axes[0].set_title("An ordinary slot: a node of rank 3 at the evaluation load",
                      loc="left", pad=30)
    panel(axes[1], offset=0.0, width_ms=252 * TICK_MS, wide=True)
    axes[1].set_title("A slot of nearly the whole cycle: the ramp peak (t432)",
                      loc="left", pad=30)
    axes[1].set_xlabel("time in the cycle [ms]")

    handles, labels = axes[0].get_legend_handles_labels()
    fig.legend(handles, labels, loc="upper right", ncol=4, fontsize=8,
               bbox_to_anchor=(0.995, 1.005))
    fig.text(0.008, 0.5, "FreeRTOS priority", rotation=90, va="center",
             fontsize=9, color=fig_style.TEXT)
    fig.suptitle("One cycle on one node: who runs, at which priority",
                 x=0.06, ha="left", fontsize=11)
    fig.tight_layout(rect=(0.02, 0, 1, 0.95))
    save(fig, "fig_cycle_timeline")


if __name__ == "__main__":
    main()
