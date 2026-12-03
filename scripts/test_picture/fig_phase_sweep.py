#!/usr/bin/env python3
"""Fleet loss against slot phase: the phase sweeps next to the queue model.

Every recording of a phase-sweep tag (t195-t204, t208-t217, t219-t241) is
described by its own env.txt (BERPS_PHASE_PCT, BERPS_LOAD_PCT, BERPS_TOPUP_N)
and counted from its sink_ts.csv, whose last complete row carries the sink's
exact sequence-gap totals. run.log's loss% column is rounded to 0.01 % per
board and is not used. A run still in progress (no "sink ran" line in run.log
yet) is skipped, so the figure can be regenerated while a sweep is running.

Measured runs are dots, the tick-level queue model a dashed line, one colour
per offered load. The model: eleven boards in priority order, each sending one
frame per tick from its slot offset scaled by the phase and floored to whole
ticks, as phase_sweep2.patch does; the switch port drains one frame per tick
into a queue capped at QUEUE_CAP frames. The cap is fitted to 268 frames at
phase 0 (t195, t200) and 10 % (t208).

Usage:
    python3 scripts/test_picture/fig_phase_sweep.py
"""
import csv
import glob
import os
import sys

from matplotlib.lines import Line2D

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fig_style  # noqa: E402
from fig_style import plt, save, CAT  # noqa: E402

REC = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                   "..", "..", "thesis", "recordings")

TAGS = ([f"t{n}" for n in range(195, 205)] + [f"t{n}" for n in range(208, 218)]
        + [f"t{n}" for n in range(219, 242)])
FLEET_N = 11
FAIR_PKTS = 24    # BERPS_FAIR_PKTS at eleven boards on the 123.05 us lattice
QUEUE_CAP = 191   # frames, fitted to phase 0 and 10 % at 268 frames
# (frames/cycle, LOAD_PCT, TOPUP_N) in colour order; colour follows the load
LOADS = [(268, 100, 4), (253, 96, 0), (242, 92, 0)]


def packets_per_board(load_pct, topup_n):
    """Packet counts in priority order, as berps_nr_of_test_payload_packets sizes them.

    Args:
        load_pct: BERPS_LOAD_PCT of the run.
        topup_n: BERPS_TOPUP_N, the number of top priorities given one extra packet.
    Returns:
        List of FLEET_N packet counts, pri 0 first.
    """
    base = FAIR_PKTS * load_pct // 100
    return [base + (1 if pri < topup_n else 0) for pri in range(FLEET_N)]


def model_loss_pct(pkts, phase_pct):
    """Tick-level queue model: lost frames as a percentage of the frames sent.

    Args:
        pkts: packet counts in priority (slot) order.
        phase_pct: BERPS_PHASE_PCT, 0..100.
    Returns:
        Loss in percent of one cycle's frames.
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
    for a in arrivals:
        queue += a
        if queue > QUEUE_CAP:
            lost += queue - QUEUE_CAP
            queue = QUEUE_CAP
        queue = max(queue - 1, 0)
    return 100.0 * lost / sum(pkts)


def read_env(d):
    """env.txt -> {name: value} with the trailing U of unsigned literals dropped."""
    env = {}
    with open(os.path.join(d, "env.txt")) as f:
        for line in f:
            if "=" in line:
                k, v = line.strip().split("=", 1)
                env[k] = v.rstrip("U")
    return env


def finished(d):
    """True once the sink has written its closing summary into run.log."""
    path = os.path.join(d, "run.log")
    if not os.path.exists(path):
        return False
    with open(path) as f:
        return any(line.startswith("sink ran") for line in f)


def sink_totals(d):
    """Fleet (delivered, lost) from the last sink_ts.csv row that has every board.

    Returns:
        Tuple of delivered packets and lost packets, summed over the fleet.
    """
    by_t = {}
    with open(os.path.join(d, "sink_ts.csv")) as f:
        for r in csv.DictReader(f):
            row = by_t.setdefault(float(r["t_s"]), [0, 0, 0])
            row[0] += int(r["cum_pkts"])
            row[1] += int(r["cum_lost"])
            row[2] += 1
    t_last = max(t for t, row in by_t.items() if row[2] == FLEET_N)
    return by_t[t_last][0], by_t[t_last][1]


def measured_runs():
    """Every finished phase-sweep recording as a dict, in tag order."""
    runs = []
    for tag in TAGS:
        for d in sorted(glob.glob(os.path.join(REC, f"*_test_{tag}_*"))):
            if not finished(d):
                print(f"  {tag}: in progress, skipped")
                continue
            env = read_env(d)
            load_pct = int(env["BERPS_LOAD_PCT"])
            topup_n = int(env.get("BERPS_TOPUP_N", "0"))
            pkts = packets_per_board(load_pct, topup_n)
            delivered, lost = sink_totals(d)
            runs.append({"tag": tag, "frames": sum(pkts), "pkts": pkts,
                         "phase": int(env["BERPS_PHASE_PCT"]),
                         "delivered": delivered, "lost": lost,
                         "loss": 100.0 * lost / (delivered + lost)})
    return runs


def main():
    fig_style.setup()
    runs = measured_runs()
    fig, ax = plt.subplots(figsize=(5.9, 3.0))
    phases = list(range(0, 101))

    print(f"  {'tag':>5} {'frames':>6} {'phase':>5} {'delivered':>11} "
          f"{'lost':>10} {'loss %':>8} {'model %':>8}")
    for i, (frames, load_pct, topup_n) in enumerate(LOADS):
        color = CAT[i]
        pkts = packets_per_board(load_pct, topup_n)
        model = [model_loss_pct(pkts, p) for p in phases]
        ax.plot(phases, model, color=color, linewidth=1.4,
                linestyle=(0, (4, 2)), zorder=2)
        # direct label left of the curve's phase-0 start, in the margin, clear of every line
        ax.annotate(str(frames), (0, model[0]), xytext=(-7, 0),
                    textcoords="offset points", fontsize=8, ha="right",
                    va="center", color=fig_style.TEXT)

        mine = [r for r in runs if r["frames"] == frames]
        for r in mine:
            print(f"  {r['tag']:>5} {frames:>6} {r['phase']:>5} "
                  f"{r['delivered']:>11,} {r['lost']:>10,} {r['loss']:>8.4f} "
                  f"{model_loss_pct(pkts, r['phase']):>8.2f}")
        if mine:
            ax.plot([r["phase"] for r in mine], [r["loss"] for r in mine],
                    linestyle="none", marker="o", markersize=5.5,
                    markerfacecolor=color, markeredgecolor=fig_style.SURFACE,
                    markeredgewidth=1.0, zorder=3)

    handles = [Line2D([], [], color=CAT[i], linewidth=1.4, linestyle=(0, (4, 2)),
                      marker="o", markersize=5, markeredgecolor=fig_style.SURFACE,
                      label=f"{frames} frames/cycle")
               for i, (frames, _, _) in enumerate(LOADS)]
    handles += [Line2D([], [], color=fig_style.TEXT2, linestyle="none",
                       marker="o", markersize=5, label="measured, 20 min per run"),
                Line2D([], [], color=fig_style.TEXT2, linewidth=1.4,
                       linestyle=(0, (4, 2)),
                       label=f"queue model, port queue {QUEUE_CAP} frames")]
    ax.legend(handles=handles, loc="upper right", fontsize=8)

    ax.set_xlim(-9, 102)
    ax.set_ylim(-0.8, 21.5)
    ax.set_xticks(range(0, 101, 10))
    ax.set_yticks(range(0, 21, 5))
    ax.set_xlabel("slot offsets scaled to [% of the schedule's spacing]")
    ax.set_ylabel("fleet loss [% of frames sent]")
    save(fig, "fig_phase_sweep")


if __name__ == "__main__":
    main()
