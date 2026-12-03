#!/usr/bin/env python3
"""One cycle on one node with the interrupt layer drawn in, and a zoom into a sync burst.

Top panel: x = time in the cycle, y = FreeRTOS priority, plus one lane above the
tasks for the interrupts, which all sit at NVIC priority 5 and preempt every task:
TIM2 CH4 (cycle probe), CH3 (lead wake), CH2 (slot start), CH1 (epoch-plane wake),
the Ethernet TX-complete interrupts of the slot's frames and the Ethernet RX
interrupts of the sync replies.

Bottom panel: two of the burst's eight exchanges, in microseconds. The three
threads a reply passes through -- EthIf, tcpip, sync worker -- all run at
osPriorityNormal, so they are drawn as rows rather than as priority lanes. It marks
where the arrival timestamp t4 is taken today (in the EthIf thread, after a
semaphore hand-off) and where it would be taken if it moved into the interrupt.

MEASURED at 216 MHz, 2026-09-20 (t451 and the on-board bench): slot 24 ticks of
123.05 us, sendto 44.0 us per data frame, schedule pass 46 us, sync burst 3.5 ms
for 8 sequential exchanges (about 440 us each), round trip 140 us.
SCHEMATIC: how the 440 us of one exchange split between the three threads. That
split has not been measured; the bars show order and ownership, not durations.

Usage:
    python3 scripts/test_picture/fig_cycle_timeline_irq.py
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_style  # noqa: E402
from fig_style import CAT, GRAYS, plt, save  # noqa: E402

CYCLE_MS = 33.0
LEAD_MS = 0.5
TICK_MS = 0.12305
SLOT_TICKS = 24
OFFSET_MS = 6.0            # a node of rank 3 at the evaluation load
PASS_MS = 0.046            # schedule pass at 216 MHz, measured
SYNC_GUARD_MS = 1.0
SYNC_BURST_MS = 3.5        # measured at 216 MHz
N_EXCH = 8
ANNOUNCE_MS = 21.0         # where this node's announce moment happens to fall

LANE = {"Idle": 0, "Low": 1, "BelowNormal": 2, "Normal": 3,
        "AboveNormal": 4, "High": 5, "Realtime": 6}
IRQ_Y = 7.35
SENDER, BERPS, SYNC, SERV = CAT[0], CAT[1], CAT[2], GRAYS[1]
ETHRX, ETHTX, TIM, EPOCH = CAT[2], CAT[0], fig_style.TEXT, CAT[3]
BAR = 0.30


def bar(ax, x0, x1, y, color, h=BAR, alpha=1.0, label=None):
    """A task running: a filled bar centred on y.

    Args:
        ax: target axes.
        x0, x1: start and end on the x axis.
        y: centre of the bar.
        color: fill colour.
        h: half height.
        alpha: fill alpha.
        label: legend label.
    """
    ax.fill_between([x0, x1], y - h, y + h, color=color, alpha=alpha, linewidth=0.8,
                    edgecolor=fig_style.SURFACE, label=label, zorder=3)


def blocked(ax, x0, x1, y, color):
    """A task that exists but is blocked: a thin dotted line."""
    ax.plot([x0, x1], [y, y], color=color, linewidth=1.0, linestyle=(0, (1, 2)),
            alpha=0.7, zorder=2)


def irq(ax, x, color, y=IRQ_Y, h=0.32, lw=1.3):
    """One interrupt: a short vertical tick in the interrupt lane."""
    ax.plot([x, x], [y - h, y + h], color=color, linewidth=lw, zorder=4,
            solid_capstyle="butt")


def overview(ax):
    """The whole cycle, tasks by priority, interrupts in their own lane on top."""
    slot0 = OFFSET_MS
    slot1 = slot0 + SLOT_TICKS * TICK_MS
    lead = slot0 - LEAD_MS
    step_end = slot1 + 2.0
    s0, s1 = slot1 + SYNC_GUARD_MS, slot1 + SYNC_GUARD_MS + SYNC_BURST_MS

    ax.axvspan(slot0, slot1, color=SENDER, alpha=0.07, zorder=0)
    ax.axhspan(IRQ_Y - 0.55, IRQ_Y + 0.55, color=GRAYS[3], alpha=0.35, zorder=0)

    blocked(ax, -1.5, lead, LANE["Normal"], SENDER)
    bar(ax, lead, slot0, LANE["High"], SENDER, label="sender")
    bar(ax, slot0, slot1, LANE["AboveNormal"], SENDER)
    blocked(ax, slot1, CYCLE_MS + 2, LANE["Normal"], SENDER)

    bar(ax, slot0, slot0 + 0.2, LANE["AboveNormal"], BERPS, label="BERPS task")
    blocked(ax, slot0 + 0.2, step_end, LANE["AboveNormal"], BERPS)
    bar(ax, step_end, step_end + max(PASS_MS, 0.12), LANE["AboveNormal"], BERPS)
    blocked(ax, step_end + 0.12, CYCLE_MS + 2, LANE["AboveNormal"], BERPS)

    for a, b in ((-1.5, lead), (slot1, CYCLE_MS + 2)):
        bar(ax, a, b, LANE["Normal"], SERV, alpha=0.30,
            label="services (lwIP, EthIf, status)" if a < 0 else None)
    bar(ax, s0, s1, LANE["Normal"], SYNC, label="sync burst, 8 exchanges")
    bar(ax, ANNOUNCE_MS, ANNOUNCE_MS + 0.25, LANE["Normal"], EPOCH, label="epoch plane: announce")

    # interrupts
    irq(ax, 0.0, TIM)
    irq(ax, lead, TIM)
    irq(ax, slot0, TIM)
    irq(ax, CYCLE_MS - LEAD_MS, TIM)
    irq(ax, CYCLE_MS, TIM)
    irq(ax, ANNOUNCE_MS, TIM)
    for k in range(SLOT_TICKS):
        irq(ax, slot0 + (k + 1) * TICK_MS, ETHTX, h=0.2, lw=0.7)
    for k in range(N_EXCH):
        irq(ax, s0 + (k + 0.4) * SYNC_BURST_MS / N_EXCH, ETHRX, lw=1.1)
    for x in (2.2, 16.4, 26.9, 30.1):   # announces of other nodes arriving
        irq(ax, x, ETHRX, h=0.2, lw=0.8)

    def tag(x, text, dy, color, ha="center"):
        ax.annotate(text, xy=(x, IRQ_Y + 0.34), xytext=(x, IRQ_Y + dy), fontsize=6.8,
                    color=color, ha=ha, va="bottom",
                    arrowprops=dict(arrowstyle="-", color=color, linewidth=0.6))
    tag(0.0, "CH4\ncycle", 0.75, TIM)
    tag(lead - 0.1, "CH3 lead", 1.45, TIM, ha="right")
    tag(slot0 + 0.1, "CH2 slot start", 0.75, TIM, ha="left")
    tag((slot0 + slot1) / 2 + 0.4, "24 x ETH TX done", 2.15, ETHTX, ha="left")
    tag((s0 + s1) / 2, "8 x ETH RX: sync replies", 1.45, ETHRX, ha="left")
    tag(ANNOUNCE_MS, "CH1 epoch plane", 0.75, TIM)
    tag(27.0, "ETH RX: others' announces", 1.45, ETHRX)
    tag(CYCLE_MS, "CH3, CH4", 0.75, TIM)

    ax.annotate("zoom below", xy=((s0 + s1) / 2, LANE["Normal"] - BAR),
                xytext=((s0 + s1) / 2 + 3.0, LANE["Low"] + 0.2), fontsize=7.5,
                color=SYNC, ha="left",
                arrowprops=dict(arrowstyle="->", color=SYNC, linewidth=0.9))
    ax.text(step_end + 0.3, LANE["AboveNormal"] + BAR + 0.1, "schedule pass, 46 us",
            fontsize=6.8, color=BERPS, ha="left", va="bottom")

    ax.set_xlim(-1.5, CYCLE_MS + 2.0)
    ax.set_ylim(-0.7, IRQ_Y + 3.1)
    ax.set_yticks(list(LANE.values()) + [IRQ_Y])
    ax.set_yticklabels(list(LANE) + ["interrupts\n(all NVIC 5)"], fontsize=7.5)
    ax.grid(axis="y", alpha=0.5)
    ax.grid(axis="x", alpha=0.0)
    ax.set_xlabel("time in the cycle [ms]")
    ax.set_title("One cycle on one node, with the interrupt layer", loc="left", pad=6)


def zoom(ax):
    """Two exchanges of the burst, in microseconds; split between threads is schematic."""
    rows = {"interrupt (NVIC 5)": 4, "EthIf thread": 3, "tcpip thread": 2,
            "sync worker": 1, "everything else at Normal,\nidle, user code": 0}
    per = SYNC_BURST_MS * 1000 / N_EXCH      # about 440 us per exchange
    rtt = 140.0
    ax.axhspan(3.5, 4.5, color=GRAYS[3], alpha=0.35, zorder=0)

    for k in range(2):
        t = k * per
        bar(ax, t, t + 30, rows["sync worker"], SYNC, h=0.22)             # build + sendto
        irq(ax, t + 37, ETHTX, y=4, h=0.28, lw=1.0)                        # TX done
        bar(ax, t + 30, t + 30 + rtt, 0, SERV, h=0.22, alpha=0.45)         # worker blocked
        irq(ax, t + 30 + rtt, ETHRX, y=4, h=0.28, lw=1.6)                  # reply arrives
        bar(ax, t + 30 + rtt + 12, t + 30 + rtt + 40, rows["EthIf thread"], CAT[4], h=0.22)
        bar(ax, t + 30 + rtt + 40, t + 30 + rtt + 80, rows["tcpip thread"], CAT[5], h=0.22)
        bar(ax, t + 30 + rtt + 80, t + 30 + rtt + 150, rows["sync worker"], SYNC, h=0.22)
        bar(ax, t + 30 + rtt + 150, t + per, 0, SERV, h=0.22, alpha=0.45)
        blocked(ax, t + 30, t + 30 + rtt + 80, rows["sync worker"], SYNC)

    a = 30 + rtt
    ax.annotate("t4 taken HERE today:\nin the EthIf thread, after a\nsemaphore hand-off",
                xy=(a + 14, rows["EthIf thread"] + 0.22), xytext=(a + 45, 3.62),
                fontsize=7, color=fig_style.TEXT, ha="left", va="bottom",
                arrowprops=dict(arrowstyle="->", color=fig_style.TEXT2, linewidth=0.9))
    ax.annotate("...and here if the stamp\nmoves into the interrupt",
                xy=(a, 4.28), xytext=(a - 25, 5.0), fontsize=7, color=ETHRX, ha="right",
                va="bottom", arrowprops=dict(arrowstyle="->", color=ETHRX, linewidth=0.9))
    ax.annotate("", xy=(30, -0.62), xytext=(a, -0.62),
                arrowprops=dict(arrowstyle="<->", color=fig_style.TEXT2, linewidth=0.9))
    ax.text((30 + a) / 2, -0.72, "round trip 140 us (measured)", fontsize=7,
            color=fig_style.TEXT2, ha="center", va="top")
    ax.annotate("", xy=(0, -1.22), xytext=(per, -1.22),
                arrowprops=dict(arrowstyle="<->", color=fig_style.TEXT2, linewidth=0.9))
    ax.text(per / 2, -1.32, "one exchange, about 440 us (3.5 ms burst / 8, measured)",
            fontsize=7, color=fig_style.TEXT2, ha="center", va="top")
    ax.text(per + 25, -1.8,
            "EthIf, tcpip and the sync worker all run at osPriorityNormal.\n"
            "While a task above them runs, the hand-off to EthIf waits,\n"
            "and t4 is late by exactly that wait.",
            fontsize=7, color=fig_style.TEXT2, ha="left", va="bottom")

    ax.set_xlim(-20, 2 * per + 10)
    ax.set_ylim(-1.9, 5.9)
    ax.set_yticks(list(rows.values()))
    ax.set_yticklabels(list(rows), fontsize=7.5)
    ax.grid(axis="y", alpha=0.5)
    ax.grid(axis="x", alpha=0.0)
    ax.set_xlabel("time inside the sync burst [us]  --  the split between the three threads is schematic")
    ax.set_title("Zoom: two of the eight exchanges of a sync burst", loc="left", pad=6)


def main():
    """Render both panels to thesis/figures/fig_cycle_timeline_irq."""
    fig_style.setup()
    fig, axes = plt.subplots(2, 1, figsize=(9.0, 8.6), gridspec_kw={"height_ratios": [1.25, 1.0]})
    overview(axes[0])
    zoom(axes[1])
    handles, labels = axes[0].get_legend_handles_labels()
    fig.suptitle("Who runs when, at which priority: as the firmware is today (216 MHz)",
                 x=0.06, ha="left", fontsize=11, y=0.995)
    fig.legend(handles, labels, loc="upper left", ncol=5, fontsize=7.5,
               bbox_to_anchor=(0.055, 0.972))
    fig.tight_layout(rect=(0, 0, 1, 0.935))
    save(fig, "fig_cycle_timeline_irq")


if __name__ == "__main__":
    main()
