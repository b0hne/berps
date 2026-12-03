#!/usr/bin/env python3
"""Per-node delivered rate and one-way delay against the breathing load cycle.

This is the graceful-degradation view. The breathing load drives the top three
priorities up and down on a 60 s triangle from the shared corrected clock, so
demand crosses the cycle's capacity twice a minute. The question the figure
answers is what the scheduler gives up when it runs out of airtime.

The answer is visible in the two panels together, and it is why both are here:
delay stays flat while the *lowest priority* node's rate collapses to zero.
The system degrades by shedding the tail, not by delaying everyone. A delay
plot alone would look like nothing happening.

Note the delay column measures transit only. berps_test_payload_send() stamps
the payload immediately before handing it to the stack, so slot-wait time is
excluded by construction; a node that is denied contributes no samples at all
rather than a large delay. That is what makes the rate panel indispensable.

Two views:
  time    rate and delay against capture time, raw bins.
  fold    the same, folded onto one 60 s breathing period. Needs the
          t_unix_us column (sink >= 2026-07-31); many cycles average into one
          curve, so a two-hour capture resolves the response to the second.

Usage:
  scripts/breathe_response.py time <recording-dir> [--out fig.png]
  scripts/breathe_response.py fold <recording-dir> [--period-s 60] [--out fig.png]
"""
import argparse
import csv
import os
import statistics as st

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

# Priority per board, from the pri= field of the status log. Kept here rather
# than parsed so the figure legends order by priority even when a capture's
# status log is absent.
PRI = {"524D80A4": 0, "772DEDD5": 1, "5063650F": 2, "4E862DD5": 3,
       "549AD464": 4, "FB2B349C": 5, "E3152B2F": 6}


def load(recdir):
    """Return {uid: [(t_s, t_unix_us, d_pkts, lat_med), ...]} from sink_ts.csv.

    Packet counts in the file are cumulative, so they are differenced here into
    a per-bin delivered count. The first bin of each node is dropped: it has no
    predecessor and its delta would be the whole cumulative total.
    """
    path = os.path.join(recdir, "sink_ts.csv")
    rows, prev = {}, {}
    with open(path) as f:
        for r in csv.reader(f):
            if not r or not r[0][:1].isdigit() or len(r) < 8:
                continue
            uid, t, cum = r[1], float(r[0]), int(r[2])
            lat = int(r[5])
            tu = int(r[8]) if len(r) > 8 else 0
            if uid in prev:
                rows.setdefault(uid, []).append((t, tu, cum - prev[uid], lat))
            prev[uid] = cum
    return rows


def fold(rows, period_s):
    """Collapse every cycle onto one period, keyed by phase in seconds.

    Returns {uid: (phases, median_rate, median_lat)}. Bins with no usable
    latency (the node was shed, so it sent nothing) contribute to the rate
    series as zero but are left out of the latency series, which keeps a shed
    node from dragging the delay curve toward a value it never experienced.
    """
    out = {}
    for uid, series in rows.items():
        by_phase_rate, by_phase_lat = {}, {}
        for _, tu, d, lat in series:
            if not tu:
                continue
            ph = int((tu / 1e6) % period_s)
            by_phase_rate.setdefault(ph, []).append(d)
            if lat >= 0:
                by_phase_lat.setdefault(ph, []).append(lat)
        if not by_phase_rate:
            continue
        ph = sorted(by_phase_rate)
        out[uid] = (ph,
                    [st.median(by_phase_rate[p]) for p in ph],
                    [st.median(by_phase_lat[p]) if p in by_phase_lat else None
                     for p in ph])
    return out


def draw(series, out, title, xlabel):
    """Two stacked panels sharing an x axis: delivered rate, then delay."""
    fig, (ax1, ax2) = plt.subplots(2, 1, figsize=(10, 7), sharex=True)
    for uid in sorted(series, key=lambda u: PRI.get(u, 99)):
        x, rate, lat = series[uid]
        label = f"pri {PRI.get(uid, '?')}"
        c = f"C{PRI.get(uid, 7)}"
        ax1.plot(x, rate, linewidth=1.1, color=c, label=label)
        xs = [a for a, b in zip(x, lat) if b is not None]
        ys = [b for b in lat if b is not None]
        ax2.plot(xs, ys, linewidth=1.1, color=c, label=label)
    ax1.set_ylabel("delivered (pkts/bin)")
    ax1.grid(alpha=0.3)
    ax1.legend(ncol=7, fontsize=8, loc="upper center")
    ax1.set_title(title, fontsize=10, loc="left")
    ax2.set_ylabel("one-way delay (µs)")
    ax2.set_xlabel(xlabel)
    ax2.grid(alpha=0.3)
    fig.tight_layout()
    fig.savefig(out, dpi=150)
    print(f"saved -> {out}")


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=["time", "fold"])
    ap.add_argument("recdir")
    ap.add_argument("--period-s", type=float, default=60.0)
    ap.add_argument("--out", default="breathe_response.png")
    a = ap.parse_args()

    rows = load(a.recdir)
    name = os.path.basename(a.recdir.rstrip("/"))
    if a.mode == "fold":
        series = fold(rows, a.period_s)
        if not series:
            raise SystemExit("no t_unix_us column: capture predates the sink "
                             "change, use 'time' mode instead")
        draw(series, a.out, f"{name} — folded on {a.period_s:.0f}s breathing period",
             "phase within breathing period (s)")
    else:
        series = {u: ([r[0] for r in v], [r[2] for r in v],
                      [r[3] if r[3] >= 0 else None for r in v])
                  for u, v in rows.items()}
        draw(series, a.out, name, "capture time (s)")


if __name__ == "__main__":
    main()
