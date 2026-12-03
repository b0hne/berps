#!/usr/bin/env python3
"""The loss map as it fills in: expected in red, measured in blue.

Every run the sweep plans is drawn from the queue model
in red before it happens; a finished run replaces its red point in blue.

Top: fleet loss against the load (frames per cycle), one curve per phase. The
part of a phase's descent not yet run is the model, red and dashed; the runs
are blue dots on a solid line. Bottom: the phase x load plane. Every planned
run is a small red dot, the first lossless load the model expects a red ring
and the model's boundary a red dashed line; finished runs are blue (filled =
lossy, ring = lossless) and the highest lossless load per phase draws the
measured boundary in solid blue.

Reads thesis/recordings/width_search_results.tsv (lossy means loss after the
first 10 s) and the earlier phase-sweep recordings t195-t217; loss percentages
come from each run's sink_ts.csv. The title says how far the sweep has got and
which run is on the fleet, from width_search.log.
thesis/recordings/loss_map_watch.sh re-runs this after every finished run.

Usage:
    python3 scripts/test_picture/fig_loss_map.py
"""
import datetime
import os
import re
import sys

from matplotlib.lines import Line2D

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(REPO, "thesis", "recordings"))
import fig_style  # noqa: E402
from fig_style import plt, save  # noqa: E402
import fig_phase_sweep as fps  # noqa: E402
import width_search as ws  # noqa: E402

PHASES = [0, 5, 10, 15, 20]
END_PHASE = 25        # the full cycle is lossless here (t210): where the sweep stops
EXPECTED = "#e34948"  # palette slot 8 (red)
MEASURED = "#2a78d6"  # palette slot 1 (blue)
DASH = (0, (4, 2))
EXPECTED_RUNS = 172
LAST_PRIOR_TAG = 217  # t195-t217 are the phase sweeps; t219 up belong to the loss map


def model_boundary(phase):
    """Largest load (frames) the queue model carries without loss at this phase."""
    for frames in range(ws.TOP_FRAMES, ws.FLOOR_FRAMES - 1, -1):
        if fps.model_loss_pct(ws.boards(frames), phase) == 0:
            return frames
    return ws.FLOOR_FRAMES


def model_loss(phase, frames):
    """Queue-model loss in percent at one point."""
    return fps.model_loss_pct(ws.boards(frames), phase)


def runs():
    """Every finished run on the map: dicts with tag, phase, frames, loss (%), lossy, new."""
    out = []
    for r in fps.measured_runs():
        if int(r["tag"][1:]) > LAST_PRIOR_TAG:
            continue
        lost_after = ws.steady_lost(ws.rec_dir(r["tag"]))
        out.append({"tag": r["tag"], "phase": r["phase"], "frames": r["frames"],
                    "loss": r["loss"], "lossy": bool(lost_after), "new": False})
    for r in ws.load_results():
        d = ws.rec_dir(r["tag"])
        delivered, lost = fps.sink_totals(d) if d else (0, int(r["lost_after_10s"]))
        out.append({"tag": r["tag"], "phase": int(r["phase"]), "frames": int(r["frames"]),
                    "loss": 100.0 * lost / (delivered + lost) if delivered + lost else 0.0,
                    "lossy": r["verdict"] == "lossy", "new": True})
    return out


def running_now(done_tags):
    """'t220, phase 0 %, 263 frames' for the run on the fleet, or None."""
    if not os.path.exists(ws.LOG):
        return None
    pat = re.compile(r"phase (\d+) %: t-width-p\d+-f(\d+)(?:-r2)? \((t\d+)\)")
    done = ("did not finish", "chain complete", "driver exited", "stopped, the probe")
    current = None
    with open(ws.LOG) as f:
        for line in f:
            m = pat.search(line)
            if m:
                current = None if m.group(3) in done_tags else \
                    f"{m.group(3)}, phase {m.group(1)} %, {m.group(2)} frames"
            elif any(mark in line for mark in done):
                current = None  # the probe failed, or the sweep ended: nothing on the fleet
    return current


def dot(ax, x, y, color, lossless, zorder):
    """One run marker: small filled dot when lossy, larger ring when lossless."""
    ax.plot(x, y, linestyle="none", marker="o",
            markersize=4.6 if lossless else 2.6,
            markerfacecolor=fig_style.SURFACE if lossless else color,
            markeredgecolor=color, markeredgewidth=1.0 if lossless else 0, zorder=zorder)


def main():
    os.chdir(REPO)
    fig_style.setup()
    pts = runs()
    new = [p for p in pts if p["new"]]
    fig, (ax_a, ax_b) = plt.subplots(2, 1, figsize=(5.9, 6.6),
                                     gridspec_kw={"height_ratios": [1, 1.05], "hspace": 0.42})

    # ---- top: loss against load, one curve per phase ---------------------------
    lo_frames = min([model_boundary(0)] + [p["frames"] for p in pts if p["phase"] in PHASES]) - 5
    for phase in PHASES:
        mine = [p for p in pts if p["phase"] == phase]
        lowest = min((p["frames"] for p in mine), default=ws.TOP_FRAMES)
        pending = list(range(model_boundary(phase) - 2, lowest + 1))
        if pending:
            ax_a.plot(pending, [model_loss(phase, f) for f in pending], color=EXPECTED,
                      linewidth=1.2, linestyle=DASH, zorder=2)
        label_y = model_loss(phase, ws.TOP_FRAMES)
        if mine:
            by_frames = {}
            for p in mine:
                by_frames.setdefault(p["frames"], []).append(p["loss"])
            xs = sorted(by_frames)
            ys = [sum(by_frames[x]) / len(by_frames[x]) for x in xs]
            ax_a.plot(xs, ys, color=MEASURED, linewidth=1.4, zorder=3)
            ax_a.plot(xs, ys, linestyle="none", marker="o", markersize=3.6, markerfacecolor=MEASURED,
                      markeredgecolor=fig_style.SURFACE, markeredgewidth=0.6, zorder=4)
            if xs[-1] == ws.TOP_FRAMES:
                label_y = ys[-1]
        ax_a.annotate(f"{phase} %", (ws.TOP_FRAMES, label_y), xytext=(6, 0),
                      textcoords="offset points", va="center", fontsize=8, color=fig_style.TEXT)
    ax_a.legend(handles=[Line2D([], [], color=EXPECTED, linewidth=1.2, linestyle=DASH,
                                label="expected (queue model)"),
                         Line2D([], [], color=MEASURED, linewidth=1.4, marker="o", markersize=3.6,
                                markeredgecolor=fig_style.SURFACE, label="measured")],
                loc="upper left", fontsize=7.5, title="phase on each curve", title_fontsize=7.5)
    ax_a.set_xlim(lo_frames, ws.TOP_FRAMES + 9)
    ax_a.set_ylim(-0.6, 22)
    ax_a.set_yticks(range(0, 21, 5))
    ax_a.set_xlabel("load [frames per cycle]")
    ax_a.set_ylabel("fleet loss [% of frames sent]")

    # ---- bottom: the phase x load plane ---------------------------------------
    phase_axis = list(range(0, 28))
    bound = [model_boundary(p) for p in phase_axis]
    ax_b.plot(phase_axis, bound, color=EXPECTED, linewidth=1.2, linestyle=DASH, zorder=2)
    for phase in PHASES + [END_PHASE]:
        b = model_boundary(phase)
        done = {p["frames"] for p in pts if p["phase"] == phase}
        planned = [f for f in range(b + 1, ws.TOP_FRAMES + 1) if f not in done]
        if planned:
            dot(ax_b, [phase] * len(planned), planned, EXPECTED, False, 3)
        if b not in done:
            dot(ax_b, [phase], [b], EXPECTED, True, 3)
    for p in pts:
        if p["phase"] <= 27:
            dot(ax_b, [p["phase"]], [p["frames"]], MEASURED, not p["lossy"], 4)
    clean_phases = sorted({p["phase"] for p in pts if p["phase"] <= 27 and not p["lossy"]})
    edge = [(ph, max(p["frames"] for p in pts if p["phase"] == ph and not p["lossy"])) for ph in clean_phases]
    if edge:
        ax_b.plot([e[0] for e in edge], [e[1] for e in edge], color=MEASURED, linewidth=1.6, zorder=3)
    ax_b.legend(handles=[Line2D([], [], color=EXPECTED, linestyle="none", marker="o", markersize=2.6,
                                label="expected lossy run"),
                         Line2D([], [], color=EXPECTED, linestyle="none", marker="o", markersize=4.6,
                                markerfacecolor=fig_style.SURFACE, label="expected first lossless"),
                         Line2D([], [], color=EXPECTED, linewidth=1.2, linestyle=DASH,
                                label="expected boundary"),
                         Line2D([], [], color=MEASURED, linestyle="none", marker="o", markersize=2.6,
                                label="measured lossy run"),
                         Line2D([], [], color=MEASURED, linestyle="none", marker="o", markersize=4.6,
                                markerfacecolor=fig_style.SURFACE, label="measured lossless run"),
                         Line2D([], [], color=MEASURED, linewidth=1.6, label="measured boundary")],
                loc="lower right", fontsize=7, ncol=2)
    ax_b.set_xlim(-1.5, 27.5)
    ax_b.set_xticks(range(0, 26, 5))
    ax_b.set_ylim(min(bound + [p["frames"] for p in pts]) - 22, ws.TOP_FRAMES + 4)
    ax_b.set_xlabel("slot offsets scaled to [% of the schedule's spacing]")
    ax_b.set_ylabel("load [frames per cycle]")

    # ---- progress title --------------------------------------------------------
    head = f"Loss map: {len(new)} of ~{EXPECTED_RUNS} runs done"
    detail = []
    if new:
        last = new[-1]
        detail.append(f"last {last['tag']}: phase {last['phase']} %, {last['frames']} frames, "
                      f"{last['loss']:.2f} % lost (model {model_loss(last['phase'], last['frames']):.2f} %)")
    now = running_now({p["tag"] for p in new})
    if now:
        detail.append(f"on the fleet: {now}")
    detail.append(f"updated {datetime.datetime.now():%a %H:%M}")
    fig.text(0.01, 0.995, head, fontsize=10, color=fig_style.TEXT, va="top")
    fig.text(0.01, 0.965, " · ".join(detail), fontsize=7.5, color=fig_style.TEXT2, va="top")
    fig.subplots_adjust(top=0.92)
    save(fig, "fig_loss_map")
    print(f"  {head}; {' · '.join(detail)}")


if __name__ == "__main__":
    main()
