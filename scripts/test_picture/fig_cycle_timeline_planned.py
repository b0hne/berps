#!/usr/bin/env python3
"""The PLANNED per-node timing, in the style of fig_cycle_timeline_irq.py (the as-is picture).

What changes against today (discussion of 2026-09-20):
  1. One ordered sequence per cycle. The schedule is derived once, at a common
     "cycle lead" just before the cycle boundary, so the new schedule is in force
     at tick 0. No BERPS wake at the slot start, hence no step-aside and no
     post-slot pass.
  2. Priorities as a plain ladder: BERPS (derive) > send > sync and services >
     user code. The sender keeps ONE priority; the High/AboveNormal/Normal dance
     of today disappears with the task it was defending against.
  3. No polling in the send: frames go to the MAC's transmit ring, the sender
     sleeps until a transmit-done interrupt frees a slot. The wire paces the
     frames; everything below the sender runs in the gaps.
  4. A sync that is due starts right after the node's last frame.
  5. Arrival stamps are taken per frame in the Ethernet interrupt (a table indexed
     by receive-descriptor slot), so t4 no longer depends on thread scheduling.
  6. Ethernet and UART interrupts move one level below TIM2, so the slot-start
     interrupt can never wait for them.
  7. NO reserved tail (considered and dropped, 2026-09-20): the derive needs
     46 us of CPU, not of wire, and the transmit ring absorbs that preemption on
     whichever node is sending at that instant; a slot of the whole cycle stops
     being degenerate once the step-aside and the lead hand-over are gone; and
     four ticks would have cost 1.5 % of capacity in every cycle, against a
     measured 0 loss at full load with BERPS_VMIN_TICKS=0 (t430).
  8. Announces need no phase: they go out in the gaps, as services do.

MEASURED at 216 MHz (2026-09-20): derive 46 us, sendto 44 us per frame, tick
123.05 us, sync burst 3.5 ms for 8 exchanges, round trip 140 us.
PROPOSED, not decided: the priority levels chosen for each role, the instant of
the common derive (drawn 500 us before the boundary), and the sender's lead,
drawn as today's 500 us.
SCHEMATIC: the split of one sync exchange between the three threads.

Usage:
    python3 scripts/test_picture/fig_cycle_timeline_planned.py
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_style  # noqa: E402
from fig_style import CAT, GRAYS, plt, save  # noqa: E402

CYCLE_MS = 33.0
TICK_MS = 0.12305
TICK_US = 123.05
SEND_US = 44.0
SLOT_TICKS = 24
OFFSET_MS = 6.0
LEAD_MS = 0.5
TAIL_MS = LEAD_MS          # the common derive runs this long before the boundary
DERIVE_MS = 0.046
SYNC_BURST_MS = 3.5
N_EXCH = 8
ANNOUNCE_MS = 21.0

LANE = {"Idle": 0, "Low": 1, "BelowNormal": 2, "Normal": 3,
        "AboveNormal": 4, "High": 5, "Realtime": 6}
ETH_Y, TIM_Y = 7.25, 8.25
SENDER, BERPS, SYNC, SERV, EPOCH, USER = CAT[0], CAT[1], CAT[2], GRAYS[1], CAT[3], CAT[6]
BAR = 0.30


def bar(ax, x0, x1, y, color, h=BAR, alpha=1.0, label=None, hatch=None):
    """A task running: a filled bar centred on y.

    Args:
        ax: target axes.
        x0, x1: start and end on the x axis.
        y: centre of the bar.
        color: fill colour.
        h: half height.
        alpha: fill alpha.
        label: legend label.
        hatch: optional hatch pattern.
    """
    ax.fill_between([x0, x1], y - h, y + h, color=color, alpha=alpha, linewidth=0.8,
                    edgecolor=fig_style.SURFACE, label=label, hatch=hatch, zorder=3)


def blocked(ax, x0, x1, y, color):
    """A task that exists but is blocked: a thin dotted line."""
    ax.plot([x0, x1], [y, y], color=color, linewidth=1.0, linestyle=(0, (1, 2)),
            alpha=0.7, zorder=2)


def irq(ax, x, color, y, h=0.30, lw=1.3):
    """One interrupt: a short vertical tick in an interrupt lane."""
    ax.plot([x, x], [y - h, y + h], color=color, linewidth=lw, zorder=4,
            solid_capstyle="butt")


def overview(ax):
    """One cycle of the planned sequence for a node of rank 3."""
    slot0 = OFFSET_MS
    slot1 = slot0 + SLOT_TICKS * TICK_MS
    s0, s1 = slot1, slot1 + SYNC_BURST_MS
    for y in (ETH_Y, TIM_Y):
        ax.axhspan(y - 0.45, y + 0.45, color=GRAYS[3], alpha=0.35, zorder=0)
    ax.axvspan(slot0, slot1, color=SENDER, alpha=0.07, zorder=0)

    # user code: whatever is left, including the gaps inside the slot
    bar(ax, -1.5, CYCLE_MS + 2, LANE["BelowNormal"], USER, alpha=0.85,
        label="user code")
    # services, sync, announce
    bar(ax, -1.5, CYCLE_MS + 2, LANE["Normal"], SERV, alpha=0.30,
        label="services (lwIP, EthIf, status)")
    bar(ax, s0, s1, LANE["Normal"], SYNC, label="sync burst, when one is due")
    bar(ax, ANNOUNCE_MS, ANNOUNCE_MS + 0.25, LANE["Normal"], EPOCH, label="announce")
    # sender: one priority, asleep 64 % of its slot
    blocked(ax, -1.5, slot0 - LEAD_MS, LANE["AboveNormal"], SENDER)
    bar(ax, slot0 - LEAD_MS, slot0, LANE["AboveNormal"], SENDER, alpha=0.55)
    bar(ax, slot0, slot1, LANE["AboveNormal"], SENDER, hatch="||||", label="sender")
    blocked(ax, slot1, CYCLE_MS + 2, LANE["AboveNormal"], SENDER)
    # BERPS: derive once per cycle in the reserved tail
    for a in (-TAIL_MS, CYCLE_MS - TAIL_MS):
        bar(ax, a, a + max(DERIVE_MS, 0.13), LANE["High"], BERPS,
            label="BERPS: derive + arm" if a < 0 else None)
    blocked(ax, -TAIL_MS + 0.13, CYCLE_MS - TAIL_MS, LANE["High"], BERPS)

    # interrupts: TIM2 above Ethernet
    for x in (-TAIL_MS, slot0 - LEAD_MS, slot0, ANNOUNCE_MS, CYCLE_MS - TAIL_MS):
        irq(ax, x, fig_style.TEXT, TIM_Y)
    for k in range(SLOT_TICKS):
        irq(ax, slot0 + (k + 1) * TICK_MS, SENDER, ETH_Y, h=0.2, lw=0.7)
    for k in range(N_EXCH):
        irq(ax, s0 + (k + 0.4) * SYNC_BURST_MS / N_EXCH, SYNC, ETH_Y, lw=1.1)
    for x in (2.2, 16.4, 26.9, 30.1):
        irq(ax, x, SYNC, ETH_Y, h=0.2, lw=0.8)

    def tag(x, text, dy, color, ha="center", y=TIM_Y):
        ax.annotate(text, xy=(x, y + 0.32), xytext=(x, TIM_Y + dy), fontsize=6.8,
                    color=color, ha=ha, va="bottom",
                    arrowprops=dict(arrowstyle="-", color=color, linewidth=0.6))
    tag(-TAIL_MS, "cycle lead:\nderive", 0.6, BERPS, ha="right")
    tag(slot0 - LEAD_MS - 0.1, "sender lead", 1.35, fig_style.TEXT, ha="right")
    tag(slot0 + 0.1, "slot start", 0.6, fig_style.TEXT, ha="left")
    tag(ANNOUNCE_MS, "epoch plane", 0.6, fig_style.TEXT)
    tag(CYCLE_MS - TAIL_MS, "next derive", 0.6, BERPS)
    ax.text(slot0 + 0.1, LANE["AboveNormal"] + BAR + 0.12, "36 % work, 64 % asleep  (zoom 1)",
            fontsize=6.8, color=SENDER, ha="left", va="bottom")
    ax.text(s0 + 0.1, LANE["Normal"] + BAR + 0.12, "right after the last frame  (zoom 2)",
            fontsize=6.8, color=SYNC, ha="left", va="bottom")
    ax.text(CYCLE_MS - TAIL_MS - 0.4, LANE["Idle"] + 0.45,
            "derive: 46 us of CPU, no wire time. It falls inside the last-ranked node's slot;\n"
            "that node's transmit ring keeps the wire busy while its sender is held off.",
            fontsize=6.8, color=BERPS, ha="right", va="center")
    ax.annotate("", xy=(CYCLE_MS - TAIL_MS + 0.05, LANE["High"] - BAR - 0.05),
                xytext=(CYCLE_MS - TAIL_MS - 0.3, LANE["Idle"] + 0.75),
                arrowprops=dict(arrowstyle="->", color=BERPS, linewidth=0.8))
    ax.text(0.6, LANE["BelowNormal"] - BAR - 0.18,
            "runs whenever nothing above it is runnable, including the gaps inside the slot",
            fontsize=6.8, color=USER, ha="left", va="top")

    ax.set_xlim(-1.5, CYCLE_MS + 2.0)
    ax.set_ylim(-0.7, TIM_Y + 2.3)
    ax.set_yticks(list(LANE.values()) + [ETH_Y, TIM_Y])
    ax.set_yticklabels(list(LANE) + ["Ethernet, UART\n(NVIC 6)", "TIM2\n(NVIC 5)"], fontsize=7.5)
    ax.grid(axis="y", alpha=0.5)
    ax.grid(axis="x", alpha=0.0)
    ax.set_xlabel("time in the cycle [ms]")
    ax.set_title("Planned: one cycle on a node of rank 3", loc="left", pad=6)


def slot_zoom(ax):
    """Steady state inside the slot: the wire paces, the sender sleeps between frames."""
    rows = {"Ethernet TX done (NVIC 6)": 3, "sender (AboveNormal)": 2,
            "services (Normal)": 1, "user code (BelowNormal)": 0}
    ax.axhspan(2.5, 3.5, color=GRAYS[3], alpha=0.35, zorder=0)
    n = 4
    for k in range(n):
        t = k * TICK_US
        irq(ax, t, SENDER, 3, h=0.28, lw=1.4)
        bar(ax, t + 3, t + 3 + SEND_US, rows["sender (AboveNormal)"], SENDER, h=0.22)
        bar(ax, t + 3 + SEND_US, t + TICK_US, rows["user code (BelowNormal)"], USER, h=0.22, alpha=0.85)
        blocked(ax, t + 3 + SEND_US, t + TICK_US, rows["sender (AboveNormal)"], SENDER)
    bar(ax, TICK_US * 2 + 60, TICK_US * 2 + 85, rows["services (Normal)"], SERV, h=0.22, alpha=0.6)

    ax.annotate("", xy=(3, 2.42), xytext=(3 + SEND_US, 2.42),
                arrowprops=dict(arrowstyle="<->", color=SENDER, linewidth=0.9))
    ax.text(3 + SEND_US / 2, 2.52, "44 us", fontsize=7, color=SENDER, ha="center", va="bottom")
    ax.annotate("", xy=(3 + SEND_US, -0.42), xytext=(TICK_US, -0.42),
                arrowprops=dict(arrowstyle="<->", color=USER, linewidth=0.9))
    ax.text((3 + SEND_US + TICK_US) / 2, -0.52, "79 us for everyone below",
            fontsize=7, color=USER, ha="center", va="top")
    ax.text(n * TICK_US + 25, 1.5,
            "Today the sender busy-waits through these gaps:\n64 % of every slot at 216 MHz.\n\n"
            "Planned: the MAC's 16-entry transmit ring holds the\nqueue, the wire paces the frames at 123.04 us,\n"
            "and one transmit-done interrupt per frame wakes\nthe sender to top the ring up.",
            fontsize=7, color=fig_style.TEXT2, ha="left", va="center")
    ax.set_xlim(-15, n * TICK_US + 330)
    ax.set_ylim(-1.1, 3.75)
    ax.set_yticks(list(rows.values()))
    ax.set_yticklabels(list(rows), fontsize=7.5)
    ax.grid(axis="y", alpha=0.5)
    ax.grid(axis="x", alpha=0.0)
    ax.set_xlabel("time inside the slot, steady state [us]")
    ax.set_title("Zoom 1: inside the slot, a send that sleeps", loc="left", pad=6)


def sync_zoom(ax):
    """Two exchanges of a burst with t4 stamped in the interrupt."""
    rows = {"Ethernet (NVIC 6)": 4, "EthIf thread": 3, "tcpip thread": 2,
            "sync worker": 1, "user code (BelowNormal)": 0}
    per = SYNC_BURST_MS * 1000 / N_EXCH
    rtt = 140.0
    ax.axhspan(3.5, 4.5, color=GRAYS[3], alpha=0.35, zorder=0)
    for k in range(2):
        t = k * per
        bar(ax, t, t + 30, rows["sync worker"], SYNC, h=0.22)
        irq(ax, t + 37, SENDER, 4, h=0.28, lw=1.0)
        bar(ax, t + 30, t + 30 + rtt, 0, USER, h=0.22, alpha=0.85)
        irq(ax, t + 30 + rtt, SYNC, 4, h=0.28, lw=1.6)
        bar(ax, t + 30 + rtt + 12, t + 30 + rtt + 40, rows["EthIf thread"], CAT[4], h=0.22)
        bar(ax, t + 30 + rtt + 40, t + 30 + rtt + 80, rows["tcpip thread"], CAT[5], h=0.22)
        bar(ax, t + 30 + rtt + 80, t + 30 + rtt + 150, rows["sync worker"], SYNC, h=0.22)
        bar(ax, t + 30 + rtt + 150, t + per, 0, USER, h=0.22, alpha=0.85)
        blocked(ax, t + 30, t + 30 + rtt + 80, rows["sync worker"], SYNC)
    a = 30 + rtt
    ax.annotate("t4 taken HERE: the interrupt writes the time\ninto a table, one entry per receive slot",
                xy=(a, 4.28), xytext=(a + 30, 4.95), fontsize=7, color=SYNC, ha="left", va="bottom",
                arrowprops=dict(arrowstyle="->", color=SYNC, linewidth=0.9))
    ax.annotate("the hook only looks the\ntime up, whenever it runs",
                xy=(a + 26, rows["EthIf thread"] - 0.22), xytext=(a + 75, 2.45), fontsize=7,
                color=fig_style.TEXT2, ha="left", va="center",
                arrowprops=dict(arrowstyle="->", color=fig_style.TEXT2, linewidth=0.9))
    ax.text(per + 25, -1.75,
            "EthIf, tcpip and the sync worker stay at osPriorityNormal, above user code.\n"
            "However long the hand-off takes, t4 no longer moves with it.",
            fontsize=7, color=fig_style.TEXT2, ha="left", va="bottom")
    ax.set_xlim(-20, 2 * per + 10)
    ax.set_ylim(-1.9, 5.9)
    ax.set_yticks(list(rows.values()))
    ax.set_yticklabels(list(rows), fontsize=7.5)
    ax.grid(axis="y", alpha=0.5)
    ax.grid(axis="x", alpha=0.0)
    ax.set_xlabel("time inside the sync burst [us]  --  the split between the three threads is schematic")
    ax.set_title("Zoom 2: a sync exchange with the stamp in the interrupt", loc="left", pad=6)


def main():
    """Render the three panels to thesis/figures/fig_cycle_timeline_planned."""
    fig_style.setup()
    fig, axes = plt.subplots(3, 1, figsize=(9.0, 11.6),
                             gridspec_kw={"height_ratios": [1.35, 0.8, 1.0]})
    overview(axes[0])
    slot_zoom(axes[1])
    sync_zoom(axes[2])
    handles, labels = axes[0].get_legend_handles_labels()
    fig.suptitle("PLANNED: who runs when, at which priority  (216 MHz; durations measured, levels proposed)",
                 x=0.06, ha="left", fontsize=11, y=0.997)
    fig.legend(handles, labels, loc="upper left", ncol=6, fontsize=7.5,
               bbox_to_anchor=(0.055, 0.98))
    fig.tight_layout(rect=(0, 0, 1, 0.955))
    save(fig, "fig_cycle_timeline_planned")


if __name__ == "__main__":
    main()
