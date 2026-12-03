#!/usr/bin/env python3
"""Draw the slots a BERPS_SLOT_PROBE capture actually recorded.

slot_overlap.py answers "do slots collide, and how often". This answers "what
does the schedule look like", which is the question a multi-rate run raises: a
node with period 3 owns a slot on every third cycle and nothing in between, and
no counter in the status log shows that shape.

Two panels, because the schedule has two structures worth seeing.

  top     a Gantt of consecutive cycles. Each bar is one board transmitting.
          Under multi-rate the periods are visible directly: rows with a bar
          every cycle, every second, every thirtieth.
  bottom  the same intervals folded modulo the cycle, over a longer window.
          This is the schedule's layout: where in the cycle each board sits and
          whether the bands are disjoint. Overlap between rows here is a
          scheduling failure, not a drawing artefact.

The fold assumes the cycle length is fixed and the fleet is synchronized, which
holds while a time server is present. Do not fold a holdover capture: the boards
drift apart by design and the bands would smear into meaningless stripes.

Channel to board mapping is not recorded anywhere, so channels are labelled by
their measured period and median width, which identify them unambiguously in a
multi-rate run.

Usage:
  scripts/slot_plot.py <recording-dir> --out fig.png
  scripts/slot_plot.py <dir> --out f.png --skip-s 300 --gantt-s 1.5 --fold-s 20
"""
import argparse
import os
import statistics as st
import sys

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
from matplotlib.patches import Rectangle  # noqa: E402

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from slot_overlap import intervals  # noqa: E402

CYCLE_US = 33000.0


def load(path, min_windows):
    """Intervals from the directory's VCD, refusing a boundary capture."""
    if os.path.isdir(path):
        if not os.path.isfile(os.path.join(path, "PROBE_SLOT_OCCUPANCY.txt")):
            raise SystemExit(
                f"{path} is not marked as a slot-occupancy capture. On a boundary\n"
                f"capture PB14 carries a 1 us pulse and every 'slot' drawn here\n"
                f"would be an artefact.")
        vcds = sorted(f for f in os.listdir(path) if f.endswith(".vcd"))
        if not vcds:
            raise SystemExit(f"no .vcd in {path}")
        path = os.path.join(path, vcds[0])
    return intervals(path, min_windows)


def describe(chans, span_s):
    """Label each channel by measured period and width; both are diagnostic."""
    busiest = max(len(v) for v in chans.values())
    out = {}
    for name, iv in chans.items():
        period = round(busiest / len(iv))
        width = st.median(e - s for s, e in iv)
        out[name] = (period, width, len(iv))
    return out


def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("capture")
    ap.add_argument("--out", default="slot_plot.png")
    ap.add_argument("--skip-s", type=float, default=300.0,
                    help="drop the start: the estimator climbs for a minute or two")
    ap.add_argument("--gantt-s", type=float, default=1.5)
    ap.add_argument("--fold-s", type=float, default=20.0)
    ap.add_argument("--cycle-us", type=float, default=None,
                    help="default: measure it from the capture")
    ap.add_argument("--min-windows", type=int, default=50)
    a = ap.parse_args()

    chans = load(a.capture, a.min_windows)
    if not chans:
        raise SystemExit("no high periods found — is this a probe build?")
    # Fold on the cycle the capture actually shows, not the nominal 33.000 ms.
    # The fleet runs 33.003 ms and the analyser has its own timebase error; over
    # 600 cycles a 3 us mismatch smears every band by ~1.8 ms and manufactures
    # overlaps that are not there. Span over count averages out per-cycle jitter.
    if a.cycle_us is None:
        busiest = max(chans, key=lambda k: len(chans[k]))
        st_ = [s for s, _ in chans[busiest]]
        a.cycle_us = (st_[-1] - st_[0]) / (len(st_) - 1)
        print(f"  cycle measured from {busiest}: {a.cycle_us:.3f} us")
    origin = min(s for iv in chans.values() for s, _ in iv)
    meta = describe(chans, 0)
    order = sorted(chans, key=lambda k: -meta[k][1])   # widest slot at the top

    fig, (ax_g, ax_f) = plt.subplots(2, 1, figsize=(10, 7))
    colors = {n: f"C{i}" for i, n in enumerate(order)}

    # --- top: consecutive cycles -------------------------------------------
    t0 = origin + a.skip_s * 1e6
    t1 = t0 + a.gantt_s * 1e6
    for row, name in enumerate(order):
        per, width, n = meta[name]
        for s, e in chans[name]:
            if e < t0 or s > t1:
                continue
            ax_g.add_patch(Rectangle(((s - t0) / 1000.0, row - 0.38),
                                     (e - s) / 1000.0, 0.76,
                                     facecolor=colors[name], edgecolor="none"))
    for c in range(int(a.gantt_s * 1e6 / a.cycle_us) + 1):
        ax_g.axvline(c * a.cycle_us / 1000.0, color="0.85", lw=0.6, zorder=0)
    ax_g.set_xlim(0, a.gantt_s * 1000.0)
    ax_g.set_ylim(-0.6, len(order) - 0.4)
    ax_g.set_yticks(range(len(order)))
    ax_g.set_yticklabels([f"{n}  1/{meta[n][0]}" for n in order], fontsize=8)
    ax_g.set_xlabel(f"time (ms), grey lines every {a.cycle_us/1000:.0f} ms cycle")
    ax_g.set_title(f"slots over {a.gantt_s:g} s "
                   f"({int(a.gantt_s*1e6/a.cycle_us)} cycles), "
                   f"from t+{a.skip_s:g} s", fontsize=10)
    ax_g.grid(axis="x", alpha=0)

    # --- bottom: folded onto one cycle -------------------------------------
    f1 = t0 + a.fold_s * 1e6
    for row, name in enumerate(order):
        per, width, n = meta[name]
        seg = [(s, e) for s, e in chans[name] if t0 <= s <= f1]
        for s, e in seg:
            ph = (s - origin) % a.cycle_us
            w = min(e - s, a.cycle_us - ph)        # clip a send that wraps
            ax_f.add_patch(Rectangle((ph / 1000.0, row - 0.38), w / 1000.0, 0.76,
                                     facecolor=colors[name], edgecolor="none",
                                     alpha=0.35))
    ax_f.set_xlim(0, a.cycle_us / 1000.0)
    ax_f.set_ylim(-0.6, len(order) - 0.4)
    ax_f.set_yticks(range(len(order)))
    ax_f.set_yticklabels([f"{n}  {meta[n][1]/1000:.1f} ms" for n in order], fontsize=8)
    ax_f.set_xlabel("phase within the cycle (ms)")
    ax_f.set_title(f"the same slots folded onto one cycle, {a.fold_s:g} s of traffic "
                   f"— disjoint bands mean an exclusive schedule", fontsize=10)

    fig.tight_layout()
    fig.savefig(a.out, dpi=150)
    print(f"  channels, widest slot first:")
    for n in order:
        per, width, cnt = meta[n]
        print(f"    {n}  period 1/{per:<3d} width {width:7.0f} us  {cnt:,} sends")
    print(f"  saved -> {a.out}")


if __name__ == "__main__":
    main()
