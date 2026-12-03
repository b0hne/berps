#!/usr/bin/env python3
"""What the spread axis means on the two loss maps: the deterministic phase and the random spread.

The first loss map (fig_loss_map_3d_full, fig_loss_map_bars) sweeps the phase p.
BERPS_PHASE_PCT scales every board's slotted start toward the cycle boundary:
board k starts at p % of the tick where the slotted schedule would put it. The
starts stay evenly spaced, in priority order, and every cycle is the same. At
p = 0 % all eleven start together at the boundary; at p = 100 % the fleet is
back to back.

The second loss map (fig_loss_map_poisson_3d) sweeps the spread W.
BERPS_SPREAD_PCT (thesis/recordings/spread_poisson.patch) lets every board draw
its start at random from [0, W % of (268 - its width)], fresh in every cycle and
independently of the other boards: a Poisson process conditioned on eleven
arrivals. W = 0 % is the same point as p = 0 %.

The top row draws the first definition at three phases for one load; the two
strips below draw the second definition over three consecutive cycles, with the
starts taken from the firmware's own generator (splitmix64 of UID key and cycle
number) at arbitrary cycle numbers. Underneath each, the switch port queue of
fig_phase_sweep (191 frames, one frame out per tick); the random strips carry
the queue from one cycle into the next, as the Monte Carlo model of
poisson_fill.py does.

Usage:
    python3 scripts/test_picture/fig_spread_explainer.py
"""
import os
import sys

from matplotlib.patches import Rectangle
from matplotlib.text import Text

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_loss_map as flm  # noqa: E402
import fig_phase_sweep as fps  # noqa: E402
import fig_style  # noqa: E402
from fig_style import plt, save  # noqa: E402
from multirate_sim import FLEET_KEYS  # noqa: E402  (UID keys in priority order 0..10)

FRAMES = 250           # one load for every panel: inside the Poisson map's soft edge
PHASES = [0, 25, 100]  # the first map's floor, its first clean phase, the slotted fleet
SPREADS = [25, 100]
FIRST_CYCLE = 100000   # arbitrary; the strips show FIRST_CYCLE .. FIRST_CYCLE + 2
WARMUP = 20            # cycles simulated before the strip so the queue carry is settled
CYCLE = 268
LANE_COLOR = "#7d8794"   # the load explainer's send windows
GHOST = "#9aa3ae"        # where the board sits in the slotted layout
WINDOW = "#e3e7ec"       # where a random burst may land
MASK64 = (1 << 64) - 1
SLIDE_FONT_SCALE = 1.35   # every text of the slide variant, so it stays readable on a beamer page


def splitmix_start(uid_key, cycle, span):
    """The start tick the spread patch draws for one board in one cycle.

    Args:
        uid_key: the board's berps_uid_key().
        cycle: the scheduler's cycle number.
        span: the largest start allowed, W % of (268 - width), in ticks.

    Returns:
        The start tick, uniform over 0..span.
    """
    z = ((uid_key << 32) ^ cycle ^ 0x9E3779B97F4A7C15) & MASK64
    z = ((z ^ (z >> 30)) * 0xBF58476D1CE4E5B9) & MASK64
    z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & MASK64
    z ^= z >> 31
    return z % (span + 1)


def run_queue(arrivals, queue=0):
    """Push per-tick arrivals through the port queue.

    Args:
        arrivals: frames offered in each tick.
        queue: frames already waiting when the first tick starts.

    Returns:
        (depth, lost, queue) with the frames left waiting after each tick, the
        frames dropped, and the queue carried past the last tick.
    """
    depth, lost = [], 0
    for a in arrivals:
        queue += a
        if queue > fps.QUEUE_CAP:
            lost += queue - fps.QUEUE_CAP
            queue = fps.QUEUE_CAP
        queue = max(queue - 1, 0)
        depth.append(queue)
    return depth, lost, queue


def phase_cycle(pkts, phase):
    """Starts, queue depth and loss of one cycle of the first map.

    Args:
        pkts: frames per board in priority order.
        phase: BERPS_PHASE_PCT.

    Returns:
        (starts, slotted, depth, lost).
    """
    slotted, acc = [], 0
    for n in pkts:
        slotted.append(acc)
        acc += n
    starts = [s * phase // 100 for s in slotted]
    arrivals = [0] * CYCLE
    for s, n in zip(starts, pkts):
        for t in range(s, s + n):
            arrivals[t] += 1
    depth, lost, _ = run_queue(arrivals)
    return starts, slotted, depth, lost


def spread_cycles(pkts, w_pct):
    """Starts, windows and queue of three consecutive cycles of the second map.

    Args:
        pkts: frames per board in priority order.
        w_pct: BERPS_SPREAD_PCT.

    Returns:
        (cycles, spans, depth, lost, carry_in) where cycles holds the start list
        of each shown cycle, spans each board's largest start, depth the queue
        over the three cycles, lost the frames dropped per shown cycle, and
        carry_in the frames already waiting when the strip begins.
    """
    spans = [(CYCLE - n) * w_pct // 100 for n in pkts]
    queue, cycles, depth, lost, carry_in = 0, [], [], [], 0
    for c in range(FIRST_CYCLE - WARMUP, FIRST_CYCLE + 3):
        starts = [splitmix_start(k, c, sp) for k, sp in zip(FLEET_KEYS, spans)]
        arrivals = [0] * CYCLE
        for s, n in zip(starts, pkts):
            for t in range(s, s + n):
                arrivals[t] += 1
        if c == FIRST_CYCLE:
            carry_in = queue
        d, l, queue = run_queue(arrivals, queue)
        if c >= FIRST_CYCLE:
            cycles.append(starts)
            depth += d
            lost.append(l)
    return cycles, spans, depth, lost, carry_in


def lanes_axis(ax, width):
    """Shared styling of a send-window axis: priority lanes, no x ticks."""
    ax.set_ylim(11, -1)
    ax.set_yticks([0, 10])
    ax.set_yticklabels(["prio 0", "prio 10"], fontsize=6.5)
    ax.set_xlim(0, width)
    ax.set_xticks([])
    ax.grid(False)
    for side in ("top", "right", "bottom"):
        ax.spines[side].set_visible(False)
    ax.tick_params(length=0)


def queue_axis(ax, depth, width, label):
    """Draw the port queue under a send-window axis.

    Args:
        ax: the axis.
        depth: frames waiting after each tick.
        width: x extent in ticks.
        label: True to put the y label on this axis.
    """
    ax.fill_between(range(len(depth)), depth, color=flm.MEASURED, alpha=0.25, linewidth=0)
    ax.plot(range(len(depth)), depth, color=flm.MEASURED, linewidth=1.0)
    ax.axhline(fps.QUEUE_CAP, color=flm.EXPECTED, linewidth=1.0, linestyle=flm.DASH)
    ax.set_xlim(0, width)
    ax.set_ylim(0, 260)
    ax.set_yticks([0, 191])
    ax.set_yticklabels(["0", "191"], fontsize=7)
    ax.tick_params(labelsize=7)
    for side in ("top", "right"):
        ax.spines[side].set_visible(False)
    if label:
        ax.set_ylabel("in port queue", fontsize=7.5)


def verdict(depth, lost):
    """Peak and loss of one stretch of queue, as a short label."""
    if lost == 0:
        return f"peak {max(depth)} waiting, no loss", fig_style.TEXT
    return f"peak {max(depth)} waiting, {100.0 * lost / FRAMES:.1f} % lost", flm.EXPECTED


def phase_row(fig, gs, pkts):
    """The first map's definition: one cycle at each of PHASES."""
    for col, phase in enumerate(PHASES):
        starts, slotted, depth, lost = phase_cycle(pkts, phase)
        ax = fig.add_subplot(gs[0, col])
        for pri, (s, g, n) in enumerate(zip(starts, slotted, pkts)):
            if phase < 100:
                ax.add_patch(Rectangle((g, pri - 0.38), n, 0.76, facecolor="none",
                                       edgecolor=GHOST, linewidth=0.6))
            ax.broken_barh([(s, n)], (pri - 0.38, 0.76), facecolor=LANE_COLOR, edgecolor="none")
        lanes_axis(ax, CYCLE)
        if col > 0:
            ax.set_yticklabels([])
        ax.set_title(f"p = {phase} %", fontsize=9, color=fig_style.TEXT, pad=3)
        if col == 0:
            ax.text(0, -3.4, "First map, phase p: the same layout in every cycle", fontsize=9,
                    color=fig_style.TEXT, ha="left", va="bottom")

        axq = fig.add_subplot(gs[1, col])
        queue_axis(axq, depth, CYCLE, col == 0)
        if col > 0:
            axq.set_yticklabels([])
        axq.set_xticks([0, 134, 268])
        axq.set_xlabel("tick of the cycle", fontsize=7)
        text, color = verdict(depth, lost)
        axq.text(0.97, 0.93, text, transform=axq.transAxes, ha="right", va="top",
                 fontsize=7, color=color)


def spread_strip(fig, gs, pkts, w_pct, last):
    """The second map's definition: three consecutive cycles at one spread."""
    cycles, spans, depth, lost, carry_in = spread_cycles(pkts, w_pct)
    width = 3 * CYCLE
    ax = fig.add_subplot(gs[0, 0])
    for i, starts in enumerate(cycles):
        base = i * CYCLE
        for pri, (s, sp, n) in enumerate(zip(starts, spans, pkts)):
            ax.add_patch(Rectangle((base, pri - 0.38), sp + n, 0.76, facecolor=WINDOW,
                                   edgecolor="none"))
            ax.broken_barh([(base + s, n)], (pri - 0.38, 0.76), facecolor=LANE_COLOR,
                           edgecolor="none")
        if i > 0:
            ax.axvline(base, color=fig_style.TEXT2, linewidth=0.8)
        label = "cycle n" if i == 0 else f"cycle n+{i}"
        ax.text(base + CYCLE / 2, -1.3, label, ha="center", va="bottom", fontsize=7.5,
                color=fig_style.TEXT2)
    lanes_axis(ax, width)
    lo, hi = min(spans), max(spans)
    reach = f"0 to {lo}" if lo == hi else f"0 to {lo}-{hi}"
    ax.set_title(f"Second map, spread W = {w_pct} %: each board starts at a random tick "
                 f"{reach}, drawn again every cycle",
                 fontsize=9, color=fig_style.TEXT, pad=14, loc="left")

    axq = fig.add_subplot(gs[1, 0])
    queue_axis(axq, depth, width, True)
    for i in range(1, 3):
        axq.axvline(i * CYCLE, color=fig_style.TEXT2, linewidth=0.8)
    axq.set_xticks([0, CYCLE, 2 * CYCLE, 3 * CYCLE])
    for i in range(3):
        text, color = verdict(depth[i * CYCLE:(i + 1) * CYCLE], lost[i])
        axq.text((i + 0.97) * CYCLE, 240, text, ha="right", va="top", fontsize=7, color=color)
    if carry_in:
        axq.text(4, 240, f"{carry_in} carried in", ha="left", va="top", fontsize=7,
                 color=fig_style.TEXT2)
    if last:
        axq.set_xlabel("tick, three consecutive cycles (1 tick = 123.05 µs, 268 ticks = 33 ms)",
                       fontsize=7)


def main():
    """Render the spread explainer to thesis/figures/fig_spread_explainer."""
    os.chdir(flm.REPO)
    fig_style.setup()
    pkts = flm.ws.boards(FRAMES)
    fig = plt.figure(figsize=(7.4, 8.6))
    outer = fig.add_gridspec(3, 1, height_ratios=[1.0, 0.9, 0.9], hspace=0.62,
                             left=0.09, right=0.98, bottom=0.06, top=0.84)
    phase_row(fig, outer[0].subgridspec(2, 3, height_ratios=[1.0, 0.75], hspace=0.12,
                                        wspace=0.08), pkts)
    for i, w in enumerate(SPREADS):
        spread_strip(fig, outer[i + 1].subgridspec(2, 1, height_ratios=[1.0, 0.75],
                                                   hspace=0.12), pkts, w, i == len(SPREADS) - 1)

    fig.text(0.02, 0.985, f"What the spread axis means on the two loss maps "
             f"({FRAMES} frames per cycle, 11 boards)", fontsize=11, color=fig_style.TEXT,
             va="top")
    fig.text(0.02, 0.955,
             "First map, phase p: board k starts at p % of its slotted start (outline). "
             "Evenly spaced, same order, identical every cycle.",
             fontsize=8, color=fig_style.TEXT2, va="top")
    fig.text(0.02, 0.933,
             "Second map, spread W: each board draws its start from W % of the cycle's free room "
             "(light band), independently and fresh each cycle.",
             fontsize=8, color=fig_style.TEXT2, va="top")
    fig.text(0.02, 0.911,
             "p = 0 % and W = 0 % are the same point: all eleven start at the boundary. "
             "Dashed red: the port queue's 191 frames; beyond that frames drop.",
             fontsize=8, color=fig_style.TEXT2, va="top")
    save(fig, "fig_spread_explainer")
    slide()


def slide(frames=268, pct=25):
    """The same percentage under both definitions at full load, one row, shaped for a 16:9 slide.

    Left: one cycle of the first map at phase pct (every cycle looks like it).
    Right: three consecutive cycles of the second map at spread pct. Both share
    the tick scale, so one cycle is equally wide on both sides.

    Args:
        frames: load in frames per cycle.
        pct: the phase and the spread, in percent.
    """
    pkts = flm.ws.boards(frames)

    def label(depth, lost):
        """Peak and lost frame count of one cycle."""
        if lost == 0:
            return f"peak {max(depth)}\nno loss", fig_style.TEXT
        return f"peak {max(depth)}\n{lost} frames lost", flm.EXPECTED

    fig = plt.figure(figsize=(7.2, 3.6))
    gs = fig.add_gridspec(2, 2, width_ratios=[1, 3], height_ratios=[1.0, 0.95], hspace=0.12,
                          wspace=0.10, left=0.10, right=0.99, bottom=0.20, top=0.80)
    starts, slotted, depth, lost = phase_cycle(pkts, pct)
    ax = fig.add_subplot(gs[0, 0])
    for pri, (s, g, n) in enumerate(zip(starts, slotted, pkts)):
        ax.add_patch(Rectangle((g, pri - 0.38), n, 0.76, facecolor="none", edgecolor=GHOST,
                               linewidth=0.6))
        ax.broken_barh([(s, n)], (pri - 0.38, 0.76), facecolor=LANE_COLOR, edgecolor="none")
    lanes_axis(ax, CYCLE)
    ax.set_title(f"first map, p = {pct} %\nsame every cycle",
                 fontsize=8.5, color=fig_style.TEXT, pad=4, loc="left")
    axq = fig.add_subplot(gs[1, 0])
    queue_axis(axq, depth, CYCLE, True)
    axq.set_ylim(0, 340)   # room above the cap for the two-line label
    axq.set_xticks([0, CYCLE])
    text, color = label(depth, lost)
    axq.text(0.97 * CYCLE, 335, text, ha="right", va="top", fontsize=7, color=color)

    cycles, spans, depth, lost, _ = spread_cycles(pkts, pct)
    ax = fig.add_subplot(gs[0, 1])
    for i, st in enumerate(cycles):
        base = i * CYCLE
        for pri, (s, sp, n) in enumerate(zip(st, spans, pkts)):
            ax.add_patch(Rectangle((base, pri - 0.38), sp + n, 0.76, facecolor=WINDOW,
                                   edgecolor="none"))
            ax.broken_barh([(base + s, n)], (pri - 0.38, 0.76), facecolor=LANE_COLOR,
                           edgecolor="none")
        if i > 0:
            ax.axvline(base, color=fig_style.TEXT2, linewidth=0.8)
    lanes_axis(ax, 3 * CYCLE)
    ax.set_yticklabels([])
    ax.set_title(f"second map, W = {pct} %\nrandom starts, drawn again in each of three "
                 f"consecutive cycles", fontsize=8.5, color=fig_style.TEXT, pad=4,
                 loc="left")
    axq = fig.add_subplot(gs[1, 1])
    queue_axis(axq, depth, 3 * CYCLE, False)
    axq.set_ylim(0, 340)
    axq.set_yticklabels([])
    for i in range(1, 3):
        axq.axvline(i * CYCLE, color=fig_style.TEXT2, linewidth=0.8)
    axq.set_xticks([0, CYCLE, 2 * CYCLE, 3 * CYCLE])
    for i in range(3):
        text, color = label(depth[i * CYCLE:(i + 1) * CYCLE], lost[i])
        axq.text((i + 0.97) * CYCLE, 335, text, ha="right", va="top",
                 fontsize=7, color=color)
    fig.text(0.55, 0.0, f"tick (268 per 33 ms cycle) · {frames} frames per cycle\noutline: "
             "slotted start · light band: where a random start may land · dashed: 191-frame "
             "port queue", ha="center", va="bottom", fontsize=7, color=fig_style.TEXT2)
    for t in fig.findobj(Text):   # a slide shows the figure at about half its size
        t.set_fontsize(t.get_fontsize() * SLIDE_FONT_SCALE)
    save(fig, "fig_spread_explainer_slide")


if __name__ == "__main__":
    main()
